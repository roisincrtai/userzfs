// tunables.h — the cache's run-time tunables, named and meant like the ZFS
// module parameters of the same names (doc/design/cache.md lists them).
//
// Values are plain 64-bit numbers held in atomics: the read path loads them
// without locks.  Several accept 0 as "automatic" exactly where ZFS does
// (zfs_arc_max, zfs_arc_min, zfs_arc_sys_free); the resolved values are
// reported by the effective*() functions and by arcstats (c_max, c_min,
// arc_sys_free).
#pragma once

#include "../util/result.h"

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace userzfs::cache {

enum class Tunable : int {
    ArcMax,                  // zfs_arc_max
    ArcMin,                  // zfs_arc_min
    ArcMetaBalance,          // zfs_arc_meta_balance
    ArcSysFree,              // zfs_arc_sys_free
    ArcEvictBatchLimit,      // zfs_arc_evict_batch_limit
    ArcShrinkShift,          // zfs_arc_shrink_shift
    ArcGrowRetry,            // zfs_arc_grow_retry
    ArcMinPrefetchMs,        // zfs_arc_min_prefetch_ms
    CompressedArcEnabled,    // zfs_compressed_arc_enabled
    PrefetchDisable,         // zfs_prefetch_disable
    ZfetchMaxDistance,       // zfetch_max_distance
    ZfetchMinDistance,       // zfetch_min_distance
    ZfetchMaxStreams,        // zfetch_max_streams
    ZfetchMaxSecReap,        // zfetch_max_sec_reap
    ZfetchArrayRdSz,         // zfetch_array_rd_sz
    L2WriteMax,              // l2arc_write_max
    L2WriteBoost,            // l2arc_write_boost
    L2Headroom,              // l2arc_headroom
    L2FeedSecs,              // l2arc_feed_secs
    L2FeedMinMs,             // l2arc_feed_min_ms
    L2FeedAgain,             // l2arc_feed_again
    L2NoPrefetch,            // l2arc_noprefetch
    L2MfuOnly,               // l2arc_mfuonly
    L2RebuildEnabled,        // l2arc_rebuild_enabled
    Count
};

struct TunableInfo {
    std::string_view name;
    uint64_t def;
    uint64_t min, max;
    bool size;                    // shown and parsed as a byte size
    std::string_view description;
};

const TunableInfo& tunableInfo(Tunable t);
// Fast read of the current value.
uint64_t tunable(Tunable t);

// By name ("zfs_arc_max"; a "zfs." or "vfs.zfs." prefix and dots for
// underscores are accepted, so FreeBSD sysctl spellings work too).
Result<uint64_t> getTunable(std::string_view name);
// Validates and applies a value: the ARC adapts at once (a smaller
// zfs_arc_max evicts down to it before returning).  UZFS_ENOENT for an
// unknown name, UZFS_EINVAL for a value out of range.
Result<void> setTunable(std::string_view name, uint64_t value);
// Restores every tunable to its default (tests, library re-init).
void resetTunables();

struct TunableEntry {
    const TunableInfo* info;
    uint64_t value;
    uint64_t effective;   // the resolved value (differs for the automatic ones)
};
std::vector<TunableEntry> listTunables();

// --- memory facts -------------------------------------------------------------

uint64_t physicalMemory();
// Memory the system could give us now (free + reclaimable pages).
uint64_t availableMemory();
// Tests replace the probe to simulate memory pressure; an empty function
// restores the system probe.
void setAvailableMemoryProbe(std::function<uint64_t()> probe);

// engine.memory_limit of userzfs.yaml (uzfs_init); 0 = none.
void setMemoryLimit(uint64_t bytes);
uint64_t memoryLimit();

// zfs_arc_max resolved: the tunable when set, else min(RAM / 2, memory
// limit when set), never below 64 MiB unless the tunable says so.
uint64_t effectiveArcMax();
// zfs_arc_min resolved: the tunable when set, else max(32 MiB, max / 32),
// never above the maximum.
uint64_t effectiveArcMin();
// zfs_arc_sys_free resolved: the tunable when set, else max(RAM / 64, 512 KiB).
uint64_t effectiveSysFree();

} // namespace userzfs::cache
