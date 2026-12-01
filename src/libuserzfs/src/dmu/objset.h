// objset.h — object sets and dnodes, read side (specs S09, S10).
#pragma once

#include "block_reader.h"

#include <array>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <vector>

namespace userzfs::dmu {

// A decoded dnode (S10).
struct DnodeInfo {
    uint64_t object = 0;
    uint8_t type = 0;              // object type (S10)
    uint8_t bonusType = 0;
    uint8_t indirectShift = 0;     // log2 of indirect block size
    uint8_t levels = 0;
    uint8_t nblkptr = 0;
    uint8_t checksum = 0, compression = 0, flags = 0;
    uint32_t dataBlockSize = 0;    // bytes
    uint16_t bonusLength = 0;
    uint8_t extraSlots = 0;        // large dnodes: slots used beyond the first
    uint64_t maxBlockId = 0;
    uint64_t used = 0;             // bytes (or sectors when the flag says so: S10)
    std::vector<format::BlockPointer> blkptr;
    std::vector<uint8_t> bonus;    // bonusLength bytes, in the dnode's byte order
    std::optional<format::BlockPointer> spill;
    ByteOrder order = ByteOrder::Little;
    bool allocated() const { return type != 0; }
    uint64_t logicalSize() const { return (maxBlockId + 1) * uint64_t(dataBlockSize); }
    // --- additions ---
    bool hasSpill() const { return (flags & kFlagSpill) != 0; }
    uint64_t usedBytes() const { return (flags & kFlagUsedBytes) ? used : used * 512; }   // S10 §4.8
    uint32_t slots() const { return 1u + extraSlots; }
    static constexpr uint8_t kFlagUsedBytes = 1 << 0;   // S10 §2.3
    static constexpr uint8_t kFlagSpill = 1 << 2;
};

// Object-set constants (S09 §3).
constexpr uint64_t kObjsetTypeNone = 0, kObjsetTypeMeta = 1, kObjsetTypeZfs = 2, kObjsetTypeZvol = 3,
                   kObjsetTypeOther = 4;
constexpr uint64_t kUserUsedObject = ~uint64_t(0);        // 2^64 − 1
constexpr uint64_t kGroupUsedObject = ~uint64_t(0) - 1;   // 2^64 − 2
constexpr uint64_t kProjectUsedObject = ~uint64_t(0) - 2; // 2^64 − 3
constexpr uint64_t kMaxObjectNumber = (uint64_t(1) << 48) - 1;
constexpr size_t kDnodeSlotSize = 512;

class ObjectSet;

// An open object (dnode plus its block tree).
class Dnode {
public:
    const DnodeInfo& info() const { return m_info; }

    // Bytes [offset, offset+length) of the object; holes read as zeros, bytes
    // past the end of the last block are an error (UZFS_EINVAL).
    Result<std::vector<uint8_t>> read(uint64_t offset, uint64_t length);
    // Into the caller's buffer.
    Result<void> read(uint64_t offset, std::span<uint8_t> out);

    // One block of the tree: level 0 = data block `blockId`.  A hole yields a
    // zero-filled block of the right size with `order` = the dnode's order.
    Result<BlockData> block(int level, uint64_t blockId);
    // The block pointer of block (level, blockId); a hole when the block
    // reads as zeros (hole on the path, beyond max block id).
    Result<format::BlockPointer> blockPointer(int level, uint64_t blockId);

private:
    friend class ObjectSet;
    Dnode(ObjectSet& os, DnodeInfo info) : m_os(&os), m_info(std::move(info)) {}
    // The indirect block at `level` with block id `id`, read through `bp`
    // (remembered per level, so sequential reads walk each indirect once).
    Result<BlockData> indirect(int level, uint64_t id, const format::BlockPointer& bp);
    ObjectSet* m_os;
    DnodeInfo m_info;
    struct CachedIndirect {
        bool valid = false;
        uint64_t id = 0;
        BlockData data;
    };
    std::array<CachedIndirect, 20> m_indirect{};   // indexed by level (S10 §4.5: at most 20 levels, shift 10)
};

// An open object set: MOS, a filesystem, a volume or a snapshot.
class ObjectSet {
public:
    // Opens the object set whose root block pointer is `rootBp`.
    static Result<std::unique_ptr<ObjectSet>> open(BlockReader& reader, const format::BlockPointer& rootBp);

    uint64_t type() const { return m_type; }            // object-set type (S09)
    const DnodeInfo& metaDnode() const { return m_meta.info(); }
    BlockReader& reader() { return m_reader; }
    // The dataset's cache policies (primarycache, secondarycache, prefetch)
    // applied to every read of this object set.
    void setCacheHints(const cache::CacheHints& hints) { m_hints = hints; }
    const cache::CacheHints& cacheHints() const { return m_hints; }

    // Object `object`; UZFS_ENOENT when it is free.
    Result<Dnode> dnode(uint64_t object);
    // Highest object number that may be allocated (from the meta-dnode size).
    uint64_t maxObject() const;
    // Calls `fn` for every allocated object (stops early when fn returns false).
    // Ordinary objects only: the meta-dnode and accounting objects are not visited.
    Result<void> forEachObject(const std::function<bool(const DnodeInfo&)>& fn);

    // --- additions ---
    uint64_t flags() const { return m_flags; }              // S09 §3.3
    uint64_t rootSize() const { return m_rootSize; }        // 1024, 2048 or 4096; 0 for an empty set
    ByteOrder order() const { return m_order; }             // byte order of the root block
    std::span<const uint8_t> intentLogHeader() const { return m_zilHeader; }   // 192 bytes, order(); S17
    // No allocated objects: a hole root, or a meta-dnode whose block
    // pointers are all holes (S09 §4.1 rev. 2).
    bool empty() const;

private:
    ObjectSet(BlockReader& reader) : m_reader(reader), m_meta(*this, {}) {}
    // Level-0 block `blockId` of the meta-dnode (a dnode block), remembered.
    Result<BlockData> dnodeBlock(uint64_t blockId);
    // A shared zero-filled buffer of `size` bytes (hole reads).
    BlockData zeroBlock(uint64_t size, ByteOrder order);
    uint32_t slotsPerBlock() const { return uint32_t(m_meta.info().dataBlockSize / kDnodeSlotSize); }

    BlockReader& m_reader;
    cache::CacheHints m_hints;
    uint64_t m_type = 0;
    Dnode m_meta;
    uint64_t m_flags = 0;
    uint64_t m_rootSize = 0;
    ByteOrder m_order = ByteOrder::Little;
    std::array<uint8_t, 192> m_zilHeader{};
    std::array<DnodeInfo, 3> m_accounting{};   // user-used, group-used, project-used
    bool m_haveDnodeBlock = false;
    uint64_t m_dnodeBlockId = 0;
    BlockData m_dnodeBlock;
    std::map<uint64_t, std::shared_ptr<const std::vector<uint8_t>>> m_zeros;
    friend class Dnode;
};

// Slot classification of a dnode block (S09 §4.5): for each slot, the number
// of slots of the dnode starting there, 0 for a free slot, or -1 for an
// interior slot.  UZFS_ECORRUPT when a dnode would cross the block's end.
Result<std::vector<int>> dnodeSlotMap(std::span<const uint8_t> block);

// Decodes one dnode from `slot` bytes (a multiple of 512) in byte order `order`.
Result<DnodeInfo> decodeDnode(std::span<const uint8_t> raw, ByteOrder order, uint64_t object);

// Encodes `d` into `out` (512 × d.slots() bytes) in byte order `order`: the
// inverse of decodeDnode (S10 §2).  A free dnode (type 0) is all zero.
// Block pointers and the spill pointer are encoded from their fields.
Result<void> encodeDnode(const DnodeInfo& d, std::span<uint8_t> out, ByteOrder order);

// Indirect block shifts readers accept (S10 §3.1 rev. 2) and the level bound
// for a shift (S10 §4.5): ceil((64 − 9) / (shift − 7)) + 1.
constexpr unsigned kMinIndirectShift = 10, kMaxIndirectShift = 17;
constexpr unsigned maxLevelsForShift(unsigned shift) { return (55 + (shift - 7) - 1) / (shift - 7) + 1; }

} // namespace userzfs::dmu
