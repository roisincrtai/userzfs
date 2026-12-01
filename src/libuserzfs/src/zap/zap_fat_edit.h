// zap_fat_edit.h — changing a fat ZAP (spec S11 §3.3 - §3.7, §5.3, §5.7.1,
// §5.8).  Internal to the ZAP writer.
//
// One FatEditor serves one ZapWriter operation: blocks are read through the
// ObjectWriter on first use, changed in memory, and written back by flush().
// Nothing reaches the object before flush(), so a failed operation leaves the
// ZAP as it was.
#pragma once

#include "../write/object_writer.h"
#include "zap_leaf_edit.h"

#include <cstdint>
#include <map>
#include <set>
#include <span>
#include <string_view>
#include <vector>

namespace userzfs::zap {

class FatEditor {
public:
    // Opens the fat ZAP in `object` (data block size `blockSize`), checking
    // its header (S11 §3.3, §6).  Only string-key ZAPs can be edited.
    static Result<FatEditor> open(write::ObjectWriter& os, uint64_t object, uint32_t blockSize);
    // A new fat ZAP in the state S11 §5.7.1 describes (header, one empty
    // leaf), built in memory only: nothing is read from the object, whose
    // current contents are replaced by flush().
    static FatEditor createEmpty(write::ObjectWriter& os, uint64_t object, uint32_t blockSize, uint64_t salt,
                                 uint64_t normFlags, uint64_t zapFlags);

    uint64_t salt() const { return m_salt; }
    uint64_t normFlags() const { return m_normFlags; }
    uint64_t entryCount() const { return m_hdr.entryCount; }

    // Adds `name` with the lowest free cd for its hash (S11 §5.3), or
    // replaces its value keeping its cd.
    Result<void> put(std::string_view name, uint8_t intSize, std::span<const uint64_t> values);
    // Adds an entry with a given cd (conversion from micro form, S11 §5.3).
    Result<void> putWithCd(std::string_view name, uint32_t cd, uint8_t intSize, std::span<const uint64_t> values);
    // Removes `name`; UZFS_ENOENT if absent.
    Result<void> erase(std::string_view name);
    // Writes every changed block and frees the blocks no longer used.
    Result<void> flush();

private:
    FatEditor(write::ObjectWriter& os, uint64_t object, uint32_t blockSize);

    struct Header {   // S11 §3.3
        uint64_t tableBlock = 0, tableBlocks = 0, tableShift = 0, freeBlock = 0, leafCount = 0, entryCount = 0;
    };

    Result<uint64_t> hashOf(std::string_view name) const;
    Result<LeafRecord> makeRecord(std::string_view name, uint64_t hash, uint32_t cd, uint8_t intSize,
                                  std::span<const uint64_t> values) const;
    // Adds a record, splitting leaves until it fits.
    Result<void> insert(const LeafRecord& r);

    Result<std::vector<uint8_t>*> block(uint64_t id);
    std::vector<uint8_t>& newBlock(uint64_t id);
    uint64_t allocBlock();
    Result<uint64_t> tableEntry(uint64_t j);
    Result<void> setTableEntry(uint64_t j, uint64_t leafBlock);
    // The leaf block serving hash H, loaded and checked (S11 §5.4.2).
    Result<uint64_t> leafFor(uint64_t hash);
    Result<LeafEditor> leaf(uint64_t id);
    Result<void> splitLeaf(uint64_t id);
    Result<void> doubleTable();

    write::ObjectWriter& m_os;
    uint64_t m_object;
    uint32_t m_blockSize;
    int m_blockShift;
    ByteOrder m_order;
    bool m_fresh = false;               // created in memory: unread blocks are new
    uint64_t m_initialFreeBlock = 0;    // "free block" when opened: blocks at or above it are new
    uint64_t m_salt = 0, m_normFlags = 0, m_flags = 0;
    Header m_hdr;
    std::map<uint64_t, std::vector<uint8_t>> m_blocks;
    std::set<uint64_t> m_dirty, m_checkedLeaves;
    std::vector<std::pair<uint64_t, uint64_t>> m_freed;   // (first block, count)
};

} // namespace userzfs::zap
