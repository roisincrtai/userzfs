// zap_verify.cpp — the S11 §6 invariants, checked over a ZAP's blocks.
//
// Used by tests on everything the writer produces and available to tools
// (zdb-style verification).  Every leaf and every chunk is visited.
#include "zap_core.h"
#include "zap_format.h"
#include "zap_view.h"

#include <cstring>
#include <set>
#include <string>

namespace userzfs::zap {

namespace {

// What each chunk of a leaf has been found to be while walking it.
enum class ChunkRole : uint8_t { Unseen, Entry, Array, Free };

uint64_t ceilDiv(uint64_t a, uint64_t b) { return (a + b - 1) / b; }

// Walks an array chain from `first` that must have exactly `chunks` chunks
// (S11 §3.7, §6), claiming each chunk for the array role.
Result<void> claimArrayChain(const LeafView& leaf, std::vector<ChunkRole>& roles, uint16_t first, uint64_t chunks,
                             const char* what) {
    uint16_t c = first;
    for (uint64_t i = 0; i < chunks; ++i) {
        if (c == kChainEnd) return corrupt(std::string(what) + " chain too short");
        if (c >= leaf.chunks()) return corrupt(std::string(what) + " chunk index out of range");
        if (roles[c] != ChunkRole::Unseen) return corrupt(std::string(what) + " chunk used twice");
        const uint8_t* p = leaf.rawChunk(c);
        if (p[0] != kChunkArray) return corrupt(std::string(what) + " chain reaches a non-array chunk");
        roles[c] = ChunkRole::Array;
        c = load16(p + 22, leaf.order());
    }
    if (c != kChainEnd) return corrupt(std::string(what) + " chain too long");
    return {};
}

} // namespace

Result<void> ZapCore::verify() { return m_micro ? verifyMicro() : verifyFat(); }

// ---------------------------------------------------------------------------
// Micro ZAP (S11 §6 "Micro ZAP" and "General")

Result<void> ZapCore::verifyMicro() {
    const uint8_t* p = m_block0.data();
    const ByteOrder o = m_block0.order;
    // Block size, salt and normalisation flags were checked by openMicro().
    for (uint32_t off = 24; off < kMicroSlotSize; ++off)
        if (p[off] != 0) return corrupt("micro ZAP header reserved words are not zero");

    std::set<std::pair<uint64_t, uint32_t>> hashCds;
    std::set<std::string> names;
    for (uint32_t i = 1; i < m_blockSize / kMicroSlotSize; ++i) {
        const uint8_t* slot = p + kMicroSlotSize * i;
        if (slot[kMicroNameOffset] == 0) continue;   // free: other bytes ignored (S11 §3.2.2)
        // Name of 1 - 49 bytes followed by NUL within the 50-byte field.
        const char* name = reinterpret_cast<const char*>(slot + kMicroNameOffset);
        const size_t len = strnlen(name, kMicroNameField);
        if (len == kMicroNameField) return corrupt("micro ZAP name without NUL");
        if (load16(slot + kMicroEntryReserved, o) != 0) return corrupt("micro ZAP entry reserved field is not zero");
        const uint32_t cd = load32(slot + kMicroEntryCd, o);
        if (cd > kMicroMaxCd) return corrupt("micro ZAP cd above 65535");
        auto h = zapHashChecked(std::string_view(name, len), m_salt, m_normFlags);
        if (!h) return h.error();
        if (!hashCds.insert({zapTruncateHash(*h, 28), cd}).second) return corrupt("micro ZAP (hash, cd) pair repeated");
        if (!names.insert(std::string(name, len)).second) return corrupt("micro ZAP name repeated");
    }
    return {};
}

// ---------------------------------------------------------------------------
// Fat ZAP (S11 §6 "Fat ZAP header" and "Fat ZAP leaf")

Result<void> ZapCore::verifyFat() {
    const FatHeader& h = m_header;
    const uint64_t t = h.tableShift;
    const bool binary = (m_flags & kZapFlagBinaryKeys) != 0;
    const int bits = hashBits();
    // Shape, location and size of the current table were checked by openFat().

    // A table copy in progress (S11 §3.4.3).  Its size is 2m blocks, or one
    // block when the current table is embedded (the first external table).
    const uint64_t copyBlocks = h.tableBlocks == 0 ? 1 : 2 * h.tableBlocks;
    if (h.nextTableBlock == 0) {
        if (h.blocksCopied != 0) return corrupt("blocks copied without a table copy");
    } else {
        if (h.nextTableBlock >= h.freeBlock || copyBlocks > h.freeBlock - h.nextTableBlock)
            return corrupt("table copy beyond free block");
        if (h.blocksCopied > std::max<uint64_t>(h.tableBlocks, 1)) return corrupt("blocks copied exceeds the table");
    }
    // Blocks that hold pointer tables; leaves must not overlap them.
    auto inTable = [&](uint64_t b) {
        const bool cur = h.tableBlocks != 0 && b >= h.tableBlock && b < h.tableBlock + h.tableBlocks;
        const bool next = h.nextTableBlock != 0 && b >= h.nextTableBlock && b < h.nextTableBlock + copyBlocks;
        return cur || next;
    };
    if (h.tableBlocks != 0 && h.nextTableBlock != 0 &&
        h.nextTableBlock < h.tableBlock + h.tableBlocks && h.tableBlock < h.nextTableBlock + copyBlocks)
        return corrupt("pointer table and its copy overlap");

    PointerTable table(*this);
    std::set<uint64_t> leaves;
    uint64_t entries = 0;
    for (uint64_t j = 0; j < table.size();) {
        auto leafBlock = table.entry(j);
        if (!leafBlock) return leafBlock.error();
        const uint64_t L = *leafBlock;
        // Every entry is a leaf block 1 <= L < free block (a live ZAP never
        // stores 0, S11 §8 question 5).
        if (L == 0 || L >= h.freeBlock) return corrupt("pointer table entry " + std::to_string(j) + " out of range");
        if (inTable(L)) return corrupt("leaf overlaps a pointer table");
        if (!leaves.insert(L).second) return corrupt("leaf referenced by more than one pointer range");
        auto block = fetch(L);
        if (!block) return block.error();
        auto leaf = LeafView::parse(std::move(*block), m_blockSize, m_blockShift);
        if (!leaf) return leaf.error();
        const unsigned p = leaf->prefixLen();
        if (p > t) return corrupt("leaf prefix length above the table shift");
        // The leaf serves exactly v * 2^(t-p) ... (v+1) * 2^(t-p) - 1 (S11 §5.8).
        const uint64_t lo = leaf->prefix() << (t - p), hi = (leaf->prefix() + 1) << (t - p);
        if (lo != j) return corrupt("leaf prefix does not match its pointer range");
        for (uint64_t k = j + 1; k < hi; ++k) {
            auto e = table.entry(k);
            if (!e) return e.error();
            if (*e != L) return corrupt("pointer range of a leaf is not uniform");
        }
        for (uint32_t off = leafhdr::flags + 1; off < kLeafHeaderSize; ++off)   // S11 §3.5.1 reserved
            if (leaf->header()[off] != 0) return corrupt("leaf header reserved bytes are not zero");

        // Chunks: each in exactly one bucket chain, array chain or the free list.
        std::vector<ChunkRole> roles(leaf->chunks(), ChunkRole::Unseen);
        std::set<std::pair<uint64_t, uint32_t>> hashCds;
        std::set<std::vector<uint8_t>> keys;
        uint64_t leafEntries = 0;
        for (uint64_t b = 0; b < (uint64_t(1) << leaf->bucketBits()); ++b) {
            bool first = true;
            uint32_t prevCd = 0;
            for (uint16_t c = leaf->bucketHead(b); c != kChainEnd;) {
                if (c >= leaf->chunks()) return corrupt("chunk index out of range");
                if (roles[c] != ChunkRole::Unseen) return corrupt("bucket chain revisits a chunk");
                auto e = leaf->entry(c);   // type, integer size, name length >= 1
                if (!e) return e.error();
                roles[c] = ChunkRole::Entry;
                ++leafEntries;
                if (zapTruncateHash(e->hash, bits) != e->hash) return corrupt("hash has low bits set");
                if (!leaf->covers(e->hash) || leaf->bucket(e->hash) != b) return corrupt("entry in the wrong leaf or bucket");
                const uint64_t maxCd = (m_flags & kZapFlagHash64) ? 65534 : 0xFFFFFFFEULL;   // S11 §5.3
                if (e->cd > maxCd) return corrupt("cd out of range");
                if (leaf->cdSorted() && !first && e->cd < prevCd) return corrupt("sorted leaf has an unsorted chain");
                first = false;
                prevCd = e->cd;

                const uint64_t keyBytes = uint64_t(e->nameLength) * (binary ? 8 : 1);
                const uint64_t valueBytes = uint64_t(e->valueLength) * e->intSize;
                if (keyBytes > kMaxNameBytes) return corrupt("key too long");
                if (valueBytes > kMaxValueBytes) return corrupt("value too long");
                if (e->valueLength == 0 && e->valueChunk != kChainEnd) return corrupt("empty value with a value chunk");
                if (auto r = claimArrayChain(*leaf, roles, e->nameChunk, ceilDiv(keyBytes, kChunkPayload), "key"); !r)
                    return r.error();
                if (auto r = claimArrayChain(*leaf, roles, e->valueChunk, ceilDiv(valueBytes, kChunkPayload), "value"); !r)
                    return r.error();

                // The key itself: NUL rules for strings, and the stored hash
                // must be the hash of the key (S11 §5.1).
                auto key = leaf->array(e->nameChunk, keyBytes);
                if (!key) return key.error();
                uint64_t raw = 0;
                if (binary) {
                    std::vector<uint64_t> words;
                    for (size_t i = 0; i < key->size(); i += 8) words.push_back(loadBigEndian(key->data() + i, 8));
                    raw = zapHashKey(words, m_salt, m_flags);
                } else {
                    if (key->back() != 0 || std::memchr(key->data(), 0, key->size() - 1) != nullptr)
                        return corrupt("string key is not NUL-terminated exactly once");
                    auto hr = zapHashChecked(
                        std::string_view(reinterpret_cast<const char*>(key->data()), key->size() - 1), m_salt, m_normFlags);
                    if (!hr) return hr.error();
                    raw = *hr;
                }
                if (zapTruncateHash(raw, bits) != e->hash) return corrupt("stored hash differs from the key's hash");
                if (!hashCds.insert({e->hash, e->cd}).second) return corrupt("(hash, cd) pair repeated");
                // Equal keys have equal hashes, so they would share this leaf.
                if (!keys.insert(std::move(*key)).second) return corrupt("key repeated");
                c = e->next;
            }
        }
        if (leafEntries != leaf->entries()) return corrupt("leaf entry count");

        uint64_t freeCount = 0;
        for (uint16_t c = leaf->freeList(); c != kChainEnd;) {
            if (c >= leaf->chunks()) return corrupt("free list index out of range");
            if (roles[c] != ChunkRole::Unseen) return corrupt("free list revisits a chunk");
            const uint8_t* fp = leaf->rawChunk(c);
            if (fp[0] != kChunkFree) return corrupt("free list reaches a non-free chunk");
            roles[c] = ChunkRole::Free;
            ++freeCount;
            c = load16(fp + 22, leaf->order());
        }
        if (freeCount != leaf->freeChunks()) return corrupt("leaf free chunk count");
        for (ChunkRole r : roles)
            if (r == ChunkRole::Unseen) return corrupt("chunk in no chain");   // entries + arrays + free = C

        entries += leafEntries;
        j = hi;
    }
    if (leaves.size() != h.leafCount) return corrupt("header leaf count");
    if (entries != h.entryCount) return corrupt("header entry count");
    return {};
}

} // namespace userzfs::zap
