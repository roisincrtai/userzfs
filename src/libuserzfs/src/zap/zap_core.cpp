// zap_core.cpp — micro and fat ZAP decoding over plain blocks (spec S11).
#include "zap_core.h"
#include "zap_format.h"

#include "../codec/byteorder.h"

#include <algorithm>
#include <cstring>

namespace userzfs::zap {

using codec::load16;
using codec::load32;
using codec::load64;

namespace {

Error corrupt(const std::string& what) { return makeError(UZFS_ECORRUPT, "ZAP: " + what); }

bool isPowerOfTwo(uint64_t v) { return v != 0 && (v & (v - 1)) == 0; }

int log2Exact(uint64_t v) {
    int s = 0;
    while ((uint64_t(1) << s) < v) ++s;
    return s;
}

// The largest block a fat ZAP may use here.  S11 §4.7 allows up to the pool's
// maximum block size, which this layer does not know; 16 MiB bounds it.
constexpr uint32_t kFatMaxBlock = 1u << 24;

// Big-endian integers of `size` bytes packed in an array payload (S11 §3.7).
uint64_t loadBigEndian(const uint8_t* p, unsigned size) {
    uint64_t v = 0;
    for (unsigned i = 0; i < size; ++i) v = (v << 8) | p[i];
    return v;
}

} // namespace

// ---------------------------------------------------------------------------
// Fat ZAP leaf (S11 §3.5, §3.6)

struct EntryChunk {
    uint8_t intSize = 0;
    uint16_t next = kChainEnd, nameChunk = kChainEnd, nameLength = 0, valueChunk = kChainEnd, valueLength = 0;
    uint32_t cd = 0;
    uint64_t hash = 0;
};

class LeafView {
public:
    static Result<LeafView> parse(dmu::BlockData block, uint32_t blockSize, int blockShift) {
        LeafView v;
        v.m_block = std::move(block);
        v.m_order = v.m_block.order;
        v.m_bucketBits = blockShift - 5;                       // w = bs - 5 (S11 §3.5.2)
        v.m_chunks = uint16_t(5 * (blockSize / 128) - 2);      // C = 5B/128 - 2 (S11 §3.5)
        v.m_chunkBase = kLeafHeaderSize + blockSize / 16;
        const uint8_t* p = v.m_block.data();
        if (load64(p + leafhdr::blockType, v.m_order) != kBlockTypeLeaf) return corrupt("leaf block type");
        if (load32(p + leafhdr::magic, v.m_order) != kLeafMagic) return corrupt("leaf magic");
        // S11 §8 question 1: a chained-leaf link is not part of the current format.
        if (load64(p + leafhdr::reserved, v.m_order) != 0)
            return makeError(UZFS_ENOTSUP, "ZAP: chained leaves are not supported");
        v.m_prefix = load64(p + leafhdr::prefix, v.m_order);
        v.m_prefixLen = load16(p + leafhdr::prefixLen, v.m_order);
        v.m_entries = load16(p + leafhdr::entries, v.m_order);
        v.m_flags = p[leafhdr::flags];
        if (v.m_flags & ~kLeafFlagCdSorted) return makeError(UZFS_ENOTSUP, "ZAP: unknown leaf flags");
        if (v.m_prefixLen > 63 || v.m_prefix >= (uint64_t(1) << v.m_prefixLen)) return corrupt("leaf prefix");
        return v;
    }

    uint64_t prefix() const { return m_prefix; }
    unsigned prefixLen() const { return m_prefixLen; }
    uint16_t entries() const { return m_entries; }
    uint16_t chunks() const { return m_chunks; }
    unsigned bucketBits() const { return m_bucketBits; }
    bool cdSorted() const { return (m_flags & kLeafFlagCdSorted) != 0; }

    // Does hash H fall in this leaf's prefix (S11 §5.4.2 step 4)?
    bool covers(uint64_t hash) const { return m_prefixLen == 0 || (hash >> (64 - m_prefixLen)) == m_prefix; }

    // The w hash bits after the p prefix bits (S11 §3.5.2).  Written as a
    // left then right shift so that p + w > 64 yields zero low bits.
    uint64_t bucket(uint64_t hash) const { return (hash << m_prefixLen) >> (64 - m_bucketBits); }

    uint16_t bucketHead(uint64_t b) const { return load16(m_block.data() + kLeafHeaderSize + 2 * b, m_order); }

    Result<EntryChunk> entry(uint16_t c) const {
        if (c >= m_chunks) return corrupt("chunk index out of range");
        const uint8_t* p = chunk(c);
        if (p[0] != kChunkEntry) return corrupt("expected an entry chunk");
        EntryChunk e;
        e.intSize = p[1];
        e.next = load16(p + 2, m_order);
        e.nameChunk = load16(p + 4, m_order);
        e.nameLength = load16(p + 6, m_order);
        e.valueChunk = load16(p + 8, m_order);
        e.valueLength = load16(p + 10, m_order);
        e.cd = load32(p + 12, m_order);
        e.hash = load64(p + 16, m_order);
        if (e.intSize != 1 && e.intSize != 2 && e.intSize != 4 && e.intSize != 8) return corrupt("value integer size");
        if (e.nameLength == 0) return corrupt("empty key");
        return e;
    }

    // Concatenated payload of the array chain starting at `first`, exactly
    // `length` bytes (S11 §3.7).  The chain must have ceil(length / 21) chunks.
    Result<std::vector<uint8_t>> array(uint16_t first, uint64_t length) const {
        std::vector<uint8_t> out;
        out.reserve(length);
        uint16_t c = first;
        while (out.size() < length) {
            if (c == kChainEnd) return corrupt("array chain too short");
            if (c >= m_chunks) return corrupt("chunk index out of range");
            const uint8_t* p = chunk(c);
            if (p[0] != kChunkArray) return corrupt("expected an array chunk");
            const uint64_t take = std::min<uint64_t>(kChunkPayload, length - out.size());
            out.insert(out.end(), p + 1, p + 1 + take);
            c = load16(p + 22, m_order);
        }
        if (c != kChainEnd) return corrupt("array chain too long");
        return out;
    }

private:
    const uint8_t* chunk(uint16_t c) const { return m_block.data() + m_chunkBase + kChunkSize * uint32_t(c); }

    dmu::BlockData m_block;
    ByteOrder m_order = ByteOrder::Little;
    uint64_t m_prefix = 0;
    unsigned m_prefixLen = 0, m_bucketBits = 0;
    uint16_t m_entries = 0, m_chunks = 0;
    uint32_t m_chunkBase = 0;
    uint8_t m_flags = 0;
};

// ---------------------------------------------------------------------------
// Pointer table (S11 §3.4): embedded in block 0, or external blocks.  Keeps
// the last external block it read.

class PointerTable {
public:
    explicit PointerTable(ZapCore& core) : m_core(core) {}

    uint64_t size() const { return uint64_t(1) << m_core.m_header.tableShift; }

    Result<uint64_t> entry(uint64_t j) {
        const uint32_t B = m_core.m_blockSize;
        const FatHeader& h = m_core.m_header;
        if (h.tableBlocks == 0)   // S11 §3.4.1: entry j at B/2 + 8j of block 0
            return load64(m_core.m_block0.data() + B / 2 + 8 * j, m_core.m_block0.order);
        auto block = tableBlock(j);
        if (!block) return block.error();
        const dmu::BlockData& tb = **block;
        return load64(tb.data() + 8 * (j % (B / 8)), tb.order);
    }

    // First index >= j whose entry is non-zero, or size() if none.  Scans
    // each table block once.
    Result<uint64_t> nextNonZero(uint64_t j) {
        for (; j < size(); ++j) {
            auto e = entry(j);
            if (!e) return e.error();
            if (*e != 0) return j;
        }
        return j;
    }

private:
    // S11 §3.4.2: entry j is word j mod (B/8) of block table block + j / (B/8).
    Result<dmu::BlockData*> tableBlock(uint64_t j) {
        const uint64_t id = m_core.m_header.tableBlock + j / (m_core.m_blockSize / 8);
        if (!m_cached || m_cachedId != id) {
            auto b = m_core.fetch(id);
            if (!b) return b.error();
            m_cached = std::move(*b);
            m_cachedId = id;
        }
        return &*m_cached;
    }

    ZapCore& m_core;
    std::optional<dmu::BlockData> m_cached;
    uint64_t m_cachedId = 0;
};

// ---------------------------------------------------------------------------
// Opening

Result<std::shared_ptr<ZapCore>> ZapCore::open(BlockFetcher fetch, uint32_t blockSize) {
    if (!fetch) return makeError(UZFS_EINVAL, "ZAP: no block source");
    if (blockSize < 512) return corrupt("block size below 512");
    std::shared_ptr<ZapCore> core(new ZapCore(std::move(fetch), blockSize));
    auto b0 = core->fetch(0);
    if (!b0) return b0.error();
    core->m_block0 = std::move(*b0);
    // S11 §2.3: the first word of block 0 tells the form.
    const uint64_t type = load64(core->m_block0.data(), core->m_block0.order);
    Result<void> r = type == kBlockTypeMicro    ? core->openMicro()
                     : type == kBlockTypeHeader ? core->openFat()
                                                : Result<void>(corrupt("block 0 is neither a micro ZAP nor a fat ZAP header"));
    if (!r) return r.error();
    return core;
}

Result<dmu::BlockData> ZapCore::fetch(uint64_t blockId) {
    auto b = m_fetch(blockId);
    if (!b) return b.error();
    if (b->size() != m_blockSize) return corrupt("block " + std::to_string(blockId) + " has the wrong size");
    return b;
}

Result<void> ZapCore::openMicro() {
    // S11 §3.2, §6: one block, a multiple of 512 bytes, at most 1 MiB.
    if (m_blockSize % 512 != 0 || m_blockSize > kMicroMaxBlock) return corrupt("micro ZAP block size");
    const uint8_t* p = m_block0.data();
    const ByteOrder o = m_block0.order;
    m_micro = true;
    m_salt = load64(p + 8, o);
    m_normFlags = load64(p + 16, o);
    m_flags = 0;   // S11 §3.2.1: a micro ZAP acts as flags = 0
    if (m_salt == 0) return corrupt("zero salt");
    if (!validNormFlags(m_normFlags)) return corrupt("invalid normalisation flags");
    return {};
}

Result<void> ZapCore::openFat() {
    if (!isPowerOfTwo(m_blockSize) || m_blockSize > kFatMaxBlock) return corrupt("fat ZAP block size");
    m_blockShift = log2Exact(m_blockSize);
    const uint8_t* p = m_block0.data();
    const ByteOrder o = m_block0.order;
    if (load64(p + fathdr::magic, o) != kFatMagic) return corrupt("fat ZAP magic");
    FatHeader& h = m_header;
    h.tableBlock = load64(p + fathdr::tableBlock, o);
    h.tableBlocks = load64(p + fathdr::tableBlocks, o);
    h.tableShift = load64(p + fathdr::tableShift, o);
    h.nextTableBlock = load64(p + fathdr::nextTableBlock, o);
    h.blocksCopied = load64(p + fathdr::blocksCopied, o);
    h.freeBlock = load64(p + fathdr::freeBlock, o);
    h.leafCount = load64(p + fathdr::leafCount, o);
    h.entryCount = load64(p + fathdr::entryCount, o);
    m_salt = load64(p + fathdr::salt, o);
    m_normFlags = load64(p + fathdr::normFlags, o);
    m_flags = load64(p + fathdr::flags, o);

    // S11 §4.4.
    if (m_flags & ~kZapFlagsKnown) return makeError(UZFS_ENOTSUP, "ZAP: unknown ZAP flags");
    if ((m_flags & kZapFlagPreHashed) && !(m_flags & kZapFlagBinaryKeys)) return corrupt("pre-hashed without binary keys");
    // S11 §4.5, §6.
    if (!validNormFlags(m_normFlags)) return corrupt("invalid normalisation flags");
    if ((m_flags & kZapFlagBinaryKeys) && m_normFlags != 0) return corrupt("normalisation on binary keys");
    if (m_salt == 0 && !(m_flags & kZapFlagPreHashed)) return corrupt("zero salt");

    // S11 §3.4, §6: the pointer table the reader uses.
    const uint64_t t = h.tableShift;
    if (h.tableBlocks == 0) {
        if (h.tableBlock != 0 || t != uint64_t(m_blockShift - 4)) return corrupt("embedded pointer table shape");
    } else {
        // 2^t = m * B/8, so m is a power of two and t = bs - 3 + log2 m.
        if (!isPowerOfTwo(h.tableBlocks) || t != uint64_t(m_blockShift - 3 + log2Exact(h.tableBlocks)))
            return corrupt("external pointer table shape");
        if (h.tableBlock == 0 || h.tableBlock >= h.freeBlock || h.tableBlocks > h.freeBlock - h.tableBlock)
            return corrupt("external pointer table location");
    }
    if (t > uint64_t(hashBits() - 2)) return corrupt("pointer table too large");
    return {};
}

// ---------------------------------------------------------------------------
// Names

uint64_t ZapCore::matchFlags(MatchMode mode) const {
    switch (mode) {
    case MatchMode::Exact: return 0;
    case MatchMode::Normalised: return m_normFlags;
    case MatchMode::NormalisedCaseSensitive: return m_normFlags & ~kNormUpper;
    }
    return 0;
}

Result<bool> ZapCore::namesMatch(std::string_view stored, const ZapQuery& query) const {
    if (query.mode == MatchMode::Exact) return stored == query.name;
    const uint64_t f = matchFlags(query.mode);
    auto a = zapPrepareName(stored, f);
    if (!a) return a.error();
    auto b = zapPrepareName(query.name, f);
    if (!b) return b.error();
    return *a == *b;
}

Result<uint64_t> ZapCore::queryHash(const ZapQuery& query) const {
    uint64_t raw = 0;
    if (query.binary) {
        raw = zapHashKey(query.words, m_salt, m_flags);
    } else {
        // S11 §5.4: every mode hashes the query's hashed form for the full flags.
        auto h = zapHashChecked(query.name, m_salt, m_normFlags);
        if (!h) return h.error();
        raw = *h;
    }
    return zapTruncateHash(raw, hashBits());
}

// ---------------------------------------------------------------------------
// Public operations

Result<ZapEntry> ZapCore::lookup(const ZapQuery& query) {
    const bool binaryZap = (m_flags & kZapFlagBinaryKeys) != 0;
    if (query.binary != binaryZap)
        return makeError(UZFS_EINVAL, binaryZap ? "ZAP has binary keys" : "ZAP has string keys");
    if (query.binary && query.words.empty()) return makeError(UZFS_EINVAL, "empty binary key");
    if (!query.binary && query.name.find('\0') != std::string_view::npos)
        return makeError(UZFS_EINVAL, "ZAP names cannot contain NUL");
    return m_micro ? microLookup(query) : fatLookup(query);
}

Result<void> ZapCore::forEach(const std::function<bool(const ZapEntry&)>& fn) {
    return m_micro ? microForEach(fn) : fatForEach(fn);
}

Result<uint64_t> ZapCore::count() {
    if (!m_micro) return m_header.entryCount;   // S11 §5.5
    uint64_t n = 0;
    const uint8_t* p = m_block0.data();
    for (uint32_t i = 1; i < m_blockSize / kMicroSlotSize; ++i)
        if (p[kMicroSlotSize * i + kMicroNameOffset] != 0) ++n;
    return n;
}

// ---------------------------------------------------------------------------
// Micro ZAP (S11 §3.2, §5.4.1)

namespace {

// The name of a used micro slot, or an error if it has no NUL in its field.
Result<std::string_view> microName(const uint8_t* slot) {
    const char* name = reinterpret_cast<const char*>(slot + kMicroNameOffset);
    const size_t len = strnlen(name, kMicroNameField);
    if (len == kMicroNameField) return corrupt("micro ZAP name without NUL");
    return std::string_view(name, len);
}

} // namespace

Result<ZapEntry> ZapCore::microLookup(const ZapQuery& query) {
    const uint8_t* p = m_block0.data();
    const ByteOrder o = m_block0.order;
    std::optional<ZapEntry> best;
    // §5.4.1: comparing the names of all used slots gives the same result as
    // filtering by hash first; normalised matches imply equal hashes.
    for (uint32_t i = 1; i < m_blockSize / kMicroSlotSize; ++i) {
        const uint8_t* slot = p + kMicroSlotSize * i;
        if (slot[kMicroNameOffset] == 0) continue;   // free slot
        auto name = microName(slot);
        if (!name) return name.error();
        auto match = namesMatch(*name, query);
        if (!match) return match.error();
        if (!*match) continue;
        const uint32_t cd = load32(slot + 8, o);
        if (best && best->cd <= cd) continue;
        ZapEntry e;
        e.name = std::string(*name);
        e.intSize = 8;
        e.values = {load64(slot, o)};
        e.cd = cd;
        auto h = zapHashChecked(*name, m_salt, m_normFlags);
        e.hash = h ? zapTruncateHash(*h, 28) : 0;
        if (query.mode == MatchMode::Exact) return e;   // names are unique
        best = std::move(e);
    }
    if (!best) return makeError(UZFS_ENOENT, "ZAP: no such name");
    return std::move(*best);
}

Result<void> ZapCore::microForEach(const std::function<bool(const ZapEntry&)>& fn) {
    const uint8_t* p = m_block0.data();
    const ByteOrder o = m_block0.order;
    for (uint32_t i = 1; i < m_blockSize / kMicroSlotSize; ++i) {
        const uint8_t* slot = p + kMicroSlotSize * i;
        if (slot[kMicroNameOffset] == 0) continue;
        auto name = microName(slot);
        if (!name) return name.error();
        ZapEntry e;
        e.name = std::string(*name);
        e.intSize = 8;
        e.values = {load64(slot, o)};
        e.cd = load32(slot + 8, o);
        auto h = zapHashChecked(*name, m_salt, m_normFlags);
        e.hash = h ? zapTruncateHash(*h, 28) : 0;
        if (!fn(e)) break;
    }
    return {};
}

// ---------------------------------------------------------------------------
// Fat ZAP (S11 §3.3 - §3.7, §5.4.2, §5.6)

namespace {

// The key bytes of an entry, checked (S11 §3.6.1, §6).
Result<std::vector<uint8_t>> readKey(const LeafView& leaf, const EntryChunk& e, bool binary) {
    auto key = leaf.array(e.nameChunk, uint64_t(e.nameLength) * (binary ? 8 : 1));
    if (!key) return key.error();
    if (!binary) {
        // String keys: last byte NUL, no NUL before it.
        if (key->back() != 0 || std::memchr(key->data(), 0, key->size() - 1) != nullptr)
            return corrupt("string key is not NUL-terminated exactly once");
    }
    return key;
}

Result<ZapEntry> decodeEntry(const LeafView& leaf, const EntryChunk& e, std::vector<uint8_t> key, bool binary) {
    ZapEntry z;
    z.hash = e.hash;
    z.cd = e.cd;
    z.intSize = e.intSize;
    if (binary) {
        z.name.assign(key.begin(), key.end());
        for (size_t i = 0; i < key.size(); i += 8) z.keyWords.push_back(loadBigEndian(key.data() + i, 8));
    } else {
        z.name.assign(key.begin(), key.end() - 1);   // without the NUL
    }
    if (e.valueLength == 0 && e.valueChunk != kChainEnd) return corrupt("empty value with a value chunk");
    auto value = leaf.array(e.valueChunk, uint64_t(e.valueLength) * e.intSize);
    if (!value) return value.error();
    z.values.reserve(e.valueLength);
    for (size_t i = 0; i < value->size(); i += e.intSize) z.values.push_back(loadBigEndian(value->data() + i, e.intSize));
    return z;
}

} // namespace

Result<ZapEntry> ZapCore::fatLookup(const ZapQuery& query) {
    auto H = queryHash(query);
    if (!H) return H.error();
    const uint64_t t = m_header.tableShift;
    PointerTable table(*this);
    auto leafBlock = table.entry(t == 0 ? 0 : *H >> (64 - t));   // S11 §5.1.6
    if (!leafBlock) return leafBlock.error();
    // S11 §8 question 5: entry 0 reads as "no entries".
    if (*leafBlock == 0) return makeError(UZFS_ENOENT, "ZAP: no such name");
    if (*leafBlock >= m_header.freeBlock) return corrupt("pointer table entry beyond free block");
    auto block = fetch(*leafBlock);
    if (!block) return block.error();
    auto leaf = LeafView::parse(std::move(*block), m_blockSize, m_blockShift);
    if (!leaf) return leaf.error();
    if (leaf->prefixLen() > t || !leaf->covers(*H)) return corrupt("leaf prefix does not match the hash");

    const bool binary = query.binary;
    std::vector<bool> seen(leaf->chunks(), false);
    std::optional<ZapEntry> best;
    for (uint16_t c = leaf->bucketHead(leaf->bucket(*H)); c != kChainEnd;) {
        if (c >= leaf->chunks() || seen[c]) return corrupt("bad hash chain");
        seen[c] = true;
        auto e = leaf->entry(c);
        if (!e) return e.error();
        c = e->next;
        if (e->hash != *H) continue;
        if (best && best->cd <= e->cd) continue;
        auto key = readKey(*leaf, *e, binary);
        if (!key) return key.error();
        bool match = false;
        if (binary) {
            match = key->size() == query.words.size() * 8;
            for (size_t i = 0; match && i < query.words.size(); ++i)
                match = loadBigEndian(key->data() + 8 * i, 8) == query.words[i];
        } else {
            auto m = namesMatch(std::string_view(reinterpret_cast<const char*>(key->data()), key->size() - 1), query);
            if (!m) return m.error();
            match = *m;
        }
        if (!match) continue;
        auto z = decodeEntry(*leaf, *e, std::move(*key), binary);
        if (!z) return z.error();
        // Exact matches are unique; on cd-sorted leaves the first normalised
        // match has the lowest cd (S11 §5.4.2 step 7).
        if (binary || query.mode == MatchMode::Exact || leaf->cdSorted()) return z;
        best = std::move(*z);
    }
    if (!best) return makeError(UZFS_ENOENT, "ZAP: no such name");
    return std::move(*best);
}

Result<void> ZapCore::fatForEach(const std::function<bool(const ZapEntry&)>& fn) {
    const bool binary = (m_flags & kZapFlagBinaryKeys) != 0;
    const uint64_t t = m_header.tableShift;
    PointerTable table(*this);
    uint64_t leaves = 0, entries = 0;
    bool sawHole = false;

    struct Ref {
        uint64_t hash;
        uint32_t cd;
        uint16_t chunk;
    };

    // Visit each leaf once: the leaf found at index j serves the range
    // v * 2^(t-p) ... (v+1) * 2^(t-p) - 1 (S11 §5.8), so continue after it.
    for (uint64_t j = 0; j < table.size();) {
        auto leafBlock = table.entry(j);
        if (!leafBlock) return leafBlock.error();
        if (*leafBlock == 0) {   // S11 §8 question 5
            sawHole = true;
            auto next = table.nextNonZero(j);
            if (!next) return next.error();
            j = *next;
            continue;
        }
        if (*leafBlock >= m_header.freeBlock) return corrupt("pointer table entry beyond free block");
        auto block = fetch(*leafBlock);
        if (!block) return block.error();
        auto leaf = LeafView::parse(std::move(*block), m_blockSize, m_blockShift);
        if (!leaf) return leaf.error();
        const unsigned p = leaf->prefixLen();
        if (p > t || (j >> (t - p)) != leaf->prefix()) return corrupt("leaf prefix does not match its pointer range");

        // Gather the leaf's entries from every bucket chain.
        std::vector<Ref> refs;
        std::vector<bool> seen(leaf->chunks(), false);
        for (uint64_t b = 0; b < (uint64_t(1) << leaf->bucketBits()); ++b) {
            for (uint16_t c = leaf->bucketHead(b); c != kChainEnd;) {
                if (c >= leaf->chunks() || seen[c]) return corrupt("bad hash chain");
                seen[c] = true;
                auto e = leaf->entry(c);
                if (!e) return e.error();
                if (!leaf->covers(e->hash) || leaf->bucket(e->hash) != b) return corrupt("entry in the wrong leaf or bucket");
                refs.push_back({e->hash, e->cd, c});
                c = e->next;
            }
        }
        if (refs.size() != leaf->entries()) return corrupt("leaf entry count");
        // S11 §5.6: inside a leaf, ascending (H, cd).
        std::sort(refs.begin(), refs.end(),
                  [](const Ref& a, const Ref& b) { return a.hash != b.hash ? a.hash < b.hash : a.cd < b.cd; });
        for (const Ref& r : refs) {
            auto e = leaf->entry(r.chunk);
            if (!e) return e.error();
            auto key = readKey(*leaf, *e, binary);
            if (!key) return key.error();
            auto z = decodeEntry(*leaf, *e, std::move(*key), binary);
            if (!z) return z.error();
            if (!fn(*z)) return {};
        }
        ++leaves;
        entries += refs.size();
        j = (leaf->prefix() + 1) << (t - p);
    }
    // S11 §6: header counts agree with the leaves (not checkable when some
    // pointer entries are 0).
    if (!sawHole && (leaves != m_header.leafCount || entries != m_header.entryCount))
        return corrupt("header leaf or entry count disagrees with the leaves");
    return {};
}

} // namespace userzfs::zap
