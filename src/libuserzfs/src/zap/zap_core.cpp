// zap_core.cpp — micro and fat ZAP decoding over plain blocks (spec S11).
#include "zap_core.h"
#include "zap_format.h"
#include "zap_view.h"

#include "../codec/byteorder.h"

#include <algorithm>
#include <cstring>

namespace userzfs::zap {

// ---------------------------------------------------------------------------
// Opening

Result<std::shared_ptr<ZapCore>> ZapCore::open(BlockFetcher fetch, uint32_t blockSize, const ZapOpenOptions& options) {
    if (!fetch) return makeError(UZFS_EINVAL, "ZAP: no block source");
    if (blockSize < 512) return corrupt("block size below 512");
    std::shared_ptr<ZapCore> core(new ZapCore(std::move(fetch), blockSize));
    core->m_options = options;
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
    // S11 §3.2, §6: one block, a multiple of 512 bytes, at most 1 MiB, and
    // at most 128 KiB where large_microzap cannot apply (S11 §8 question 6).
    const uint32_t limit = std::min(kMicroMaxBlock, m_options.maxMicroBlock);
    if (m_blockSize % kMicroBlockStep != 0 || m_blockSize > limit) return corrupt("micro ZAP block size");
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
    // S11 §4.7: a power of two up to 1 MiB (16-bit chunk numbers).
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
    std::vector<ZapEntry> entries;
    for (uint32_t i = 1; i < m_blockSize / kMicroSlotSize; ++i) {
        const uint8_t* slot = p + kMicroSlotSize * i;
        if (slot[kMicroNameOffset] == 0) continue;
        auto name = microName(slot);
        if (!name) return name.error();
        ZapEntry e;
        e.name = std::string(*name);
        e.intSize = 8;
        e.values = {load64(slot, o)};
        e.cd = load32(slot + kMicroEntryCd, o);
        // S11 §5.6: the order is by the hash of each name, so it must be known.
        auto h = zapHashChecked(*name, m_salt, m_normFlags);
        if (!h) return h.error();
        e.hash = zapTruncateHash(*h, 28);
        entries.push_back(std::move(e));
    }
    // S11 §5.6: ascending (H, cd); slot positions do not matter.
    std::sort(entries.begin(), entries.end(), [](const ZapEntry& a, const ZapEntry& b) {
        return a.hash != b.hash ? a.hash < b.hash : a.cd < b.cd;
    });
    for (const ZapEntry& e : entries)
        if (!fn(e)) break;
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
        if (*leafBlock == 0) {   // S11 §8 question 5: the iteration ends here
            sawHole = true;
            break;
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
