# Space management

## On-disk model (fixed by the format)

- Each top-level vdev is divided into **metaslabs** of equal size (a power of two).
- Each metaslab has a **space map** object: an append-only log of
  alloc/free records in its own encoding (v1 and v2 records, spec S14).
  Optionally there is a **histogram** of free segment sizes.
- With **log space maps**, changes from each txg are appended to one pool-wide
  log space map instead of every touched metaslab. Metaslabs are flushed to
  their own space maps gradually. The pool keeps a summary that tracks which
  logs must be replayed (spec S15).
- Frees are **deferred**: space freed in txg *N* is not allocatable until
  txg *N* + 2 (the deferred-free window).
- **Allocation classes:**
  - `normal`;
  - `special` (metadata and small blocks);
  - `dedup` (dedup table);
  - `log` (intent log on separate devices; the embedded log uses a reserved
    metaslab on normal vdevs).
- **Checkpoint:** while one exists, freed blocks born before the checkpoint
  go to a checkpoint space map instead of being freed.

## In-memory design

### Metaslab state

A loaded metaslab holds:

- a **free-extent tree**: a B-tree keyed by offset, with a secondary index by
  size, for allocation;
- **pending trees** for this txg's allocations and frees (one per in-flight
  txg), plus **deferred trees** for the two-txg window;
- the histogram, maintained incrementally.

Unloaded metaslabs keep only their summary (free space, largest free segment,
histogram), so allocator selection can rank them without loading.

Loading reads the metaslab's space map (and the log space maps that apply)
and replays them into the free tree. It runs on the background executor and
is prefetched for metaslabs the allocator is likely to pick next.

### Allocator policy

This policy is our own design; only its constraints come from ZFS semantics.

1. **Pick a top-level vdev.** Rotate across vdevs in the class, weighted by
   free space and recent latency. Separate copies (DVAs) of one block always go
   to different top-level vdevs when possible, otherwise at a distance on the
   same vdev.
2. **Pick a metaslab.** Each vdev keeps metaslabs ranked by a weight:
   - largest free segment;
   - free fraction;
   - for rotational media, a bonus for lower offsets;
   - a penalty for metaslabs not loaded yet.

   Several allocation streams per vdev use different metaslabs, so parallel
   writers don't contend.
3. **Pick a segment.** Small requests use a per-metaslab cursor within
   size-bucketed free lists. Large requests use best-fit by size. When a
   metaslab's free space becomes fragmented, its weight drops and the
   allocator moves on.
4. **Fallback.** On failure: try other metaslabs, then other vdevs, then other
   classes when the class rules allow it. As a last resort, a gang allocation.

### Reservations and slop

The pool reserves a slop fraction for administrative operations (destroy,
property changes), so the pool never fills completely. The amount follows
the spec's accounting rules (S14).

### Sync of space

During txg sync, after all other changes:

1. Apply pending frees and allocations to each touched metaslab.
2. Append records to the log space map (or to per-metaslab space maps if log
   space maps are disabled).
3. Flush a few metaslabs from the log to their own space maps. The policy
   bounds the number of logs to replay on import and the memory used by
   unflushed changes.
4. **Condense** space maps whose on-disk size is much larger than needed: a
   fresh space map is written from the in-memory tree.
5. Move frees into the deferred trees. Release deferred space from txg *N* − 2.

Space map writes themselves allocate and free space. That is resolved by sync
passes (see [txg.md](txg.md)). From a configurable pass number on, allocations
use only already-loaded space and frees are deferred, so passes converge.

## Free paths

| Source | Handling |
|---|---|
| Block overwritten or freed in a dataset | born after the latest snapshot: free now (via pending tree). Otherwise: add to the dataset's deadlist |
| Snapshot destroyed | walk the deadlists and free blocks no longer referenced (spec S19) |
| Background destroy | blocks queued in a persistent destroy tree; freed over many txgs |
| Dedup / cloned block | decrement the reference count; free when it reaches zero |
| Device removal | old locations become obsolete, with counts kept in obsolete space maps |

## Trim and initialize

- **Trim** issues discards for free extents. It is manual (whole pool) or
  automatic, batching recently freed extents after the deferred window. A
  metaslab being trimmed is excluded from allocation for the extent being discarded.
- **Initialize** writes a pattern to free space, so thin storage below is
  allocated or scrubbed.
- Both record progress in per-leaf ZAP entries, so they resume after export/import (spec S23).
