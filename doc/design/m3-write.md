# M3: the write path (version 1)

M3 makes userzfs create pools and write them: `zpool create`, `zpool export`,
read-write import of pools userzfs created, `zfs create -V`, volume writes
and frees over iSCSI and NBD. Done when native ZFS (the gold reference)
imports the pools userzfs writes, `zdb -bcc` finds every block and no leaked
space, scrub is clean, and volume contents match.

Version 2 (features): read-write import of pools whose active features
are all supported as a writer (S03 §10): lz4_compress, embedded_data,
hole_birth, spacemap_v2, spacemap_histogram, log_spacemap (replayed, then
left in the first txg), vdev_zaps_v2, extensible_dataset, enabled_txg,
head_errlog, userobj_accounting, project_quota, empty_bpobj, async_destroy.
The label `features_for_read` is derived from the MOS refcounts. Snapshot,
clone and destroy operations refuse pools with bookmarks, livelists,
filesystem limits, encryption or block cloning active, and extended DSL
objects.

Status: version 1 is implemented (`dsl/writable_pool`, C API, userzfsd) and
passes the native checks in `doc/testing.md`.

## Version 1 choices

- **No optional features.** Pools are created at version 5000 with every
  feature disabled, so every structure is the plain form: v1 space maps
  without histogram (S14), no log space maps (S15), no embedded blocks, holes
  without birth. Features are enabled one by one in later steps, each with
  native-ZFS checks.
- **One writer, synchronous sync.** All changes go into the open txg under
  the pool's write lock. `sync()` writes them (several passes until nothing is
  dirty, S16), then commits the uberblock (and labels on config changes) with
  the S16 flush order. The volume layer calls `sync()` on flush (NBD FLUSH,
  SCSI SYNCHRONIZE CACHE) and the daemon on a timer and on export.
- **Deferred frees** follow S16 (two txgs). Export syncs until none are pending.

## Layers and owners

| Header | Owner | Contract |
|---|---|---|
| `vdev/vdev.h` (write side), `pool/pool_writer.h` | W1 | `writeDva`, `flush`, `allocatedSize`; `buildNewTree`, `writeLabels`, `commitTxg` |
| `space/space_manager.h` | W1 | metaslabs (S13), allocation, v1 space maps written and loaded (S14), deferred frees (S16) |
| `write/object_writer.h` | W2 | `BlockWriter`, `WritableObjectSet` (dirty blocks, CoW sync, accounting), bpobj where needed |
| `zap/zap_writer.h` | W3 | micro ZAP create/set/remove; conversion to and writing of fat ZAPs |
| `dsl/pool_writer.*`, API, daemon | W4 | pool creation (S18 §6.5), dataset and volume creation (§6.6–6.7), the txg loop, `uzfs_pool_create`, `uzfs_volume_write`, `zpool create`, `zfs create -V` |

## Sync of one txg

1. Dataset object sets with dirty state: `sync()` → new root block pointers
   into their DSL dataset records (MOS), accounting into DSL records.
2. The MOS: config object if changed, space manager `syncTxg()`, MOS `sync()`.
3. Repeat 2 while anything is dirty (later passes rewrite only blocks born in
   this txg, in place when the size is unchanged, S16).
4. `commitTxg()`: flush, uberblocks, flush. Then `txgDone()`.

## Tests

- Unit tests per layer with synthetic devices.
- Round trip: create pools (stripe, mirror, raidz1-3), write volumes, export;
  re-import with userzfs's reader and compare.
- Gold reference: the same pools in the `zfs-ref` guest: `zdb -bcc`,
  `zpool import`, `zpool scrub`, volume SHA-256 compared.
