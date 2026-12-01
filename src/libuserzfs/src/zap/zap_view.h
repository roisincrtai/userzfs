// zap_view.h — read-only views of fat ZAP blocks (spec S11 §3.4 - §3.6),
// shared by the decoder (zap_core.cpp) and the invariant checks
// (zap_verify.cpp).  Internal to the ZAP sources.
#pragma once

#include "zap_core.h"
#include "zap_format.h"

#include "../codec/byteorder.h"

#include <algorithm>
#include <optional>
#include <vector>

namespace userzfs::zap {

using codec::load16;
using codec::load32;
using codec::load64;

namespace detail {

inline Error corrupt(const std::string& what) { return makeError(UZFS_ECORRUPT, "ZAP: " + what); }

inline bool isPowerOfTwo(uint64_t v) { return v != 0 && (v & (v - 1)) == 0; }

inline int log2Exact(uint64_t v) {
    int s = 0;
    while ((uint64_t(1) << s) < v) ++s;
    return s;
}

// Big-endian integers of `size` bytes packed in an array payload (S11 §3.7).
inline uint64_t loadBigEndian(const uint8_t* p, unsigned size) {
    uint64_t v = 0;
    for (unsigned i = 0; i < size; ++i) v = (v << 8) | p[i];
    return v;
}

} // namespace detail

using detail::corrupt;
using detail::isPowerOfTwo;
using detail::log2Exact;
using detail::loadBigEndian;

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

    // Raw access for the invariant checks (zap_verify.cpp).
    ByteOrder order() const { return m_order; }
    uint8_t flags() const { return m_flags; }
    uint16_t freeChunks() const { return load16(m_block.data() + leafhdr::freeChunks, m_order); }
    uint16_t freeList() const { return load16(m_block.data() + leafhdr::freeList, m_order); }
    const uint8_t* header() const { return m_block.data(); }
    const uint8_t* rawChunk(uint16_t c) const { return chunk(c); }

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

} // namespace userzfs::zap
