# S15 — Log space maps

| | |
|---|---|
| Revision | 2 |
| Status | draft |
| Needed by | M3 |

## 1. Scope

With feature `log_spacemap` (GUID `com.delphix:log_spacemap`, S03), a writer
records the allocations and frees of each txg for all metaslabs of the pool in
one pool-wide **log space map** for that txg, instead of appending them to
every metaslab's own space map. From time to time it **flushes** a metaslab:
it appends the metaslab's accumulated changes to the metaslab's own space map
and records up to which txg that has been done (the metaslab's **unflushed
txg**). A metaslab's allocated set is its own space map plus the log entries
of txgs at or after its unflushed txg.

This document covers:

- the pool log index (object directory entry `com.delphix:log_spacemap_zap`)
  and its contents;
- the per-txg log space map objects;
- where each metaslab's unflushed txg is stored;
- the replay rule on import;
- the flush and cleanup rules visible on disk;
- invariants.

Left to other documents:

- space map objects, entry encoding (two-word entries), debug entries,
  condensing: S14;
- metaslab geometry, the metaslab array, top-level vdev ZAPs: S13;
- object directory: S08 4.5; hex keys: S11 5.9; feature states: S03;
- txg sync ordering and the deferred-free window: S16;
- indirect vdevs and holes after device removal: S30; checkpoint: S32.

## 2. Structures

### 2.1 Pool log index

| Property | Value |
|---|---|
| Object directory entry | `com.delphix:log_spacemap_zap` (S08 4.5) |
| Entry value | uint64: MOS object number of the index ZAP |
| Index object type | 0xC4 (generic ZAP metadata) |
| Bonus | none |
| Entry name | hex key (S11 5.9) of a txg t |
| Entry value | one uint64 (integer length 8, count 1): MOS object number of the log space map of txg t |

- There is at most one log space map per txg.
- The index can be empty.
- The index and the directory entry are created in the first txg in which the
  pool writes a log space map; in that txg the refcount of `log_spacemap`
  goes from 0 to 1 (the feature becomes active). Current writers never
  decrement it and never remove the directory entry; a writer may leave the
  scheme and deactivate the feature as 4.6 describes.

### 2.2 Log space map of txg t

| Property | Value |
|---|---|
| Object | a space map object (type 8, bonus type 7, S14 2.1) |
| Header | short or full, by the rule of S14 2.2; the histogram is always 0 |
| Base | DVA offset 0 of the top-level vdev named by each entry |
| Size | unbounded (the whole DVA space) |
| shift | 9 (512-byte units) |
| Entries | **two-word entries only**, with the vdev field = top-level vdev index; plus debug and padding entries |
| Data block size (current writers) | 128 KiB; indirect block size 16 KiB |
| `alloc` field | signed net sum of the entries (S14 4.4); may be negative |

For each range entry: top-level vdev v = vdev field; byte range
`[offset × 512, offset × 512 + run × 512)` in v's DVA address space. Every
non-padding debug entry in the log space map of txg t carries txg t.

Because the entries carry a vdev index, `log_spacemap` depends on
`spacemap_v2` (S03), which must be active.

### 2.3 Unflushed txgs (per top-level vdev)

The unflushed txg of each metaslab is stored in one object per top-level
vdev. It is **not** in the space map header and there is no per-metaslab ZAP.

| Property | Value |
|---|---|
| Located through | top-level vdev ZAP (`com.delphix:vdev_zap_top`, S13 2.4) entry `com.delphix:ms_unflushed_phys_txgs` |
| ZAP entry value | one uint64: MOS object number of the unflushed-txg object |
| Object type | 0xC3 (generic uint64 metadata) |
| Bonus | none |
| Data block size (current writers) | 128 KiB |
| Contents | array of 8-byte records, one per metaslab |

| Byte offset | Size | Type | Name | Meaning |
|---|---:|---|---|---|
| 8 × m | 8 | uint64 | unflushed txg of metaslab m | U_m: every change of metaslab m made in a txg ≥ U_m is recorded only in log space maps; the metaslab's own space map holds every change made in txgs < U_m. 0 = the metaslab has never been handled through log space maps: all its changes are in its own space map. |

- If the ZAP entry does not exist, U_m = 0 for every metaslab of the vdev.
- Records that were never written (beyond the end of the object, or in a
  hole) read as 0.
- The object is created, and the ZAP entry added, in the first txg in which a
  metaslab of the vdev gets a non-zero unflushed txg. It is freed and the ZAP
  entry removed when the vdev's space maps are destroyed (vdev removal).
- Integers are in the byte order of the block holding them.

## 3. Constants and enumerations

| Name | Value |
|---|---|
| object directory entry | `com.delphix:log_spacemap_zap` |
| top-level vdev ZAP entry | `com.delphix:ms_unflushed_phys_txgs` |
| log space map shift | 9 |
| log space map base | 0 |
| unflushed-txg record size | 8 bytes |
| index ZAP type | 0xC4 |
| unflushed-txg object type | 0xC3 |
| feature | `com.delphix:log_spacemap` (read-only compatible; depends on `com.delphix:spacemap_v2`) |

Limits used by current writers (policy, not format): about 1 000 txgs of log
space maps at most, and a total log size of between 1 000 and 131 072 blocks
(4 × the number of metaslabs, clamped). A reader must accept any number of
log space maps.

## 4. Algorithms

### 4.1 Recording changes (writer)

A writer that uses the scheme (current writers do so whenever
`log_spacemap` is enabled; it is not an obligation while the feature is not
active, S03 10.4.5), for every txg t in which at least one metaslab has
allocations or frees, or in which metaslabs are flushed:

1. The log space map of txg t is created in txg t when it is first needed
   (a flush in sync pass 1, or the first metaslab change of the txg) and added
   to the index under the hex key of t. Flushes (4.2) happen in sync pass 1
   before any metaslab change of txg t is recorded.
2. For each metaslab m with changes in a sync pass of txg t:
   - if U_m = 0, set U_m = t (record written in txg t);
   - append to the log space map of txg t one group of allocation entries and
     one group of free entries (S14 4.5), each preceded by its debug entry,
     with the vdev field set to the vdev's index;
   - do **not** append these changes to the metaslab's own space map.
3. Space map histograms of metaslabs are still updated (S14 4.6), so they
   include unflushed frees.

The order of groups between different metaslabs in one log space map is not
defined. The entries for one metaslab appear in the order the changes were
made (sync pass order).

If `log_spacemap` is not enabled, or a writer does not use the scheme
(feature enabled but not active, or after 4.6), every change goes directly to
the metaslab's own space map (S14) and nothing of this document applies to
the writes.

### 4.2 Flushing a metaslab (writer)

A flush of metaslab m happens in sync pass 1 of some txg F > U_m, before any
change of txg F is recorded. The writer either:

- appends to m's own space map an allocation group with the net ranges
  allocated and a free group with the net ranges freed by all log entries for
  m in txgs U_m … F − 1 (the two sets are disjoint; debug entries carry
  txg F, pass 1), or
- condenses m's own space map (S14 4.7), which includes those changes;

and in the same txg F sets **U_m = F**. If m also changes in txg F, those
changes go to the log space map of F (4.1), which the new U_m = F makes
applicable.

A metaslab with no log entries since U_m may have U_m moved to F without
writing anything to its space map.

Note that the debug entries a flush writes into the metaslab's own space map
carry txg F although they describe changes of earlier txgs.

### 4.3 Replay on import

To obtain the allocated set A_m of each metaslab m of each concrete top-level
vdev:

1. Reconstruct S_m from m's own space map (S14 4.3); S_m = ∅ if the
   metaslab array entry is 0.
2. Read U_m for every metaslab (2.3).
3. Read the index (2.1): the set of pairs (t, object). Sort by t ascending.
4. Start with A_m = S_m. For each log space map in ascending t, for each
   range entry in word order:
   - v = the entry's vdev field. If top-level vdev v is a `hole` or
     `indirect` vdev, ignore the entry (its contents were removed or
     remapped, S30).
   - m = ⌊(offset × 512) / 2^metaslab_shift(v)⌋.
   - If t < U_m, ignore the entry: it is already in m's own space map.
   - Otherwise apply it: allocation `A_m ← A_m ∪ R`, free `A_m ← A_m \ R`.

The order in which different metaslabs are processed does not matter; for one
metaslab, entries must be applied in ascending t and word order.

**Equivalent net form.** Keep for each metaslab two disjoint sets, unflushed
allocations UA_m and unflushed frees UF_m, both initially empty. For each
applicable entry with range R:

```
allocation:  UA_m ← UA_m ∪ (R \ UF_m),   UF_m ← UF_m \ R
free:        UF_m ← UF_m ∪ (R \ UA_m),   UA_m ← UA_m \ R
```

Then `A_m = (S_m \ UF_m) ∪ UA_m`. For correctly written pools both forms give
the same result, and

```
allocated bytes of m = alloc(m's space map) + |UA_m| − |UF_m|
```

A flush in txg F writes exactly UA_m as the allocation group and UF_m as the
free group (4.2).

**Read-only use.** Space maps are not needed to read data. A reader that never
allocates may skip log space maps (and metaslab space maps) entirely.

### 4.4 Cleanup of obsolete log space maps (writer)

Let `U_min` = the smallest non-zero U_m over all metaslabs of the pool. A log
space map of txg t < U_min holds no entry that applies to any metaslab
(**obsolete**). Writers free obsolete log space maps: in the same txg they
free the space map object (S14 4.9) and remove its index entry. Current
writers do this whenever they move some U_m forward, so obsolete logs can
exist briefly (for example after a vdev was removed); readers ignore them by
rule 4.3.

At pool export, current writers try to flush every metaslab first, so that a
cleanly exported pool usually has few applicable log entries. This is not
guaranteed (and never after a crash); readers always replay.

### 4.5 Worked example

Computed by the spec author. Top-level vdev 0 has `metaslab_shift` 29 and
`ashift` 12. Its unflushed-txg object holds, little-endian:

```
offset 0x18 (metaslab 3):  E8 03 00 00 00 00 00 00     U_3 = 1000
offset 0x28 (metaslab 5):  E6 03 00 00 00 00 00 00     U_5 = 998
```

and every other record is 0. The index ZAP has the entries

| Name | Value |
|---|---|
| `3e6` | 300 (log space map of txg 998) |
| `3e8` | 310 (txg 1000) |
| `3e9` | 311 (txg 1001) |

U_min = 998, so no log is obsolete. Log contents:

| Log txg | Words | Meaning |
|---:|---|---|
| 998 | `0x80040000000003E6` | debug: allocation, pass 1, txg 998 |
| 998 | `0xC00000000F000000`, `0x0000000000300800` | A vdev 0, offset 0x300800 × 512 = 0x60100000, run 16 × 512 = 0x2000 |
| 998 | `0xC000000007000000`, `0x0000000000500000` | A vdev 0, offset 0xA0000000, run 0x1000 |
| 1000 | `0x80040000000003E8` | debug: allocation, pass 1, txg 1000 |
| 1000 | `0xC00000001F000000`, `0x0000000000301000` | A vdev 0, `[0x60200000, 0x60204000)` |
| 1001 | `0x90040000000003E9` | debug: free, pass 1, txg 1001 |
| 1001 | `0xC000000007000000`, `0x8000000000300080` | F vdev 0, `[0x60010000, 0x60011000)` |

Replay:

- `[0x60100000, 0x60102000)` (txg 998): metaslab 0x60100000 >> 29 = 3;
  998 < U_3 = 1000 → ignored (already in metaslab 3's own space map).
- `[0xA0000000, 0xA0001000)` (txg 998): metaslab 5; 998 ≥ U_5 = 998 →
  applied: UA_5 = that range.
- `[0x60200000, 0x60204000)` (txg 1000): metaslab 3, 1000 ≥ 1000 → applied:
  UA_3 = that range.
- `[0x60010000, 0x60011000)` (txg 1001): metaslab 3, applied as a free. The
  range is not in UA_3, so UF_3 = that range (it must be allocated in S_3).

Result: A_3 = (S_3 \ [0x60010000, 0x60011000)) ∪ [0x60200000, 0x60204000);
allocated bytes of metaslab 3 = alloc(S_3's map) + 0x4000 − 0x1000.
A_5 = S_5 ∪ [0xA0000000, 0xA0001000).

If metaslab 5 is flushed in txg 1002, the writer appends two words to its own
space map: the debug entry (allocation, pass 1, txg 1002) `0x80040000000003EA`,
then the allocation entry for `[0xA0000000, 0xA0001000)` relative to
metaslab 5's base 0xA0000000 in 4096-byte units: offset 0, run 1 →
`0x0000000000000000`. UF_5 is empty, so no free group is written. U_5 becomes
1002, and the log space map of txg 1002 is created (index entry `3ea`) if
the txg had none yet. U_min becomes 1000, so the log of txg 998 is now
obsolete: object 300 is freed and the entry `3e6` removed, all in txg 1002.

(Note: the one-word entry `0x0000000000000000` is a valid allocation of the
first unit of the metaslab; an all-zero word is not "empty".)

### 4.6 Leaving the scheme (writer)

A writer that does not want to keep recording changes in log space maps may
leave the scheme in one txg F, sync pass 1, before recording any other space
map change of F and no later than the first txg in which it records any
allocation or free after opening the pool (it must have replayed the logs,
4.3, before allocating):

1. every metaslab with U_m ≠ 0 is flushed (4.2);
2. every U_m becomes 0 (records rewritten as 0, or the unflushed-txg object
   freed and its vdev ZAP entry removed);
3. every log space map is freed and its index entry removed;
4. optionally, the index is freed, `com.delphix:log_spacemap_zap` removed
   and the refcount of `log_spacemap` set to 0.

From F on, every change goes directly to the metaslab space maps (S14). The
result is valid: with an empty index and every U_m = 0, replay (4.3) gives
each metaslab's own space map. After step 4 the pool is identical to one in
which the feature was enabled and never used. The procedure and its reasons
are stated in S03 10.4.5.

## 5. Invariants and ordering rules

- `com.delphix:log_spacemap_zap` exists in the object directory exactly when
  feature `log_spacemap` is active; current writers never remove it (a
  writer may, by 4.6 step 4).
- Each index entry names a distinct log space map object, created in the txg
  of its key; all debug entries in it carry that txg.
- Log space maps contain only two-word range entries (plus debug and padding
  entries), with shift 9 and base 0; each range lies inside one metaslab of
  the named top-level vdev.
- For every metaslab with U_m ≠ 0, the index contains an entry for txg U_m
  (importing software requires it).
- U_m is non-decreasing over time for a metaslab while its vdev exists,
  except that 4.6 sets every U_m to 0 in the txg that frees every log space
  map; and U_m ≤ the txg of the latest synced uberblock.
- A metaslab's own space map contains every change of metaslab m made before
  txg U_m and no change made in a txg ≥ U_m. The log space maps of txgs ≥ U_m
  contain every change of m made in those txgs.
- No log entry refers to a metaslab whose U_m is 0.
- Log space maps with t < U_min are obsolete and may be freed at any time
  (index entry and object in the same txg).
- A flush (or condense) of metaslab m and the update of U_m happen in the same
  txg, in sync pass 1, before any change of that txg is recorded for m.
- The index, the log space map objects, the metaslab space maps and the
  unflushed-txg objects are all MOS objects; all updates of one txg become
  durable together with that txg's uberblock (S06, S16).
- Entries of top-level vdevs that later became `hole` or `indirect` remain in
  old logs and are ignored.
- The histograms of metaslab space maps include unflushed changes; the `alloc`
  fields of metaslab space maps do not (4.3).

## 6. Examples

To be filled from golden reference pools: a pool with `log_spacemap` active
after a crash-like export (log space maps not flushed): hexdumps of the
index ZAP, a log space map, an unflushed-txg object and the matching metaslab
space map, each with the pool image and offset.

## 7. Open questions

| # | Question | Status |
|---|---|---|
| Q1 | The unflushed-txg record is 8 bytes (one field). Confirm no released version stored a larger record, which would change the stride. | open |
| Q2 | After a clean export by current software, does the index always still contain the log of the newest U_m (required on import), possibly with no applicable entries? Confirm on a golden pool. | open |
| Q3 | Behaviour when a log entry names a top-level vdev index that does not exist, or a metaslab index ≥ N: treat as corruption (proposal). | open |
| Q4 | Whether any writer appends to a log space map in sync passes after pass 1 for flushes (current writers flush in pass 1 only). Readers do not depend on it. | open |

## 8. Revision history

| Revision | Date | Change |
|---:|---|---|
| 1 | — | initial draft |
| 2 | 2026-12-01 | 2.1: refcount and directory entry may be removed by a writer; 4.1: using the scheme is optional while the feature is not active; new 4.6: leaving the scheme; invariants adjusted |
