// zap_leaf_edit.cpp — editing one fat ZAP leaf block (spec S11 §3.5 - §3.7).
#include "zap_leaf_edit.h"

#include <algorithm>
#include <cstring>

namespace userzfs::zap {

namespace {

Error corruptLeaf(const char* what) { return makeError(UZFS_ECORRUPT, std::string("ZAP leaf: ") + what); }

unsigned arrayChunks(size_t bytes) { return unsigned((bytes + kChunkPayload - 1) / kChunkPayload); }

int log2Of(size_t v) {
    int s = 0;
    while ((size_t(1) << s) < v) ++s;
    return s;
}

// Entry chunk field offsets (S11 §3.6.1).
namespace entry {
constexpr uint32_t type = 0, intSize = 1, next = 2, nameChunk = 4, nameLength = 6, valueChunk = 8, valueLength = 10,
                   cd = 12, hash = 16;
}
// "next" of array and free chunks (S11 §3.6.2, §3.6.3).
constexpr uint32_t kArrayNext = 22;

} // namespace

unsigned LeafRecord::chunksNeeded() const { return 1 + arrayChunks(key.size()) + arrayChunks(value.size()); }

LeafEditor::LeafEditor(std::span<uint8_t> block, ByteOrder order)
    : m_block(block),
      m_order(order),
      m_chunks(chunkCount(uint32_t(block.size()))),
      m_chunkBase(kLeafHeaderSize + uint32_t(block.size()) / 16),   // S11 §3.5
      m_bucketBits(unsigned(log2Of(block.size()) - 5)) {}           // w = bs - 5 (S11 §3.5.2)

uint64_t LeafEditor::prefix() const { return codec::load64(m_block.data() + leafhdr::prefix, m_order); }
unsigned LeafEditor::prefixLen() const { return get16(m_block.data() + leafhdr::prefixLen); }
uint16_t LeafEditor::freeChunks() const { return get16(m_block.data() + leafhdr::freeChunks); }
uint16_t LeafEditor::entries() const { return get16(m_block.data() + leafhdr::entries); }

// The w hash bits after the p prefix bits (S11 §3.5.2); bits beyond the end
// of the hash read as zero.
uint64_t LeafEditor::bucketOf(uint64_t hash) const { return (hash << prefixLen()) >> (64 - m_bucketBits); }

void LeafEditor::format(uint64_t prefix, unsigned prefixLen, uint8_t flags) {
    std::fill(m_block.begin(), m_block.end(), uint8_t(0));
    uint8_t* p = m_block.data();
    codec::store64(p + leafhdr::blockType, kBlockTypeLeaf, m_order);
    codec::store64(p + leafhdr::prefix, prefix, m_order);
    codec::store32(p + leafhdr::magic, kLeafMagic, m_order);
    set16(p + leafhdr::prefixLen, uint16_t(prefixLen));
    p[leafhdr::flags] = flags;
    for (uint64_t b = 0; b < (uint64_t(1) << m_bucketBits); ++b) set16(bucketLink(b), kChainEnd);
    // Free list: every chunk, in ascending order.
    for (uint16_t c = 0; c < m_chunks; ++c) {
        chunk(c)[0] = kChunkFree;
        set16(chunk(c) + kArrayNext, c + 1 < m_chunks ? uint16_t(c + 1) : kChainEnd);
    }
    set16(p + leafhdr::freeList, 0);
    setFreeChunks(m_chunks);
    setEntries(0);
}

Result<void> LeafEditor::validate(unsigned keyIntSize) const {
    const uint8_t* p = m_block.data();
    if (codec::load64(p + leafhdr::blockType, m_order) != kBlockTypeLeaf) return corruptLeaf("block type");
    if (codec::load32(p + leafhdr::magic, m_order) != kLeafMagic) return corruptLeaf("magic");
    if (codec::load64(p + leafhdr::reserved, m_order) != 0)   // S11 §8 question 1
        return makeError(UZFS_ENOTSUP, "ZAP leaf: chained leaves are not supported");
    if (flags() & ~kLeafFlagCdSorted) return makeError(UZFS_ENOTSUP, "ZAP leaf: unknown leaf flags");
    if (prefixLen() > 63 || prefix() >= (uint64_t(1) << prefixLen())) return corruptLeaf("prefix");

    std::vector<uint8_t> seen(m_chunks, 0);
    auto claim = [&](uint16_t c, uint8_t type) -> Result<void> {
        if (c >= m_chunks) return corruptLeaf("chunk index out of range");
        if (seen[c]) return corruptLeaf("chunk in two chains");
        if (chunk(c)[0] != type) return corruptLeaf("chunk of the wrong type");
        seen[c] = 1;
        return {};
    };
    auto claimArray = [&](uint16_t first, size_t bytes) -> Result<void> {
        uint16_t c = first;
        for (unsigned i = 0; i < arrayChunks(bytes); ++i) {
            if (c == kChainEnd) return corruptLeaf("array chain too short");
            if (auto r = claim(c, kChunkArray); !r) return r;
            c = get16(chunk(c) + kArrayNext);
        }
        if (c != kChainEnd) return corruptLeaf("array chain too long");
        return {};
    };
    unsigned entryCount = 0, freeCount = 0;
    for (uint64_t b = 0; b < (uint64_t(1) << m_bucketBits); ++b) {
        for (uint16_t c = get16(bucketLink(b)); c != kChainEnd; c = get16(chunk(c) + entry::next)) {
            if (auto r = claim(c, kChunkEntry); !r) return r;
            const uint8_t* e = chunk(c);
            const uint8_t s = e[entry::intSize];
            if (s != 1 && s != 2 && s != 4 && s != 8) return corruptLeaf("value integer size");
            if (bucketOf(codec::load64(e + entry::hash, m_order)) != b) return corruptLeaf("entry in the wrong bucket");
            // The key's integer size is not stored (S11 §3.6.1): the caller
            // passes it from the ZAP's flags.
            if (get16(e + entry::nameLength) == 0) return corruptLeaf("empty key");
            if (auto r = claimArray(get16(e + entry::nameChunk), size_t(get16(e + entry::nameLength)) * keyIntSize); !r)
                return r;
            const size_t valueBytes = size_t(get16(e + entry::valueLength)) * s;
            if (valueBytes == 0 && get16(e + entry::valueChunk) != kChainEnd) return corruptLeaf("empty value with a chunk");
            if (auto r = claimArray(get16(e + entry::valueChunk), valueBytes); !r) return r;
            ++entryCount;
        }
    }
    for (uint16_t c = get16(p + leafhdr::freeList); c != kChainEnd; c = get16(chunk(c) + kArrayNext)) {
        if (auto r = claim(c, kChunkFree); !r) return r;
        ++freeCount;
    }
    if (entryCount != entries() || freeCount != freeChunks()) return corruptLeaf("header counts");
    if (std::find(seen.begin(), seen.end(), 0) != seen.end()) return corruptLeaf("chunk in no chain");
    return {};
}

uint16_t LeafEditor::allocChunk() {
    uint8_t* p = m_block.data();
    const uint16_t c = get16(p + leafhdr::freeList);
    set16(p + leafhdr::freeList, get16(chunk(c) + kArrayNext));
    setFreeChunks(uint16_t(freeChunks() - 1));
    std::memset(chunk(c), 0, kChunkSize);
    return c;
}

void LeafEditor::releaseChunk(uint16_t c) {
    // S11 §3.6.3: a free chunk with its unused bytes zeroed, pushed on the list.
    uint8_t* p = m_block.data();
    std::memset(chunk(c), 0, kChunkSize);
    chunk(c)[0] = kChunkFree;
    set16(chunk(c) + kArrayNext, get16(p + leafhdr::freeList));
    set16(p + leafhdr::freeList, c);
    setFreeChunks(uint16_t(freeChunks() + 1));
}

uint16_t LeafEditor::writeArray(std::span<const uint8_t> bytes) {
    // S11 §3.7: 21-byte pieces in a chain of array chunks.
    uint16_t first = kChainEnd, prev = kChainEnd;
    for (size_t pos = 0; pos < bytes.size(); pos += kChunkPayload) {
        const uint16_t c = allocChunk();
        uint8_t* q = chunk(c);
        q[0] = kChunkArray;
        std::memcpy(q + 1, bytes.data() + pos, std::min<size_t>(kChunkPayload, bytes.size() - pos));
        set16(q + kArrayNext, kChainEnd);
        if (prev == kChainEnd) first = c;
        else set16(chunk(prev) + kArrayNext, c);
        prev = c;
    }
    return first;
}

void LeafEditor::releaseArray(uint16_t first) {
    for (uint16_t c = first; c != kChainEnd;) {
        const uint16_t next = get16(chunk(c) + kArrayNext);
        releaseChunk(c);
        c = next;
    }
}

std::vector<uint8_t> LeafEditor::readArray(uint16_t first, size_t length) const {
    std::vector<uint8_t> out;
    out.reserve(length);
    for (uint16_t c = first; out.size() < length; c = get16(chunk(c) + kArrayNext)) {
        const size_t take = std::min<size_t>(kChunkPayload, length - out.size());
        out.insert(out.end(), chunk(c) + 1, chunk(c) + 1 + take);
    }
    return out;
}

void LeafEditor::insert(const LeafRecord& r) {
    const uint16_t nameChunk = writeArray(r.key);
    const uint16_t valueChunk = r.value.empty() ? kChainEnd : writeArray(r.value);
    const uint16_t c = allocChunk();
    uint8_t* e = chunk(c);
    e[entry::type] = kChunkEntry;
    e[entry::intSize] = r.intSize;
    set16(e + entry::nameChunk, nameChunk);
    set16(e + entry::nameLength, r.keyLength);
    set16(e + entry::valueChunk, valueChunk);
    set16(e + entry::valueLength, r.valueLength);
    codec::store32(e + entry::cd, r.cd, m_order);
    codec::store64(e + entry::hash, r.hash, m_order);
    // Into the bucket chain before the first entry with a larger cd, so the
    // chain stays in non-decreasing cd order (S11 §4.6).
    uint8_t* link = bucketLink(bucketOf(r.hash));
    while (get16(link) != kChainEnd && codec::load32(chunk(get16(link)) + entry::cd, m_order) <= r.cd)
        link = chunk(get16(link)) + entry::next;
    set16(e + entry::next, get16(link));
    set16(link, c);
    setEntries(uint16_t(entries() + 1));
}

uint16_t LeafEditor::find(uint64_t hash, std::span<const uint8_t> key) const {
    for (uint16_t c = get16(bucketLink(bucketOf(hash))); c != kChainEnd; c = get16(chunk(c) + entry::next)) {
        const uint8_t* e = chunk(c);
        if (codec::load64(e + entry::hash, m_order) != hash) continue;
        // String keys: the key length in integers equals the byte count.
        if (get16(e + entry::nameLength) != key.size()) continue;
        const auto stored = readArray(get16(e + entry::nameChunk), key.size());
        if (std::equal(stored.begin(), stored.end(), key.begin())) return c;
    }
    return kChainEnd;
}

LeafRecord LeafEditor::record(uint16_t c) const {
    const uint8_t* e = chunk(c);
    LeafRecord r;
    r.hash = codec::load64(e + entry::hash, m_order);
    r.cd = codec::load32(e + entry::cd, m_order);
    r.intSize = e[entry::intSize];
    r.keyLength = get16(e + entry::nameLength);
    r.key = readArray(get16(e + entry::nameChunk), r.keyLength);
    r.valueLength = get16(e + entry::valueLength);
    r.value = readArray(get16(e + entry::valueChunk), size_t(r.valueLength) * r.intSize);
    return r;
}

std::vector<LeafRecord> LeafEditor::records() const {
    std::vector<LeafRecord> out;
    for (uint64_t b = 0; b < (uint64_t(1) << m_bucketBits); ++b)
        for (uint16_t c = get16(bucketLink(b)); c != kChainEnd; c = get16(chunk(c) + entry::next))
            out.push_back(record(c));
    return out;
}

std::vector<uint32_t> LeafEditor::cdsWithHash(uint64_t hash) const {
    std::vector<uint32_t> out;
    for (uint16_t c = get16(bucketLink(bucketOf(hash))); c != kChainEnd; c = get16(chunk(c) + entry::next))
        if (codec::load64(chunk(c) + entry::hash, m_order) == hash) out.push_back(codec::load32(chunk(c) + entry::cd, m_order));
    return out;
}

void LeafEditor::erase(uint16_t c) {
    const uint8_t* e = chunk(c);
    uint8_t* link = bucketLink(bucketOf(codec::load64(e + entry::hash, m_order)));
    while (get16(link) != c) link = chunk(get16(link)) + entry::next;
    set16(link, get16(e + entry::next));
    releaseArray(get16(e + entry::nameChunk));
    releaseArray(get16(e + entry::valueChunk));
    releaseChunk(c);
    setEntries(uint16_t(entries() - 1));
}

} // namespace userzfs::zap
