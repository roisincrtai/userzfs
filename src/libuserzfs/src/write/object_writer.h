// object_writer.h — the write side of object sets (specs S07, S09, S10, S16).
//
// A WritableObjectSet holds the dirty state of one object set (the MOS or a
// dataset) for the open txg on top of its last synced root block pointer.
// Reads see the dirty state.  sync() writes it copy-on-write, bottom-up, and
// returns the new root block pointer.
#pragma once

#include "../dmu/block_reader.h"
#include "../dmu/objset.h"
#include "../space/space_manager.h"

#include <cstdint>
#include <memory>
#include <span>
#include <vector>

namespace userzfs::write {

// Writes blocks: compress, checksum, allocate, write the DVA copies (S07).
class BlockWriter {
public:
    BlockWriter(vdev::Vdev& root, space::SpaceManager& space) : m_root(root), m_space(space) {}

    struct Params {
        uint8_t type = 0;                 // object type of the contents (S10)
        uint8_t level = 0;
        uint8_t checksum = 7;             // S02 algorithm number (fletcher4 by default)
        uint8_t compression = 2;          // S04 algorithm number (off by default)
        int copies = 1;
        ByteOrder order = ByteOrder::Little;
    };
    // Writes `logical` (lsize bytes) in txg `txg`; an all-zero data block is
    // written as a hole (S07) unless it is metadata.
    Result<format::BlockPointer> write(std::span<const uint8_t> logical, const Params& p, uint64_t txg);
    // Frees the block of `bp` in txg `txg` (deferred unless born in `txg`).
    void free(const format::BlockPointer& bp, uint64_t txg);

private:
    vdev::Vdev& m_root;
    space::SpaceManager& m_space;
};

// Object-level writes, as the space manager, the ZAP writer and the DSL use them.
class ObjectWriter {
public:
    virtual ~ObjectWriter() = default;
    // Allocates a free object number and creates the object (S10 fields).
    virtual Result<uint64_t> createObject(uint8_t type, uint32_t dataBlockSize, uint8_t bonusType,
                                          uint16_t bonusLength, uint8_t indirectShift = 17) = 0;
    // Creates an object at a fixed number (object directory = 1, volume objects 1/2, ...).
    virtual Result<void> createObjectAt(uint64_t object, uint8_t type, uint32_t dataBlockSize,
                                        uint8_t bonusType, uint16_t bonusLength, uint8_t indirectShift = 17) = 0;
    virtual Result<void> destroyObject(uint64_t object) = 0;
    // Data: reads see dirty data; writes extend the object (max block id).
    virtual Result<void> read(uint64_t object, uint64_t offset, std::span<uint8_t> out) = 0;
    virtual Result<void> write(uint64_t object, uint64_t offset, std::span<const uint8_t> data) = 0;
    // Punches holes in [offset, offset+length) (frees the blocks).
    virtual Result<void> freeRange(uint64_t object, uint64_t offset, uint64_t length) = 0;
    // Bonus buffer (in the object set's byte order).
    virtual Result<std::vector<uint8_t>> bonus(uint64_t object) = 0;
    virtual Result<void> setBonus(uint64_t object, std::span<const uint8_t> bonus) = 0;
    // The dnode as it is now (dirty state included).
    virtual Result<dmu::DnodeInfo> info(uint64_t object) = 0;
    virtual ByteOrder order() const = 0;
};

class WritableObjectSet : public ObjectWriter {
public:
    // A new, empty object set of `type` (S09: 1 MOS, 2 filesystem, 3 volume).
    static Result<std::unique_ptr<WritableObjectSet>> create(uint64_t type, dmu::BlockReader& reader);
    // An existing object set whose last synced root is `rootBp`.
    static Result<std::unique_ptr<WritableObjectSet>> open(const format::BlockPointer& rootBp, dmu::BlockReader& reader);

    virtual bool dirty() const = 0;
    // Writes every dirty block of txg `txg` copy-on-write and returns the new
    // root block pointer.  Old blocks are freed through `writer`.  May be
    // called several times in one txg (sync passes): later passes rewrite
    // only what changed again (S16 rewrite rules).
    virtual Result<format::BlockPointer> sync(uint64_t txg, BlockWriter& writer) = 0;
    // Bytes of blocks born and freed by the last sync (S16 §5.9 accounting).
    struct Accounting { int64_t used = 0, compressed = 0, uncompressed = 0; };
    virtual Accounting takeAccounting() = 0;
};

} // namespace userzfs::write
