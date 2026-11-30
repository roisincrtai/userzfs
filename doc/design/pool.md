# Pool

## Labels and uberblocks (spec S05, S06)

- Each leaf device carries **four labels**: two at the start, two at the
  end. Each label holds:
  - a reserved area;
  - an nvlist with the vdev configuration (pool name/GUID, txg, vdev tree of
    this top-level vdev, features for read, ...);
  - an **uberblock ring**.
- The data area starts after the front labels and the boot region. It ends
  before the back labels.
- The **uberblock** points to the MOS root and records the txg, timestamp,
  GUID sum, and optional multihost and checkpoint data.

## Import

1. **Scan.** Read labels from the given device paths and group devices by pool
   GUID and top-level vdev GUID. Report candidates: name, GUID, state,
   missing devices, last-access host (multihost).
2. **Assemble.** Build the vdev tree from the newest consistent label config.
   Mark missing devices. Decide whether enough redundancy is present.
3. **Pick the uberblock.** Take the highest txg (ties broken by timestamp)
   whose GUID sum matches the assembled devices, and whose MOS root reads and
   verifies. For rewind imports, try older uberblocks within the allowed
   window and verify each candidate more deeply.
4. **Feature check.** Read the feature ZAPs:
   - an active *read* feature we don't support → refuse;
   - only unsupported *read-only compatible* features → import read-only.
5. **Open the MOS.** Load the configuration object (the authoritative config)
   and reconcile it with the labels. Open the object directory, DSL root,
   history, error logs, dedup/clone tables, and metaslab summaries.
6. **Claim the intent logs**, replay volume logs, resume background jobs, and
   start the sync thread.

Read-only import skips steps that write (claim, replay, job resume), and the
txg never advances.

## Create

1. Validate the vdev tree and devices; check that no device belongs to an active pool.
2. Write fresh labels with an empty uberblock ring.
3. Build in memory:
   - the MOS: object directory, configuration, feature objects
     (for read / for write / descriptions / enabled txg), history;
   - the DSL root directory, with the origin snapshot and the free directory
     as the format requires (spec S18);
   - the root dataset.
4. Enable the requested features. Default: every feature libuserzfs supports,
   or the set named by a compatibility file.
5. Sync the initial txg (its number is in spec S18) with the normal sync path.
   Pool creation has no special writer.

## Export and destroy

- **Export:**
  1. stop background jobs at a resumable point;
  2. wait for all open volumes and streams to close (or force);
  3. sync;
  4. write labels with state "exported".
- **Destroy:** the same, with state "destroyed". Data is not erased.

## Configuration

- The MOS config object is the source of truth while the pool is open.
  Labels carry the per-top-level-vdev subset.
- Config changes (add/attach/detach/remove/split/online/offline) run as sync
  tasks that update both, following the label write ordering.
- An optional **cache file** in the application's container lists known
  pools for fast re-import at startup. The target app uses it to reopen
  pools without scanning.

## Features (spec S03)

- A process-wide `FeatureRegistry` holds every feature from
  [features.md](../features.md) with: GUID, name, read/read-only-compat
  class, scope (MOS or per dataset), dependencies, and our support level.
- **Per pool:** each feature is disabled, enabled, or active. Reference counts
  live in the feature ZAPs.
- **Activation** happens through a sync task when a feature is first used. It
  activates dependencies first.
- Supported features are enabled by default at create. `uzfs_pool_upgrade`
  enables all supported features.
- **Compatibility files** limit which features may be enabled, so pools stay
  importable by older implementations.

## History and error log

- **History:** a ring object of packed nvlist records (command, time, host,
  txg). libuserzfs writes records for its administrative operations.
- **Error log:** persistent lists of blocks with unrecoverable errors, per
  dataset head when `head_errlog` is active, otherwise pool-wide. There is
  two-phase rotation across scrubs.

## Background jobs

A `JobManager` per pool runs long operations in steps. Each step is planned
into a txg, so progress is persistent and crash-safe:

| Job | Persistent state | Notes |
|---|---|---|
| scrub / resilver (scan) | scan state object in the MOS (spec S22) | block-pointer walk in birth or sorted order; resilver limited by dirty-time logs; pause/resume; error scrub (re-check only logged errors) |
| sequential rebuild | per-top-level-vdev rebuild state | copies allocated ranges in offset order for mirror and dRAID; scrub verification follows |
| trim / initialize | per-leaf ZAP progress | see [space.md](space.md#trim-and-initialize) |
| background destroy | destroy tree object | see [datasets.md](datasets.md#destroy) |
| device removal | removal state, indirect mapping, obsolete space maps | copies allocated segments to other vdevs, then the vdev becomes indirect |
| raidz expansion | expansion state in vdev ZAP | reflows data to the new width; reads switch over at the expansion offset |
| metaslab condense / log flush | — | part of space sync |
| livelist condense | livelist objects | see datasets |
| multihost heartbeat | uberblock fields | periodic uberblock writes and an import-time activity check |

Each job:

- has a rate limit and is scheduled through the background I/O classes;
- reports progress to status and events;
- stops at a step boundary on export and resumes on import.
