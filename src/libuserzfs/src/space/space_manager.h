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
#include <vector>

namespace userzfs::write { class ObjectWriter; }

namespace userzfs::space {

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
};

} // namespace userzfs::space
