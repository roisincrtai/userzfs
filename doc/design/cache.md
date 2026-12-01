# Cache: ARC, prefetch and cache devices

`src/libuserzfs/src/cache/`. The in-memory policy is our own design; it
keeps the documented behaviour and tunables of ZFS where they apply, so
administrators find the same names, meanings and statistics.

## Where it sits

```
 Dnode::read / ObjectSetWriter::read ──► zfetch (prefetch streams) ──► prefetch threads
                │                                                         │
                ▼                                                         ▼
           BlockReader::read(bp, hints) ──► Domain::read: ARC ─► cache devices ─► verified read (vdevs)
                                                   ▲
 BlockWriter::write / rewrite / free ──────────────┘ (writes populate, frees and in-place rewrites invalidate)
```

- One **ARC** per process, shared by every open pool.
- A **domain** is one open pool as the cache sees it. Pool readers
  (`PoolView`, `WritablePool`) enable it on their `BlockReader`; the scrub
  and tools read uncached. Destroying the reader (export, destroy, close)
  drops the domain's buffers, cancels its prefetch reads and closes its
  cache devices.
- The ARC caches **verified** blocks only. Self-healing stays on the demand
  path: a prefetch read that met a bad copy or a failed device does not
  cache the block, so the demand read sees the damage and repairs it.
  Scrub repairs and self-healing rewrites write the bytes the cache already
  holds, so they need no invalidation.

## Keys and identity

Key: (domain, DVA[0] vdev, DVA[0] offset). A buffer must also match the
block pointer's logical and physical birth, checksum, lsize, psize,
compression and byte order. A DVA that is freed and reused, or rewritten in
place within a txg (S16 §5.6 rule 2), therefore never serves stale bytes;
`BlockWriter::free` and in-place rewrites also drop the old buffer at once.
Holes, embedded block pointers, encrypted blocks and blocks without a
checksum are not cached.

## Lists and adaptation

Two kinds (data; metadata = indirect blocks and metadata object types),
each with four lists: MRU, MFU, MRU ghost, MFU ghost. Ghosts keep the
header and the size, not the data.

- First access: MRU. A second demand access at least 62 ms later moves
  the buffer to MFU (accesses closer together are one logical access, as a
  sequential reader touching a block several times). A prefetched buffer's
  first demand access keeps it in MRU.
- A miss that finds a ghost inserts into MFU.
- **p** (MRU target): an MRU ghost hit of b bytes raises p by
  b · max(1, |B2| / |B1|); an MFU ghost hit lowers it by
  b · max(1, |B1| / |B2|) (|B1|, |B2| = ghost bytes).
- **Metadata share m** of c: moves by the same delta (as a fraction of c,
  at most 1/8 per hit), up on a metadata ghost hit, down by
  delta · 100 / `zfs_arc_meta_balance` on a data ghost hit; kept in
  [1/64, 63/64].
- **Eviction** takes the kind above its share (metadata above m·c, else
  data), then the MRU list when it is above its share of p, else MFU; from
  each shard's tail, `zfs_arc_evict_batch_limit` buffers per shard visit.
  Prefetched buffers younger than `zfs_arc_min_prefetch_ms` are skipped
  unless nothing else can go. Evicted buffers become ghosts (and L2ARC
  candidates).
- **Ghost bounds:** |T1| + |B1| ≤ c and |T1| + |T2| + |B1| + |B2| ≤ 2c.
- **Size** = buffer bytes + a fixed per-header charge (ghosts included);
  inserts make room first, so size stays ≤ c.

## Limits and memory pressure

- c starts at c_max = `zfs_arc_max`, or when 0, min(RAM / 2,
  `engine.memory_limit`), at least 64 MiB. c_min = `zfs_arc_min`, or when 0,
  max(32 MiB, c_max / 32).
- Once a second the maintenance thread compares available memory (free +
  inactive + purgeable pages on macOS, MemAvailable on Linux) with
  `zfs_arc_sys_free` (0: max(RAM / 64, 512 KiB)). Below it, c shrinks by
  max(c >> `zfs_arc_shrink_shift`, the deficit), never below c_min, and the
  ARC evicts down to c.
- c grows back by the inserted bytes when the ARC is full, there is no
  pressure and `zfs_arc_grow_retry` seconds have passed since the last
  shrink. Lowering `zfs_arc_max` evicts before the call returns.

## Compressed buffers

`zfs_compressed_arc_enabled = 1` keeps compressed blocks in their stored
form and decompresses on every hit (more blocks per byte). The default is
0 here: userzfs has no decompressed buffer layer above the ARC, so keeping
blocks decompressed is the faster default.

## Policies

The dataset properties apply per object set (read-only views read them at
volume open, writable pools at every property change):

| Property | Effect |
|---|---|
| `primarycache` | `all`: data and metadata enter the ARC; `metadata`: only metadata; `none`: nothing (buffers already there still hit) |
| `secondarycache` | which evicted buffers may go to cache devices |
| `prefetch` | `all` / `metadata` / `none`: what predictive prefetch reads ahead |

Writes populate the ARC under `primarycache`.

## Prefetch

A stream detector per domain (`Zfetch`), keyed by object set and object:

- a read that continues no stream creates one (at most
  `zfetch_max_streams` per object, the least recently used is replaced);
- a read that reaches a stream's expected next block is a hit: the
  stream's distance doubles up to `zfetch_min_distance`, then grows by 1/8
  per hit up to `zfetch_max_distance` while demand reads still find
  prefetches queued (late);
- reads larger than `zfetch_array_rd_sz` do not drive prefetch;
- idle streams go after `zfetch_max_sec_reap` seconds.

The window's level-0 block pointers are resolved on the demand thread
(indirect blocks come from the ARC) and handed to four prefetch threads,
which read, verify and insert with the prefetch flag.
`zfs_prefetch_disable = 1` turns it off.

## Cache devices (L2ARC)

`zpool add POOL cache DEV`, `zpool remove POOL DEV`; the on-disk parts
follow spec S27 (`cache/l2arc.cpp`, `dsl/l2cache.cpp`):

- **Pool records** (S27 §3.1, §3.2, §5.1, §5.2): adding writes the four
  auxiliary labels (`state` 4, `guid`, `ashift`, `path`, a txg-0 copy of the
  current uberblock in ring slot 0) and appends the device's element to the
  MOS `l2cache` packed-nvlist list in one txg. A device with a pool member
  label needs `-f`; a device that already carries a cache label keeps its
  GUID and labels. Removing rewrites the list and leaves labels and header
  alone. A writable import opens every listed device (label GUID checked);
  a missing or foreign device is reported `UNAVAIL` and never stops the
  import. Read-only imports do not use cache devices.
- **Layout** (§3.3): header at [4 MiB, 4 MiB + H), H = max(512, 2^ashift);
  rotary region [S, E) with S = 4 MiB + H, E = A − 512 KiB.
- **Buffers** (§3.8) are the blocks' physical bytes exactly as stored in
  the pool, a whole number of sectors; a read verifies them against the
  requesting block pointer's checksum and falls back to the pool on any
  mismatch (`l2_cksum_bad`). While a pool has cache devices the ARC keeps
  that pool's compressed blocks in their stored form so that they can go
  to the device; blocks kept decompressed are not eligible.
- **Feed**: buffers leaving the ARC (allowed by `secondarycache`, not
  prefetched-and-unused when `l2arc_noprefetch`, MFU only when
  `l2arc_mfuonly`) queue on their domain, bounded by `l2arc_write_max` ×
  `l2arc_headroom`. Every `l2arc_feed_secs` (or `l2arc_feed_min_ms` when the
  last feed used its whole budget and `l2arc_feed_again` is set) the
  maintenance thread writes up to `l2arc_write_max` bytes
  (+ `l2arc_write_boost` until a device has wrapped once), newest first,
  round-robin over the pool's devices, then flushes each device and writes
  its header (§5.5.4).
- **Rotary writing** (§5.5.2): the hand moves through [S, E); at the end
  it wraps, the first-sweep flag clears and `evict` runs ahead of the hand,
  dropping the index entries and log blocks the next writes overwrite.
- **Log blocks** (§3.5–§3.7, §5.5.3): on devices with E ≥ 1 GiB, every
  buffer gets a 64-byte log entry; every N_e = min(⌊(E − S) / 2^24⌋, 1022)
  entries a 64 KiB log block is committed at the hand (lz4 when it saves a
  sector, fletcher-4 in native order) and chained: block k names block
  k − 2, the header names the newest two. Buffers after the newest log block
  are in memory only. Smaller devices keep only a valid header.
- **Rebuild** (§5.3, §5.4): at import, an acceptable header (checksum,
  pool and device GUIDs, version, N_e, end, evict range) starts the walk
  over the log-block chain with the validity rules of §5.6 and the loop
  guard; restored entries serve reads at once (`zpool status`/`arcstat -a`
  show `rebuild: successful, restored N blocks`). An unacceptable header,
  or no valid log block, gives a fresh header and an empty cache.
  `l2arc_rebuild_enabled = 0` skips the walk.
- Not implemented: trim of cache devices (`l2arc_trim_ahead`, header trim
  fields stay 0), `zpool offline`/`online` of cache devices (an `offline`
  key in the list is honoured as unavailable), encrypted (protected)
  buffers.

## Tunables

Set in `userzfs.yaml` (`tunables:`), with `userzfs_cli tunable set`, or
`uzfs_tunable_set()`. FreeBSD sysctl spellings (`vfs.zfs.arc.max`) are
accepted.

| Name | Default | Meaning |
|---|---|---|
| `zfs_arc_max` | 0 (auto) | maximum ARC size |
| `zfs_arc_min` | 0 (auto) | memory pressure never shrinks c below it |
| `zfs_arc_meta_balance` | 500 | metadata vs data weight of ghost hits |
| `zfs_arc_sys_free` | 0 (auto) | free memory the ARC leaves the system |
| `zfs_arc_evict_batch_limit` | 10 | buffers evicted per shard visit |
| `zfs_arc_shrink_shift` | 7 | shrink step under pressure: c >> shift |
| `zfs_arc_grow_retry` | 5 s | wait after a shrink before growing |
| `zfs_arc_min_prefetch_ms` | 1000 | protection of unused prefetched buffers |
| `zfs_compressed_arc_enabled` | 0 | keep compressed blocks compressed |
| `zfs_prefetch_disable` | 0 | disable predictive prefetch |
| `zfetch_max_distance` | 64 MiB | furthest read-ahead per stream |
| `zfetch_min_distance` | 4 MiB | distance reached by doubling |
| `zfetch_max_streams` | 8 | streams per object |
| `zfetch_max_sec_reap` | 2 s | idle stream lifetime |
| `zfetch_array_rd_sz` | 1 MiB | larger reads do not drive prefetch |
| `l2arc_write_max` | 8 MiB | bytes per feed |
| `l2arc_write_boost` | 8 MiB | extra bytes per feed while a device is cold |
| `l2arc_headroom` | 2 | feed queue, in multiples of `l2arc_write_max` |
| `l2arc_feed_secs` | 1 | feed interval |
| `l2arc_feed_min_ms` | 200 | shortest feed interval |
| `l2arc_feed_again` | 1 | feed sooner after a full feed |
| `l2arc_noprefetch` | 1 | keep unused prefetched buffers off cache devices |
| `l2arc_mfuonly` | 0 | only MFU buffers go to cache devices |
| `l2arc_rebuild_enabled` | 1 | rebuild the index from the log blocks at import |

## Statistics

`userzfs_cli arcstat` (arcstat-style columns, `-f`, interval and count),
`userzfs_cli arcstat -a` (every counter), `uzfs_arc_stats()`, and a summary
in `daemon status`. Names follow arcstats: `hits`, `misses`,
`demand_data_hits` … `prefetch_metadata_misses`, `mru_hits`, `mfu_hits`,
`mru_ghost_hits`, `mfu_ghost_hits`, `demand_hit_predictive_prefetch`,
`deleted`, `evict_skip`, `evict_l2_eligible`, `evict_l2_ineligible`,
`hash_elements(_max)`, `p`, `c`, `c_min`, `c_max`, `size`, `hdr_size`,
`data_size`, `metadata_size`, `mru_size`/`_data`/`_metadata`,
`mru_ghost_*`, `mfu_*`, `mfu_ghost_*`, `memory_throttle_count`,
`memory_all_bytes`, `memory_available_bytes`, `arc_sys_free`, `l2_hits`,
`l2_misses`, `l2_feeds`, `l2_writes_sent`, `l2_write_bytes`,
`l2_read_bytes`, `l2_cksum_bad`, `l2_io_error`, `l2_size`, `l2_asize`;
plus userzfs's own `evictions`, `evicted_bytes`, `stale_drops`,
`invalidations`, `inserts`, `write_populates`, `meta` (metadata share, ‰)
and zfetchstats (`hits`, `misses`, `max_streams`, `io_issued`,
`io_active`, `io_queued`, `io_dropped`, `io_errors`).

## Threads and locks

The table has 64 shards, each with a mutex, a hash map and the eight
lists; sizes and targets are atomics. Readers receive shared immutable
buffers, so eviction never takes bytes from under them. One evictor runs at
a time. A domain's cache devices sit behind a reader-writer lock; feeds
write outside the domain registry lock and `detach` waits for them.

## Tests

`userzfs_unit_tests arc_ zfetch_ l2arc_` (policy on scan, loop and Zipf
patterns against an LRU of the same size, limits, adaptation, metadata
balance, concurrency, pools read identically in every mode, overwrites
never stale, prefetch, cache devices); product case `cases/cache.sh`;
`tests/arc_bench` for throughput with and without the cache.
