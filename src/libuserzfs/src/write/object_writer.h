// object_writer.h — the write side of object sets (specs S07, S09, S10, S16).
//
// A WritableObjectSet holds the dirty state of one object set (the MOS or a
// dataset) for the open txg on top of its last synced root block pointer.
// Reads see the dirty state.  sync() writes it copy-on-write, bottom-up, and
// returns the new root block pointer.
#pragma once

#include "../cache/policy.h"
#include "../dmu/block_reader.h"
#include "../dmu/objset.h"
#include "../space/space_manager.h"

#include <array>
#include <cstdint>
#include <utility>
#include <functional>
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
        uint8_t compressionLevel = 0;     // zstd level code (S04 §9.1); 0 = level 3
        int copies = 1;
        ByteOrder order = ByteOrder::Little;
        cache::Policy primaryCache = cache::Policy::All;   // whether the written block enters the ARC
    };
    // The pool's cache domain: written blocks populate the ARC, freed ones
    // leave it (cache/arc.h).  Null: no cache.
    void setCache(cache::Domain* domain) { m_cache = domain; }
    // Writes `logical` (lsize bytes) in txg `txg`; an all-zero data block is
    // written as a hole (S07) unless it is metadata.
    Result<format::BlockPointer> write(std::span<const uint8_t> logical, const Params& p, uint64_t txg);
    // Frees the block of `bp` in txg `txg` (deferred unless born in `txg`).
    // A hole or an embedded pointer has no DVA: nothing is freed.
    void free(const format::BlockPointer& bp, uint64_t txg);

    // --- additions ---

    // Replaces the block `old` with new contents.  When `allowInPlace` and
    // S16 §5.6 rule 2 allows it (old born in `txg`, same psize and number of
    // copies), the new contents go to old's DVAs: births and DVAs are kept,
    // nothing is allocated or freed, and `inPlace` is true.  Otherwise a new
    // block is written (or a hole returned) and the caller kills `old`.
    struct Rewrite {
        format::BlockPointer bp;
        bool inPlace = false;
    };
    Result<Rewrite> rewrite(const format::BlockPointer& old, std::span<const uint8_t> logical, const Params& p,
                            uint64_t txg, bool allowInPlace);

    // U(b) of S16 §5.9.1: the sum of the DVAs' asize scaled by each vdev's
    // deflation ratio (pools at version ≥ 3 have `deflate` = 1).
    uint64_t chargedSize(const format::BlockPointer& bp) const;

    // Blocks free() could not free (gang or dedup blocks, which need reads or
    // table updates first, S16 §5.9.4; never written by version 1).
    uint64_t unfreedBlocks() const { return m_unfreed; }

    // Blocks written since the last take, by algorithm (S18 §6.8 per-dataset
    // feature triggers): checksum and compression numbers, and blocks with
    // lsize > 131072.
    struct Born {
        std::array<uint64_t, 16> checksum{};
        std::array<uint64_t, 17> compression{};
        uint64_t large = 0;
    };
    Born takeBorn() { return std::exchange(m_born, Born{}); }

private:
    struct Prepared;
    Result<Prepared> prepare(std::span<const uint8_t> logical, const Params& p) const;
    Result<void> writeCopies(const std::array<format::Dva, 3>& dvas, const Prepared& prep);
    vdev::Vdev* topLevel(uint32_t id) const;
    uint32_t largestAshift() const;

    vdev::Vdev& m_root;
    space::SpaceManager& m_space;
    cache::Domain* m_cache = nullptr;
    uint64_t m_unfreed = 0;
    Born m_born;
    void noteBorn(uint8_t checksum, uint8_t compression, uint64_t lsize) {
        if (checksum < m_born.checksum.size()) ++m_born.checksum[checksum];
        if (compression < m_born.compression.size()) ++m_born.compression[compression];
        if (lsize > 131072) ++m_born.large;
    }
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

    // --- additions ---
    // Changes the data block size (S10 §4.5: only while max block id is 0;
    // the single block keeps its contents, truncated or zero-extended).
    virtual Result<void> setBlockSize(uint64_t object, uint32_t dataBlockSize) {
        (void)object, (void)dataBlockSize;
        return makeError(UZFS_ENOTSUP, "setBlockSize not supported by this object writer");
    }
    // Changes the object type (S18 §3.4: a DSL directory or dataset becomes
    // type 196 when it is extended); bonus and data are kept.
    virtual Result<void> setObjectType(uint64_t object, uint8_t type) {
        (void)object, (void)type;
        return makeError(UZFS_ENOTSUP, "setObjectType not supported by this object writer");
    }

    // --- filesystem objects (S10 §2.4 large dnodes, §2.2 spill; S33 §5.6.1) ---
    struct ObjectSpec {
        uint8_t type = 0;
        uint32_t dataBlockSize = 512;
        uint8_t bonusType = 0;
        uint16_t bonusLength = 0;
        uint8_t indirectShift = 17;
        uint8_t slots = 1;          // dnode size / 512 (1 … 32)
        uint8_t nblkptr = 0;        // 0: as many as the bonus leaves room for (at most 3)
    };
    // Allocates `slots` free slots inside one dnode block and creates the
    // object there; `maxObject` bounds the number (S33 §5.6.1, Q4).
    virtual Result<uint64_t> createObjectSpec(const ObjectSpec& spec, uint64_t maxObject = (uint64_t(1) << 48) - 1) {
        (void)spec, (void)maxObject;
        return makeError(UZFS_ENOTSUP, "createObjectSpec not supported by this object writer");
    }
    // The same at a given number (intent-log replay, S17 §5.5.1).
    virtual Result<void> createObjectSpecAt(uint64_t object, const ObjectSpec& spec) {
        (void)object, (void)spec;
        return makeError(UZFS_ENOTSUP, "createObjectSpecAt not supported by this object writer");
    }
    // The spill block's contents (S10 §2.2; empty when the object has none).
    virtual Result<std::vector<uint8_t>> spill(uint64_t object) {
        (void)object;
        return makeError(UZFS_ENOTSUP, "spill blocks not supported by this object writer");
    }
    // Replaces the spill block (a multiple of 512 bytes, 512 … 131072); an
    // empty span removes it.  The bonus room shrinks by 128 bytes while a
    // spill pointer exists, so a caller sets the spill before a bonus that
    // depends on it.
    virtual Result<void> setSpill(uint64_t object, std::span<const uint8_t> data) {
        (void)object, (void)data;
        return makeError(UZFS_ENOTSUP, "spill blocks not supported by this object writer");
    }
    // Changes the bonus type (S34 §5.7: a legacy znode becomes SA).
    virtual Result<void> setBonusType(uint64_t object, uint8_t bonusType) {
        (void)object, (void)bonusType;
        return makeError(UZFS_ENOTSUP, "setBonusType not supported by this object writer");
    }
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

    // --- additions ---

    // Writer policy (not format): algorithms and copies for the blocks this
    // set writes.  A dnode's own checksum/compression fields, when set and
    // writable, override the data choices for that object (S10 §2.1).
    struct Policy {
        uint8_t checksum = 7;              // fletcher4 (S02 §3)
        uint8_t dataCompression = 2;       // off
        uint8_t dataCompressionLevel = 0;  // zstd level code (S20 §4.4); 0 = default
        uint8_t metadataCompression = 2;   // off
        int dataCopies = 1;
        int metadataCopies = 1;
        // redundant_metadata (S20 §6.15): -1 = every metadata block gets
        // metadataCopies; 0 all, 1 most, 2 some, 3 none = dataCopies plus
        // one for the metadata blocks that value names (capped at 3).
        int redundantMetadata = -1;
        // Feature hole_birth is active on the pool (S03 §10.4.1, S07 §4.6):
        // every hole that replaces a block pointer with non-zero logical birth
        // (free, truncation, all-zero contents, a whole span punched) carries
        // lsize, type, level and logical birth = the sync txg.  Off: plain
        // all-zero holes (pools without the feature).  Children made from a
        // hole indirect block with a birth inherit it (rule 3) either way,
        // since such holes exist only where the feature is active.
        bool holeBirth = false;
        // primarycache / secondarycache / prefetch of the dataset (S20):
        // applied to this set's reads, and primarycache to its writes.
        cache::CacheHints cache;
    };
    virtual void setPolicy(const Policy& policy) = 0;
    virtual const Policy& policy() const = 0;

    // Root size class (S09 §4.2): 1024, 2048 or 4096.  New sets start at 2048
    // (version 5000 without project_quota); a root is never shrunk.  Bytes of
    // an opened root beyond the meta-dnode (intent-log header, type, flags,
    // MACs, the user/group/project-used dnodes of V2/V3 roots) are kept as
    // they were.
    virtual Result<void> setRootSize(uint64_t lsize) = 0;
    // Object-set flags of the root (S09 §3.3).  A set whose flags say that
    // accounting is complete can be modified only once setAccounting() has
    // said which accounting the pool keeps (S37 §6): until then every object
    // change returns UZFS_ENOTSUP.
    virtual uint64_t rootFlags() const = 0;
    virtual void setRootFlags(uint64_t flags) = 0;

    // User/group/project accounting kept by sync (S37 §4.3, §6): every
    // ordinary dnode written gets dnode flag bit 1 (and 3 with object
    // counts), and the deltas of the dnode states are applied to the used
    // objects 2^64−1, −2 (and −3 with project accounting, which needs a
    // 4096-byte root), creating them when needed.  Filesystems only.
    struct AccountingMode {
        bool space = false;     // pool version ≥ 15
        bool objects = false;   // userobj_accounting enabled
        bool project = false;   // project_quota enabled (root 4096 bytes)
        bool operator==(const AccountingMode&) const = default;
    };
    virtual void setAccounting(const AccountingMode& mode) = 0;
    virtual AccountingMode accounting() const = 0;
    // Whether a dnode with extra slots was written since the last take
    // (per-dataset feature large_dnode, S18 §6.8).
    virtual bool takeLargeDnodeWritten() = 0;
    // The intent-log header (S17 §2.1): 192 bytes of the root, in order().
    virtual std::vector<uint8_t> intentLogHeader() const = 0;
    // Replaces it (claim, replay, destroy, reset: S17 §5.4–5.6); the root is
    // rewritten by the next sync.
    virtual void setIntentLogHeader(std::span<const uint8_t> header) = 0;
    // A number unique to this instance (caches keyed by an object set).
    virtual uint64_t instanceId() const = 0;

    // What happens to a block killed by sync (replaced or freed).  Default:
    // BlockWriter::free.  The DSL installs its own handler for datasets with
    // snapshots (S16 §5.9.3 case B: deadlist instead of free).  It is called
    // for every killed block that is not a hole, embedded block pointers
    // included (no DVA: freeing one is a no-op; they go to deadlists, S03
    // §10.4.2).  takeAccounting() counts an embedded pointer with U = C = 0
    // and X = its lsize for data, 0 for metadata (S16 §5.9.1).
    using KillHandler = std::function<void(const format::BlockPointer& bp, uint64_t txg)>;
    virtual void setKillHandler(KillHandler handler) = 0;

    virtual uint64_t type() const = 0;                       // S09 §3.2
    virtual format::BlockPointer rootBp() const = 0;         // last synced root (a hole before the first sync of create())
    virtual uint64_t syncPass() const = 0;                   // passes made so far in the current txg
};

} // namespace userzfs::write
