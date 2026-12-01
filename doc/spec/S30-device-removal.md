# S30 — Device removal and indirect vdevs

| | |
|---|---|
| Revision | 1 |
| Status | draft |
| Needed by | M14 (reading indirect DVAs: M1 optional) |

## 1. Scope

**Device removal** evacuates a top-level vdev by copying its allocated
space to other top-level vdevs, then replaces it with an **indirect vdev**
that maps old DVA offsets to new locations. Block pointers are not
rewritten, so DVAs on the removed vdev stay in use for the life of the pool.

This document covers:

- the configuration keys and MOS objects of a removal: the removal state
  record, the indirect mapping, the mapping's obsolete counts, the indirect
  births, the obsolete space map, the condensing record, the obsolete bpobj
  and remap deadlists (section 3);
- how a reader loads them and translates a DVA on an indirect vdev,
  including split blocks and chains of removals (5.1–5.4);
- what a writer must do when it frees or remaps blocks with indirect DVAs
  (5.5–5.8);
- how a removal is performed, completed and cancelled (5.9–5.11), and how to
  refuse it safely (section 6).

Removal of log vdevs (they become holes, no mapping) and of spare and cache
devices is in S39 14. Related documents: vdev keys S05 6.2, 6.7; DVAs and
births S07 2, 4.4; MOS directory entries S08 4.6, 4.7; space maps S14;
log space maps S15; bpobjs S16 3; deadlists S19; scan S22; per-vdev ZAPs
S23 3.4; features `device_removal`, `obsolete_counts` S03.

## 2. Conventions

- **Source vdev**: the top-level vdev being removed, id `r`. After
  completion it is the **indirect vdev** `r`.
- **Source offset**: a DVA offset on vdev `r` (S07). **Destination**: a DVA
  (vdev, offset, asize) on another top-level vdev.
- "Reference implementation" as in S22 2.
- Words are uint64 in the byte order of the block holding them (S07 B bit);
  object types are those of S10 (0xC2 = uint32 metadata, 0xC3 = uint64
  metadata).

## 3. Structures

### 3.1 Configuration keys (S05 6.2)

| State | Top-level vertex `r` in the MOS configuration and labels |
|---|---|
| removal running | ordinary concrete vertex (type `disk`, `file` or `mirror`) with `removing` = 1, `non_allocating` = 1, and `com.delphix:indirect_object`, `com.delphix:indirect_births` naming the partial mapping and births (3.3, 3.5). It is read normally (S05 6.7). |
| removal completed | type `indirect`, a **new** random GUID, same `id`; `metaslab_array` = 0; `metaslab_shift`, `ashift`, `asize` unchanged; `is_log` = 0; `com.delphix:indirect_object`, `com.delphix:indirect_births`; `com.delphix:prev_indirect_vdev` if an earlier removal completed (3.2); `com.delphix:vdev_zap_top` (MOS only) = the removed vertex's top ZAP. No children, no device, no labels. It may still carry `non_allocating` = 1 (Q1). |

Every vertex, including indirect ones, counts in the GUID sum (S06 5.1).

### 3.2 Removal state record (`com.delphix:removing`)

Object-directory entry, uint64[7] (S08 4.6), present from the first removal
on and never deleted:

| Word | Field | Meaning |
|---:|---|---|
| 0 | state | 0 none, 1 removing, 2 finished, 3 cancelled (S22 4.2 values) |
| 1 | removing vdev | id of the vdev of the most recent removal **attempt**; 2^64 − 1 if none |
| 2 | last indirect vdev | id of the most recently **completed** removal (the head of the indirect chain, 5.1); 2^64 − 1 if none |
| 3 | start time | of the most recent attempt |
| 4 | end time | 0 while running |
| 5 | bytes to copy | allocated bytes of the source at start (minus space being freed in the start txg) |
| 6 | bytes copied | bytes copied **or freed before being copied**; equals word 5 at completion |

Each indirect vdev's `com.delphix:prev_indirect_vdev` names the indirect
vdev completed before it (absent for the first), so the chain is: word 2 →
its `prev_indirect_vdev` → … → absent.

### 3.3 Indirect mapping object

| Property | Value |
|---|---|
| Named by | `com.delphix:indirect_object` of vertex `r` |
| Object type | 0xC3 |
| Data block size | 128 KiB (reference) |
| Bonus type | 0xC3, bonus length 24 (old format) or 32 |
| Data | array of `n` mapping entries (24 bytes each), sorted by source offset |

Bonus:

| Offset | Size | Field | Meaning |
|---:|---:|---|---|
| 0 | 8 | max offset | every source offset below this value has been processed (copied or found free) |
| 8 | 8 | bytes mapped | sum of the entries' sizes |
| 16 | 8 | entries | `n` |
| 24 | 8 | counts object | object number of the obsolete-counts object (3.4); present only when the bonus is 32 bytes. A 24-byte bonus means the pool predates obsolete counts: no counts object exists. |

Mapping entry (3 words):

| Offset | Size | Field | Meaning |
|---:|---:|---|---|
| 0 | 8 | source word | bits 0–62: source offset ÷ 512; bit 63: a mark used only by diagnostic tools (readers ignore it, writers write 0) |
| 8 | 16 | destination | a DVA in the layout of S07 2.1: vdev, offset, asize; the gang bit is 0. Its asize is the **length** of the mapped range. |

Rules:

- Entry ranges `[src, src + length)` are disjoint and sorted by `src`.
  Gaps between entries are source space that was free when copied; no block
  pointer may refer to a gap.
- `src`, `length` and the destination offset are multiples of 2^ashift of
  vertex `r`. `length` ≤ 16 MiB in reference output (Q2).
- An entry may cover several blocks and parts of blocks: entries follow
  allocated segments of the source, merged across free gaps no longer than
  32 KiB (reference). So one block's range may span several entries (a
  **split block**) and one entry may serve many blocks.
- The destination vdev is never `r` itself. It was concrete when the entry
  was written, but may itself have been removed later (5.2).

### 3.4 Obsolete counts object

| Property | Value |
|---|---|
| Named by | bonus word 3 of the mapping (3.3) |
| Object type | 0xC2 (uint32 metadata) |
| Data block size | 128 KiB (reference); no bonus |
| Data | `n` uint32 values, one per mapping entry, in entry order: bytes of that entry that were obsolete (no longer referenced) when the mapping was last condensed |

### 3.5 Indirect births object

| Property | Value |
|---|---|
| Named by | `com.delphix:indirect_births` of vertex `r` |
| Object type | 0xC3, bonus type 0xC3, bonus length 8 |
| Bonus | uint64 `count` |
| Data | `count` entries of 16 bytes: (offset, txg) |

Entry `i` means: the source offsets in `[offset(i−1), offset(i))` (with
`offset(−1)` = 0) were copied in txg `txg(i)`. Entries are sorted by both
fields. The last entry's offset equals the mapping's max offset at the time
it was written.

### 3.6 Obsolete space map and precision flag

Top ZAP entries of vertex `r` (S23 3.4):

| Entry | Value | Meaning |
|---|---|---|
| `com.delphix:indirect_obsolete_sm` | uint64 object | space map (S14) over the source address space (base 0, shift 0, size `asize`) whose **allocated** ranges are source ranges that became obsolete since the last condense. Data block size 128 KiB (reference). Absent = empty. |
| `com.delphix:obsolete_counts_are_precise` | uint64 = 1 | obsolete tracking has been complete since the removal started (feature `obsolete_counts` was enabled then). Absent = counts may under-report. |

### 3.7 Condensing record (`com.delphix:condensing_indirect`)

Object-directory entry, uint64[3] (S08 4.7), present only while a condense
(5.8) runs:

| Word | Field |
|---:|---|
| 0 | id of the indirect vdev being condensed |
| 1 | its previous obsolete space map (being folded into counts; read-only) |
| 2 | the new mapping object being built (format 3.3) |

While it exists, vertex `r`'s `com.delphix:indirect_object` still names the
old, complete mapping, which readers use.

### 3.8 Obsolete bpobj and remap deadlists

- Object-directory entry `com.delphix:obsolete_bpobj`: a bpobj (S16 3.1)
  whose entries are pseudo block pointers (only DVA[0] and logical birth
  meaningful, DVA[0] on an indirect vdev) whose source ranges must be marked
  obsolete (5.6). Created on demand (feature `obsolete_counts` refcount + 1)
  and destroyed when empty (refcount − 1). Readers ignore it; it is not
  traversed by scans (S22 5.3).
- Dataset ZAP entry `com.delphix:remap_deadlist` (S18): a deadlist (S19)
  of such pseudo block pointers: DVAs that the head dataset stopped using by
  remapping (5.7) while an earlier snapshot still references the old DVA.

## 4. Constants

| Name | Value |
|---|---|
| mapping entry size | 24 bytes |
| mapping bonus size | 24 (old) or 32 |
| births entry size | 16 bytes |
| removal record length | 7 words |
| condensing record length | 3 words |
| reference maximum segment (`zfs_remove_max_segment`) | 16 MiB |
| reference merge span for free gaps (`vdev_removal_max_span`) | 32 KiB |
| reference mapping/births/counts data block size | 128 KiB |
| condense trigger (reference policy) | obsolete ≥ 25 % of mapped bytes, or obsolete space map ≥ 1 GiB, and mapping ≥ 128 KiB |
| split-block reconstruction limit (reference policy) | 4096 combinations, then 100 random ones per read |

## 5. Algorithms

### 5.1 Loading (reader)

At import, after the MOS configuration is trusted (S08 6.3 step 5):

1. Read `com.delphix:removing`. If absent: no removal ever happened; no
   vertex may be indirect or have `removing` = 1.
2. If its state = 1, open the partial mapping and births of the vdev in
   word 1 (needed only by writers, for frees, 5.10).
3. Starting from word 2, follow the chain of `prev_indirect_vdev` and load
   each indirect vdev's mapping (entries into memory, sorted) and births.
   **Order matters**: the blocks of an older vdev's mapping may themselves
   have DVAs on a more recently removed vdev, so mappings are loaded from the
   most recent removal backwards, and every block read during loading is
   translated with the mappings already loaded.
4. A reader must load all mappings before reading any other block that may
   have indirect DVAs (MOS blocks included, S05 6.7).
5. If `com.delphix:condensing_indirect` exists, readers ignore it (3.7).

A reader that never meets an indirect DVA does not need step 3 (S05 6.7).

### 5.2 Translating a range on an indirect vdev

Input: indirect vdev `v`, source offset `o`, length `L` (5.3 says which
length). Output: an ordered list of pieces (destination vdev, destination
offset, length, position in the input range).

```
translate(v, o, L, pos):
    find the entry e of v's mapping with src(e) ≤ o < src(e) + len(e)
        (binary search; if none: corrupt pool)
    while L > 0:
        inner = o − src(e)
        k     = min(L, len(e) − inner)
        d     = destination(e)
        if vdev(d) is indirect:
            translate(vdev(d), offset(d) + inner, k, pos)
        else:
            emit (vdev(d), offset(d) + inner, k, pos)
        o += k;  L −= k;  pos += k
        e = next entry           (must start exactly at o; a gap is corruption)
```

The pieces concatenated in `pos` order form the input range. Each emitted
piece lies on a concrete top-level vdev and is read with that vdev's rules
(single device, mirror, raidz: S05 2.3, S21).

**Worked example.** Indirect vdev 1, mapping entries
`(src 0x10000, len 0x8000 → vdev 0, 0x200000)` and
`(src 0x18000, len 0x4000 → vdev 2, 0x40000)`. A block with DVA
(vdev 1, offset 0x16000) and psize 0x3000 on ashift 12: range
`[0x16000, 0x19000)` → piece 1: vdev 0, offset 0x206000, length 0x2000
(position 0); piece 2: vdev 2, offset 0x40000, length 0x1000 (position
0x2000). This block is a split block.

### 5.3 Reading a DVA on an indirect vdev (reader)

- The range to translate is the bytes the read would have touched on the
  source: from the DVA offset, the block's psize (or the gang header size
  for a gang DVA) rounded up to 2^ashift of the indirect vertex. Indirect
  vertices were never raidz or dRAID, so no further rounding applies.
- Read every piece and assemble the buffer; then verify the block checksum
  as usual (S07). Gang headers translate the same way.
- Destinations that are mirrors: any child may supply a piece. If the
  assembled block fails its checksum, the reference retries other children
  piece by piece (for split blocks: other combinations, within the limits of
  section 4) before declaring the copy bad; with every combination failing,
  the DVA is an unreadable copy and other DVAs of the block pointer are
  tried.
- A scrub or resilver verifies through the same translation (S22 5.5.1);
  DVAs on indirect vdevs always pass the resilver DTL filter (S22 5.4).

### 5.4 Physical birth of a remapped range

`birth(v, o)` for a non-split range starting at source offset `o` of
indirect vdev `v`: the `txg` of the first births entry whose offset is
greater than `o` (binary search). It is the txg in which that data was
copied. Used only when remapping block pointers (5.7).

### 5.5 Freeing a block with an indirect DVA (writer)

For each DVA of a freed block that is on an indirect vdev `v`, in the
syncing txg:

1. **Obsolete marking** (only if feature `obsolete_counts` is enabled):
   add the source range `[o, o + asize(DVA))` to `v`'s set of obsolete
   ranges for this txg (5.6).
2. **Free the destinations**: translate the range (5.2) and free each piece
   on its concrete vdev by the normal free rules (S14, S16 deferred frees,
   checkpoint rules of S32). When a piece's destination is itself indirect,
   step 1 applies to that vdev as well before descending.

The free uses the DVA's asize (the allocated range), not the read length of
5.3.

### 5.6 Obsolete tracking (writer)

- At the end of each txg in which ranges became obsolete on indirect vdev
  `v` (or on the vdev being removed), append them as **allocated** entries to
  `v`'s obsolete space map. If the map does not exist, create it (128 KiB
  blocks), store it as `com.delphix:indirect_obsolete_sm` in `v`'s top ZAP and
  increment the `obsolete_counts` refcount, all in that txg.
- Sources of obsolete ranges: frees (5.5), remaps (5.7), and the obsolete
  bpobj: when a snapshot is destroyed, entries of the next dataset's remap
  deadlist born after the destroyed snapshot's previous snapshot txg move to
  the obsolete bpobj (creating it as in 3.8), and the snapshot's own remap
  deadlist is merged into the next dataset's (created if needed) and freed
  (S19 merge rules). The pool processes the obsolete bpobj asynchronously:
  each entry's DVA[0] range is marked obsolete; when the bpobj is empty it is
  freed and its directory entry removed.
- A writer that never remaps block pointers creates no remap deadlists. It
  must still perform the snapshot-destroy steps above for remap deadlists
  written by other software, or refuse to destroy snapshots that have them
  (Q3).
- Without feature `obsolete_counts` enabled, nothing is recorded (counts are
  then imprecise, which only affects condensing).

### 5.7 Remapping block pointers (optional writer behaviour)

The reference, when it rewrites an indirect block or a dnode block anyway,
may replace DVA[0] of each contained block pointer by its translation:

- only if the translation of DVA[0]'s full asize is a single piece (not a
  split block);
- never for dedup block pointers, gang block pointers, embedded block
  pointers, or (non-metadata) blocks that may be in the block-reference table
  (S26);
- only DVA[0] is changed; DVA[1] and DVA[2] keep their indirect values;
- the physical birth is set to `birth(v, o)` (5.4) — greater than the
  logical birth (S07 4.4); for a block with the rewrite flag set (S07), the
  old physical birth becomes the logical birth and the rewrite flag is
  cleared;
- the old source range becomes obsolete: in the MOS directly; in a dataset,
  directly if the block was born after the dataset's previous snapshot,
  else the old DVA (with the block's birth) is added to the dataset's remap
  deadlist (3.8);
- for clones with a livelist (S19), a free entry for the old block pointer
  and an alloc entry for the new one are appended.

A writer is free never to remap. Readers must accept both forms.

### 5.8 Condensing (optional writer behaviour)

1. Start (one txg): store the condensing record (3.7) with a new empty
   mapping object; the vdev's current obsolete space map becomes the
   "previous" one and its top ZAP entry is removed (a new obsolete map is
   created on demand, 5.6).
2. Build (any number of txgs): compute, for each old entry, obsolete bytes =
   stored count (3.4) + bytes of the previous obsolete map inside the entry;
   append every entry that is not wholly obsolete, with its count, to the new
   mapping and its counts object, in source order. Progress resumes at the
   new mapping's max offset after an import.
3. Complete (one txg): free the old mapping object and its counts object;
   point `com.delphix:indirect_object` at the new mapping; free the previous
   obsolete space map (`obsolete_counts` refcount − 1); remove the condensing
   record; configuration write with all top-level vdevs dirty.

A writer that does not condense must leave a condensing record and the
objects it names untouched (a later stock import resumes the condense).

### 5.9 Performing a removal (writer)

Preconditions (reference):

- the target is a concrete top-level vdev (single device or mirror of
  leaves; never raidz, dRAID, a log vdev — see S39 14.1 — or an
  already-removing vdev); feature `device_removal` enabled; no checkpoint
  (S32); no other removal in state 1;
- no top-level vdev of the normal class is raidz or dRAID; every normal-class
  vdev has the same `ashift`; a special or dedup target has the same `ashift`
  as the normal class and as the other vdevs of its class;
- the target has no missing data (its DTLs empty, no child needing
  resilver) and is readable;
- enough free space: for a normal-class target, the pool's available space ≥
  the target's allocated (deflated) space; for special/dedup, the normal
  class's free space ≥ the target's allocated space; the target is not the
  last allocating normal vdev.

Start, in one txg `t0`:

1. Stop allocating on the target (`non_allocating` = 1), wait until its
   recent allocations and deferred frees are synced, and empty all intent
   logs so that no log block is on it. Running trim and initialize on its
   leaves are stopped (state kept).
2. Set `removing` = 1; free the DTL objects of its leaves.
3. Feature `device_removal` refcount + 1. If `obsolete_counts` is enabled:
   its refcount + 1 and `com.delphix:obsolete_counts_are_precise` = 1 in the
   target's top ZAP.
4. Create an empty mapping object (32-byte bonus with a counts object) and
   an empty births object; record them in the target's configuration keys.
5. Removal record: state 1, word 1 = target id, start time, end time 0,
   bytes to copy, bytes copied 0.
6. Rewrite every block of the MOS object directory (so that the blocks
   needed to read the newest mapping are all on concrete vdevs) and write
   the configuration with the target dirty.
7. History `vdev remove started` with text `<pool> vdev <id> <path>`.

Copy (subsequent txgs, metaslab by metaslab in increasing offset order):

- Allocated segments of the source (from its space maps, S14/S15) are
  merged across free gaps ≤ 32 KiB and cut into pieces ≤ 16 MiB; each piece
  is copied to a newly allocated DVA on another concrete vdev and, once the
  copy write is complete, in the same txg: the entry (source, destination) is
  appended to the mapping (bonus updated), one births entry (new max offset,
  this txg) is appended, and words 5–6 of the removal record are updated.
- Frees of source ranges during the removal: the range is always freed in
  the source's own metaslabs (so it is never copied later and a cancel knows
  what is still allocated). The part below the durable mapping's max offset
  is also marked obsolete on the source vertex (5.6) and its destination
  pieces are freed (5.5 step 2). A part whose copy is in flight has its
  destination freed in the txg in which that part's mapping entry is
  written. A part not yet visited is simply skipped by the copy. All freed
  bytes count as copied (word 6) in the txg of the free.
- Reads keep going to the source vertex during the whole removal; it still
  holds every live block.

Completion, after everything is copied and all deferred frees synced, in
one txg:

1. The source vertex is replaced in the tree by an `indirect` vertex
   (3.1) with a new GUID that takes over its `id`, `asize`, `ashift`,
   `metaslab_shift`, top ZAP, mapping and births.
2. In the same txg: the source's metaslab space maps, metaslab array and
   unflushed-txg object (S15) are freed; the leaf ZAPs of its former leaves
   are destroyed and removed from the index; removal record: state 2, end
   time, word 2 = `r` (the vertex's `prev_indirect_vdev` = the old word 2);
   history `vdev remove completed`; configuration write, dirty all.
3. In a later txg the former leaves get leaving labels (S39 2) and the
   configuration is written again, dirty all.

Log space maps (S15) may still contain entries for vdev `r`; replay skips
entries whose vdev is not concrete (indirect or hole).

### 5.10 Cancelling a removal (writer)

`zpool remove -s`, one txg:

- `device_removal` refcount − 1; if the precision flag is set,
  `obsolete_counts` refcount − 1 and the flag removed; if an obsolete space
  map exists it is freed, its ZAP entry removed, `obsolete_counts` refcount
  − 1;
- every destination range of the partial mapping is freed (for each source
  segment that is still allocated and below the max offset);
- mapping (and counts) and births objects freed; the configuration keys are
  removed with them;
- removal record: state 3, end time; `removing` cleared; allocation
  resumes unless the vdev property `allocating` is off; configuration write;
  history `vdev remove canceled`.

### 5.11 Resuming at import

A writer importing a pool whose removal record has state 1 must either
continue the copy from the mapping's max offset (5.9) or cancel it (5.10).
It must not leave the pool imported read-write with state 1 and ignore it:
frees from the source would then not free the copied space (leaks), and
allocations must stay off the source.

## 6. Refusing safely

| Pool condition | Reader without S30 | Writer without S30 |
|---|---|---|
| feature `device_removal` active (any indirect vdev, or a removal record in state 1) | must refuse to open the pool: the feature is in `features_for_read` (S03, S05 6.7) | must refuse read-write import |
| removal record exists, state 2 or 3, no indirect vertex, feature not active (cancelled only) | may open | may open; must keep the record unchanged |
| feature `obsolete_counts` active | readable (it is a write-only feature, S03) | must refuse read-write import |
| condensing record present | readable | must not modify the objects it names (5.8) |

A writer that implements reading (5.1–5.3) and freeing (5.5–5.6) but not
5.8–5.11 may import read-write if no removal is running (state ≠ 1), and
must refuse `zpool remove` of top-level data vdevs.

## 7. Invariants and ordering rules

- An indirect vertex never receives allocations and never changes `asize`.
- Mapping entries are appended only in increasing source order; the
  mapping, births and removal record are updated in the same txg.
- An entry is appended only after its copy write is durable in that txg's
  data phase (S06 6.1 step 1).
- Every DVA on an indirect vertex lies inside mapped ranges (no gaps).
- The removal record's word 2 heads a chain that visits every indirect
  vertex exactly once.
- `obsolete_counts` refcount = (precision flags present) + (obsolete space
  maps present, including a condense's previous map) + (1 if the obsolete
  bpobj exists).
- A completed removal keeps `device_removal` active for the life of the pool.

## 8. Examples

To be filled from golden pools: MOS configuration of a pool after
`zpool remove` of a single disk (indirect vertex), the mapping bonus and
first entries, the births object, the removal record during and after the
removal, and a split block's translation.

## 9. Open questions

| # | Question | Status |
|---|---|---|
| Q1 | Does a completed indirect vertex keep `non_allocating` = 1 in its configuration (the flag appears to be carried over from the removing vertex)? Readers ignore it; confirm on a golden pool. | open |
| Q2 | Can mapping entries longer than 16 MiB exist (pools removed with a larger `zfs_remove_max_segment`)? The DVA asize field allows up to 2^24 sectors of 512 bytes. Readers must accept any length the DVA can encode. | open |
| Q3 | 5.6: is it acceptable for libuserzfs to refuse destroying snapshots whose next dataset has a remap deadlist, rather than implementing the obsolete bpobj? | open (design) |
| Q4 | Mapping objects with the 24-byte bonus (pools whose removal predates `obsolete_counts`): confirm that no counts object exists and that condensing never runs for them. | open |
| Q5 | 5.3: confirm the exact retry policy for mirror destinations of split blocks; not a format question, any policy that verifies the block checksum is correct. | open |
| Q6 | Removal of special/dedup vdevs: destination class policy (same class first, then normal) is not specified here; only the mapping matters to readers. | open |

## 10. Revision history

| Revision | Date | Change |
|---:|---|---|
| 1 | 2026-12-01 | initial draft |
