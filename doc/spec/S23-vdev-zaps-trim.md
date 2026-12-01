# S23 — Per-vdev ZAPs, trim, initialize, rebuild

| | |
|---|---|
| Revision | 1 |
| Status | draft |
| Needed by | M9 |

## 1. Scope

This document covers:

- which vdevs have a **per-vdev ZAP** (root, top-level, leaf), how the ZAPs
  are named from the MOS configuration and listed in the index
  `com.delphix:vdev_zap_map` (S08 4.4), and when they are created and
  destroyed;
- every entry name that occurs in these ZAPs, with its value form, and the
  document that specifies its meaning;
- the **manual trim** record and the **initialize** record of leaf vdevs:
  keys, states, offsets, and what a writer performing `zpool trim` or
  `zpool initialize` must persist so that stock `zpool status -t` / `-i`
  report it correctly;
- which device ranges may be trimmed or initialized;
- automatic trim (`autotrim`);
- the **sequential rebuild** record of top-level vdevs;
- vdev properties stored in per-vdev ZAPs;
- what `zpool clear` persists.

Left to other documents:

- ZAP encoding (S11); the MOS configuration keys that name the ZAPs (S05
  6.6, S08 3.4.1); features `vdev_zaps_v2`, `allocation_classes`,
  `device_rebuild` (S03 10.4.11, 10.4.16);
- metaslabs and allocation bias (S13 2.4–2.5); space maps (S14); log space
  maps and the unflushed-txg object (S15); the deferred-free window (S16
  5.5.2); checkpoint space maps (S32); indirect vdevs and obsolete space
  maps (S30); raidz expansion entries (S31); dRAID and anyRAID translation
  (S29, S31);
- scans, dirty-time logs and resilver deferral (S22);
- pool properties, including `autotrim` (S08 3.5, S20).

## 2. Conventions

- Integers are unsigned 64-bit. "uint64" values are ZAP entries with integer
  length 8 and count 1; "uint64[n]" count n; "string" integer length 1, count
  = length + 1 including the terminating NUL (S08 2).
- Times are seconds since 1970-01-01 00:00:00 UTC.
- **Leaf offset**: a byte offset from the start of a leaf device (S05 2.1).
  **Data-area offset**: leaf offset − 4 MiB (S05 2.3). **DVA offset**: an
  offset in a top-level vdev's address space (S07).
- "Reference implementation" and "stock tools" as in S22 2.

## 3. Structures

### 3.1 Which vdevs have ZAPs

| Vdev | ZAP | Configuration key (MOS only, S05 6.6) | Created by the reference implementation |
|---|---|---|---|
| root | **root ZAP** | `com.klarasystems:vdev_zap_root` on the root vdev | when feature `vdev_zaps_v2` is enabled; activates the feature (S03 10.4.11) |
| top-level (any type, including a leaf that is itself top-level, mirror, raidz, dRAID, indirect) | **top ZAP** | `com.delphix:vdev_zap_top` | when the vdev is created or the pool is first imported by software with per-vdev ZAPs |
| leaf (`disk`, `file`; also dRAID spare leaves) | **leaf ZAP** | `com.delphix:vdev_zap_leaf` | same |
| `hole`, `missing`, `replacing`, `spare` vertices and interior vdevs that are not top-level | none | — | — |
| vdevs of a top-level vdev that is being removed | none created | — | — |
| hot spares and cache devices (aux lists, S08 3.4.2) | none | — | — |

A leaf that is also a top-level vdev has **two** distinct ZAPs, a top ZAP and
a leaf ZAP.

Every per-vdev ZAP:

| Property | Value |
|---|---|
| Object type | 0xC4 (generic ZAP metadata) |
| Encoding | ZAP (S11), no normalisation, no bonus |
| Listed in | `com.delphix:vdev_zap_map` (S08 4.4): one hex-key entry per ZAP |

### 3.2 Index and sentinel

- `com.delphix:vdev_zap_map` (object directory) lists every root, top and
  leaf ZAP named in the current MOS vdev tree, and no other object.
- `com.delphix:has_per_vdev_zaps` (BOOLEAN, top level of the MOS
  configuration) says that the ZAPs named in the vdev tree are valid.
- Import by the reference implementation:

  | Index entry | Sentinel | Action |
  |---|---|---|
  | absent | absent | creates the index and a ZAP for every vdev of 3.1 at the next configuration write |
  | present | present | uses the ZAPs; creates ZAPs for vdevs that lack them at the next configuration write |
  | present | absent | treats all listed ZAPs as orphans: destroys them and the index, then recreates empty ones (all records in this document are lost; see S03 10.4.11 for the danger with `log_spacemap`) |

- When a vdev is detached or a log vdev is removed, its leaf ZAP (and top
  ZAP) is destroyed and removed from the index in the same txg. When a pool
  is split, the index is rebuilt (ZAPs not named by the new tree are
  destroyed).

### 3.3 Root ZAP entries

The root ZAP holds only vdev properties of the root vdev (3.6). The
reference implementation writes nothing else there.

### 3.4 Top ZAP entries

| Entry name | Value | Meaning | Spec |
|---|---|---|---|
| `org.zfsonlinux:allocation_bias` | string | allocation class `log`, `special` or `dedup` | S13 2.4 |
| `com.delphix:ms_unflushed_phys_txgs` | uint64 object | per-metaslab unflushed txgs | S15 2.3 |
| `com.delphix:pool_checkpoint_sm` | uint64 object | checkpoint space map | S32 |
| `com.delphix:indirect_obsolete_sm` | uint64 object | obsolete space map of an indirect vdev | S30 |
| `com.delphix:obsolete_counts_are_precise` | uint64 (1) | obsolete counts are precise | S30 |
| `org.openzfs:vdev_rebuild` | uint64[12] | sequential rebuild record | 3.9 |
| `org.openzfs:raidz_expand_state` | uint64 | raidz expansion state (S22 4.2 values) | S31 |
| `org.openzfs:raidz_expand_start_time` | uint64 | time | S31 |
| `org.openzfs:raidz_expand_end_time` | uint64 | time | S31 |
| `org.openzfs:raidz_expand_bytes_copied` | uint64 | bytes | S31 |
| vdev property names | 3.6 | properties of this top-level vdev | 3.6 |

### 3.5 Leaf ZAP entries

| Entry name | Value | Meaning | Section |
|---|---|---|---|
| `org.zfsonlinux:vdev_trim_state` | uint64 | manual trim state (4.1) | 3.7 |
| `org.zfsonlinux:vdev_trim_action_time` | uint64 | time of the last trim state change (5.2) | 3.7 |
| `org.zfsonlinux:next_offset_to_trim` | uint64 | trim progress offset (5.4) | 3.7 |
| `org.zfsonlinux:vdev_trim_rate` | uint64 | requested rate limit in bytes per second; 0 = unlimited | 3.7 |
| `org.zfsonlinux:vdev_trim_partial` | uint64 | 1 = partial trim (skip metaslabs never allocated from), else 0 | 3.7 |
| `org.zfsonlinux:vdev_trim_secure` | uint64 | 1 = secure trim requested, else 0 | 3.7 |
| `com.delphix:vdev_initialize_state` | uint64 | initialize state (4.2) | 3.8 |
| `com.delphix:vdev_initialize_action_time` | uint64 | time of the last initialize state change | 3.8 |
| `com.delphix:next_offset_to_initialize` | uint64 | initialize progress offset (5.4) | 3.8 |
| `org.openzfs:vdev_initialize_value` | uint64 | the 64-bit fill pattern of the current run | 3.8 |
| vdev property names | 3.6 | properties of this leaf (only for leaves that are not top-level; a top-level leaf keeps its properties in its top ZAP) | 3.6 |

### 3.6 Vdev properties in per-vdev ZAPs

Settable vdev properties are stored in the ZAP of the vdev they are set on:
the root ZAP for the root vdev, else the top ZAP if the vdev is top-level,
else the leaf ZAP. A vdev without such a ZAP cannot have stored properties.
Entry name = property name; read-only properties are never stored.

| Name | Value | Meaning of stored values | Read back by the reference implementation |
|---|---|---|---|
| `comment` | string | free text | on property query |
| `path` | string | stored, but the effective path is the configuration's `path` key (S05) | no |
| `allocating` | uint64 | 0 off, 1 on; the effective state is the configuration's non-allocating key | no |
| `failfast` | uint64 | 0 off, 1 on, 2 inherit (not on root) | at import (top-level) |
| `sit_out` | uint64 | 0 / 1; a run-time state | no |
| `autosit` | uint64 | 0 / 1 (raidz and dRAID top-level vdevs) | at import |
| `checksum_n`, `checksum_t`, `io_n`, `io_t`, `slow_io_n`, `slow_io_t` | uint64 | event thresholds (counts, seconds); 2^64 − 1 = use the software default | at import |
| `slow_io_events` | uint64 | 0 / 1 | at import |
| `scheduler` | uint64 | 0 auto, 1 on, 2 off | at import |
| `alloc_bias` | — | not stored under this name: setting it writes or removes `org.zfsonlinux:allocation_bias` (S13 2.4) | — |
| user property: name containing `:` | string | free text; setting the empty string removes the entry | on query |

Unknown entry names in per-vdev ZAPs are ignored by readers.

### 3.7 Manual trim record

Six leaf-ZAP entries (3.5). Present from the first manual trim of the leaf
on; never removed (a later start overwrites them). Absent entries read as:
state 0, time 0, offset 0, rate 0, partial 0, secure 0.

### 3.8 Initialize record

Four leaf-ZAP entries (3.5). Present from the first `zpool initialize` of
the leaf; all four are **removed** by `zpool initialize -u` (uninitialize,
state 0). The fill value entry is absent in pools initialized by older
software, meaning the default pattern (4.4).

### 3.9 Rebuild record (`org.openzfs:vdev_rebuild`)

uint64[12], in the top ZAP of a top-level vdev that has had a sequential
rebuild (`zpool attach -s` / `zpool replace -s`). Only meaningful while
feature `device_rebuild` is enabled; readers treat an absent, too long, or
unreadable value as all zeros.

| Word | Field | Meaning |
|---:|---|---|
| 0 | state | 4.3 |
| 1 | last offset | DVA offset up to which the top-level vdev has been rebuilt |
| 2 | lower txg | smallest txg missing (from the DTLs, S22 3.9), minus 1 |
| 3 | upper txg | largest missing txg, plus 1 |
| 4 | start time | |
| 5 | end time | 0 while active |
| 6 | run time | total milliseconds spent rebuilding (accumulated across imports) |
| 7 | bytes scanned | allocated bytes scanned |
| 8 | bytes issued | bytes read for rebuilding |
| 9 | bytes rebuilt | bytes written to leaves |
| 10 | bytes estimated | total allocated bytes to scan |
| 11 | errors | rebuild errors |

Lifecycle (reference implementation):

- start: words zeroed, state 1, start time, txg range from the DTLs; feature
  `device_rebuild` refcount + 1; history `rebuild` with text
  `vdev_id=<i> vdev_guid=<g> started`;
- progress: words 1, 6–10 rewritten as it proceeds;
- completion: state 3, end time; refcount − 1; leaf DTLs trimmed (S22 5.13);
  history `… complete`;
- cancel: state 2, end time; refcount − 1; history `… canceled`;
- reset (a second failure during the rebuild): progress words reset, state
  stays 1; history `… reset`;
- a healing resilver (S22 5.2) zeroes every record of the pool that is not
  in state 1 (where the entry exists);
- the record is kept after completion so that `zpool status` can report the
  last rebuild.

Stock `zpool status` shows the rebuild line of a top-level vdev when its
state ≠ 0, preferring an active resilver or rebuild, else whichever of the
last resilver and the last rebuild ended later.

### 3.10 Automatic trim

The only persistent state of automatic trim is the pool property `autotrim`
(S08 3.5): uint64 in `pool_props`, 0 off (default, entry absent), 1 on.
There is no progress record and nothing in per-vdev ZAPs.

## 4. Constants and enumerations

### 4.1 Trim states (`org.zfsonlinux:vdev_trim_state`)

| Value | State | `zpool status -t` (verbose) |
|---:|---|---|
| 0 | none | `(untrimmed)` (or `(trim unsupported)` if the device cannot trim; run-time knowledge) |
| 1 | active | `(<pct>% trimmed, started at <time>)` |
| 2 | cancelled | `(untrimmed)` |
| 3 | suspended | `(<pct>% trimmed, suspended, started at <time>)` |
| 4 | complete | `(100% trimmed, completed at <time>)` |

`<time>` is the action time (`ctime` format without the newline). `<pct>` is
computed by the running software from the progress offset (5.5); a complete
trim always shows 100%. Without `-t`, `(trimming)` is shown for state 1 only.

### 4.2 Initialize states (`com.delphix:vdev_initialize_state`)

| Value | State | `zpool status -i` (verbose) |
|---:|---|---|
| 0 | none | `(uninitialized)` |
| 1 | active | `(<pct>% initialized, started at <time>)` |
| 2 | cancelled | `(uninitialized)` |
| 3 | suspended | `(<pct>% initialized, suspended, started at <time>)` |
| 4 | complete | `(100% initialized, completed at <time>)` |

### 4.3 Rebuild states (word 0 of 3.9)

| Value | State |
|---:|---|
| 0 | none |
| 1 | active |
| 2 | cancelled |
| 3 | complete |

Note that the numbering differs from 4.1 and 4.2 (no "suspended").

### 4.4 Other constants

| Name | Value |
|---|---|
| default initialize pattern | 0xdeadbeefdeadbeee |
| rebuild record length | 12 words |
| front region of a leaf (labels 0, 1, boot region), never trimmed or initialized | leaf offsets [0, 4 MiB) |
| reference minimum trim extent (manual and automatic; policy) | 32 KiB (ranges smaller are skipped); 512 bytes for a secure trim |
| reference maximum trim request (policy) | 128 MiB |
| reference initialize write size (policy) | 1 MiB |

## 5. Algorithms

### 5.1 Creating per-vdev ZAPs (writer)

When a writer creates a pool, adds a vdev, or finds a vdev of 3.1 without
its ZAP, it may create the ZAP (type 0xC4, empty), store its object number
under the key of 3.1 in the MOS configuration, add it to the index, and
write `com.delphix:has_per_vdev_zaps`, all in one txg (S03 10.4.11). A top
ZAP of a log, special or dedup vdev receives its allocation-bias entry in the
same txg (S13 2.5). Missing ZAPs are not an error; the reference
implementation creates them at its next configuration write.

### 5.2 Manual trim: state changes (writer)

A manual trim is a per-leaf operation; `zpool trim <pool>` requests it for
every leaf (leaves whose device cannot trim are refused). For each leaf,
each state change, and each txg in which trim requests were issued, writes
in that txg: state, partial and secure always; action time when non-zero;
rate when non-zero or when it is reset to 0 by a fresh start; next offset
when progress was made in that txg or when it is reset to 0 by a fresh
start. Resulting values:

| Change | state | action time | next offset | rate, partial, secure |
|---|---|---|---|---|
| start (from 0, 2 or 4) | 1 | now | 0 (written as 0 when restarting from 2 or 4) | requested values (0 when not requested) |
| resume (from 3) | 1 | unchanged | unchanged | a requested non-zero value replaces the stored one; otherwise unchanged |
| progress (state 1) | 1 | unchanged | 5.4 | unchanged |
| suspend (from 1) | 3 | now | last progress | unchanged |
| cancel (from 1) | 2 | now | last progress | unchanged |
| cancel (from 3) | 2 | unchanged | unchanged | unchanged |
| complete (from 1) | 4 | now | last progress | unchanged |

Rules:

- Action time is set to the current time on every state change **except**
  changes out of state 3 (suspended). (So in state 3 it is the time of
  suspension, and a resumed or cancelled-from-suspended trim keeps it.)
- History (internal record, S08 3.6) in the same txg: `internal_name` =
  `trim`, text `vdev=<path> activated` / `suspended` / `canceled` (only from
  1 or 3) / `complete`, where `<path>` is the leaf's `path` key.
- **What `zpool status` needs.** For a finished manual trim done entirely by
  the writer, it is enough to write, in one txg after all trim requests have
  completed: state 4, action time = completion time, next offset = the
  progress offset reached (5.4), rate, partial, secure (a writer may always
  write all six entries). `zpool status -t`
  then shows `(100% trimmed, completed at <time>)`. Without these entries it
  shows `(untrimmed)`.
- A leaf without a leaf ZAP cannot hold the record: create one first (5.1).
- **Export with state 1**: software that imports the pool resumes the trim
  from the stored offset if the leaf is writable. State 3 is kept as is;
  state 2 and 4 are final.

### 5.3 Trimmable and initializable ranges

A writer may trim (or initialize, 5.6) a range of a leaf only if all of the
following hold for the whole range:

1. **Device region.** The range lies in the leaf's data area
   `[4 MiB, A − 512 KiB)` (S05 2.3). Labels, the boot region and the unused
   tail are never trimmed or initialized.
2. **Metaslab coverage.** The range is the image (5.3.1) of DVA ranges of the
   leaf's top-level vdev that lie inside metaslabs
   (`[0, M)`, S13 4.3). The reference implementation never touches the part
   of the address space beyond the last metaslab (Q2).
3. **Free.** Every DVA byte of those ranges is free in the top-level vdev's
   allocation state as defined by its metaslab space maps after replaying
   the log space maps (S14 4.3, S15 4.3), and is not allocated by the writer
   in any txg that is not yet committed.
4. **Out of the deferred window.** Space freed in txg `f` may be trimmed
   only once txg `f + D` (D = 2) has committed, i.e. at the same moment it
   could be reallocated (S16 5.5.2). A trim destroys the old contents just as
   a reallocation would, so trimming earlier would break the rewind window.
   With a checkpoint (S32), space freed since the checkpoint is not free in
   the space maps and is therefore never trimmed.
5. **No concurrent allocation.** No allocation from the range may be written
   until the trim request (or initialize write) has completed; the reference
   implementation disables allocation from a metaslab while it trims or
   initializes it.
6. **Not during structural changes.** Not while the top-level vdev is being
   removed (S30) or a raidz expansion of it is running (S31); the reference
   implementation stops and refuses trim and initialize then.
7. **Partial trim** (partial = 1): metaslabs whose space map object is 0
   (never allocated from) are skipped.

Ranges smaller than the reference minimum extent (4.4) are skipped by the
reference implementation; that is policy.

#### 5.3.1 From DVA ranges to leaf ranges

Let `[s, e)` be a free DVA range of the top-level vdev (multiples of
`2^ashift`).

| Top-level vdev | Range on each leaf (data-area offsets) |
|---|---|
| leaf itself | `[s, e)` |
| mirror (and its `replacing` / `spare` children) | `[s, e)` on every child |
| raidz with `n` children, ashift `a` | for child `c` (0 ≤ c < n): `[r_s · 2^a, r_e · 2^a)` where `b_s = s / 2^a`, `b_e = e / 2^a`, `r_s = ⌈(b_s − c) / n⌉` if `b_s > c` else 0, `r_e = ⌈(b_e − c) / n⌉` if `b_e > c` else 0 |
| dRAID, anyRAID | S29, S31 |

The raidz rule follows from S21 4: sector `b` of the address space is on
child `b mod n` at row `⌊b / n⌋`, whatever role (data, parity, skip) it has
in its block. The rows `[r_s, r_e)` of child `c` are exactly the sectors of
`[s, e)` that lie on child `c`. During a raidz expansion no translation is
valid (rule 6).

Leaf offset = data-area offset + 4 MiB.

### 5.4 Progress offsets

`org.zfsonlinux:next_offset_to_trim` and
`com.delphix:next_offset_to_initialize`:

- unit: **leaf offset** (includes the 4 MiB front region): the end of the
  last range for which a trim request (initialize write) was issued in the
  txg that records it; the requests of that txg complete before the txg
  commits;
- the leaf is processed in increasing offset order, metaslab by metaslab, so
  every free range below the offset has been processed;
- a writer that does not record progress may write the final value only
  (any value ≥ the end of the last range processed);
- the reference implementation compares the stored value with **data-area**
  offsets when it resumes and when it estimates progress, so on resume it
  treats up to 4 MiB beyond the last processed range as done (Q1). A writer
  that wants identical resume behaviour stores the same value; a writer that
  resumes its own runs should subtract 4 MiB before comparing with
  data-area offsets.

The initialize offset is written only when non-zero progress was made in the
txg; it is not reset when a run completes or is cancelled, so a new
initialize of the same leaf resumes from it (stock documentation: use
uninitialize first to start over).

### 5.5 How stock software reports progress (informative)

At import, for leaves in state 1 or 3, the reference implementation
estimates "bytes done" and "bytes to do" by walking the metaslabs of the
top-level vdev: free space of a metaslab (its size minus allocated space,
divided by the number of data disks of the top-level vdev) counts as done if
the metaslab's image on the leaf ends before the stored offset, as to do if
it starts after it, and for the metaslab containing the offset the free
ranges are compared individually. Percent = done × 100 / (to do + 1).
These numbers are in memory only.

### 5.6 Initialize (writer)

`zpool initialize` writes a fixed 64-bit pattern repeatedly over the free
ranges of each leaf (same range rules as 5.3, except rule 7; there is no
partial mode). Each 8-byte word written is the pattern in the **writer's
native byte order**. State changes, each written in one txg:

| Change | state | action time | next offset | value |
|---|---|---|---|---|
| start or restart (from 0, 2, 4) | 1 | now | kept (not reset) | requested pattern, or the default (4.4) |
| resume (from 3) | 1 | unchanged | kept | kept unless a pattern is given explicitly |
| progress | 1 | unchanged | 5.4 | unchanged |
| suspend | 3 | now | kept | unchanged |
| cancel | 2 | now unless from 3 | kept | unchanged |
| complete | 4 | now | kept | unchanged |
| uninitialize (`-u`, not while active) | 0 | — | — | all four entries removed |

The entries written at each change are state, action time (if non-zero),
value, and the offset (only if progress was made in that txg). History:
`internal_name` `initialize`, text `vdev=<path> activated` / `suspended` /
`canceled` / `complete`; `uninitialize` with `vdev=<path>`.

Export with state 1: the importing software resumes initializing.

### 5.7 Automatic trim (writer)

With `autotrim` = 1, a writer may trim space as it becomes reallocatable
(rule 4 of 5.3), i.e. space freed in txg `f` once `f + D` has committed,
subject to the other rules of 5.3. Nothing is recorded on disk. The reference
implementation trims, per top-level vdev, the ranges whose deferral ended,
and when deferral is not used (S16 5.5.2 exceptions) the ranges freed in the
txg itself; it skips leaves that are being replaced or that have hot spares
attached.

### 5.8 What `zpool clear` persists

`zpool clear [pool] [device]`:

- resets the in-memory per-vdev error counters (read, write, checksum,
  slow I/O): **not persistent**;
- for each cleared vdev that was **faulted or degraded** (S05 6.3 keys
  `faulted`, `degraded`, `aux_state`) or could not be read or written: clears
  those states and reopens the device; the top-level vdev's configuration
  becomes dirty, so in the next txg the **MOS configuration and the labels
  of that top-level vdev's leaves are rewritten** without `faulted`,
  `degraded` and `aux_state` for the cleared leaves (S05, S06 6.1);
- if nothing was faulted, degraded or unopenable, **nothing is written**;
- does not change the error logs (S22 3.8), the scan record (S22), DTLs,
  trim/initialize/rebuild records, or any per-vdev ZAP entry;
- may cause the importing or running software to start a resilver if a
  reopened leaf has a non-empty DTL (S22 5.13);
- with the rewind policy options (`-F`), may rewind the pool as at import
  (S06 5.5); that is outside this document;
- stock tools write a command record (`zpool clear …`) to the history.

A writer implementing `zpool clear` therefore persists at most the
configuration change above (and an optional history record).

## 6. Persistent versus in-memory state

| Item | Persistent? | Where |
|---|---|---|
| trim state, action time, progress offset, rate, partial, secure | yes | leaf ZAP (3.7) |
| trim bytes done / estimated, percent | no | derived at import (5.5) |
| "trim unsupported", "secure trim supported" | no | device capability probed at open |
| trim and initialize error counts, per-vdev trim I/O counts and histograms | no | |
| initialize state, action time, offset, pattern | yes | leaf ZAP (3.8) |
| rebuild record | yes | top ZAP (3.9) |
| rebuild pass statistics (pass time, pass bytes scanned/issued/skipped) | no | |
| autotrim on/off | yes | pool property |
| autotrim pending ranges | no | lost at export; those ranges are simply not trimmed |
| vdev properties (3.6) | yes | per-vdev ZAPs |
| per-vdev error counters | no | reset at import and by `zpool clear` |

## 7. Invariants and ordering rules

- Every ZAP named by `com.delphix:vdev_zap_*` / `com.klarasystems:vdev_zap_root`
  in the MOS vdev tree is listed in `com.delphix:vdev_zap_map`, and every
  listed ZAP is named by exactly one vdev of the tree.
- The MOS configuration of a pool with the index contains
  `com.delphix:has_per_vdev_zaps` (S03 10.4.11).
- Trim and initialize records exist only in leaf ZAPs; rebuild and
  allocation-bias records only in top ZAPs.
- A trimmed or initialized range satisfies 5.3 at the time the request is
  issued, and remains unallocated until the request completes.
- The progress offset recorded in txg `t` covers only requests that
  completed before `t` committed.
- `device_rebuild` refcount = number of top-level vdevs whose rebuild record
  is in state 1.

## 8. Examples

To be filled from golden reference pools: the leaf ZAP of a disk after a
completed `zpool trim`, after `zpool initialize` (completed and suspended),
the top ZAP of a special vdev, and the rebuild record after
`zpool replace -s`, each with pool image and offsets.

## 9. Open questions

| # | Question | Status |
|---|---|---|
| Q1 | Progress offsets (5.4) are stored as leaf offsets but compared by the reference implementation with data-area offsets. Confirm on a golden pool (suspend a trim, inspect the stored value and the reported percentage) and decide whether libuserzfs stores the reference value or the data-area value. | open |
| Q2 | May a writer trim or initialize the part of the top-level address space beyond the last metaslab (`[M, asize)`), which is never allocated? The reference implementation does not. Not a format question unless a later expansion creates a metaslab there (then the range is free anyway). | open (design) |
| Q3 | `zpool status -t` "(trim unsupported)" depends on the device. On a user-space target (files, iSCSI LUNs) the reference implementation's device probe decides; libuserzfs needs its own capability model. | open (design) |
| Q4 | Vdev property `path` is stored in the ZAP as well as applied to the configuration; confirm that the reference implementation never reads it back from the ZAP (only for display on query). | open |
| Q5 | Initialize pattern byte order: the pattern is written in the writer's native order (5.6), so pools initialized on hosts of different byte order hold different bytes. Confirm on a golden pool; no reader depends on the pattern. | open |
| Q6 | dRAID distributed-spare leaves and anyRAID leaves: which of them get leaf ZAPs and how trim ranges translate (S29, S31). | open (M14) |
| Q7 | Rebuild record words 2–3: confirm on a golden pool that the bounds are DTL min − 1 and DTL max + 1 as for a resilver (S22 5.2 step 3). | open |

## 10. Revision history

| Revision | Date | Change |
|---:|---|---|
| 1 | 2026-12-01 | initial draft |
