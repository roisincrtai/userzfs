// space_manager.h — metaslabs, allocation and space maps (specs S13, S14,
// S15, S16).
//
// Owns the free-space state of every top-level vdev.  Allocation and frees
// are in-memory operations; syncTxg() records them in the on-disk space maps
// (MOS objects written through a write::ObjectWriter).  Frees are deferred
// for the S16 window (blocks freed in txg t are reusable from txg t + 3).
//
// Pools written by OpenZFS with default features (S03 §10.2):
//   - spacemap_histogram: maps with the full 320-byte header are loaded and,
//     when appended to, get an exact histogram (S14 §4.6).  New maps are
//     created with the short header (S03 §10.4.3).
//   - spacemap_v2: two-word entries are read anywhere; appends use one-word
//     entries, which S03 §10.4.4 allows in every metaslab map.
//   - log_spacemap: load() with a LogSpacemapSource replays the log space
//     maps (S15 §4.3); the caller then leaves the scheme with
//     leaveLogScheme() in the first txg, before the first syncTxg() (S15
//     §4.6, S03 §10.4.5).  From then on every change goes to the metaslab maps.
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

constexpr uint64_t kHistogramBuckets = 32;
constexpr uint64_t kHistogramOffset = 64;              // S14 §2.2: histogram at bonus byte 64

// One-word entry; run 1 … 32 768, offset < 2^47.
uint64_t oneWord(uint64_t offset, uint64_t run, bool isFree);
// Two-word entry (S14 §2.3): run 1 … 2^36, offset < 2^63, vdev < 2^24.
std::array<uint64_t, 2> twoWord(uint64_t offset, uint64_t run, uint32_t vdev, bool isFree);
// S14 §4.6: adds one free segment of `bytes` to `histogram` for a map whose
// unit is 2^shift (bucket ⌊log2 bytes⌋ − shift; from bucket 31 on by weight).
void addHistogramSegment(std::array<uint64_t, kHistogramBuckets>& histogram, uint64_t bytes, uint64_t shift);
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

// Where the log space map state of a pool is found (S15 §2.1, §2.3).  The
// caller fills it from the MOS configuration; the space manager reads the
// ZAPs and objects it names through the ObjectWriter.
struct LogSpacemapSource {
    // MOS object directory (S08): looked up for `com.delphix:log_spacemap_zap`.
    uint64_t objectDirectory = 1;
    // Per top-level vdev index (vdev_tree children order): the value of
    // `com.delphix:vdev_zap_top` (S13 §2.4), 0 when absent or when the
    // configuration lacks `com.delphix:has_per_vdev_zaps` (S13 §4.7).
    std::vector<uint64_t> vdevZapTop;
};

// What leaveLogScheme() did, and what the caller must change in the MOS in
// the same txg.
struct LogSchemeChanges {
    bool left = false;                  // anything was written
    uint64_t flushedMetaslabs = 0;      // metaslabs whose unflushed changes were appended (S15 §4.2)
    uint64_t clearedUnflushedObjects = 0;   // unflushed-txg objects rewritten as 0 (S15 §4.6 step 2)
    uint64_t freedLogMaps = 0;          // log space map objects freed, index entries removed
    uint64_t fullHeaderLogMapsFreed = 0;    // of those, full-header ones; already counted in
                                            // takeHistogramRefcountDelta(), not to be applied twice
    // Set only with `deactivate` (S15 §4.6 step 4): the index object was
    // freed; the caller removes `com.delphix:log_spacemap_zap` from the object
    // directory and sets the refcount of `com.delphix:log_spacemap` in
    // `features_for_write` from 1 to 0, both in this txg.
    bool removeLogSpacemapZapEntry = false;
    bool setLogSpacemapRefcountZero = false;
};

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

    // Records a DVA another writer already wrote as allocated in txg `txg`
    // (intent-log claim, S17 §5.4).  UZFS_EEXIST when any of the range is
    // not free (the claim fails).
    virtual Result<void> claim(const format::Dva& dva, uint64_t txg) {
        (void)dva, (void)txg;
        return makeError(UZFS_ENOTSUP, "claim not supported by this space manager");
    }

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

    // ---- features of OpenZFS pools (S03 §10.4.3–10.4.5) ----

    // load() of a pool whose `log_spacemap` feature is active: also reads the
    // unflushed txgs and the log space maps named through `logs` and replays
    // them (S15 §4.3).  Frees found in logs of the last two txgs stay deferred
    // as in the five-argument load().
    static Result<std::unique_ptr<SpaceManager>> load(vdev::Vdev& root, write::ObjectWriter& mos,
                                                      const std::vector<uint64_t>& metaslabArrays,
                                                      const std::vector<uint64_t>& metaslabShift,
                                                      uint64_t lastSyncedTxg, const LogSpacemapSource& logs);

    // True while the replayed log state still has to be left (some U_m ≠ 0
    // or some log space map exists).  syncTxg() fails while it is true.
    virtual bool logSchemePending() const { return false; }

    // S15 §4.6 / S03 §10.4.5, steps 1–3 (and 4 with `deactivate`): in txg
    // `txg`, before the first syncTxg() of that txg, flushes every metaslab's
    // unflushed changes to its own space map, rewrites every unflushed txg as
    // 0, frees every log space map and removes its index entry.  Allocations
    // and frees made in memory before the call are kept and written by
    // syncTxg() after the flush groups.  A no-op (out.left = false) when
    // nothing is pending, unless `deactivate` finds an index to free.
    virtual Result<void> leaveLogScheme(uint64_t txg, write::ObjectWriter& mos, LogSchemeChanges& out,
                                        bool deactivate = false) {
        (void)txg, (void)mos, (void)deactivate;
        out = {};
        return {};
    }

    // Change of the number of full-header (320-byte bonus) space map objects
    // since the last call: the caller adds it to the refcount of
    // `com.delphix:spacemap_histogram` in `features_for_write` in the same
    // txg (S14 §4.9).  Space maps this manager creates have the short header,
    // so only freed full-header maps (log space maps in leaveLogScheme())
    // change it.
    virtual int64_t takeHistogramRefcountDelta() { return 0; }
    // Full-header space maps this manager knows of (metaslab and log maps).
    // Not the whole refcount: other space maps (S14 §2.4: checkpoint,
    // obsolete, dirty-time logs) count too.
    virtual uint64_t fullHeaderMapCount() const { return 0; }

    // ---- scan and trim support (S22 §5.6 rule 6, S23 §5.3, §5.7) ----

    // Reuse hold for a scan: while set, ranges freed in txgs > `afterTxg`
    // stay unallocatable when their deferral ends, so the blocks of the tree
    // committed at `afterTxg` keep their contents until the hold is released.
    // An allocation that would fail without the held space releases the hold
    // (reuseHoldActive() turns false) instead of failing.
    virtual void setReuseHold(uint64_t afterTxg) { (void)afterTxg; }
    virtual void releaseReuseHold() {}
    virtual bool reuseHoldActive() const { return false; }

    // One metaslab as trim sees it (S13 §2.3).
    struct MetaslabExtent {
        uint64_t start = 0, size = 0;
        bool hasSpaceMap = false;   // allocated from at least once (S23 §5.3 rule 7)
        uint64_t freeBytes = 0;     // allocatable now
    };
    virtual std::vector<MetaslabExtent> metaslabExtents(uint32_t id) const { (void)id; return {}; }
    // Takes the allocatable ranges [start, end) of metaslab `k` of top-level
    // vdev `id` out of the allocator until returnFreeRanges() (S23 §5.3
    // rule 5: nothing is allocated from a range while it is trimmed).
    virtual std::vector<std::pair<uint64_t, uint64_t>> takeFreeRanges(uint32_t id, uint64_t k) {
        (void)id, (void)k;
        return {};
    }
    virtual void returnFreeRanges(uint32_t id, const std::vector<std::pair<uint64_t, uint64_t>>& ranges) {
        (void)id, (void)ranges;
    }
    // The allocatable parts of [start, end) of top-level vdev `id`, taken out
    // of the allocator like takeFreeRanges() (automatic trim).
    virtual std::vector<std::pair<uint64_t, uint64_t>> takeFreeSubrange(uint32_t id, uint64_t start, uint64_t end) {
        (void)id, (void)start, (void)end;
        return {};
    }
    // Automatic trim (S23 §5.7): while collecting, ranges that become
    // allocatable again at the end of their deferral are remembered;
    // takeReleased() hands them over (vdev id, start, end) and forgets them.
    struct ReleasedRange {
        uint32_t vdev = 0;
        uint64_t start = 0, end = 0;
    };
    virtual void setCollectReleased(bool on) { (void)on; }
    virtual std::vector<ReleasedRange> takeReleased() { return {}; }
};

} // namespace userzfs::space
