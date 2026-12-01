# S06 — Uberblocks

| | |
|---|---|
| Revision | 2 |
| Status | draft |
| Needed by | M1 |

## 1. Scope

The uberblock is the root of a pool's block tree for one txg. This document
covers:

- the uberblock's fields, byte order and validity;
- the uberblock ring in each label: slot size, slot count, which slot a txg
  uses, the slot reserved for multihost;
- the GUID sum;
- how a reader selects the active uberblock across all labels of all devices;
- the order in which labels and uberblocks are written when a txg is
  committed, as invariants.

Other documents hold the related details:

- label positions and the ring's position in a label: S05;
- the embedded label checksum: S02 section 6.3 and S05 section 4;
- the block pointer inside the uberblock: S07;
- the MOS object set the root block pointer points to: S09; the MOS
  configuration: S08;
- multihost activity checks and timing: S32; checkpoints: S32;
- raidz expansion state: S31;
- txg numbering and the durability of non-label writes: S16.

## 2. Uberblock structure

An uberblock is 216 bytes: 27 unsigned 64-bit words. It is stored at the start
of a ring slot (section 3). Every word, including the 16 words of the
embedded block pointer, is in the **writer's native byte order**.

| Offset | Size | Type | Name | Meaning | Valid values |
|---:|---:|---|---|---|---|
| 0 | 8 | uint64 | magic | identifies an uberblock and the writer's byte order (2.1) | 0x00bab10c |
| 8 | 8 | uint64 | version | pool version (S03) at the time of writing | 1–28, 5000 |
| 16 | 8 | uint64 | txg | txg this uberblock commits | ≥ 1 for a usable uberblock |
| 24 | 8 | uint64 | guid_sum | sum of the GUIDs of all vdevs in the pool's vdev tree (5.1) | any |
| 32 | 8 | uint64 | timestamp | time of writing, seconds since 1970-01-01 00:00:00 UTC | any |
| 40 | 128 | block pointer | root_bp | block pointer to the MOS object set (S07, S09) | |
| 168 | 8 | uint64 | software_version | highest pool version supported by the software that wrote this uberblock | 5000 for current writers; 0 in very old uberblocks |
| 176 | 8 | uint64 | mmp_magic | marks the multihost fields 184–199 as present | 0xa11cea11, or anything else (fields absent) |
| 184 | 8 | uint64 | mmp_delay | multihost: average time between successive multihost writes, in nanoseconds; 0 means multihost is off (2.2) | |
| 192 | 8 | uint64 | mmp_config | multihost settings and sequence number (2.2) | |
| 200 | 8 | uint64 | checkpoint_txg | 0, or the original txg of a checkpointed uberblock (2.4) | |
| 208 | 8 | uint64 | reflow_info | raidz expansion progress (2.3); 0 when no expansion | |
| 216 | — | — | — | zero up to the checksum record of the slot | 0 |

### 2.1 Byte order

- The writer stores all 27 words in its native byte order.
- A reader reads `magic` as an unsigned 64-bit integer in its own byte order:
  - `0x00bab10c`: the writer had the reader's byte order;
  - `0x0cb1ba0000000000`: the writer had the other byte order. The reader
    byte-swaps **every** 64-bit word of the 216 bytes (all scalar fields and
    all 16 words of `root_bp`);
  - any other value: the slot holds no uberblock.
- In bytes, a little-endian uberblock starts `0c b1 ba 00 00 00 00 00` and a
  big-endian one starts `00 00 00 00 00 ba b1 0c`.
- The byte order of the uberblock does not have to match the byte order of
  the blocks it points to. Each block pointer carries its own byte-order bit
  (S07).

### 2.2 Multihost fields

The multihost fields are valid only if `magic` is valid **and**
`mmp_magic` = 0xa11cea11. Uberblocks from software without multihost support
have zeros there (old slots are zero-filled) and are treated as "no multihost
information".

- `mmp_delay`: if the fields are valid and `mmp_delay` = 0, multihost was off
  when the uberblock was written. Otherwise multihost was on, and the value
  is the writer's running estimate, weighted towards recent writes, of the
  nanoseconds between completed multihost writes.
- `mmp_config` bit layout (bit 0 = least significant):

| Bits | Width | Field | Meaning |
|---|---:|---|---|
| 0 | 1 | interval-valid | bits 8–31 are valid |
| 1 | 1 | seq-valid | bits 32–47 are valid |
| 2 | 1 | fail-valid | bits 48–63 are valid |
| 3–7 | 5 | reserved | 0 |
| 8–31 | 24 | write interval | the writer's multihost write interval, in milliseconds |
| 32–47 | 16 | sequence | sequence number within one `timestamp` second (5.4) |
| 48–63 | 16 | fail intervals | the writer's number of missed intervals before it suspends the pool |

When multihost is off, a writer sets `mmp_delay` = 0 and `mmp_config` = 0
(with `mmp_magic` still 0xa11cea11). When it is on, a txg-sync uberblock has
sequence 0 with seq-valid set, and all three valid bits are set.

Test vector: interval 1000 ms, sequence 3, fail intervals 10, all valid →
`mmp_config` = 0x000a00030003e807.

### 2.3 raidz expansion progress (`reflow_info`)

| Bits | Width | Field | Meaning |
|---|---:|---|---|
| 0–54 | 55 | offset ÷ 512 | the reflow has copied everything below byte offset `(bits 0–54) × 512` of the expanding raidz vdev |
| 55–63 | 9 | scratch state | 0 = scratch area not in use; 1 = scratch area valid; 2 = scratch invalid, synced; 3 = scratch invalid, synced on import; 4 = scratch invalid, synced after reflow |

The meaning of the states and the use of the scratch area are in S31.
Test vector: offset 0x123456000, state 1 → `reflow_info` = 0x008000000091a2b0.

### 2.4 Checkpointed uberblocks (`checkpoint_txg`)

- In ordinary uberblocks `checkpoint_txg` is 0.
- When a pool checkpoint is taken, a copy of the uberblock is kept in the MOS
  (S32) with `checkpoint_txg` = its `txg`.
- When the pool is rewound to the checkpoint, that copy is written to the
  labels with `txg` = (newest txg on disk) + 1 and a new `timestamp`, and
  `checkpoint_txg` still holds the original txg. So an uberblock in a label
  with a non-zero `checkpoint_txg` marks a pool rewound to a checkpoint. Intent
  log blocks with a logical birth txg above `checkpoint_txg` must be treated
  as not allocated (S17, S32).
- The next txg sync writes `checkpoint_txg` = 0 again.

## 3. The uberblock ring

Each label (S05) holds a 128 KiB uberblock ring at label offset 131 072.

### 3.1 Slot size and count

Let `a` be the `ashift` of the **top-level vdev** that contains the leaf (key
`ashift` of the label's `vdev_tree`, S05 6.2). The slot shift is:

```
u = min(max(a, 10), 13)
slot size  = 2^u bytes
slot count = 131072 / 2^u = 2^(17 − u)
```

| Top-level ashift | Slot shift u | Slot size | Slots per label |
|---:|---:|---:|---:|
| 9 | 10 | 1 024 | 128 |
| 10 | 10 | 1 024 | 128 |
| 11 | 11 | 2 048 | 64 |
| 12 | 12 | 4 096 | 32 |
| 13 | 13 | 8 192 | 16 |
| 14–16 | 13 | 8 192 | 16 |

Slot `n` (0 ≤ n < count) of label `l` starts at device offset
`offset(l) + 131072 + n × 2^u` (S05 2.2 for `offset(l)`).

A reader learns `a` from the label's nvlist (S05 8.2) before it reads the
ring. Spare and cache devices (auxiliary labels) are not read for uberblocks.

### 3.2 Slot contents

| Offset in slot | Size | Contents |
|---:|---:|---|
| 0 | 216 | uberblock (section 2) |
| 216 | 2^u − 256 | zero |
| 2^u − 40 | 40 | embedded checksum record: label checksum over the whole slot, verifier = `(slot's absolute device offset, 0, 0, 0)` (S02 6.3, S05 4) |

### 3.3 Slot for a txg

Let `count` be the slot count and `m` the number of slots reserved for
multihost: `m` = 1 if the pool's multihost property is on, otherwise 0. A
writer puts the uberblock of txg `t` in slot

```
n = (t − e) mod (count − m)
```

where `e` = 1 if the uberblock's `reflow_info` scratch state is 1 ("scratch
valid", 2.3), else `e` = 0. (That state is written with the same txg as the
uberblock before it. Shifting it one slot back keeps the earlier uberblock of
the same txg intact.)

The same slot number is used in all four labels of the leaf. Successive txgs
use successive slots, so a ring keeps the last `count − m` txgs that were
written to that leaf.

### 3.4 Multihost slot

When multihost is on, the **last** slot (`n = count − 1`) of each label is
reserved for multihost "heartbeat" writes:

- a heartbeat uberblock is a copy of the last synced uberblock with only
  `timestamp`, `mmp_delay` and `mmp_config` (sequence) changed;
- each heartbeat goes to one leaf (the leaves take turns) and to one of its
  four labels, chosen at random;
- when `timestamp` (seconds) changes, the sequence restarts at 1; within one
  second each heartbeat increments it.

Heartbeats never overwrite a txg-sync slot. Readers treat the multihost slot
like any other slot. The ordering rule 5.4 makes the newest heartbeat the
best uberblock of its txg.

## 4. Constants

| Quantity | Value |
|---|---|
| uberblock magic | 0x00bab10c |
| multihost magic | 0xa11cea11 |
| uberblock size (fields) | 216 bytes (27 × 8) |
| ring size per label | 131 072 |
| minimum slot shift | 10 (1 KiB) |
| maximum slot shift | 13 (8 KiB) |
| multihost slots per label | 1 (when multihost is on) |
| embedded checksum magic | 0x0210da7ab10c7a11 |
| minimum top-level vdevs receiving the uberblock of an unchanged-configuration txg | 3 (or all eligible ones, if fewer) |
| largest sequence number | 65 535 |

## 5. Algorithms

### 5.1 GUID sum

```
guid_sum = ( Σ guid(v) ) mod 2^64
```

over every vertex `v` of the pool's vdev tree:

- the root vdev (its GUID is the pool GUID);
- every top-level vdev, holes (GUID 0) and indirect vdevs included;
- every interior vdev below them (`mirror`, `raidz`, `draid`, `replacing`,
  `spare`, …);
- every leaf, including leaves in `replacing` and `spare` vertices and the
  distributed spares of dRAID.

Inactive hot spares and cache devices are not in the tree and are not
counted.

The sum is unsigned 64-bit with wraparound. Test vector: root
0xF000000000000001, mirror 0x8000000000000002, leaves 0x1111111111111111 and
0x2222222222222222 → guid_sum = 0xa333333333333336 (the true sum
0x1a333333333333336 wrapped).

A writer recomputes the sum on every txg sync. A reader checks it against the
trusted (MOS) vdev tree **after** the MOS is open (5.6). The check is not part
of uberblock selection (5.5): no uberblock is skipped or preferred because of
its `guid_sum`. The sum is over the vertices of the tree, whether or not
their devices are present or readable, so absent devices do not change it. A
mismatch means that the MOS configuration does not describe the vdev set the
uberblock was written for.

### 5.2 Validity of a slot

A slot holds a **valid uberblock** if all of these hold:

1. it was read without I/O error;
2. its embedded checksum verifies (3.2) with verifier = the slot's absolute
   offset;
3. `magic` is 0x00bab10c in one of the two byte orders (2.1).

A valid uberblock with `txg` = 0 (written when a label is initialised,
S05 5.3) can never be selected.

### 5.3 Where to look

The reader examines every slot of every **trusted** label (S05 8.3: labels 2
and 3 of a device are skipped when they belong to another pool) of every
readable leaf of every top-level vdev in the configuration it has. Distributed
spares of dRAID have no rings and are skipped.

- **Readable leaf:** a leaf that was opened (S05 6.3: leaves that are
  `offline`, or `faulted` with `aux_state` = `external`, are not opened and
  their rings are not read).
- **Rings of labels with an invalid nvlist area.** The uberblock ring of a
  label is read whether or not that label's own nvlist area is valid. Each
  slot is validated on its own (5.2). The slot size comes from the `ashift`
  of the leaf's top-level vdev **in the configuration in use** (the assembled
  or cached configuration, S05 8.4), not from the label being read, so it is
  known even when this label's nvlist cannot be read.
- Only the choice of which labels are trusted (labels 2 and 3 of a grown or
  reused device, S05 8.3) excludes rings; the validity of a label's nvlist
  does not.

### 5.4 Ordering

Two valid uberblocks U and V compare by, in order:

1. `txg`: larger is newer;
2. if equal, `timestamp`: larger is newer;
3. if equal, the multihost sequence: `seq(U)` = bits 32–47 of `mmp_config`
   if the multihost fields are valid (2.2) and the seq-valid bit is set,
   otherwise 0; larger is newer.

If all three are equal the two are equivalent and either may be used.

(Two different uberblocks can share a txg when a txg was written to only some
devices, those devices became unavailable, and the same txg number was written
again elsewhere. The timestamp decides. The sequence decides between
multihost heartbeats within one second.)

### 5.5 Selecting the active uberblock

Input: an optional upper bound `T_max` on the txg (used to rewind to an
earlier txg; no bound normally).

**Extreme rewind.** A reader is doing an *extreme rewind* when either:

- the caller asked for an explicit txg bound `T_max` (opening the pool at a
  chosen txg); or
- the reader is retrying at successively older uberblocks after failing to
  open the pool, and `T_max` has fallen below `t_latest − 2`, where
  `t_latest` is the txg of the uberblock it tried first. (Blocks freed in a
  txg can be reused from the third txg after it, S16; going back more than
  two txgs can therefore reach a state whose blocks have been overwritten.)

An ordinary rewind (no explicit bound, `T_max ≥ t_latest − 2`) is not
extreme. The distinction changes only step 5 below and how much of the pool a
reader should verify before trusting it (S16); it does not change the format.

1. Over all valid uberblocks found by 5.3, find the newest by 5.4. Call it
   **latest**.
2. Over all valid uberblocks with `txg` ≤ `T_max`, find the newest by 5.4.
   Call it **best**, and remember the leaf device it was read from.
3. If no best exists, or best has `txg` = 0, the pool cannot be opened ("no
   valid uberblock").
4. If best's `reflow_info` differs from latest's `reflow_info`, the pool
   cannot be opened at that txg: rewinding across raidz expansion progress is
   not possible (S31).
5. Read the label configuration of best's leaf by the rule of S05 8.3 with
   `T` = best's `txg`. If none qualifies and the reader is doing an extreme
   rewind (defined above), it may retry without the txg bound.
6. best's `version` must be supported: 1–28 or 5000. If `version` ≥ 5000,
   the label configuration from step 5 must exist and contain
   `features_for_read`. Every GUID in it must be a feature the reader
   supports (S03 section 7). **This check is made here, at label level,
   before the MOS is read**: an unsupported GUID means the MOS itself cannot
   be read safely, so the pool is refused without reading any block. The
   MOS feature check (S03 7 step 2) follows later, after the MOS is open, and
   is an additional check, not a replacement.
7. Multihost: if the label says the pool is active (`state` 0), the label's
   `hostid` differs from the reader's, and best has valid multihost fields
   with `mmp_delay` ≠ 0, an activity check is needed before importing for
   writing (S32).
8. best's `root_bp` is the MOS root (S07, S09).

There is **no** rule that an uberblock's txg must be at most its label's
`txg`. Labels are rewritten only when the configuration changes, so
uberblocks are normally much newer than labels. The rule goes the other way:
the configuration used must have `txg` ≤ the uberblock's `txg` (step 5).

### 5.6 Checks after the MOS is open

- The MOS configuration (S08) replaces the label configuration (S05 8.5).
- The GUID sum of the MOS vdev tree (5.1) must equal best's `guid_sum`. If it
  does not, the pool cannot be opened at best's txg (a rewind to an older
  uberblock may be tried). The check is made after the MOS configuration has
  replaced the label configuration (S05 8.5) and after the devices have been
  validated against it. Absent devices do not affect it.
- Before the GUID sum check, top-level **log** vdevs whose devices could not
  be opened are detected. Their absence makes the open fail, unless the
  reader is explicitly told to discard the intent log, in which case the
  open continues and intent-log records are not replayed (S17). Log vdevs
  that are offline, or faulted as above, do not count as absent for this
  rule.
- Rewind: when a writer opens a pool at a txg older than latest (step 1), the
  first txg it writes must be greater than latest's `txg`. Otherwise a later
  import would select the newer, discarded uberblocks again.

### 5.7 Test vector: a slot

Computed from the definitions, not taken from a pool. A little-endian writer,
top-level ashift 12 (slot size 4 096), label 0, slot 5 (txg 5), so the slot's
absolute offset is 131 072 + 5 × 4 096 = 151 552. Fields: magic 0x00bab10c,
version 5000, txg 5, guid_sum 0x123456789abcdef0, timestamp 1 700 000 000,
root_bp all zero, software_version 5000, mmp_magic 0xa11cea11, all other
fields 0.

Slot bytes 0–47:

```
0c b1 ba 00 00 00 00 00  88 13 00 00 00 00 00 00   magic, version
05 00 00 00 00 00 00 00  f0 de bc 9a 78 56 34 12   txg, guid_sum
00 f1 53 65 00 00 00 00  00 00 00 00 00 00 00 00   timestamp, root_bp…
```

Slot bytes 168–183:

```
88 13 00 00 00 00 00 00  11 ea 1c a1 00 00 00 00   software_version, mmp_magic
```

Checksum record (slot bytes 4 056–4 095):

```
11 7a 0c b1 7a da 10 02                            magic
38 d3 db 28 7f ee 3e af  c2 41 c1 48 ff 48 3f 47   w[0], w[1]
12 b9 ee 82 a1 9a 45 ef  4f 7d 72 4c 69 d2 4f 15   w[2], w[3]
```

So w = (af3eee7f28dbd338, 473f48ff48c141c2, ef459aa182eeb912,
154fd2694c727d4f).

## 6. Invariants and ordering rules

### 6.1 Committing a txg

When txg `t` is committed, a writer performs these steps in this order. Each
step completes before the next one starts. A **flush** means every written
device has made its earlier writes durable (cache flush).

1. **Data first.** All blocks written for txg `t` (including the MOS blocks
   that `root_bp` reaches) are written, and every device written in `t` is
   flushed.
2. **Even labels.** If the configuration of any top-level vdev changed in `t`
   (it is "dirty"): for every leaf of every dirty top-level vdev, write the
   nvlist area of labels **0 and 2** with a new label nvlist whose `txg` = `t`.
   Then flush those devices. (Cache devices and spares whose labels need
   updating are written at the same time, and their write failures are
   ignored.)
3. **Extra per-txg metadata** that is not in the block tree (anyRAID maps,
   S31) is written and flushed.
4. **Uberblocks.** Write the new uberblock (`txg` = `t`) into slot
   `n(t)` (3.3) of **all four labels** of every writable leaf of the chosen
   top-level vdevs:
   - if any configuration changed in `t`: all top-level vdevs;
   - otherwise: at least three top-level vdevs (all of them if fewer are
     eligible). Eligible vdevs are those that are not log vdevs, have a
     metaslab array, and store data (not holes, not indirect).

   Then flush those devices. The step succeeds if at least one uberblock
   write to a leaf of a top-level vdev with a metaslab array succeeded.
5. **Odd labels.** For the same dirty top-level vdevs as in step 2, write the
   nvlist area of labels **1 and 3** with the same nvlist (`txg` = `t`). Then
   flush.

If the txg changed nothing (the MOS root block pointer was not rewritten),
the configuration is unchanged and multihost is off, a writer may skip
steps 2–5 entirely.

The sequence can be repeated from the start if it fails partway. Writing the
same labels and uberblock again is harmless.

### 6.2 Crash consistency

The order above guarantees a consistent state after a crash at any point:

- **Crash during step 2:** some even labels have `txg` = `t`, but no
  uberblock of `t` exists. Those labels are newer than every uberblock, so
  rule S05 8.3 (label `txg` ≤ uberblock `txg`) rejects them and the odd
  labels are used.
- **Crash during step 4:** if no uberblock of `t` reached disk, the previous
  uberblock is the newest and the odd labels match it. If some did, they are
  the newest and the even labels (already durable) match them.
- **Crash during step 5:** the even labels and the new uberblocks are enough.
  A writer that later opens the pool rewrites all labels in its first txg.

### 6.3 Other invariants

- An uberblock is never written before every block it references is durable
  (step 1).
- The four labels of a leaf receive the same uberblock in the same slot.
- An uberblock of txg `t` never overwrites the slot that holds the newest
  committed uberblock, except in the case 3.3 handles (same-txg rewrite with
  the scratch state).
- Multihost heartbeats use only the reserved last slot (3.4).
- After a pool is opened for writing, the first txg sync rewrites every label
  of every device. So labels left stale by a crash during step 5, or by a
  device that was absent, are brought up to date.
- When a leaf grows, its labels 2 and 3 move (S05 2.2). Before those labels
  are used, their uberblock rings are rebuilt by copying each slot of label 0
  (slots that are unreadable or invalid are written as zeros). The same is
  done when labels 2 and 3 were found to belong to another pool (S05 8.3).
- A device added to a pool gets an initial ring with a txg-0 uberblock
  (S05 5.3). It holds no selectable uberblock until the first txg sync that
  includes it.
- The uberblock's `version` is not raised by a txg sync on its own. It
  changes only when the pool is upgraded.
- Uberblocks of txgs newer than a rewind target stay on disk until
  overwritten. 5.6 makes sure they are never selected again.

## 7. Examples

To be filled from golden reference pools (annotated hexdumps of a ring at
ashift 9 and ashift 12, a ring with multihost on, and the selection across a
mirror whose sides hold different txgs).

## 8. Open questions

| # | Question | Status |
|---|---|---|
| Q1 | The initial ring written when a device is added (S05 5.3) is one 128 KiB region whose checksum record is at the end of the ring, not of slot 0. So slot 0 should fail its own checksum and be ignored, whatever its txg-0 contents. Confirm on a golden pool of a just-added device. | open |
| Q2 | Step 4 of 5.5 (refusing a rewind whose `reflow_info` differs from the newest uberblock's) and the "first new txg above latest" rule of 5.6 were found in a recent source version. Confirm against older readers and writers. | open |
| Q3 | Which top-level vdevs receive the uberblock of an unchanged-configuration txg is the writer's choice (6.1 step 4). Readers must therefore examine all devices and never assume that a particular vdev holds the newest uberblock. Confirm that no reader depends on more. | open |
| Q4 | Uberblocks written by Oracle Solaris ZFS at pool versions above 28 use the same magic but are not covered here. `version` values 29–4999 and above 5000 are rejected (5.5 step 6). | closed (out of scope) |
| Q5 | `timestamp` is the writer's wall-clock time. A host with a wrong clock can produce same-txg uberblocks whose ordering by 5.4 does not match the real write order. No further rule exists in the format. | closed (noted) |
| Q6 | Is the GUID-sum check part of choosing the uberblock (5.5) or a check after opening the MOS (5.6)? | answered (rev. 2): after opening the MOS, on the MOS tree; see 5.1 and 5.6 |
| Q7 | Should a label's uberblock ring be read when that label's nvlist area is invalid? | answered (rev. 2): yes; see 5.3 |
| Q8 | When exactly is a reader doing an "extreme rewind" (5.5 step 5)? | answered (rev. 2): see 5.5, "Extreme rewind" |
| Q9 | Are unsupported `features_for_read` refused at label level or only after the MOS feature check? | answered (rev. 2): at label level, before the MOS is read; the MOS check follows; see 5.5 step 6 |

## 9. Revision history

| Revision | Date | Change |
|---:|---|---|
| 1 | — | initial draft |
| 2 | 2026-12-01 | 5.1 and 5.6: GUID-sum check placement and meaning, missing log vdevs; 5.3: readable leaves and rings of labels with invalid nvlist areas; 5.5: definition of extreme rewind, label-level feature refusal; open questions Q6–Q9 answered |
