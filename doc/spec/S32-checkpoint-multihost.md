# S32 — Pool checkpoint and multihost protection

| | |
|---|---|
| Revision | 1 |
| Status | draft |
| Needed by | M14 (read-side refusal rules: M1) |

## 1. Scope

Part A (sections 3–5): the **pool checkpoint**: the checkpointed uberblock
in the MOS, the per-vdev checkpoint space maps, the rules for frees while a
checkpoint exists, discarding, rewinding to the checkpoint and importing the
checkpointed state read-only.

Part B (sections 6–8): **multihost protection** (MMP): the `multihost`
property and host ID, the uberblock fields and reserved slot, the heartbeat
writes, and the activity check an importer performs.

Both parts give enough for an implementation to read such pools correctly
and to perform the operations or refuse them safely (sections 5.7 and 8.6).

Related documents: uberblock fields `checkpoint_txg`, `mmp_*`, slot rules,
ordering and selection: S06 2.2, 2.4, 3.3, 3.4, 5.4, 5.5; label keys
`hostid`, `hostname`, `state`: S05 5.1, 8.5; object directory entry
`com.delphix:zpool_checkpoint`: S08 4.8; top ZAP entry
`com.delphix:pool_checkpoint_sm`: S23 3.4; space map format and the
checkpoint space map's base and shift: S14 2.4; deferred frees: S16 5.5;
intent-log claim after a checkpoint rewind: S17 5.4; features: S03
(`zpool_checkpoint`, `spacemap_v2`); pool properties `multihost`,
`checkpoint`: S20; operations refused while a checkpoint exists: S39 3.3.

## 2. Conventions

- **C**: the checkpoint txg (the txg of the checkpointed uberblock).
- "Physical birth" as in S07 4.4.
- "Reference implementation" as in S22 2.
- Times: uberblock `timestamp` in seconds; MMP intervals in milliseconds;
  `mmp_delay` in nanoseconds (S06 2.2).

---

## Part A — Pool checkpoint

## 3. Structures

### 3.1 Checkpointed uberblock (`com.delphix:zpool_checkpoint`)

| Property | Value |
|---|---|
| Location | object-directory entry (S08 4.8), integer length 8 |
| Value | the uberblock of txg C as 27 uint64 words in S06 2 field order (Q1: older writers stored 26 words, without `reflow_info`) |
| Field rules | `txg` = C, `checkpoint_txg` = C, `timestamp` = the original timestamp of txg C, all other fields as written in txg C (its `root_bp` is the MOS of txg C) |
| Present | from the txg that takes the checkpoint until a discard starts or the pool is rewound |

### 3.2 Checkpoint space maps

| Property | Value |
|---|---|
| Where | top ZAP entry `com.delphix:pool_checkpoint_sm` (uint64 object) of each concrete top-level vdev that has freed checkpointed space |
| Object | space map (S14), data block size 128 KiB (reference) |
| Address space | base 0, size `asize`, shift = the vdev's `ashift` (S14 2.4) |
| Entries | **free** entries only, one per range of checkpointed space freed after C; never condensed; no entry crosses a metaslab boundary (reference) |
| Header `alloc` | the negative of the bytes recorded (S14 4.4) |
| Created | in the first txg after the checkpoint in which such a free happens on that vdev |
| Removed | during discard (4.4) |

### 3.3 Feature and states

Feature `zpool_checkpoint` (S03; write-compatible) refcount is 1 while
checkpoint state exists, 0 otherwise.

| State | `com.delphix:zpool_checkpoint` entry | feature refcount | checkpoint space maps |
|---|---|---|---|
| none | absent | 0 | none |
| exists | present | 1 | zero or more |
| discarding | absent | 1 | zero or more, shrinking |

The pool property `checkpoint` (read-only) reports the space held by the
checkpoint: the sum over vdevs of the bytes recorded in their checkpoint
space maps (S20).

## 4. Algorithms

### 4.1 Taking a checkpoint (writer)

Preconditions (reference): feature `zpool_checkpoint` enabled; no
checkpoint state (refcount 0); no top-level removal running (S30) and no
raidz expansion running (S31); every top-level vdev is **space-map
addressable**: either feature `spacemap_v2` is active, or `asize <
2^(ashift + 47)` (one-word space map entries have a 47-bit offset field,
S14).

Procedure:

1. Wait until the latest txg is synced; its uberblock U (txg C) becomes the
   checkpoint.
2. In txg C + 1, **before any free of that txg is processed**: store U with
   `checkpoint_txg` = C as the directory entry (3.1); feature refcount → 1;
   history `spa checkpoint` with text `checkpointed uberblock txg=<C>`.
   From this moment the free rule of 4.2 applies.

### 4.2 Frees while a checkpoint exists (writer)

For every block freed in a syncing txg `s` > C while the state is "exists":

- if the block's **physical birth ≤ C** (it is referenced by the checkpoint),
  each of its DVA ranges is **not** freed in the metaslab: the metaslab space
  map keeps it allocated, and a free entry for the range is appended to the
  vdev's checkpoint space map (created on demand, 3.2) in txg `s`;
- otherwise the block is freed normally (S14, S16).

Physical birth is used because a cloned block's logical birth can be later
than the time its space was allocated. DVAs on indirect vdevs are translated
first (S30 5.5) and the rule applies to the destination pieces.

Consequences (all derived, nothing else is stored):

- checkpointed space is never reused, trimmed (S23 5.3 rule 4) or
  reallocated while the checkpoint exists;
- frees in txg C + 1 itself of blocks born ≤ C are processed normally
  only if they were already scheduled before the checkpoint task ran; the
  reference prevents this by running the task first (step 2 of 4.1);
- a scan does not traverse blocks referenced only by the checkpoint (S22
  5.3).

### 4.3 Discarding (writer)

1. One txg, before any other change in it: remove the directory entry
   (state becomes "discarding"); history `spa discard checkpoint` with text
   `started discarding checkpointed state from the pool`. From this txg on,
   rule 4.2 no longer applies to new frees.
2. Over later txgs, per top-level vdev with a checkpoint space map: take
   entries from the **end** of the map; for each free entry `[o, o + n)`,
   free the range in its metaslab by the normal free path (so it becomes
   reusable after the deferred window, S16 5.5.2); truncate the map by the
   words consumed, in the same txg. When the map is empty: free the object
   and remove the top ZAP entry.
3. When no top-level vdev has a checkpoint space map: feature refcount → 0;
   history `spa discard checkpoint` with text `finished discarding
   checkpointed state from the pool`.

A writer may process any number of entries per txg. If interrupted, the
next import resumes from the remaining maps.

### 4.4 Rewinding to the checkpoint (writer)

Requested at import (`zpool import --rewind-to-checkpoint`):

1. Open the pool normally (latest uberblock L), read the directory entry
   (3.1). Absent → "no checkpoint"; the rewind fails.
2. Build U' = the stored uberblock with `txg` = L.txg + 1 and `timestamp` =
   now; `checkpoint_txg` stays C.
3. Write U' into the uberblock rings like a txg commit without
   configuration change (S06 6.1 step 4: at least three eligible top-level
   vdevs chosen at random, all four labels of each writable leaf, then
   flush), in the slot of its txg. Labels are not rewritten.
4. Restart the import from U'. Its MOS is the MOS of txg C, which contains
   no checkpoint entry, no checkpoint space maps and a refcount of 0 for the
   feature (they were all created after C); the pool is therefore back in
   state "none" and all space allocated after C is free again.
5. The first txg written afterwards is greater than L.txg + 1 (S06 5.6).
   Its uberblock has `checkpoint_txg` = 0 (S06 2.4).
6. Intent logs (S17 5.4): datasets whose log header was not claimed at the
   time of the checkpoint (claim txg 0) have their logs discarded without
   replay: log blocks born before the first txg are freed, blocks born at or
   after it are treated as never allocated and not read, and the log header
   is zeroed; claimed logs are processed normally. The same rule applies whenever the selected
   uberblock has `checkpoint_txg` ≠ 0 (for example after a crash right after
   step 3).

Configuration effects: the vdev tree of the MOS of txg C is used. Because
attach, detach, split, reguid and removals were refused while the
checkpoint existed (S39 3.3), the devices still match it; vdevs added after
C are not in that tree and are no longer part of the pool (their labels
remain until overwritten or cleared).

### 4.5 Importing the checkpointed state read-only

A reader may open the pool read-only "at the checkpoint": it reads the
directory entry from the latest MOS, then uses the stored uberblock as the
selected uberblock (its `root_bp` and txg C) without writing anything. All
blocks of txg C are intact because 4.2 kept their space allocated. The GUID
sum check (S06 5.6) uses the stored uberblock's `guid_sum` and the MOS
configuration of txg C. Nothing is written in this mode (no claim of
intent logs, no label or uberblock writes).

### 4.6 Selecting uberblocks after a rewind

Uberblocks with `checkpoint_txg` ≠ 0 are ordinary uberblocks for selection
(S06 5.4, 5.5). Older uberblocks with txgs in `(C, L.txg]` remain in the
rings until overwritten and are never selected again because U' and its
successors are newer.

### 4.7 Writers without checkpoint support

| Pool condition | Rule |
|---|---|
| feature `zpool_checkpoint` refcount > 0 | must not import read-write (the feature is write-incompatible, S03); read-only import of the current state is safe |
| uberblock with `checkpoint_txg` ≠ 0 selected | read-only: no special action; read-write: apply 4.4 step 6 to intent logs or refuse |

A writer with partial support may import read-write if it implements 4.2
and 4.3 and refuses the operations of S39 3.3; rewinding (4.4) can be left
unimplemented and refused.

## 5. Invariants (checkpoint)

- While the state is "exists", every byte allocated at txg C is allocated in
  the metaslab space maps (directly, or as a checkpointed free recorded in a
  checkpoint space map).
- The checkpoint space maps contain only free entries; each range was
  allocated at C and is not free in its metaslab space map.
- No checkpoint space map exists in state "none".
- The stored uberblock's `txg` equals its `checkpoint_txg`.

---

## Part B — Multihost protection

## 6. Structures

### 6.1 Property and host identity

- Pool property `multihost` (S20): `off` (0, default) or `on` (1), in
  `pool_props`. Setting it `on` requires a non-zero host ID on the setting
  host.
- Every member label carries `hostid` (when the writing host has one) and
  `hostname` (S05 5.1); they identify the host that last imported the pool
  for writing.

### 6.2 Uberblock fields

`mmp_magic`, `mmp_delay`, `mmp_config` (S06 2.2):

| Writer state | `mmp_magic` | `mmp_delay` | `mmp_config` |
|---|---|---|---|
| multihost off | 0xa11cea11 | 0 | 0 |
| multihost on, txg-sync uberblock | 0xa11cea11 | current delay estimate (6.4) | interval, sequence 0, fail intervals, all three valid bits |
| multihost on, heartbeat uberblock (6.3) | 0xa11cea11 | current delay estimate | interval, sequence ≥ 1, fail intervals, all three valid bits |
| software without multihost support | not 0xa11cea11 | — | — |

Interval = the writer's MMP interval in ms (minimum 100); fail intervals =
the writer's fail-interval count (0, or at least 2).

### 6.3 Reserved slot and heartbeats

- With multihost on, the last slot of every uberblock ring is reserved
  (S06 3.3, 3.4) and txg uberblocks use the other slots.
- A **heartbeat** is a copy of the last synced uberblock with `timestamp` =
  now (seconds), the sequence = 1 for the first heartbeat in a new second
  and +1 for each further heartbeat in the same second, and `mmp_delay`,
  `mmp_config` current. A txg sync resets the copy to the new uberblock with
  sequence restarting at 1.
- Each heartbeat goes to one leaf (leaves taken in turn, skipping leaves that
  are unwritable, offline or detached and dRAID distributed spares), to one
  of its four labels chosen at random, into the reserved slot, with the
  slot's embedded checksum (S06 3.2).
- Heartbeats are issued so that every leaf is written about once per
  interval: one heartbeat every `interval / number of leaves` ms.

### 6.4 Delay estimate and suspension (writer policy)

- `mmp_delay` is a running estimate of the time between successful
  heartbeat completions: on each completion with gap `g`, if `g` exceeds the
  estimate the estimate becomes `g`; otherwise it becomes
  `max((g + 127 × estimate) / 128, interval / leaves)`. It is set to the
  interval when multihost is switched on or the pool resumes, and to 0 when
  multihost is switched off.
- With fail intervals F > 0: if no heartbeat has succeeded for F × interval,
  the writer suspends the pool (no more writes of any kind). This is what
  makes the importer's wait in 7.2 case 1 sufficient.

## 7. Algorithms

### 7.1 When an activity check is required (importer)

Given the selected best uberblock B (S06 5.5) and the label of its leaf:

1. Not required if B's `mmp_magic` ≠ 0xa11cea11, or `mmp_delay` = 0
   (multihost was off when B was written).
2. Not required if the label's `state` = 1 (exported) **and** the label's
   `hostid` equals the importer's non-zero host ID.
3. Not required if the label's `state` = 2 (destroyed).
4. Not required for a read-only diagnostic open that explicitly skips it.
5. Otherwise required. If the importer's host ID is 0, the import is
   refused ("no host ID").

(The consulted reference performs the check even for an active pool whose
label `hostid` matches the importer; older releases skipped it when the
host IDs matched. Both are conservative compared with S06 5.5 step 7, which
this rule refines. See Q4.)

### 7.2 Duration of the read-only check

With `I_loc` = the importer's interval in ns (`zfs_multihost_interval`,
minimum 100 ms), `N` = max(`zfs_multihost_import_intervals`, 1) and
`base = max(1 s, N × I_loc)`:

| Case (from B) | Duration `T` |
|---|---|
| interval-valid and fail-valid bits set, F > 0 | `F × interval(B) × 2` (ms → ns) |
| interval-valid and fail-valid bits set, F = 0 | `max(base, (interval(B) + mmp_delay(B)) × N)` |
| fields valid but those bits not set (first-generation writers) | `max(base, (I_loc + mmp_delay(B)) × N)` |
| otherwise | `base` |

`T` is then increased by a random 0–25 % to separate simultaneous importers.

### 7.3 The read-only check

Until `T` has elapsed, about once per second: select the best uberblock B'
again over all devices (S06 5.3–5.5). If B' differs from B in `txg`,
`timestamp`, or (when present) sequence or `mmp_config`, another host is
active: the import fails ("pool is active on another host"). If `T`
elapses without change, the pool is considered inactive.

`zpool import` (scan) runs this check and passes its result (txg, timestamp,
sequence of B) to the actual import, which then verifies that the best
uberblock is still exactly B and skips the wait; otherwise it repeats the
check.

### 7.4 The claim phase (consulted reference; newer than older releases)

After the read-only check, before the pool is opened for writing:

1. Re-read the best uberblock; it must be byte-identical to B and have all
   MMP fields valid, else the import fails.
2. Ten times: write a copy of B whose sequence is a random value greater
   than B's sequence (wrapping to 0 first if B's sequence is 65 535) into the
   reserved slot of **label 0** of every writable leaf of every concrete,
   non-log top-level vdev; flush; wait one interval of B; re-read the best
   uberblock; it must equal the written copy (by S06 5.4 ordering), else
   another importer is racing and the import fails.
3. Enough writes must succeed: for raidz/dRAID `nparity + 1` per top-level
   vdev, for a mirror one per child that is not persistently offline,
   faulted or removed, for a single device one. Otherwise the import fails
   (a missing device cannot carry the claim).
4. Finally write B itself back to those slots (restoring the original
   sequence).

Older releases skip 7.4; their protection rests on 7.3 alone.

### 7.5 Running with multihost on (writer duties)

- Reserve the last slot (6.3) and write txg uberblocks per 6.2.
- Issue heartbeats (6.3) and maintain `mmp_delay` (6.4); suspend on
  heartbeat failure when F > 0 (6.4).
- Write `hostid` and `hostname` in labels at import (the first txg rewrites
  all labels, S06 6.3).
- A suspended pool must not be resumed if another host's activity is
  visible: the reference refuses to clear the suspension when the best
  uberblock's label names another host ID or the uberblock changed.

### 7.6 Turning multihost off or exporting

- `multihost` → off: subsequent txg uberblocks and heartbeats stop carrying
  a delay (`mmp_delay` = 0, `mmp_config` = 0); importers then skip the check
  (7.1 step 1). The reserved slot is released for txg uberblocks.
- Export: labels get `state` = 1 with the exporting host's `hostid`; the same
  host re-imports without a check (7.1 step 2); another host checks.

## 8. Tunables and safe behaviour

### 8.1 Tunables (behavioural)

| Tunable | Default | Meaning |
|---|---|---|
| `zfs_multihost_interval` | 1000 ms (minimum 100) | heartbeat period per leaf; written into `mmp_config` |
| `zfs_multihost_import_intervals` | 20 | multiplier for the check duration (0 treated as 1) |
| `zfs_multihost_fail_intervals` | 10 | intervals without a successful heartbeat before suspension; 0 = never suspend; 1 treated as 2; written into `mmp_config` |
| `zfs_multihost_history` | 0 | number of heartbeat records kept for statistics |

### 8.2 Constants

| Name | Value |
|---|---|
| MMP magic | 0xa11cea11 |
| reserved slots per ring | 1 (the last) |
| minimum interval | 100 ms |
| safety factor in 7.2 case 1 | 2 (200 %) |
| random extension | 0–25 % |
| claim iterations (7.4) | 10 |
| largest sequence | 65 535 |

### 8.3 Implementations without multihost support

| Pool condition (best uberblock B) | Reader (read-only) | Writer |
|---|---|---|
| no MMP fields, or `mmp_delay` = 0 | normal | normal; a writer that does not write MMP fields must write `mmp_magic` = 0xa11cea11, `mmp_delay` = 0, `mmp_config` = 0 (or zeros, which older software also accepts) |
| `mmp_delay` ≠ 0 and 7.1 says "required" | may import read-only only after performing 7.2–7.3 (reading another host's live pool can return inconsistent data but cannot damage it); simplest safe choice: refuse unless forced | must perform 7.2–7.4 or refuse |
| pool property `multihost` = on and the writer does not implement 7.5 | — | must refuse read-write import, or set `multihost` = off in its first txg and write uberblocks with `mmp_delay` = 0 (other hosts then lose protection: allowed only on explicit request) |

## 9. Invariants (multihost)

- Txg uberblocks never use the reserved slot while multihost is on.
- A heartbeat never changes any uberblock field other than `timestamp`,
  `mmp_delay` and `mmp_config` (and the slot checksum).
- Between two txg syncs, successive heartbeats of the same host are ordered
  by (timestamp, sequence) in S06 5.4.

## 10. Examples

To be filled from golden pools: (a) MOS directory entry and a vdev's
checkpoint space map after `zpool checkpoint` and some frees; (b) the rings
after `zpool import --rewind-to-checkpoint` (uberblock with
`checkpoint_txg` ≠ 0); (c) a ring with multihost on showing txg slots and the
reserved slot with a heartbeat (sequence ≥ 1); test vector for `mmp_config`
in S06 2.2.

**Worked example (7.2).** B has interval 1000 ms, fail intervals 10, both
valid: `T` = 10 × 1000 ms × 2 = 20 s, extended to 20–25 s. With fail
intervals 0, `mmp_delay(B)` = 50 ms, defaults locally: base = max(1 s,
20 × 1 s) = 20 s; `T` = max(20 s, (1 s + 0.05 s) × 20) = 21 s, extended to
21–26.25 s.

## 11. Open questions

| # | Question | Status |
|---|---|---|
| Q1 | Checkpoint entries written by software whose uberblock had 26 words: confirm that readers must accept a 26-word value (missing `reflow_info` = 0). Same as S08 Q1. | open |
| Q2 | 4.4 step 3: confirm on a golden pool that the rewind writes U' only to uberblock rings (no label nvlist rewrite) and in which slot (slot of txg L.txg + 1). | open |
| Q3 | 4.2: frees processed in txg C + 1 before the checkpoint task (would they be freed normally?) — believed impossible in the reference because the task runs first in that txg; a writer must order it the same way. | open |
| Q4 | 7.1: the consulted reference requires the activity check when an *active* pool's label names the importer's own host ID; S06 5.5 step 7 (from older behaviour) says the check is needed only when host IDs differ. Decide which rule libuserzfs follows (the stricter one is always safe). | open |
| Q5 | 7.4 (claim phase) is present only in recent reference versions; confirm which released version introduced it and whether older importers misinterpret the claim writes (they look like heartbeats, so no harm is expected). | open |
| Q6 | 8.3: is writing all-zero MMP fields (instead of the magic with zero delay) accepted by every stock version? The reference treats a missing magic as "no multihost information". | open |
| Q7 | Should libuserzfs implement multihost at all for M14, given single-host iSCSI targets? Not a format question; the refusal rules of 8.3 are sufficient for safety. | open (design) |

## 12. Revision history

| Revision | Date | Change |
|---:|---|---|
| 1 | 2026-12-01 | initial draft |
