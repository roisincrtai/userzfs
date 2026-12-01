// zap_leaf_edit.h — editing one fat ZAP leaf block in memory (spec S11 §3.5 -
// §3.7).  Internal to the ZAP writer.
#pragma once

#include "zap_format.h"

#include "../util/result.h"
#include "../codec/byteorder.h"

#include <cstdint>
#include <span>
#include <vector>

namespace userzfs::zap {

using codec::ByteOrder;

// One entry as the writer moves it into and between leaves: the key and the
// value already encoded as array bytes (S11 §3.7).
struct LeafRecord {
    uint64_t hash = 0;            // truncated hash H (S11 §5.1.5)
    uint32_t cd = 0;              // collision differentiator (S11 §5.3)
    uint8_t intSize = 8;          // value integer size s
    uint16_t keyLength = 0;       // key integers: bytes incl. NUL, or 64-bit words
    std::vector<uint8_t> key;     // key bytes
    uint16_t valueLength = 0;     // value integers n
    std::vector<uint8_t> value;   // n * s bytes, each integer most significant byte first

    // Chunks this entry occupies in a leaf (S11 §3.7).
    unsigned chunksNeeded() const;
};

// A leaf block being edited.  The bytes belong to the caller; the editor
// keeps the header counters, the free list and the bucket chains consistent.
// Chains are always kept in non-decreasing cd order (S11 §4.6).  Lookups by
// key (find) and records() assume string keys (key integer size 1).
class LeafEditor {
public:
    LeafEditor(std::span<uint8_t> block, ByteOrder order);

    // Chunks of a leaf of `blockSize` bytes: C = 5B/128 - 2 (S11 §3.5).
    static uint16_t chunkCount(uint32_t blockSize) { return uint16_t(5 * (blockSize / 128) - 2); }

    // Makes the block an empty leaf (S11 §3.5.1): all chunks free, all
    // buckets empty.
    void format(uint64_t prefix, unsigned prefixLen, uint8_t flags);
    // Checks a leaf read from disk before it is edited: header fields, every
    // chain in range and acyclic, every chunk in exactly one chain, counters
    // matching (the structural part of S11 §6).
    // `keyIntSize` is 1 for string keys, 8 for binary keys (S11 §3.6.1).
    Result<void> validate(unsigned keyIntSize) const;

    uint64_t prefix() const;
    unsigned prefixLen() const;
    uint8_t flags() const { return m_block[leafhdr::flags]; }
    uint16_t freeChunks() const;
    uint16_t entries() const;
    uint16_t chunks() const { return m_chunks; }
    bool fits(const LeafRecord& r) const { return r.chunksNeeded() <= freeChunks(); }

    // Adds an entry; the caller has checked fits().
    void insert(const LeafRecord& r);
    // The entry chunk holding (hash, key), or kChainEnd.
    uint16_t find(uint64_t hash, std::span<const uint8_t> key) const;
    LeafRecord record(uint16_t entryChunk) const;
    std::vector<LeafRecord> records() const;
    // cds of the entries with hash `hash` (all of them live in this leaf).
    std::vector<uint32_t> cdsWithHash(uint64_t hash) const;
    // Removes the entry and frees its chunks.
    void erase(uint16_t entryChunk);

private:
    uint8_t* chunk(uint16_t c) { return m_block.data() + m_chunkBase + kChunkSize * uint32_t(c); }
    const uint8_t* chunk(uint16_t c) const { return m_block.data() + m_chunkBase + kChunkSize * uint32_t(c); }
    uint8_t* bucketLink(uint64_t b) { return m_block.data() + kLeafHeaderSize + 2 * b; }
    const uint8_t* bucketLink(uint64_t b) const { return m_block.data() + kLeafHeaderSize + 2 * b; }
    uint64_t bucketOf(uint64_t hash) const;
    uint16_t get16(const uint8_t* p) const { return codec::load16(p, m_order); }
    void set16(uint8_t* p, uint16_t v) { codec::store16(p, v, m_order); }

    uint16_t allocChunk();
    void releaseChunk(uint16_t c);
    uint16_t writeArray(std::span<const uint8_t> bytes);
    void releaseArray(uint16_t first);
    std::vector<uint8_t> readArray(uint16_t first, size_t length) const;
    void setFreeChunks(uint16_t v) { set16(m_block.data() + leafhdr::freeChunks, v); }
    void setEntries(uint16_t v) { set16(m_block.data() + leafhdr::entries, v); }

    std::span<uint8_t> m_block;
    ByteOrder m_order;
    uint16_t m_chunks;
    uint32_t m_chunkBase;
    unsigned m_bucketBits;
};

} // namespace userzfs::zap
