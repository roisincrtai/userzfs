# Transactions, sync and the intent log

## Transaction groups

A pool advances through **transaction groups** (txgs). Each txg is applied
atomically: after a crash the pool is at the last txg whose uberblock is
durable. libuserzfs keeps at most three txgs in flight:

| State | Meaning |
|---|---|
| open | accepting new changes |
| quiescing | no new changes; waiting for in-progress transactions to finish |
| syncing | being written to disk by the sync thread |

### Transactions

A `Tx` is a short-lived handle:

```cpp
auto tx = pool.beginTx();
tx.holdWrite(dnode, off, len);    // declares intent; reserves dirty-data budget
tx.holdObjectCreate(objset);
TRY(tx.assign(Wait::Yes));        // joins the open txg, may block on the throttle
... modify buffers ...
tx.commit();
```

- Holds estimate the dirty data and space a change will need. `assign`
  checks pool space (with slop) and quota/reservation limits, then joins the
  open txg.
- A transaction never spans txgs. If `assign` must wait, it waits before any
  change is made.

### Sync tasks

Operations that change pool or dataset structure run **in syncing context**
as sync tasks. Examples: create/destroy/rename dataset, snapshot, property
set, feature activation, vdev configuration changes.

- A sync task has a `check` step and a `apply` step. Both run in the sync
  thread with a consistent view of the pool. `check` can fail the request with
  no side effects.
- The caller queues the task for the open txg and waits until that txg is synced.
- Multi-dataset atomic operations (recursive snapshots) are one task.

### The sync loop

For txg *N*, the sync thread:

1. runs queued sync tasks (check + apply);
2. syncs dirty datasets: object sets, then DSL objects;
3. processes frees and deferred frees, dedup/clone table changes, and
   background job steps planned for this txg;
4. syncs the MOS;
5. syncs space (see [space.md](space.md#sync-of-space)).

Steps 2–5 repeat as **sync passes** while anything is still dirty. Space map
writes dirty the MOS, which allocates, which dirties space maps. After a
configurable number of passes:

- new allocations are restricted to loaded metaslabs;
- compression of MOS blocks is turned off;
- frees are deferred to the next txg.

Each further pass therefore changes strictly less, so the loop converges.

When the loop ends, the sync thread writes the uberblock with the durability
ordering in [io.md](io.md#durability-ordering), then runs post-sync work:
release deferred space, wake waiters, and emit events.

### When txgs close

A txg closes when any of these happens:

- the txg timeout passes (default 5 s);
- dirty data passes the sync threshold;
- a caller needs it (`uzfs_pool_sync`, a sync task, export).

## Write throttle

The throttle bounds dirty data so a txg can always be written within its
target time:

- Limit `dirty_max` per pool, derived from the memory budget.
- Below `delay_min` (a fraction of `dirty_max`), no delay.
- Between `delay_min` and `dirty_max`, each assigned transaction is delayed
  by a smooth, convex function of how full the budget is. The delay is
  scaled by the measured sync throughput, so writers see steady latency
  instead of stalls.
- At `dirty_max`, `assign` blocks until the syncing txg finishes.
- For the iSCSI target, the throttle state is visible to the volume layer.
  The target can answer with BUSY or TASK SET FULL instead of blocking a
  connection thread (see [volumes.md](volumes.md)).

## Intent log

Each dataset has an **intent log**: a chain of log blocks hanging off its
header. It records synchronous changes so they are durable before the txg that
contains them syncs. The format is spec S17: log block header and trailer,
record types, chain links, sequence numbers, and the claim txg.

### Writing (volumes)

- A `flush()`, FUA write or sync write creates log records:
  - **write** records, with data embedded for small writes, or a block
    pointer to data written directly;
  - **truncate** (free) records;
  - **clone range** records.
- Records are packed into log blocks. A log block is written with a
  self-describing checksum and then linked from the previous block. Several
  log writers batch concurrent commits: one block per batch, sized adaptively.
- Log blocks are allocated from log devices if present, otherwise from the
  embedded log metaslab.
- `commit` returns when every record up to the caller's is on stable storage,
  confirmed by a flush of the devices written.
- Once txg *N* is durable, log records whose changes are in txg ≤ *N* are no
  longer needed. The log is trimmed from its head.

### Import: claim and replay

- On read-write import, every dataset's log is walked and its blocks are
  **claimed** at the import txg, so they cannot be reallocated.
- **Volumes:** the log is replayed in order (write, truncate, clone range),
  then destroyed.
- **Filesystem datasets:** the log is replayed by the filesystem layer
  (create, remove, link, rename, write, truncate, setattr, ACL, xattr and
  clone records; spec S17) when the dataset is first opened after import,
  then destroyed. Read-only imports leave logs untouched.
- Unreadable log blocks end the chain. The rules for what counts as the end of
  a valid chain versus damage are in spec S17.

### Separate log devices

- Log vdevs are a separate allocation class. Mirrored log vdevs are allowed.
- Removing a log vdev first stops new allocations on it. Removal finishes
  once its blocks are no longer referenced.
- If a log device is missing at import, libuserzfs only proceeds when the
  caller explicitly accepts losing the unreplayed records.
