// space_manager.h — metaslabs, allocation and space maps (specs S13, S14, S16).
//
// Owns the free-space state of every top-level vdev.  Allocation and frees
// are in-memory operations; syncTxg() records them in the on-disk space maps
// (MOS objects written through a write::ObjectWriter).  Frees are deferred
// for the S16 window (blocks freed in txg t are reusable from txg t + 3).
#pragma once

#include "../format/blkptr.h"
#include "../util/result.h"
#include "../vdev/vdev.h"

#include <array>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace userzfs::write { class ObjectWriter; }

namespace userzfs::space {

// S13 §4.1: the metaslab_shift current writers choose for a new top-level
// vdev of DVA address-space size `asize`.
uint64_t chooseMetaslabShift(uint64_t asize);

// Space map entries (S14 §2.3).  Offsets and runs are in units of 2^shift.
namespace smap {
constexpr uint64_t kPadding = 0x8000000000000000ULL;   // S14 §2.3: padding debug entry
constexpr uint64_t kMaxOneWordRun = 32768;             // S14 §3.1
constexpr uint64_t kMaxOneWordOffset = (uint64_t(1) << 47) - 1;
constexpr uint64_t kShortHeaderSize = 24;              // S14 §2.2
constexpr uint64_t kFullHeaderSize = 320;

// One-word entry; run 1 … 32 768, offset < 2^47.
uint64_t oneWord(uint64_t offset, uint64_t run, bool isFree);
// Debug entry: action 0 = allocation, 1 = free; txg 0 is padding.
uint64_t debugWord(uint64_t action, uint64_t syncPass, uint64_t txg);

// One decoded range entry with the txg and pass of the debug entry before it.
struct Entry {
    uint64_t offset = 0, run = 0;   // units
    bool isFree = false;
    uint32_t vdev = 0;              // two-word entries only
    uint64_t txg = 0, syncPass = 0;
    bool twoWord = false;
};
// Decodes the valid entries (`data` = bytes [0, length) of the object, in
// `order`), with the block rule for two-word entries (S14 §2.5, §4.1).
Result<std::vector<Entry>> decode(std::span<const uint8_t> data, ByteOrder order, uint64_t blockSize);
} // namespace smap

struct SpaceStats {
    uint64_t size = 0;        // allocatable bytes of all normal-class top-level vdevs
    uint64_t allocated = 0;
    uint64_t deferred = 0;    // freed, not yet reusable
};

class SpaceManager {
public:
    virtual ~SpaceManager() = default;

    // A new pool: chooses metaslab_shift per top-level vdev (S13), all space free.
    // Returns per top-level vdev the (metaslab_shift) to put in the vdev_tree config.
    static Result<std::unique_ptr<SpaceManager>> forNewPool(vdev::Vdev& root);

    // An existing pool opened read-write: loads every metaslab's space map
    // (S14) from the MOS.  `metaslabArrays[i]` is the metaslab_array object of
    // top-level vdev i (0 = none), `metaslabShift[i]` its metaslab_shift.
    static Result<std::unique_ptr<SpaceManager>> load(vdev::Vdev& root, write::ObjectWriter& mos,
                                                      const std::vector<uint64_t>& metaslabArrays,
                                                      const std::vector<uint64_t>& metaslabShift);

    // metaslab_shift and metaslab_array object of top-level vdev `id` (for the config).
    virtual uint64_t metaslabShift(uint32_t id) const = 0;
    virtual uint64_t metaslabArray(uint32_t id) const = 0;

    // Allocates `copies` (1..3) DVAs for a block of `psize` physical bytes in
    // txg `txg`, on different top-level vdevs when possible.  UZFS_ENOSPC.
    virtual Result<std::array<format::Dva, 3>> allocate(uint64_t psize, int copies, uint64_t txg) = 0;

    // Frees one DVA in txg `txg`.  `immediate`: the block was born in this
    // same txg (S16: no deferral needed).
    virtual void free(const format::Dva& dva, uint64_t txg, bool immediate) = 0;

    // Writes the space-map changes of txg `txg` (creating the metaslab
    // arrays and space map objects on first use) through `mos`.  May be
    // called several times per txg (sync passes); returns true when it
    // dirtied anything (so another pass is needed).
    virtual Result<bool> syncTxg(uint64_t txg, write::ObjectWriter& mos) = 0;

    // Called once a txg is committed: makes frees of txg - 2 reusable.
    virtual void txgDone(uint64_t txg) = 0;
    // True while deferred frees are pending (export keeps syncing until false).
    virtual bool hasDeferred() const = 0;

    virtual SpaceStats stats() const = 0;

    // ---- additions ----
    // load() with the txg of the uberblock the pool was opened at.  Ranges
    // freed by space-map entries of the last two txgs (debug-entry txg
    // > lastSyncedTxg − 2) stay unallocatable until txgDone() releases them,
    // as if this writer had freed them (S16 §5.5.2, Q4).  The four-argument
    // load() uses the largest debug-entry txg found instead.
    static Result<std::unique_ptr<SpaceManager>> load(vdev::Vdev& root, write::ObjectWriter& mos,
                                                      const std::vector<uint64_t>& metaslabArrays,
                                                      const std::vector<uint64_t>& metaslabShift,
                                                      uint64_t lastSyncedTxg);

    // Defaults keep test doubles of this interface compiling.
    virtual uint64_t metaslabCount(uint32_t) const { return 0; }
    // S13 §4.9 slop for the normal class (no embedded log metaslab is kept).
    virtual uint64_t slopSpace() const { return 0; }
    // S13 §4.6: deflated size of a DVA (asize / 512 × the vdev's ratio).
    virtual uint64_t deflatedSize(const format::Dva& dva) const { return dva.asize; }
    // Frees that were refused (range not allocated, outside a metaslab,
    // unknown vdev): count and the last reason.  Such frees change nothing.
    virtual uint64_t refusedFrees() const { return 0; }
    // S13 §4.9: normal class space D_n in deflated bytes.
    virtual uint64_t normalClassSpace() const { return 0; }
    virtual std::string lastRefusal() const { return {}; }
};

} // namespace userzfs::space
