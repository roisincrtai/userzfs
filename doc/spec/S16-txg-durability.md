# S16 — Txg and durability rules

| | |
|---|---|
| Revision | 1 |
| Status | draft |
| Needed by | M3 |

## 1. Scope

A **txg** (transaction group) is the unit in which a pool changes on disk:
every change belongs to exactly one txg, and a txg becomes durable all at once
when its uberblock is written. This document covers the rules a writer must
follow so that every txg it commits, and every crash in between, leaves a pool
that current readers and writers accept:

- txg numbering: the first txg of a new pool, how txgs advance, and what an
  empty txg writes;
- the copy-on-write rule and its exceptions;
- birth txgs of the block pointers written in a txg;
- freeing: the deferred-free window and where frees that cannot be applied at
  once are recorded;
- sync passes and convergence, as far as they constrain what is on disk;
- the write and flush ordering of a txg commit and why it is crash-consistent;
- the **bpobj** (block-pointer object) format and its uses (`sync_bplist`,
  `free_bpobj`, `empty_bpobj`);
- the space-accounting equations a writer must keep in DSL records when blocks
  are born and freed.

Left to other documents:

- label and uberblock layout, the uberblock ring and the label/uberblock write
  steps of a commit: S05, S06 (this document refers to S06 §6.1 for them);
- block pointer fields, logical/physical/allocation birth definitions: S07;
- the MOS object directory entries that name bpobjs: S08;
- DSL directory and dataset records and their fields: S18;
- metaslabs, allocation classes and the deflation ratio: S13; space maps and
  their histograms: S14; log space maps: S15;
- intent log: S17;
- deadlists, livelists and background destroy (which use bpobjs): S19;
- block cloning and dedup reference counting: S25, S26; device removal and the
  obsolete bpobj: S30.

## 2. Conventions

- Integers are unsigned 64-bit unless stated otherwise. Byte order is that of
  the containing block (S07 2.1, S10).
- **Committed txg**: a txg whose uberblock is durable on at least one device
  (S06 §6.1 step 4). The **newest committed txg** is the txg of the uberblock a
  reader selects (S06 §5.5).
- **Syncing a txg**: the work a writer does to make txg `t` durable: writing
  all blocks changed in `t`, then the commit sequence (§5.7).
- **Allocation birth** of a block pointer: as in S07 4.4 (the physical birth if
  the rewrite flag R = 1, else the logical birth; the logical birth for
  embedded block pointers).
- For a non-hole, non-redacted block pointer `b`, three sizes are used for
  accounting (§5.9):
  - **U(b)**, the charged allocated size ("used" bytes);
  - **C(b)**, the physical size ("compressed" bytes);
  - **X(b)**, the logical size counted as "uncompressed" bytes.
- "Object" means a MOS object number; 0 means none.

## 3. Structures

### 3.1 bpobj object

A **bpobj** is a MOS object that holds an append-only list of block pointers
plus space totals, and optionally a list of other bpobjs (**sub-bpobjs**)
whose contents logically belong to it.

| Property | Value |
|---|---|
| Object type | 5 (bpobj); byteswap class uint64 (S10) |
| Bonus type | 6 (bpobj header) |
| Bonus length | 16, 32, 48 or 56 bytes (header versions below) |
| Data | array of 128-byte entries (3.2) |
| Data block size | fixed at creation: 16384 for `sync_bplist`, 131072 for all other bpobjs written by current software |
| Indirect block shift | 17 (writer default; readers use the dnode value) |

**Header (bonus buffer)**, 64-bit words in the byte order of the dnode block:

| Offset | Size | Field | Meaning | Present when bonus length ≥ |
|---:|---:|---|---|---:|
| 0 | 8 | entries | number of entries in the data array (`n`) | 16 |
| 8 | 8 | bytes | Σ U over the entries, plus `bytes` of every sub-bpobj (5.8.4); signed contributions, see 3.2 | 16 |
| 16 | 8 | comp | Σ C, same rule | 32 |
| 24 | 8 | uncomp | Σ X, same rule | 32 |
| 32 | 8 | sub-object list | object of the sub-object list (3.3); 0 = none | 48 |
| 40 | 8 | sub-object count | number of valid entries in the sub-object list (`m`) | 48 |
| 48 | 8 | freed entries | number of entries whose freed flag is set (livelists only, S19) | 56 |

**Header versions** (the version is identified only by the bonus length):

| Bonus length | Name here | Fields | Written by a writer when |
|---:|---|---|---|
| 16 | v0 | entries, bytes | pool version 1–2 |
| 32 | v1 | + comp, uncomp | pool version 3–25 |
| 48 | v2 | + sub-object list, sub-object count | pool version ≥ 26 (including 5000) and feature `livelist` not active when the bpobj is created |
| 56 | v3 | + freed entries | feature `livelist` active when the bpobj is created |

A writer never changes the bonus length of an existing bpobj. Absent fields
read as 0, with this exception: a reader of a v0 bpobj that needs comp and
uncomp computes them by summing C and X over the entries.

Sub-bpobjs require a v2 or v3 header. A bpobj with a v0 or v1 header never has
sub-bpobjs.

### 3.2 bpobj entry

Entry `i` (0 ≤ i < n) occupies data bytes `[128·i, 128·i + 128)`. It is a
block pointer (S07) stored with these changes:

| Part | Stored value |
|---|---|
| fill word (word 11) | 0, except bit 0 = **freed flag** (1 only in livelist entries, S19). In encrypted block pointers the IV2 half of the word is therefore also 0. |
| checksum words (12–15) | the block's checksum if the dedup bit D = 1; **otherwise 0** (the MAC of crypt forms is also lost) |
| embedded block pointer | only word 6 (property word) and word 10 (logical birth) are kept; all payload words are 0 (the fill bit rule still applies to word 11) |
| all other words | as in the block pointer that was listed (DVAs, properties, rewrite flag, both births) |

Consequences:

- An entry is an accounting and freeing record, not a readable block pointer:
  its checksum is usually absent. A reader must never read data through an
  entry.
- An entry carries everything needed to free the block (DVAs, gang bits, the
  dedup bit and checksum for dedup lookups, births) and to compute U, C and X.
- Holes are never listed.
- The **sign** of an entry is +1, or −1 if its freed flag is set. Every total
  in the header adds the entry's sizes times its sign. Entries with the freed
  flag occur only in livelists (S19); every other bpobj has `freed entries` = 0.

Data bytes at and beyond offset `128·n` are not part of the list. They may be
holes, zeros or stale entries; readers ignore them.

### 3.3 Sub-object list

| Property | Value |
|---|---|
| Object type | 53 (bpobj subobj); byteswap class uint64 |
| Bonus | none |
| Data block size | 131072 |
| Data | array of uint64 object numbers of sub-bpobjs; entry `j` at byte `8·j`, valid for 0 ≤ j < m |

- Each listed object is itself a bpobj (type 5), which may have its own
  sub-bpobjs. The structure is a tree; no bpobj is listed twice and no bpobj
  lists an ancestor.
- The shared empty bpobj (3.4) is never listed as a sub-bpobj.
- The sub-object list field may be non-zero while the sub-object count is 0
  (an emptied list that was not freed). Readers use the count only.

### 3.4 bpobjs in a pool

| Instance | Named by | Created | Contents | Charged to |
|---|---|---|---|---|
| `sync_bplist` | object directory (S08) | at pool creation; block size 16384, compression off (per-object compression field = off, S10) | blocks freed in sync passes ≥ 2 of a txg that could not be freed in that txg (§5.5.3); entries only, never sub-bpobjs, never freed flags | nothing (their space was already removed from all DSL records) |
| `free_bpobj` | object directory (S08) | at pool creation (version ≥ 26) | blocks freed by dataset destroys (sub-bpobjs moved from deadlists, S19) and blocks freed from head datasets that need extra work to free (§5.9.4) | the `$FREE` DSL directory (S18 §4.4) |
| `empty_bpobj` | object directory (S08), present only while feature `empty_bpobj` is active | when the feature becomes active (3.5) | always empty | nothing |
| deadlist and livelist entries | deadlist ZAPs (S19) | per snapshot / clone | blocks born before and killed after a snapshot; livelist allocations and frees | S19 |
| obsolete bpobj | `com.delphix:obsolete_bpobj` (S08) | with feature `obsolete_counts` | S30 | S30 |

### 3.5 Shared empty bpobj (feature `empty_bpobj`)

- When feature `empty_bpobj` (S03) is enabled, a writer that needs a new,
  empty bpobj for a deadlist entry (S19) may instead reference one shared
  empty bpobj.
- The shared object is created (type 5, data block size 131072, header
  version by 3.1) in the txg in which the feature's refcount goes from 0 to 1,
  and the directory entry `empty_bpobj` is added in the same txg.
- The feature refcount equals the number of references to the shared object
  from deadlist entries. Each new reference adds 1; each removed reference
  (the entry is deleted, or merged into another bpobj) subtracts 1.
- When the refcount returns to 0, the shared object is freed and the
  directory entry removed, in the same txg.
- The shared object always has entries = 0, all totals 0 and no sub-bpobjs.
  Nothing is ever appended to it. Merging it into another bpobj (5.8.2) only
  decrements the refcount.

## 4. Constants

| Name | Value |
|---|---|
| first txg of a new pool | 4 |
| creation txg recorded for datasets created in the first txg | 1 (S18) |
| txg value meaning "none" or "unknown" | 0 |
| deferred-free window D | 2 txgs (§5.5.2) |
| safe rewind distance | D = 2 txgs before the newest committed txg (§5.5.2) |
| bpobj entry size | 128 bytes |
| bpobj header sizes | 16, 32, 48, 56 bytes |
| `sync_bplist` data block size | 16384 |
| other bpobj and sub-object list data block size | 131072 |
| first sync pass in which the reference writer rewrites in place | 2 |
| first sync pass in which the reference writer defers frees to `sync_bplist` | 2 (only while `log_spacemap` is not active) |
| first sync pass in which the reference writer stops compressing rewritten blocks | 8 |
| deflation scale (§5.9.1) | 2^17 bytes, ratio unit 512 |

The three pass numbers are the reference writer's policy, not format
constants. The format requires only the rules of §5.6.

## 5. Algorithms

### 5.1 Txg numbering

- Txg numbers are unsigned 64-bit and strictly increasing over the life of a
  pool. Every txg a writer opens gets the previous number plus 1, whether or
  not it changes anything.
- **New pool.** The first txg is 4. Everything created by pool creation is
  written in txg 4: the first uberblock written to every device has txg 4,
  and the first label configurations have `txg` 4 (S05, S06). Labels written
  while a device is being added carry `txg` 0 and `create_txg` = the txg in
  which the device was added (4 for devices of a new pool, S05 5.3).
- Txgs 1–3 are never synced. The value 1 is used as the creation txg of
  `$ORIGIN@$ORIGIN` and of every dataset created in txg 4 (S18), so that it is
  below the birth of every block in the pool.
- **Opening an existing pool for writing.** The first txg a writer syncs is
  (txg of the selected uberblock) + 1. If newer uberblocks exist on disk than
  the one selected (rewind), the first txg is (largest uberblock txg found on
  any device) + 1 (S06 §5.6).
- **Rewind to a checkpoint**: S06 2.4.

### 5.2 What a txg writes

A txg `t` is **empty** if, at the end of its first sync pass, nothing was
written to the MOS: the MOS root block pointer still has logical birth < `t`
and no MOS object is dirty. Then:

- no block is written in `t`, and frees waiting in `sync_bplist` are not
  processed in `t` (§5.5.3);
- if the configuration is unchanged and multihost is off, nothing at all is
  written: no uberblock, no label (S06 §6.1);
- if multihost is on, an uberblock with txg `t` is written whose `root_bp` is
  the previous MOS root (logical birth < `t`).

Consequences visible on disk:

- The txgs of the uberblocks in a ring increase but may skip numbers. An
  empty txg leaves its ring slot (S06 3.3) with whatever it held.
- For every uberblock, `root_bp` logical birth ≤ uberblock `txg`; equality
  holds exactly when the MOS was rewritten in that txg.
- Any change to any dataset changes its DSL dataset record (S18) or another
  MOS object, so a non-empty txg always rewrites the MOS root and writes an
  uberblock.

### 5.3 Copy-on-write rule

Let `t` be the txg being synced and `c` the newest committed txg.

1. A writer never overwrites, in place, any byte of a block that is reachable
   from the uberblock of `c` or of any earlier txg still selectable within the
   rewind window (§5.5.2), from any snapshot, or from any list of §3.4
   (`sync_bplist`, `free_bpobj`, deadlists, …). Changing such a block means
   writing a new block at newly allocated space and updating its parent block
   pointer, which in turn is changed the same way, up to the object-set root,
   the DSL dataset record in the MOS, and the MOS root.
2. The only regions a writer overwrites in place are:
   - the nvlist area of labels (S05 3.3) and the boot-environment block;
   - uberblock ring slots (S06 3), never the slot holding the newest committed
     uberblock (S06 6.3);
   - space it allocated in txg `t` itself, before the uberblock of `t` is
     written (§5.6);
   - space freed long enough ago to be reallocated (§5.5.2);
   - regions defined by other documents (raidz expansion scratch area, S31;
     multihost slot, S06 3.4; cache devices, S27).
3. Space allocated in txg `t` is always recorded as allocated in the space maps
   (S14) or log space map (S15) written in the same txg `t`.

### 5.4 Birth txgs of blocks written in txg `t`

For every block pointer a writer stores while syncing txg `t`:

| Case | Logical birth | Physical birth (word 9) | Rewrite flag R |
|---|---|---|---|
| new block (data or metadata) written in `t` | `t` | 0 (= logical) | 0 |
| every indirect block, dnode block, object-set root and MOS block rewritten because a descendant changed | `t` | 0 | 0 |
| embedded block pointer created in `t` | `t` | (no field) | (no field) |
| hole created by a free in `t` with `hole_birth` active (S07 4.6) | `t` | 0 | 0 |
| dedup hit (S25) | `t` | birth of the dedup-table copy (≤ `t`); stored as 0 if equal to `t` | 0 |
| block clone (S26) | `t` | physical birth of the source | 0 |
| unchanged contents detected by the writer ("no-op write"): the block pointer is kept as it was | unchanged (< `t`) | unchanged | unchanged |
| physical rewrite (feature `physical_rewrite`) | unchanged | `t` | 1 |
| block remapped after device removal | S30 | S30 | S30 |
| block rewritten in place in a later pass of `t` (§5.6) | unchanged (= `t`) | unchanged | unchanged |

Rules that follow:

- No block pointer reachable from the uberblock of txg `t` has a logical birth
  or physical birth greater than `t`.
- The logical birth of a block pointer is ≥ the logical birth of every block
  pointer in the block it points to (S07 §5).
- A DSL dataset that has a previous snapshot with creation txg `s` (S18
  `previous snapshot txg`) receives new blocks only with allocation birth > `s`.
  A snapshot created in txg `s` contains every block of its head with
  allocation birth ≤ `s`: snapshot creation happens after the head's blocks of
  txg `s` were written.
- A block pointer with allocation birth `t` is unique to the head dataset it
  was written into (it cannot be in any snapshot), except for block clones,
  whose sharing is tracked by S26.

### 5.5 Freeing

#### 5.5.1 Kinds of free

When a block is removed from a tree in txg `t` (its parent block pointer is
rewritten without it), the block is **killed** in `t`. Then exactly one of:

1. it remains referenced by a snapshot: it is appended to a deadlist (S19)
   and its space stays allocated;
2. it is **freed**: its space becomes free in the space maps (S14, S15) as of
   txg `t`, subject to the deferral of 5.5.2 before it is reused;
3. it is **queued**: appended to `free_bpobj` (blocks needing extra work to
   free, §5.9.4) or to `sync_bplist` (5.5.3); its space stays allocated until
   the queue is processed in a later txg, which then frees it as in case 2 in
   that later txg.

Embedded block pointers allocate nothing; killing one frees nothing (it still
changes accounting, §5.9).

#### 5.5.2 Deferred-free window

Let D = 2.

- Space freed in txg `f` is written as free in the space maps of txg `f`
  (S14, S15). On disk it is free from txg `f` on.
- A writer must not allocate that space in txgs `f + 1` … `f + D`. It may
  allocate it from txg `f + D + 1` on.
- There is **no on-disk record** of the deferral: no "defer space map" or
  other object lists recently freed space. Space map histograms (S14) count
  deferred space as free.

Effect: while a writer keeps this rule, at the time it writes txg `w` the
block trees of the uberblocks of txgs `w − 1`, `w − 2` and `w − 3` are intact
(no block they reference has been overwritten). After `w` commits, the trees
of `w` … `w − D` remain intact during txg `w + 1`. This is what makes a rewind
by up to D txgs from the newest committed txg safe (S06 5.5 with
`T_max` ≥ newest − D). Rewinding further is possible only if the space freed
since then happens not to have been reused.

Situations in which the reference writer does not defer (frees become
allocatable at the end of the freeing txg), which therefore shorten the
intact window:

- the pool's free space in the normal class is at or below the slop space
  (S13 4.9);
- the vdev is being removed (S30) or its raidz expansion is running (S31);
- after a pool is opened, frees made by the previous writer in its last D
  txgs are not known (no on-disk record) and are allocatable at once.

A writer must never allocate space freed in the txg it is currently syncing
before that txg has committed, except the space it allocated itself in the
same txg (§5.6 rule 2).

#### 5.5.3 `sync_bplist` (frees from late sync passes)

- In sync pass 1 of txg `t`, all frees issued in `t` are applied to the space
  maps of `t`.
- In sync passes ≥ 2, applying a free changes space maps, which are MOS
  objects, which forces another pass. While feature `log_spacemap` (S03, S15)
  is **not** active, the reference writer instead appends the block pointers
  freed in passes ≥ 2 to `sync_bplist` (entries only, freed flag 0). These
  blocks stay allocated on disk at the commit of `t`.
- The next **non-empty** txg `t' > t` processes `sync_bplist` at the end of
  its pass 1: every listed block is freed in `t'` (5.5.2 applies from `t'`),
  and the list is emptied (entries = 0, totals 0) in `t'`.
- While `log_spacemap` is active, frees in every pass are recorded in the
  txg's log space map (S15) and `sync_bplist` stays empty. In the txg that
  activates `log_spacemap`, entries left from earlier txgs are still processed.
- Space accounting (§5.9) is done when the block is killed, not when
  `sync_bplist` is processed.
- A pool may be committed with `sync_bplist` non-empty. A writer opening such
  a pool processes it in its first non-empty txg. A leak checker counts its
  entries as allocated space.

#### 5.5.4 `free_bpobj`

- Blocks appended to `free_bpobj` stay allocated until processed. Processing
  may take many txgs. In each txg the writer frees some entries (and, depth
  first, entries of sub-bpobjs), removing them from the list (5.8.3), and
  reduces the `$FREE` directory by U, C, X of each freed entry (§5.9.4).
- A partly processed `free_bpobj` is valid on disk at every commit.
- When processing has removed every entry and `$FREE` still shows non-zero
  `used`, `compressed` or `uncompressed` (space lost to unreadable blocks),
  the reference writer moves those amounts to a `$LEAK` directory (S18 §4.4),
  creating it if needed: `$LEAK` += amounts, `$FREE` −= amounts.

### 5.6 Sync passes and convergence

Syncing txg `t` takes one or more **passes**. In pass 1 the writer writes
every dirty dataset and the MOS; writing blocks allocates and frees space,
which changes MOS objects (space maps, bpobjs, DSL records), so the MOS is
written again in pass 2, and so on until a pass leaves the MOS unchanged.
Only then is the commit sequence (§5.7) run. Rules visible on disk:

1. **DSL changes happen in pass 1.** Creating, renaming, snapshotting or
   destroying datasets, setting properties, enabling features and other
   administrative changes are applied in the first pass of a txg. Later passes
   only finish the bookkeeping caused by writing (space maps, `sync_bplist`,
   DSL accounting, dedup and clone tables, scan state).
2. **In-place rewrite within a txg.** A block whose allocation birth is `t`
   (allocated earlier in the same txg, so no committed uberblock references
   it) may be rewritten in place at its existing DVAs when its new physical
   size equals its current physical size and its number of DVAs is unchanged.
   Its block pointer keeps DVAs and births; only the checksum (and contents)
   change. Such a rewrite allocates and frees nothing and changes no
   accounting. The reference writer does this from pass 2 on; in pass 1 a
   rewritten block always gets new space.
3. **Reallocation within a txg.** If the size changed, a new block is
   allocated and the old one (birth `t`) is freed in `t` (in pass 1) or queued
   to `sync_bplist` (passes ≥ 2 without `log_spacemap`).
4. **Compression in late passes.** From pass 8 on, the reference writer writes
   rewritten blocks of birth `t` uncompressed, to make sizes stable. Readers
   see an ordinary uncompressed block pointer.
5. **Convergence.** The last pass of a txg allocates nothing new in the MOS
   (all its MOS writes are in-place rewrites, rule 2). Its writes are
   therefore covered by the space maps already written in `t`.
6. **Accounting lag of `$MOS`.** MOS block births and frees are charged to the
   `$MOS` directory (§5.9.5) in the pass after they happen. Charges arising in
   the final pass of `t` are applied in the next non-empty txg. So `$MOS` used
   may differ, at a commit, from the space actually allocated to the MOS by
   the blocks written in the last pass(es).
7. Dataset object sets (other than the MOS) are written in pass 1 only (a
   dataset created by an administrative change of pass 1 may first be written
   in pass 2).

### 5.7 Commit sequence and crash consistency

To commit txg `t` a writer performs, in order, each step completing before the
next starts:

1. **Blocks.** Write every block of txg `t`: data and metadata of all changed
   datasets, the MOS objects including space maps and bpobjs, and the MOS
   root. Blocks written ahead of the sync (intent-log override writes, S17)
   with birth `t` are included.
2. **Flush** every device written in `t` (S06 §6.1 step 1).
3. **Even labels**, if the configuration changed, then flush (S06 §6.1 step 2);
   then any per-txg metadata kept outside the block tree (S06 §6.1 step 3).
4. **Uberblock** of txg `t` to the ring slots of the chosen devices, then
   flush (S06 §6.1 step 4).
5. **Odd labels**, if the configuration changed, then flush (S06 §6.1 step 5).

The full device-selection and label rules are in S06 §6.1; the label-side
crash cases are in S06 §6.2.

**Why a crash at any point leaves a consistent pool:**

- Before step 4 completes on any device, the newest durable uberblock is that
  of `c` < `t`. By §5.3 no block reachable from it was overwritten, and by
  §5.5.2 no block reachable from it was reallocated, so its tree is intact.
  Blocks written for `t` occupy space that the space maps of `c` show as free;
  they are garbage and are simply reused later. Nothing leaks: allocations of
  `t` are recorded only in space maps written in `t` (§5.3 rule 3).
- After the uberblock of `t` is durable on one device, the reader selects it
  (S06 5.4). Step 2 guarantees that every block it reaches, including the
  space maps of `t` that record `t`'s allocations and frees, was durable
  before any uberblock of `t` existed.
- In-place rewrites (§5.6 rule 2) touch only space allocated in `t`, never
  reachable from `c`.
- Frees of `t` do not let space be overwritten before `t + D + 1` (§5.5.2),
  so even if `t` is lost the older trees within the window stay valid.
- A crash between steps 4 and 5 is covered by S06 §6.2; the next writer
  rewrites all labels in its first txg.
- The commit can be retried from step 1; writing the same blocks, labels and
  uberblock again is harmless.

### 5.8 bpobj operations

These operations define what a valid bpobj looks like after each change. They
are the only ways bpobjs change.

#### 5.8.1 Append an entry

Given block pointer `b` (not a hole) and freed flag `f`:

- write the stored form of `b` (3.2) at entry index `n`;
- entries += 1; if `f`, freed entries += 1;
- with sign s = −1 if `f` else +1: bytes += s·U(b); comp += s·C(b);
  uncomp += s·X(b) (comp and uncomp only for v1 and later headers).

The data object grows block by block as entries are appended.

#### 5.8.2 Merge a sub-bpobj

Merging bpobj `S` into bpobj `P` (v2 or v3 header) makes `S`'s blocks part of
`P`:

- If `S` is the shared empty bpobj (3.5): decrement the `empty_bpobj`
  refcount (3.5); `P` is unchanged.
- If `S` has no entries and no sub-bpobjs: free `S` (and its sub-object list);
  `P` is unchanged.
- Otherwise `P`'s totals increase by `S`'s totals (bytes, comp, uncomp), and
  `S`'s contents are attached in one of these ways (writer's choice; the
  reference writer uses (b) or (c) when the relevant arrays fit in one data
  block, and (a) otherwise):
  - (a) append `S`'s object number to `P`'s sub-object list (creating the list
    if `P` has none); sub-object count += 1;
  - (b) append `S`'s sub-object list entries to `P`'s sub-object list, then
    append `S`'s entries to `P`'s entries, and free `S` and its sub-object
    list;
  - (c) append `S`'s sub-object list entries to `P`'s sub-object list, free
    `S`'s sub-object list (setting `S`'s field to 0), then append `S` itself as
    in (a).

#### 5.8.3 Process (free) all entries

Processing a bpobj visits every entry and every entry of every sub-bpobj, and
removes each after use. Order in the reference writer: the bpobj's own entries
from the last to the first, then its sub-bpobjs from the last listed to the
first, each processed the same way (depth first). After each visited entry
with sizes (U, C, X) and sign s:

- entries −= 1 (and freed entries −= 1 if its flag is set) in the bpobj that
  holds it;
- bytes, comp and uncomp are reduced by s·U, s·C, s·X in that bpobj **and in
  every ancestor bpobj** up to the one being processed;
- the data beyond the new entry count may be freed (becomes holes).

When a sub-bpobj becomes empty (no entries, sub-object count 0), it is freed
(and its sub-object list, if any), and it is removed from its parent's
sub-object list (parent's sub-object count −= 1; its list entry may be
zeroed). The top bpobj being processed is not freed; it is left empty.

Processing may stop after any entry (for example at the end of a txg's time
budget) and continue in a later txg; every intermediate state satisfies the
invariants of §6.

#### 5.8.4 Space totals

For a bpobj `P` with entries `e_1 … e_n` (signs s_i) and sub-bpobjs
`S_1 … S_m`:

- bytes(P) = Σ s_i·U(e_i) + Σ bytes(S_j)
- comp(P) = Σ s_i·C(e_i) + Σ comp(S_j)
- uncomp(P) = Σ s_i·X(e_i) + Σ uncomp(S_j)

A reader that needs totals of a v1–v3 bpobj uses the header. For space
restricted to a range of births (as deadlists need, S19), it iterates the
entries, selecting those with `a < allocation birth ≤ b`.

U(e) depends on the deflation ratios of the vdevs named by the DVAs at the
time it is computed (§5.9.1); writers compute it the same way when appending
and when removing.

### 5.9 Space accounting

#### 5.9.1 Sizes of a block pointer

For a block pointer `b` that is neither a hole nor redacted:

- **U(b)** = Σ over its DVAs `d` with asize ≠ 0 (DVA[2] excluded in the
  encrypted variant, S07 2.7) of dsize(d), where
  - dsize(d) = asize(d) if the pool's `deflate` entry (S08) is absent or 0;
  - otherwise dsize(d) = (asize(d) / 512) × r(v), with `v` the top-level vdev
    of `d` and r(v) its **deflation ratio**:
    r(v) = ⌊2^17 / (A_v(2^17) / 512)⌋, where A_v(2^17) is the allocated size
    vdev `v` needs for a block of 2^17 physical bytes at its original layout
    (normative definition: S13 4.6; for raidz S21, using the width before any
    expansion, S31). For vdevs without parity or padding A_v(2^17) = 2^17 and
    r(v) = 512, so dsize = asize.
  - Embedded block pointers have no DVAs: U = 0.
  - For a gang block the DVA asize already covers the whole gang tree
    (S07 4.8).
- **C(b)** = psize in bytes (S07 4.1); 0 for embedded block pointers.
- **X(b)** = C(b) if `b` is metadata (level > 0, or its type is a metadata
  type, S10 3.3); otherwise its lsize in bytes (for an embedded block pointer,
  the embedded lsize, S07 2.6). So embedded metadata has X = 0.

Every pool created at version ≥ 3 (so every pool created at version 5000)
has `deflate` = 1. A pool upgraded from version 1 or 2 has it only if the
upgrade found no vdev with r(v) ≠ 512.

Notes:

- A dedup hit or a block clone is charged in full (U, C, X) to the dataset
  that references it, although no new space is allocated. Pool-level
  allocated space is accounted by space maps (S14), not by DSL records.
- Intent-log blocks (S17) are not charged to any DSL record.

#### 5.9.2 Blocks born in a head dataset

All changes of txg `t` are applied before `t` commits. Let `H` be a head
dataset in directory `D`, `s` = H.previous snapshot txg, and `b` a block
pointer written into `H`'s tree in `t` (allocation birth `t` > `s`), with sizes
U, C, X. Let R = H's effective `refreservation` property value in bytes (S20;
0 if none), and u₀ = H.unique before the change.

Dataset record (S18 3.3):

- referenced += U; compressed += C; uncompressed += X; unique += U.

Directory `D` (S18 3.2), with Δ = max(u₀ + U, R) − max(u₀, R) (Δ = U when
R = 0):

- used += Δ; compressed += C; uncompressed += X;
- if flags bit 0: breakdown[0] (usedbydataset) += U and
  breakdown[4] (usedbyrefreservation) −= (U − Δ).

Then propagate to the ancestors (5.9.6) with child delta Δ, C, X.

Blocks written in the MOS are charged to `$MOS` (5.9.5), not to a dataset.

#### 5.9.3 Blocks killed in a head dataset

Same notation; `b` has allocation birth `a` ≤ `t`.

**Case A, a > s** (the block is not in any snapshot):

- Dataset: referenced −= U; compressed −= C; uncompressed −= X; unique −= U.
- Directory and ancestors: as 5.9.2 with U, C, X negated
  (Δ = max(u₀ − U, R) − max(u₀, R)).
- The block is freed (5.5.1 case 2), or queued to `free_bpobj` with the
  charge of 5.9.4.

**Case B, a ≤ s** (the block is still in the previous snapshot):

- The block is appended to `H`'s deadlist (S19); no space is freed.
- Dataset: referenced −= U; compressed −= C; uncompressed −= X; unique
  unchanged.
- Directory used, compressed, uncompressed: unchanged (the space is still
  charged to `D`, now held by snapshots).
- Let P = H's previous snapshot. If P.next snapshot = H (P is in the same
  directory) and a > P.previous snapshot txg: P.unique += U.
- If a > o, where o = creation txg of `D`'s origin snapshot when `D` is a clone
  (S18 §4.4) and o = 0 otherwise: if flags bit 0, breakdown[0] −= U and
  breakdown[1] (usedbysnapshots) += U.

Embedded block pointers follow the same rules with U = C = 0 (and X as
5.9.1); they are never freed or queued.

#### 5.9.4 Blocks queued to `free_bpobj`, and `$FREE`

In pools of version ≥ 26, a block killed in case A whose freeing needs reads
or reference-count updates — a gang block, a block with D = 1 (dedup), or a
block that may be in the block-reference table (S26) — is appended to
`free_bpobj` instead of being freed, and charged to `$FREE`:

- `$FREE`: used += U; compressed += C; uncompressed += X; breakdown[0] += U
  (flags bit 0); propagated to the root directory as 5.9.6.

When `free_bpobj` processing (5.5.4) frees an entry with sizes U, C, X:

- `$FREE`: used −= U; compressed −= C; uncompressed −= X; breakdown[0] −= U;
  propagated as 5.9.6.

Dataset destroys move whole deadlists into `free_bpobj` and charge `$FREE`
with their totals (S19).

#### 5.9.5 MOS blocks and `$MOS`

For every block born in the MOS: `$MOS` used += U, compressed += C,
uncompressed += C (all MOS blocks are metadata, so X = C), breakdown[0] += U.
For every MOS block freed: the same amounts subtracted. Propagated to the root
directory as 5.9.6. Timing: §5.6 rule 6.

#### 5.9.6 Propagation to ancestor directories

When directory `E` changes by (used δ, compressed C, uncompressed X), its
parent `F` (if any) changes as follows. Let Q = E.reservation (S18 3.2 offset
72; 0 = none) and e₀ = E.used before the change.

- δ' = max(e₀ + δ, Q) − max(e₀, Q) (δ' = δ when Q = 0);
- F.used += δ'; F.compressed += C; F.uncompressed += X;
- if F's flags bit 0: F.breakdown[2] (child used) += δ and
  F.breakdown[3] (unused child reservation) −= (δ − δ');
- then propagate from `F` to its parent with (δ', C, X).

The chain ends at the root directory, whose parent is 0. Directories `$MOS`,
`$FREE` and `$LEAK` are children of the root and take part like any other
child.

#### 5.9.7 Resulting identities

For a directory `D` with flags bit 0 set, head dataset `H`, refreservation R
and reservation Q, at every commit:

- D.used = Σ D.breakdown[0…4];
- D.breakdown[4] = max(R − H.unique, 0) (0 when D has no head);
- D.breakdown[2] = Σ over child directories c of c.used;
- D.breakdown[3] = Σ over child directories c of max(c.Q − c.used, 0), with
  c.Q the child's reservation (c.used never includes c's own reservation; the
  reservation shows up only in the parent's index 3);
- D.compressed (D.uncompressed) = Σ C (Σ X) over the blocks with allocation
  birth > o (o as in 5.9.3) that are referenced by `H` or by a snapshot of
  `D`, plus the compressed (uncompressed) totals of `D`'s children;
- if `D` is not a clone, the born and kill rules keep D.breakdown[0] =
  H.referenced (usedbydataset = referenced). Operations specified elsewhere
  (rollback, promote, receive, S18/S19) must preserve it.

(The identities involving reservations hold because the deltas of 5.9.2 and
5.9.6 are differences of the same max() expressions; applying a txg's deltas
together or one block at a time gives the same result.)

### 5.10 Worked examples

**Example 1: new pool numbering.** A pool is created on one disk with
ashift 12 (32 ring slots, S06 3.1). Pool creation is txg 4: the root dataset,
`$ORIGIN` head and `$ORIGIN@$ORIGIN` have creation txg 1; every block written
by the creation has logical birth 4; the uberblock goes to slot 4 mod 32 = 4
of all four labels; the labels carry `txg` 4. If txgs 5 and 6 are empty and
txg 7 writes data, the ring next receives an uberblock in slot 7, and slots
5 and 6 keep their old (zero) contents.

**Example 2: deferral.** A 128 KiB block is freed in txg 1000. The space map
written in txg 1000 records the range as free. A writer may place a new block
in that range in txg 1003 or later, not in 1001 or 1002. A rewind from newest
committed txg 1002 to txg 1000 finds the tree of 1000 intact.

**Example 3: in-place rewrite.** In pass 1 of txg 500 a space-map block is
allocated at DVA ⟨0:0x8000:0x1000⟩ with psize 4096. In pass 2 the same block
changes again and still compresses to 4096 bytes: it is written again at
⟨0:0x8000:0x1000⟩, its block pointer keeps births 500 and gets a new checksum.
Nothing is allocated, freed or charged. Had it grown to 8192 bytes, a new
block would be allocated and the 4096-byte one queued to `sync_bplist`
(without `log_spacemap`), to be freed in the next non-empty txg.

**Example 4: birth accounting.** A filesystem `H` with no snapshots (s = 1,
the `$ORIGIN@$ORIGIN` txg), no refreservation, in directory `D` = `pool/fs`
with no reservation. In txg 200 one level-0 block of a regular file is written:
lsize 131072, lz4 to psize 4096, one DVA of asize 4096 on a single-disk vdev
(r = 512, so U = 4096). Considering only this block:

- H: referenced +4096, compressed +4096, uncompressed +131072, unique +4096;
- `pool/fs`: used +4096, compressed +4096, uncompressed +131072,
  breakdown[0] +4096;
- root directory `pool`: used +4096, compressed +4096, uncompressed +131072,
  breakdown[2] +4096.

(The indirect blocks, dnode block and object-set root rewritten in the same
txg are born and killed by the same rules, each with X = C.)

**Example 5: refreservation.** Same dataset with refreservation
R = 10 485 760 and unique u₀ = 4 194 304. Writing U = 1 048 576 gives
Δ = max(5 242 880, R) − max(4 194 304, R) = 0: `pool/fs` used is unchanged,
breakdown[0] += 1 048 576, breakdown[4] −= 1 048 576. With u₀ = R, the same
write gives Δ = 1 048 576 and breakdown[4] stays 0.

**Example 6: kill under a snapshot.** `H` has previous snapshot `P` created in
txg 80 (P.previous snapshot txg = 30, P.next snapshot = H). In txg 120 a block
with allocation birth 50 and U = 8192, C = 8192, X = 16384 is overwritten.
Case B: the block goes to H's deadlist; H.referenced −8192, compressed −8192,
uncompressed −16384; P.unique +8192 (50 > 30); `D` breakdown[0] −8192,
breakdown[1] +8192; `D` used, compressed, uncompressed unchanged. A block with
birth 25 would leave P.unique unchanged (it is shared with an older snapshot).

**Example 7: bpobj header.** A v2 bpobj with entries for two blocks
(U, C, X) = (4096, 4096, 131072) and (512, 512, 512), plus one sub-bpobj whose
header holds bytes 65536, comp 32768, uncomp 98304, has: entries 2,
bytes 70144, comp 37376, uncomp 229888, sub-object count 1. Its bonus length
is 48. Processing it frees the two blocks, then the sub-bpobj's contents,
frees the sub-bpobj and leaves entries 0, all totals 0, sub-object count 0.

## 6. Invariants and ordering rules

- **Monotonic txgs.** Uberblock txgs on a device never decrease over time
  except by rewind or checkpoint rewind (S06). The first txg of a pool is 4.
- **No future births.** No block pointer reachable from the uberblock of txg
  `t` has a logical or physical birth > `t`. No DSL dataset reachable from it
  has a creation txg > `t`.
- **Parent births.** The logical birth of a block pointer ≥ the logical birth
  of every block pointer below it (S07).
- **Snapshot boundary.** Every non-hole block pointer in a head dataset's tree
  with allocation birth > its previous snapshot txg is absent from all of its
  snapshots (block clones excepted, S26).
- **Copy-on-write.** No committed block is overwritten in place (§5.3). Space
  is overwritten only after being free for at least D = 2 further txgs
  (§5.5.2), with the exceptions listed there.
- **Durability order.** Every block of txg `t` is durable before any
  uberblock of `t` is written; labels follow S06 §6.1.
- **Allocation records.** The space maps (or log space map) written in txg `t`
  record every allocation and every applied free of `t`. Blocks listed in
  `sync_bplist`, `free_bpobj`, deadlists and the background destroy tree
  (S19) are allocated space.
- **bpobj consistency.** For every bpobj: entries = number of valid entries;
  freed entries = number with freed flag; the totals obey 5.8.4; v0/v1
  headers have no sub-bpobjs; sub-bpobj references form a tree; the shared
  empty bpobj is never a sub-bpobj and is always empty.
- **`empty_bpobj` refcount** = number of deadlist entries referencing the
  shared empty bpobj; the directory entry exists exactly while it is > 0.
- **`sync_bplist`** never contains entries with the freed flag or
  sub-bpobjs; it is empty whenever `log_spacemap` has been active for a whole
  non-empty txg.
- **`$FREE`** used, compressed, uncompressed = the space queued for
  background freeing: totals of `free_bpobj`, plus the space of the background
  destroy tree and of livelist-based clone deletions still to be freed (S19),
  until processing ends (§5.5.4).
- **Accounting identities** of 5.9.7 hold at every commit (for `$MOS`, up to
  the lag of §5.6 rule 6).
- **Empty txgs** write nothing unless multihost is on (§5.2).

## 7. Examples

To be filled from golden reference pools: the ring of a new pool after a few
txgs (showing skipped txgs), a `sync_bplist` header after a txg with
late-pass frees, a `free_bpobj` with sub-bpobjs during a destroy, and the DSL
accounting of a filesystem before and after writing a known file, each with
the pool image and offset.

## 8. Open questions

| # | Question | Status |
|---|---|---|
| Q1 | The deflation ratio formula (5.9.1) depends on the raidz allocation-size rule and on the vdev's original width after raidz expansion. | answered: S13 4.6 is normative; the expanded-raidz case remains S13 Q6 |
| Q2 | `$MOS` accounting lag (§5.6 rule 6): confirm on golden pools that `$MOS` used can differ from the MOS's actual allocated space after a commit, so that readers and checkers must tolerate it. | open |
| Q3 | Intent-log blocks are believed not to be charged to DSL records (5.9.1). Confirm with S17 and a golden pool with an unreplayed intent log. | open (S17) |
| Q4 | After a pool is opened, frees from the previous writer's last txgs are not deferred (5.5.2). Should libuserzfs add extra caution (for example, not reusing space freed in the first D txgs after import) to protect rewind? This is a design choice, not a format rule. | open (design) |
| Q5 | Pass numbers in §4 are the reference writer's policy. Confirm that no reader depends on them (they are not visible on disk except through the shape of a txg's allocations). | open |
| Q6 | bpobj v3 headers (56 bytes) are written only when `livelist` is active at creation time; confirm that readers of other implementations accept a v2 header in a pool where `livelist` is active, and a v3 header for non-livelist bpobjs. | open |
| Q7 | `free_bpobj` charging of block-cloned blocks: a block "that may be in the block-reference table" is decided from the table's per-vdev summary (S26), so a writer may queue blocks that turn out not to be cloned. Confirm that this has no other on-disk effect. | open (S26) |
| Q8 | Identity "usedbydataset = referenced for non-clones" (5.9.7) is derived from the born/kill rules only. Confirm on golden pools after snapshots, rollbacks and receives. | open (M6) |
