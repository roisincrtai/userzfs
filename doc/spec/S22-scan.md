# S22 — Scan (scrub, resilver), error logs and dirty-time logs

| | |
|---|---|
| Revision | 1 |
| Status | draft |
| Needed by | M9 |

## 1. Scope

A **scan** is a pool-wide pass over the block trees that reads and verifies
blocks. Two kinds are recorded in the same structure:

- **scrub**: verify every copy of every block in a txg range and repair
  damaged copies from good ones;
- **resilver** (healing resilver): the same traversal, restricted to the
  blocks that some leaf vdev is known to lack (its dirty-time log).

A third, independent kind, the **error scrub**, re-reads only the blocks listed
in the persistent error log.

This document covers:

- the object-directory entries `scan`, `error_scrub`, `last_scrubbed_txg`
  and the legacy `scrub_*` entries (S08 4.1), with every field;
- the scan queue object (type 38);
- what a writer that performs a scrub must record, in which txgs, so that the
  reference `zpool status` afterwards reports it correctly (finished,
  cancelled, paused);
- what a scrub reads and verifies, and how self-healing repair writes are
  formed (mirror, raidz, ditto copies, gang blocks);
- maintenance of the persistent error logs (`errlog_last`, `errlog_scrub`,
  S08 3.7) by a scrub: which log receives errors, rotation at scrub end;
- dirty-time logs (`DTL` key of leaf vdevs, S05 6.3): their format and
  meaning, and exactly what a scrub must and must not do to them;
- resilver deferral (`com.datto:resilver_defer`, feature `resilver_defer`);
- the pool-history records written at scan start, finish and cancel;
- which scan statistics are persistent and which exist only in memory.

Left to other documents:

- the encodings of the referenced containers: ZAP (S11), space maps (S14),
  history object and error-log objects (S08 3.6, 3.7), vdev nvlist keys (S05);
- block pointers, DVAs, gang blocks, birth times (S07); checksums (S02);
- raidz layout, parity and reconstruction (S21); dRAID (S29);
- DSL records used by the traversal (S18); intent log (S17);
- the dedup table and its walk position (S25); this document only fixes the
  fields that store it;
- sequential rebuild (`zpool attach -s`, `org.openzfs:vdev_rebuild`) and
  manual trim/initialize: S23;
- performing a resilver after a device outage (only the records are given
  here; the policy for when and how to resilver is outside M9's minimum).

## 2. Conventions

- Integers are unsigned 64-bit unless stated otherwise. Values stored in the
  object directory are ZAP integer arrays (integer length 8); their byte
  order follows S11 2.2.
- **Times** are seconds since 1970-01-01 00:00:00 UTC (wall clock of the
  writer).
- **Txg range notation.** A scan has a **lower bound** `L` and an **upper
  bound** `U`. A block is *in range* when `L < p < U`, where `p` is the
  block's physical birth (S07 4.4). Both bounds are exclusive.
- **Bookmark.** A block's position in the pool, as four values
  `(objset, object, level, blkid)`: objset = object number of the DSL
  dataset (S18) whose object set contains the block, 0 for the MOS;
  object = object number in that object set; level = indirection level
  (signed 64-bit); blkid = block id at that level (S10). Special values are
  in 4.5.
- "Reference implementation" means the OpenZFS release line whose on-disk
  behaviour this specification describes; "stock tools" means its `zpool`
  and `zdb` commands.
- D = 2 is the deferred-free window of S16 5.5.2.

## 3. Structures

### 3.1 Object-directory entries

| Name | Value | Present | Section |
|---|---|---|---|
| `scan` | uint64[24] | from the first scan started on the pool (pool version ≥ 25) | 3.2 |
| `error_scrub` | uint64[9] | from the first scan or error scrub started by software that knows error scrubs | 3.6 |
| `last_scrubbed_txg` | uint64 | after the first scrub that **completed** | 3.7 |
| `errlog_last`, `errlog_scrub` | uint64 object or 0 | after the first txg in which an error was logged or a scan ended | 3.8, S08 3.7 |
| `scrub_func`, `scrub_queue`, `scrub_min_txg`, `scrub_max_txg`, `scrub_bookmark`, `scrub_ddt_bookmark`, `scrub_ddt_class_max`, `scrub_errors` | — | legacy (pool version < 25 scrub format) | 3.10 |

A pool that has never been scanned has none of these entries. A reader that
finds no `scan` entry and no `error_scrub` entry (or both with function 0)
reports that no scan was ever requested; stock `zpool status` then prints no
`scan:` line.

### 3.2 Scan record (`scan`)

24 words, in this order:

| Word | Name in this spec | Meaning |
|---:|---|---|
| 0 | function | 4.1: 0 none, 1 scrub, 2 resilver. (Value 3 never appears here.) |
| 1 | state | 4.2: 0 none, 1 scanning, 2 finished, 3 cancelled |
| 2 | queue object | MOS object number of the scan queue (3.5) while the scan is running; 0 otherwise |
| 3 | lower bound `L` | exclusive lower txg bound; 0 for a full scrub |
| 4 | upper bound `U` | exclusive upper txg bound: the txg in which the scan was started, or a later end txg for a ranged scrub (5.2) |
| 5 | current lower bound | traversal bound for the dataset being traversed (5.4) |
| 6 | current upper bound | traversal bound for the dataset being traversed (5.4) |
| 7 | start time | time the scan was started |
| 8 | end time | time the scan finished or was cancelled; 0 while running |
| 9 | bytes to examine | sampled once at start: total allocated bytes of the pool (5.7) |
| 10 | bytes examined | allocated bytes of the blocks traversed so far (5.7) |
| 11 | bytes skipped | allocated bytes of traversed blocks that were not verified (5.7). Written as 0 by software older than this field; such software left the word unused. |
| 12 | bytes repaired | bytes written to leaf devices by repair writes of this scan (5.7); shown as "repaired" (scrub) or "resilvered" (resilver) |
| 13 | errors | count of blocks that could not be read correctly during this scan (5.7) |
| 14 | DDT class limit | dedup-table classes ≤ this value are scrubbed in the dedup phase (5.5.8) |
| 15 | DDT position: class | dedup-table walk position (5.5.8) |
| 16 | DDT position: type | |
| 17 | DDT position: checksum | |
| 18 | DDT position: cursor | |
| 19 | resume bookmark: objset | where to resume traversal (5.8); all four words 0 = start of traversal |
| 20 | resume bookmark: object | |
| 21 | resume bookmark: level | signed |
| 22 | resume bookmark: blkid | |
| 23 | flags | 4.3 |

**Readers.** A reader reads the entry as 24 integers. A value with fewer than
24 integers is read with the missing words as 0. A value with exactly 25
integers is the signature of an old defective writer that stored the flags
in word 24 instead of 23: the reference implementation then takes word 24 as
the flags and words 0–22 as above, and reports pool errata 1 (S05 7.3) if the
state is finished or cancelled; if the flags have any bit other than bit 0
set, or an asynchronous destroy is active, it reports errata 2 and refuses to
open the pool. A writer never writes other lengths than 24.

### 3.3 Flags (word 23)

| Bit | Meaning |
|---:|---|
| 0 | **visit again**: the dataset named by the resume bookmark was only partly traversed (its snapshot was destroyed and replaced, 5.11); traverse it once more before going on |
| 1 | **paused**: the scrub is paused; no traversal or verification happens until it is resumed |
| 2 | **thorough**: blocks are verified after decompression (and decryption where keys are loaded), not only by checksum. Set at start, never changed. Software that predates this bit ignores it. |
| 3–63 | 0 |

Bit 1 is honoured only while function = scrub and state = scanning. A
resilver is never paused.

### 3.4 Resume bookmark and DDT position

The resume bookmark (words 19–22) is a bookmark (2) with these special
objset values:

| objset value | Meaning |
|---|---|
| all four words 0 | traversal has not started, or restarts from the beginning: dedup phase (if any), then the MOS, then the datasets (5.4) |
| 2^64 − 1 (with the other words 0) | the dataset being traversed was destroyed (5.11), or all datasets have been traversed. Traversal continues with the queue. |
| a DSL dataset object number, other words 0 | resume at the start of that dataset's object set |
| a DSL dataset object number, other words a level-0 bookmark | resume inside that dataset after the given block (reference order; see Q3) |

The DDT position (words 15–18) is the dedup-table walk position of S25:
class, table type, checksum algorithm of the table, and a ZAP cursor value
(S11 5.6) in that table object. All zero = walk not started. The walk is
finished when class > DDT class limit (the reference implementation leaves
class = 3, one past the last class, when the walk ran to the end).

### 3.5 Scan queue object

| Property | Value |
|---|---|
| Object type | 38 (scan queue); type "other ZAP" (S10) in pools of version < 11 |
| Encoding | ZAP (S11), no normalisation, no bonus |
| Entry name | hex key (S08 2) of a DSL dataset object number |
| Entry value | uint64: the lower traversal bound to use for that dataset (5.4); 0 = use the dataset's "previous snapshot txg" (S18 3.3) |

The queue holds the datasets still to be traversed, in addition to the one
named by the resume bookmark. Order: ascending object number. It exists
exactly while state = scanning, and is freed when the scan ends (5.9,
5.10). The reference implementation replaces it by a newly created object
each time it records progress (old object freed, new object written with the
current entries), so its object number changes during a scan; that is not
required.

### 3.6 Error-scrub record (`error_scrub`)

9 words:

| Word | Name | Meaning |
|---:|---|---|
| 0 | function | 0 none, 3 error scrub |
| 1 | state | 4.2: 4 error-scrubbing while running; 2 finished; 3 cancelled |
| 2 | position | ZAP cursor value (S11 5.6) in the top-level ZAP of the last error log: 0 = beginning; 2^64 − 1 = no position. Meaningful only while state = 4 |
| 3 | start time | |
| 4 | end time | 0 while running |
| 5 | to examine | set at start to the entry count of the top-level last-log ZAP (with `head_errlog`, that is the number of datasets with errors), decremented by 1 per block re-read (it may wrap below 0) |
| 6 | examined | number of logged blocks re-read so far |
| 7 | errors | number of re-read blocks that failed again |
| 8 | paused | 1 = paused, 0 = not paused |

When a scrub or resilver is started, the reference implementation writes this
record as all zeros (except possibly word 2, which may hold any value) in the
start txg. An error scrub requires feature `head_errlog` to be enabled and is
refused while a scan is running.

### 3.7 Last scrubbed txg (`last_scrubbed_txg`)

uint64: the upper bound `U` of the most recent scrub (function 1) that
**completed**. Not written by a cancelled scrub or by a resilver. It is the
lower bound used by `zpool scrub -C` ("from last scrubbed txg").

### 3.8 Error logs

Layouts: S08 3.7 (classic, and per-dataset with `head_errlog`). This section
adds the rules a scan follows; 5.12 gives the algorithm.

- While a scan or error scrub is running (state scanning / error-scrubbing,
  not merely recorded), every newly found unrecoverable block is added to the
  **scrub log** (`errlog_scrub`), whether found by the scan or by ordinary
  reads. Otherwise it is added to the **last log** (`errlog_last`).
- An entry is added once per bookmark per log.
- Entry names for special blocks use the bookmark values of 4.5 (the level
  field is printed as a 64-bit two's-complement hexadecimal number, S08
  3.7.1).
- With `head_errlog`, the per-dataset entry's birth field is the block's
  physical birth (S07 4.4).

### 3.9 Dirty-time logs

A **dirty-time log** (DTL) of a leaf vdev is the set of txgs whose blocks may
be missing or stale on that leaf (because it was absent, unwritable, or a
write to it failed).

| Property | Value |
|---|---|
| Where | leaf vdevs only, `DTL` key (UINT64) of the leaf's vdev nvlist in the label and MOS configuration (S05 6.3) |
| Object | a space map (S14) in the MOS; data block size 4096 in the reference implementation |
| Address space | txgs: base 0, shift 0, size 2^64 − 1 (S14 2.4) |
| Entries | allocated ranges only: each range `[t, t + n)` means txgs t … t + n − 1 are missing on this leaf |
| Empty | an existing object whose net allocated length is 0 means "nothing missing", the same as no `DTL` key |
| Rewrite | whenever the set changes, the whole object is truncated and rewritten (S14 4.8); if a new object is allocated, the `DTL` key changes and the configuration is rewritten |
| Interior vdevs | no stored DTL. The DTL of a mirror is the set of txgs missing on all its children; of raidz with parity p, txgs missing on more than p children (computed, never stored) |

The per-vdev ZAPs (S23) hold no DTL data.

### 3.10 Legacy scrub entries

Pools last scrubbed by software of pool version < 25 may hold the directory
entries listed in 3.1 (`scrub_func` is a uint64 function number; the others'
forms are not specified, S08 Q2). Rules:

- If `scrub_func` exists, the reference implementation treats the old scrub
  as in progress and starts a new scrub from the beginning at import (it
  reads `scrub_queue` only to free that object).
- All eight entries are removed in the txg in which any scan ends (5.9).
- A writer never creates them.

## 4. Constants and enumerations

### 4.1 Scan function

| Value | Function |
|---:|---|
| 0 | none |
| 1 | scrub |
| 2 | resilver |
| 3 | error scrub (only in `error_scrub` word 0) |

### 4.2 Scan state

| Value | State | Used in |
|---:|---|---|
| 0 | none | both records |
| 1 | scanning | `scan` |
| 2 | finished | both records; also the removal state (S08 4.6, S30) and raidz expansion state (S31) |
| 3 | cancelled | both records |
| 4 | error-scrubbing | `error_scrub` |

### 4.3 Flag bits

| Bit | Value | Name |
|---:|---:|---|
| 0 | 1 | visit again |
| 1 | 2 | paused |
| 2 | 4 | thorough |

### 4.4 Dedup classes (for words 14–18)

| Value | Class |
|---:|---|
| 0 | ditto (obsolete; may exist in old pools) |
| 1 | duplicate |
| 2 | unique |
| 3 | one past the last class (walk finished) |

DDT class limit written by the reference implementation at start: 1 for a
full scrub or resilver (lower bound `L` ≤ 4), 0 when `L` > 4.

### 4.5 Special bookmark values

| Block | objset | object | level | blkid |
|---|---|---|---|---|
| object-set root block of a dataset (or the MOS) | dataset object (0 for the MOS) | 0 | −1 | 0 |
| meta-dnode blocks | dataset | 0 | ≥ 0 | block id |
| user / group / project accounting objects | dataset | 2^64 − 1, 2^64 − 2, 2^64 − 3 | ≥ 0 | block id |
| spill block of object o | dataset | o | 0 | 2^64 − 2 |
| intent-log chain block | dataset of the log (word 2 of the log block's checksum seed, S17) | 0 | −2 | the block's sequence number (word 3 of the seed) |
| block written through an intent-log write record | dataset | the record's object | −2 | record offset ÷ the block's logical size |
| top-level block pointers of a dnode | dataset | object | (number of levels − 1) | index 0 … (number of block pointers − 1) |

"Dataset" is the object number of the DSL dataset whose object set is being
traversed; for a snapshot that is the snapshot's own object number.

### 4.6 Other constants

| Name | Value |
|---|---|
| scan record length | 24 words |
| error-scrub record length | 9 words |
| first txg of a pool (TXG_INITIAL in the sense of S16 5.1) | 4 |
| default DTL space-map block size | 4096 |

## 5. Algorithms

### 5.1 What `zpool status` shows, and from which fields

Stock `zpool status` combines the persistent fields with in-memory pass
statistics of the running software (5.16). After import by the reference
implementation:

| `scan` record | Printed `scan:` line |
|---|---|
| absent, or function 0 | nothing (or "none requested") |
| function 1, state 2 | `scrub repaired <word 12> in <word 8 − word 7 as [D days ]HH:MM:SS> with <word 13> errors on <ctime(word 8)>` ("thorough scrub repaired …" if flag bit 2) |
| function 1, state 3 | `scrub canceled on <ctime(word 8)>` |
| function 2, state 2 | `resilvered <word 12> in <duration> with <word 13> errors on <ctime(word 8)>` |
| function 2, state 3 | `resilver canceled on <ctime(word 8)>` |
| function 1, state 1, flag bit 1 | `scrub paused since <time of import>` and `scrub started on <ctime(word 7)>`, then progress (below) |
| function 1 or 2, state 1, not paused | the reference implementation **resumes** the scan after import (a few txgs later) and shows live progress |

Progress lines use: scanned = word 10; total = word 9; issued = (word 10 −
word 11) + bytes verified since import; total to issue = word 9 − word 11;
repaired = word 12. Negative durations print as 0.

If the `error_scrub` record has function 3 and its start time ≥ the `scan`
record's start time, the error-scrub line replaces the scrub line: state 2 →
"scrubbed <word 6> error blocks in <duration> on <end>"; state 3 → "error
scrub canceled on <end>"; state 4 → in progress or paused.

The `errors:` section is computed from the error logs (3.8): "No known data
errors" exactly when both logs are absent, 0, or empty (and the running
software has no pending in-memory errors).

The per-device READ / WRITE / CKSUM columns are **not persistent** (5.16):
after export and import they are 0.

### 5.2 Starting a scrub (writer)

In one txg `s` (the **start txg**):

1. Preconditions: no scan in state 1 and no error scrub in state 4 is
   recorded (a paused scrub is resumed instead, 5.8); the pool is writable.
2. Write the `scan` record:

   | Word | Value |
   |---|---|
   | function | 1 |
   | state | 1 |
   | queue object | a newly created, empty scan queue (3.5), allocated in txg `s` |
   | `L` | 0 for a full scrub; `last_scrubbed_txg` for "from last scrubbed txg"; the txg chosen from the txg time database (S08 4.10, greatest txg whose time ≤ the requested start date) for a date-ranged scrub |
   | `U` | `s`, except for a date-ranged scrub with an end date: the least txg whose time ≥ the end date |
   | current bounds | 0, 0 (they are set when traversal begins) |
   | start time | now |
   | end time | 0 |
   | bytes to examine | 5.7 |
   | examined, skipped, repaired, errors | 0 |
   | DDT class limit | 4.4 |
   | DDT position, resume bookmark | 0 |
   | flags | 0, or 4 for a thorough scrub |

3. If any leaf vdev's DTL (3.9) is non-empty at this moment, the reference
   implementation replaces `L` and `U` by `m − 1` and `M + 1`, where `m` is
   the smallest and `M` the largest txg in any leaf's DTL (the scrub then
   covers only the txgs some device lacks, like a resilver). A writer that
   does not handle DTLs should not start a scrub on such a pool (5.13).
4. Write the `error_scrub` record as zeros (3.6).
5. Append the history record of 5.15.
6. Optional (reference behaviour): rewrite the configuration in all labels
   in txg `s` (S06 6.1). The configuration content does not change.

A resilver is started the same way with function 2; its range is always
taken from the DTLs (step 3), and when it starts it also zeroes every
existing `org.openzfs:vdev_rebuild` record that is not active (S23).

### 5.3 What is traversed

The traversal visits, in this order:

1. **Dedup phase** (only if the pool has dedup tables, S25): the entries of
   the dedup tables of classes ≤ the DDT class limit; each entry's stored
   block (with its DVAs) is verified once (5.5.8).
2. **MOS**: the tree below the MOS root block pointer of the current
   uberblock (S06), with current bounds = (`L`, `U`). This reaches every MOS
   object: object directory, DSL records, space maps, bpobjs, ZAPs, error
   logs, the history, dedup and clone tables, etc.
3. **Datasets**, starting with the `$ORIGIN` snapshot (S18 4.4; for pool
   versions < 11, with the oldest snapshot of every dataset), then following
   the snapshot chain: after a dataset `X` is traversed, enqueue
   - `X`'s next snapshot (if `X` is a snapshot with one), with lower bound =
     `X`'s creation txg;
   - each clone of `X` (the next-clones ZAP of `X`, S18 3.3), with lower
     bound = `X`'s creation txg.
   This reaches every snapshot, head dataset and clone exactly once. A
   dataset is traversed with current lower bound = max(`L`, its queue value
   or, if 0, its previous-snapshot txg) and current upper bound = `U` for a
   head and min(`U`, creation txg) for a snapshot.
4. **Intent logs** of head datasets (not snapshots, not `$ORIGIN`): only if
   the log header's claim txg (S17) is non-zero; then every log chain block
   with logical birth > current lower bound, and every block referenced by a
   write record with birth ≥ claim txg.

Within one object set, traversal starts at the object-set root block and
descends: meta-dnode, every dnode's block pointers and spill block pointer,
and the accounting objects (always visited, never skipped, never used as a
resume point). For every block pointer met:

- hole or redacted: nothing;
- logical birth ≤ current lower bound: neither the block nor anything below
  it is visited (it was visited through an older snapshot);
- otherwise, if the block is an indirect, dnode or object-set block, it is
  read (verified as an ordinary read, which also self-heals, 5.6) and its
  children are visited; if it cannot be read, the errors count (word 13) is
  incremented, the block is logged (3.8) and its subtree is skipped;
- then, unless the block was already verified in the dedup phase (its dedup
  entry has class ≤ the class limit) or its physical birth > current upper
  bound, the block is passed to verification (5.4, 5.5).

Not traversed: blocks referenced only by `free_bpobj`, the background
destroy tree, deleted-clone livelists, the obsolete bpobj, `sync_bplist`
(S16, S19, S30), and blocks freed since a checkpoint (S32). Labels and
uberblocks are not verified by a scan. Blocks shared by block cloning (S26)
may be verified once per reference.

### 5.4 The txg filter

A block passed to verification is verified only if it is **in range**:
`L < p < U`, with `p` its physical birth. Otherwise it is only counted as
examined and skipped (5.7).

Consequences:

- Embedded block pointers (S07 2.6) have no DVA and no physical birth; they
  are never read. Their payload was verified with the block containing them.
- Blocks written in or after the start txg `s` are not verified (their
  checksums were computed when they were written).
- For a resilver, a block in range is read only if at least one of its DVAs
  touches a leaf whose DTL contains `p` and whose resilver is not deferred
  (5.14); DVAs on indirect vdevs and gang DVAs always qualify. For a scrub,
  every in-range block is read.

### 5.5 Verifying a block

A verification read reads **every copy** and compares each against the
checksum, then repairs (5.6). Precisely:

#### 5.5.1 DVAs

Every DVA of the block pointer (1 to 3, S07) is read and verified
independently: the contents read at that DVA must pass the block pointer's
checksum (S02; for a gang leader see 5.5.5). The block is **good** if at
least one DVA yields good contents. DVAs on vdevs that cannot be opened are
skipped (counted as failed copies only for the purpose of repair).

#### 5.5.2 Single device and file top-level vdevs

The `psize` bytes (rounded up to the allocation unit) at the DVA offset are
read from the leaf (S05 2.3: leaf offset + 4 MiB).

#### 5.5.3 Mirror (and `replacing`, `spare`) vertices

Every child that can be opened is read (children not opened, 6.3 of S05,
are skipped). Children whose DTL contains `p` are read too during a scrub.
Each child's copy is verified against the checksum on its own. If the
vertex is a child of a raidz vdev (so no checksum applies to a single
column), the copies are compared byte for byte instead; any difference marks
the column as damaged for the raidz level (5.5.4), which then rewrites it.

#### 5.5.4 raidz

For each DVA on a raidz vdev:

1. Compute the column layout from the DVA offset and `psize` (S21 4). Read
   **every column with non-zero size**, data and parity, from every child
   that can be opened. Skip sectors (S21 4.5) are not read and not verified.
2. Concatenate the data columns (S21 4.4) and verify the checksum.
3. If a column could not be read, or the checksum fails, reconstruct
   (S21 7), trying combinations of up to p columns when the damaged ones are
   unknown (S21 7.7). The DVA's copy is good if some reconstruction passes
   the checksum.
4. **Parity verification.** Let `k` be the number of parity columns used by
   the reconstruction (0 if none was needed). If fewer than `p` parity
   columns were consumed, regenerate all parity columns from the verified
   data (S21 6) and compare each parity column that was read successfully;
   each mismatch is a damaged column. (So a scrub detects a bad parity sector
   even when all data columns are intact.)
5. Damaged columns: those that could not be read, those identified by
   reconstruction, those whose parity mismatched, and those forced by 5.5.3.

Columns on children whose DTL contains `p` are not read (treated as missing
and reconstructed); during a scrub they are rewritten only if the DVA has
some other damaged column, during a resilver always.

#### 5.5.5 Gang blocks

For a gang leader (S07 4.8):

- the gang header is read at **every** DVA of the leader and each copy is
  verified with the gang-header embedded checksum (S02 6.4; the verifier
  always uses DVA[0]'s address and the leader's physical birth);
- every member block pointer of the header is verified as a block in its own
  right (all its DVAs; recursively for nested gangs);
- the reassembled data is verified against the leader's checksum as for an
  ordinary gang read.

Gang leaders and their members are verified with the leader, whatever the
members' own physical births.

#### 5.5.6 Intent-log blocks

Intent-log chain blocks are verified like other blocks, but a checksum
failure on them is not an error (the end of a log chain normally fails); it
is neither counted (word 13) nor logged.

#### 5.5.7 Thorough scrub

With flag bit 2, each good copy is additionally decompressed (S04) and, for
encrypted datasets whose keys are available, decrypted and authenticated
(S28); a failure counts as a damaged copy. Without keys the block counts as
good once its checksum passes.

#### 5.5.8 Dedup phase

Each dedup entry of class ≤ the limit describes stored copies (DVAs, birth)
of a block; each such stored block is verified as in 5.5.1–5.5.7. During the
traversal, block pointers with the dedup bit (S07) whose entry is in a class
≤ the limit are not verified again. A pool without dedup tables has an empty
dedup phase.

### 5.6 Repair (self-healing)

A repair is an **in-place overwrite** of an allocated location with the
exact bytes the block pointer describes. It is an exception to the
copy-on-write rule (S16 5.3), allowed because the location already belongs
to the block and the written contents have the checksum stored in the block
pointer. Rules:

1. Repair only if the pool is writable and the block has at least one good
   copy. Never write data that did not pass the checksum (or, for 5.5.3 under
   raidz, data that raidz did not verify).
2. **Mirror children**: each child whose read failed or whose copy failed
   verification is written with a good copy, at the same offset, full length
   of the I/O. Children that verified are not rewritten. A child that could
   not be opened cannot be written (the reference implementation attempts it
   and the attempt fails).
3. **raidz columns**: each damaged column (5.5.4 step 5) is written with its
   correct contents (reconstructed data, or regenerated parity) at the
   column's offset on its child. Undamaged columns are not rewritten. Skip
   sectors are not written.
4. **DVA copies**: a DVA whose copy failed while another DVA was good is
   rewritten with the good contents, through its top-level vdev: on a mirror
   all children are written; on raidz the full column layout for that DVA's
   offset and `psize` is written, with parity regenerated (S21 6).
5. **Gang headers**: a bad header copy is rewritten at its DVA with the bytes
   of a good copy (all copies are byte-identical, since the verifier uses
   DVA[0]).
6. Repairs are not tied to a txg: they may be issued at any time while the
   location is still allocated to the block, i.e. before the block can be
   freed and its space reused (S16 5.5.2). A writer that frees blocks while a
   repair is outstanding must order the repair before reuse.
7. A failed repair write does not make the block unrecoverable (a good copy
   exists). The reference implementation then adds `[p, p + 1)` to that
   leaf's DTL (3.9) in the current txg, which causes a later resilver. A
   writer may instead record nothing; the next scrub finds the copy again.

Blocks with no good copy are **unrecoverable**: count them (word 13) and add
them to the error log (3.8). Nothing is written.

The same repair rules apply to ordinary (non-scan) reads that find a damaged
copy, except that ordinary reads read only as many copies as needed.

### 5.7 Counters

| Word | Updated as follows (reference definitions) |
|---|---|
| 9 bytes to examine | at start: the sum, over all top-level vdevs **except log vdevs**, of allocated bytes (the net `alloc` of their space maps after log replay, S14 4.4, S15). Not updated later. |
| 10 bytes examined | for each block passed to verification: + asize of each DVA (S07 4.1) if in range; + the block pointer's total asize (sum over DVAs) if out of range. Embedded block pointers add 0. |
| 11 bytes skipped | + the block pointer's total asize for each block passed to verification but not verified (out of range, or a resilver that needs no I/O for it). Embedded: 0. |
| 12 bytes repaired | + the length of every successful repair write to a leaf device (5.6), in bytes |
| 13 errors | + 1 per block found unrecoverable by verification (5.6), per metadata block that could not be read during traversal, per block pointer failing the validity checks of S07 4.10, and per dnode with an invalid bonus length (S10). Intent-log checksum failures excluded (5.5.6). |

Derived (not stored): bytes verified = word 10 − word 11. The reference
implementation, after import, sets its "issued" display counter to that
value (or 0 if word 11 > word 10).

Counters are only meaningful for display; no reader uses them to decide
correctness.

### 5.8 Recording progress, pausing, resuming, export

**Progress records.** While a scan runs, the writer rewrites the `scan`
record (and the queue object) from time to time; the reference implementation
does so in each txg in which it made progress and all verification reads
issued before have completed. Every recorded state must be a valid **resume
point**:

- every block that precedes the resume point in traversal order has been
  verified (and repaired) or deliberately skipped, and the counters include
  it;
- the queue (3.5) lists exactly the datasets still to traverse besides the
  one named by the resume bookmark;
- the current bounds (words 5, 6) are those of the dataset named by the
  resume bookmark.

Valid resume points a writer can produce:

| Form | Resume bookmark | Queue | Current bounds | Notes |
|---|---|---|---|---|
| **restart** | 0 | empty | 0, 0 | always valid. Set words 10 and 11 to 0 (repaired and errors may be kept); DDT position 0. Software that resumes repeats the whole traversal. |
| **dataset boundary** | (X, 0, 0, 0) | the remaining datasets with their lower bounds | bounds of X (5.3 step 3) | X is traversed from its start on resume. Valid only after the dedup phase is complete (DDT position class > limit) and the MOS has been traversed. |
| **all traversed** | (2^64 − 1, 0, 0, 0) | empty | any | everything traversed and verified; the next step is completion (5.9) |
| inside a dataset | (X, object, 0, blkid) | as above | bounds of X | reference order not specified here (Q3); a writer should not produce it |

**Pause** (scrub only): in txg `t`, set flag bit 1 and write the record
(a valid resume point). No history record. Stock `zpool status` after import
shows "paused since" the import time.

**Resume**: clear bit 1 in txg `t'`; traversal continues from the resume
point. Starting a scrub when a paused scrub exists resumes it (a thorough
request resumes only a thorough scrub; flags other than thorough are
refused).

**Export or crash with a running scan.** The newest committed record is the
resume point; software that imports the pool resumes the scan automatically
unless it is paused. A writer that cannot guarantee a valid resume point at
export must write the restart form, pause it, or cancel it (5.10).

### 5.9 Completing a scan (writer)

When the traversal is complete (resume bookmark = all traversed, queue empty)
and every verification and repair write has finished, in one txg `e`:

1. `scan` record: state = 2, end time = now, resume bookmark objset =
   2^64 − 1 (others 0), DDT position class 3 (or whatever the walk left),
   flag bit 1 cleared, queue object = 0. Counters final.
2. Free the scan queue object (if any) in txg `e`.
3. If function = 1: write `last_scrubbed_txg` = `U`.
4. Remove the legacy entries (3.10) if present.
5. **Rotate the error logs** (5.12) in txg `e`.
6. If feature `resilver_defer` is active: decrement its refcount to 0 and
   remove every `com.datto:resilver_defer` key from the MOS configuration
   (5.14), rewriting the configuration in txg `e`.
7. Append the history record "scan done" (5.15).
8. DTLs: see 5.13. A scrub of a pool whose leaf DTLs are all empty, with no
   failed repair write, changes no DTL.

The reference implementation additionally, in txg `e`, rewrites the DTL
space map of every concrete leaf (creating empty ones where no `DTL` key
exists, which adds the key and rewrites the configuration), and removes the
`resilver_txg` / `rebuild_txg` key of leaves whose DTL became empty. A writer
need not; readers accept both.

### 5.10 Cancelling a scan

In one txg: state = 3, end time = now, flag bit 1 cleared, queue object freed
and set to 0, legacy entries removed, **error logs rotated** (5.12 — the
reference implementation rotates on cancel too, so entries of the old last
log that the partial scan did not see again are dropped), feature
`resilver_defer` handled as in 5.9 step 6, history record "scan cancelled".
`last_scrubbed_txg` is not changed. DTLs are not changed except as in 5.13
(the reference implementation rewrites them unchanged).

A resilver cannot be cancelled or paused through the normal command; it may
be restarted (history "scan aborted, restarting", followed by a new start in
the same txg).

### 5.11 DSL changes while a scan is recorded as running

If the writer creates or destroys snapshots, destroys datasets, or promotes
clones while a scan is in state 1 (running or paused), it must keep the
resume point valid, in the same txg as the DSL change:

| Change | Update |
|---|---|
| snapshot of head H taken (new snapshot S becomes H's previous snapshot) | if the resume bookmark's objset = H, set it to S; if H is in the queue with value v, replace that entry by (S, v) |
| snapshot S destroyed | if the resume bookmark's objset = S, set it to S's next snapshot and set flag bit 0; if S is in the queue with value v, replace that entry by (S's next snapshot, v) |
| head or clone dataset destroyed | if the resume bookmark's objset = it, set the bookmark to (2^64 − 1, 0, 0, 0); remove it from the queue |
| clone promotion / swap of datasets A and B | swap A and B in the resume bookmark objset and in the queue (S18 Q9) |

A writer that does not want to implement this table cancels or restarts
(restart form of 5.8) the scan before such a change.

### 5.12 Error-log maintenance

Error-log contents and layouts: S08 3.7. Per txg, a writer that logs errors:

1. Adds new entries to the appropriate log (3.8), creating the log objects
   (type 28) when needed, and writes both directory entries `errlog_last` and
   `errlog_scrub` (value 0 if the log does not exist) in the same txg.
2. **Rotation** (scan completed or cancelled, error scrub completed or
   cancelled), in the scan's ending txg:
   - free the last log (with `head_errlog`: the top-level ZAP and every
     per-dataset ZAP it names);
   - the scrub log becomes the last log; the scrub-log entry becomes 0;
   - errors found in that txg but not yet written go into the new last log;
   - write `errlog_last` and `errlog_scrub`.
   So after a clean full scrub, `errlog_last` = 0 if the scrub found no
   errors, and `errlog_scrub` = 0.
3. A writer that never logged an error and never ended a scan writes neither
   entry.

The reference implementation also removes entries of blocks healed by a
corrective receive (S24) from both logs; a scan never removes individual
entries.

### 5.13 Dirty-time logs and scans

What a scan writer must do with DTLs:

1. **All leaf DTLs empty or absent, no failed repair write**: nothing. The
   writer need not create, rewrite or delete any DTL object, any `DTL` key,
   or any `resilver_txg` / `rebuild_txg` key.
2. **Some leaf DTL non-empty at start**: the reference implementation
   narrows the scan range (5.2 step 3) and, when the scan completes, if the
   leaf was present and writable for the whole scan, the scan had no errors
   (or started in this session), the leaf's resilver is not deferred, and its
   DTL's largest txg ≤ `U`, replaces the leaf's DTL by its part ≥ `U` plus
   the txgs of failed repair writes on that leaf (5.6 rule 7). A writer that
   does not implement resilvering must leave every DTL unchanged and should
   not start a scrub (stock software will resilver on import, S05 6.3).
3. **Repair write failures**: rule 7 of 5.6.

DTLs are read by the reference implementation at import; a leaf with a
non-empty DTL that is writable causes a resilver to be started.

### 5.14 Resilver deferral

Feature `resilver_defer` (S03 10.4.16). When a new leaf needs a resilver
while a resilver is running, the reference implementation defers it:

- the leaf's vdev nvlist in the **MOS** configuration gets the BOOLEAN key
  `com.datto:resilver_defer` (S05 6.6); labels never carry it;
- the feature's refcount is set to 1 (it is incremented once, not once per
  leaf);
- while deferred, the running resilver does not repair that leaf, and its
  DTL is not trimmed at completion.

When any scan (scrub or resilver) completes or is cancelled, and the feature
is active: refcount → 0, all `com.datto:resilver_defer` keys removed, and if
some writable leaf still has a non-empty DTL, a new resilver is started
(history "starting deferred resilver"). A writer that does not resilver must
keep the keys and the refcount unchanged (S03 10.4.16) unless it ends a scan,
in which case it may clear them as above and leave the resilver to the next
importing software.

### 5.15 History records

Internal records (S08 3.6: keys `internal_name`, `history internal str`,
`history txg`, `history time`, `history hostname`) written by the reference
implementation, in the txg of the event:

| Event | `internal_name` | `history internal str` |
|---|---|---|
| scrub or resilver started | `scan setup` | `func=<function> mintxg=<L> maxtxg=<U>` |
| scan completed | `scan done` | `errors=<n>` |
| scan cancelled | `scan cancelled` | `errors=<n>` |
| resilver restarted | `scan aborted, restarting` | `errors=<n>` |
| deferred resilver started at scan end | `starting deferred resilver` | `errors=<n>` |
| error scrub started | `error scrub setup` | `func=3 mintxg=0 maxtxg=<txg>` |
| error scrub completed | `error scrub done` | `errors=<n>` |
| error scrub cancelled | `error scrub canceled` | `errors=<n>` |

Numbers are decimal. `<n>` is an approximate count of error-log entries
(both logs plus unwritten ones). Pause and resume write no internal record.

The stock command additionally writes an ioctl record (`ioctl` = `scrub`,
`in_nvl` with the request) and a command record (`history command` =
the command line, e.g. `zpool scrub tank`). All three are informational;
readers never interpret history text. A writer should write at least the
internal records.

### 5.16 Persistent versus in-memory statistics

| Statistic | Persistent? | Where |
|---|---|---|
| function, state, bounds, times, to examine, examined, skipped, repaired, errors, flags | yes | `scan` (3.2) |
| error-scrub function, state, times, counters, paused | yes | `error_scrub` (3.6) |
| last completed scrub's upper bound | yes | `last_scrubbed_txg` |
| list of unrecoverable blocks | yes | error logs |
| txgs missing per leaf | yes | DTLs |
| per-pass bytes examined/issued, pass start time, pause time, time spent paused, bytes issued in this session | **no** | software memory; reset at import |
| "paused since" time | **no** | set to the import time for a paused scrub |
| per-vdev read, write and checksum error counts (READ/WRITE/CKSUM columns), slow I/O counts | **no** | reset at import and by `zpool clear` (S23) |
| per-vdev bytes repaired by the scan, bytes self-healed, I/O counts and latency histograms | **no** | |
| block statistics collected during a scan | **no** | |

## 6. Invariants and ordering rules

- `scan` has exactly 24 words; `error_scrub` exactly 9.
- State 1 ⇔ the queue object is non-zero and names a scan-queue ZAP
  (reference writers); states 0, 2, 3 ⇒ queue object 0 and end time ≠ 0 for
  2 and 3.
- Flag bit 1 set ⇒ function 1 and state 1.
- At most one of {`scan` state 1, `error_scrub` state 4} at a time.
- `L` ≤ `U`; `U` = the start txg for a full scrub that was not narrowed to
  a DTL range (5.2 step 3).
- The resume point recorded at every commit is valid (5.8).
- Completion, error-log rotation, `last_scrubbed_txg`, queue freeing and the
  history record of an ending scan are all in the same txg.
- Repair writes are only to locations allocated to the block being repaired
  and only with verified contents (5.6).
- A scan never changes block pointers, births, DSL accounting or space maps
  (apart from freeing its queue object and error-log objects).

## 7. Examples

To be filled from golden reference pools: the `scan` value after a clean
full scrub of a small mirror pool, after a scrub that repaired a corrupted
mirror child, after a paused scrub, and the error-log objects after a scrub
that found one unrecoverable block (classic and `head_errlog` layouts), each
with pool image and offsets.

## 8. Open questions

| # | Question | Status |
|---|---|---|
| Q1 | S16 5.3 lists the regions a writer overwrites in place; self-healing repair writes (5.6) should be added there as an exception. | open (S16 revision) |
| Q2 | Is the reference implementation's narrowing of a scrub to the DTL range (5.2 step 3) visible to users only through `scan` words 3–4? Confirm on a golden pool with an outage that the displayed "repaired" amount and the finished state are as for a full scrub. | open |
| Q3 | Resume bookmarks inside a dataset (level-0 bookmarks): the comparison order of bookmarks against traversal position (which depends on dnode sizes and indirection) is not specified. Needed only if userzfs wants finer resume points than dataset boundaries. | open |
| Q4 | Dedup phase (5.5.8): the dedup-table walk order and position encoding belong to S25. Until S25 exists, a writer must not leave a dataset-boundary or finer resume point in a pool that has dedup tables (use the restart form, or complete or cancel the scan). | open (S25) |
| Q5 | Is it acceptable for libuserzfs to skip recording failed repair writes in DTLs (5.6 rule 7)? Format-wise yes; the consequence is that stock software does not start a resilver for that copy. Design decision. | open (design) |
| Q6 | The 25-word `scan` signature (3.2): only the reference implementation's errata handling is described. Should libuserzfs refuse read-write import of such a pool? | open (design) |
| Q7 | Time fields: confirm on a golden pool that the start and end times are wall-clock seconds and that `zpool status` prints the duration as end − start even when the scrub was paused in between (paused time included). | open |
| Q8 | Blocks referenced by bookmarks' redaction lists, or by pending background-destroy structures, are not verified (5.3). Confirm no other reference-implementation traversal (for example `zpool scrub -e`) covers them. | open |

## 9. Revision history

| Revision | Date | Change |
|---:|---|---|
| 1 | 2026-12-01 | initial draft |
