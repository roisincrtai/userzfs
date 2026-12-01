# S14 — Space maps

| | |
|---|---|
| Revision | 2 |
| Status | draft |
| Needed by | M3 |

## 1. Scope

A **space map** is a MOS object that records a sequence of allocations and
frees of ranges in some address space, as an append-only log of 64-bit
entries. The current allocated set is obtained by replaying the entries in
order. Each metaslab has one (S13); the pool-wide log space maps (S15), the
checkpoint (S32), indirect vdevs (S30) and dirty-time logs (S22) also use the
format.

This document covers:

- the space map object and its bonus header, including the histogram;
- the one-word (v1) entry, the two-word entry (feature `spacemap_v2`) and
  debug entries;
- how offsets and runs are encoded (units, base, shift) for each use;
- replaying entries to reconstruct an allocated set;
- the relation between the header's `length` and `alloc` fields and the
  entries;
- block size and block-boundary rules;
- the shape of a condensed space map and object replacement on condense;
- worked encoding and decoding examples.

Left to other documents:

- metaslab geometry, the metaslab array, allocation classes: S13;
- log space maps, unflushed txgs and replay across logs: S15;
- the deferred-free window and txg ordering: S16;
- dirty-time logs: S22; obsolete space maps: S30; checkpoint space maps: S32;
- dnode, bonus area and object byte order: S10; feature refcounts: S03.

Bit numbering: bit 0 is the least significant bit of a 64-bit word. "Bits
a–b" means bits a to b inclusive.

## 2. Structures

### 2.1 Space map object

| Property | Value |
|---|---|
| Object type | 8 (space map) |
| Bonus type | 7 (space map header) |
| Bonus length | 24 bytes (short header) or 320 bytes (full header, 2.2) |
| Data | a byte stream of 64-bit words: the entries (2.3) |
| Byteswap class (data and bonus) | uint64 |
| Data byte order | the B bit of the block pointer of each data block (S07) |
| Bonus byte order | that of the dnode block holding the dnode (S10) |
| Data block size | any; fixed per object (2.5) |

### 2.2 Header (bonus)

| Offset | Size | Type | Name | Meaning |
|---:|---:|---|---|---|
| 0 | 8 | uint64 | object | object number of this space map. Rewritten on each update; readers ignore it. |
| 8 | 8 | uint64 | length | number of bytes of valid entries, from offset 0 of the data. A multiple of 8. |
| 16 | 8 | int64 | alloc | signed net allocated bytes: (sum of runs of allocation entries) − (sum of runs of free entries), in bytes, over the valid entries (4.4) |
| 24 | 40 | uint64[5] | reserved | written as 0 |
| 64 | 256 | uint64[32] | histogram | free-segment histogram (4.6); only in the full header |

- **Short header** (24 bytes): fields `object`, `length`, `alloc` only.
  Written by current writers when feature `spacemap_histogram` is not enabled
  at the time the object is created. Any writer may also create it while the
  feature is enabled (S03 10.4.3).
- **Full header** (320 bytes): all fields. May be created only while
  `spacemap_histogram` is enabled; current writers create only this form
  then. Creating a space map with a full header increments the feature's
  refcount; freeing one decrements it (4.9).
- A reader distinguishes the two forms by the bonus length.

### 2.3 Entries

Entries are 64-bit words, read in order from data offset 0 up to `length`.
The two most significant bits (bits 62–63) select the kind:

| Bits 63–62 | Kind | Words |
|---|---|---:|
| 00 or 01 (bit 63 = 0) | one-word entry | 1 |
| 10 | debug entry | 1 |
| 11 | two-word entry (first word) | 2 |

Bit 62 of a one-word entry is the high bit of its offset field, so both 00
and 01 are one-word entries.

**One-word entry:**

| Bits | Width | Field | Meaning |
|---|---:|---|---|
| 63 | 1 | prefix | 0 |
| 16–62 | 47 | offset | start of the range in units of 2^shift, relative to the map's base (2.4) |
| 15 | 1 | type | 0 = allocation, 1 = free |
| 0–14 | 15 | run | length of the range in units of 2^shift, **bias +1**: units = field + 1 (1 … 32 768) |

**Debug entry:**

| Bits | Width | Field | Meaning |
|---|---:|---|---|
| 62–63 | 2 | prefix | binary 10 |
| 60–61 | 2 | action | type of the entries that follow: 0 = allocation, 1 = free (3.2) |
| 50–59 | 10 | sync pass | sync pass of the txg in which the following entries were written (1, 2, …) |
| 0–49 | 50 | txg | low 50 bits of the txg in which the following entries were written; **0 = padding entry** |

A debug entry carries no range. A **padding entry** is a debug entry with all
of action, sync pass and txg equal to 0: the word `0x8000000000000000`.

**Two-word entry:**

Word 1:

| Bits | Width | Field | Meaning |
|---|---:|---|---|
| 62–63 | 2 | prefix | binary 11 |
| 60–61 | 2 | reserved | written as 0 |
| 24–59 | 36 | run | length in units of 2^shift, **bias +1**: units = field + 1 (1 … 2³⁶) |
| 0–23 | 24 | vdev | top-level vdev index (log space maps, S15); written as 0 elsewhere and ignored |

Word 2:

| Bits | Width | Field | Meaning |
|---|---:|---|---|
| 63 | 1 | type | 0 = allocation, 1 = free |
| 0–62 | 63 | offset | start of the range in units of 2^shift, relative to the map's base |

A two-word entry needs feature `spacemap_v2` to be active (S03; it activates
when enabled). Space maps written while it is not active contain only
one-word and debug entries.

### 2.4 Base, size and shift of each kind of space map

The entry fields do not say which address space they describe; that follows
from who references the space map:

| Use | Referenced from | Base (byte at offset 0) | Size of the address space | shift | Entry kinds |
|---|---|---|---|---:|---|
| metaslab space map | metaslab array (S13) | `start(m)` of metaslab m (DVA offset) | `size(m)` | `ashift` of the top-level vdev | one-word; two-word when needed (4.5); vdev field 0 |
| log space map | `com.delphix:log_spacemap_zap` (S15) | DVA offset 0 of the vdev named in each entry | whole DVA space | 9 | two-word only; vdev field = top-level vdev index |
| checkpoint space map | `com.delphix:pool_checkpoint_sm` (S32) | DVA offset 0 | `asize` of the vdev | `ashift` | free entries (S32) |
| obsolete space map | `com.delphix:indirect_obsolete_sm` (S30) | DVA offset 0 | `asize` | 0 | S30 |
| dirty-time log | `DTL` key of a leaf vdev (S05, S22) | txg 0 | all txgs | 0 (units are txgs) | S22 |

For any entry: start = base + offset × 2^shift, length = run × 2^shift, and
the range is `[start, start + length)`.

### 2.5 Blocks

- The entries are stored in the object's data blocks of the object's data
  block size `b` (S10 4.2). Entry word k is at data offset 8k, in block
  ⌊8k / b⌋.
- **A two-word entry never straddles a block boundary.** If only one word is
  left in the current block when a two-word entry is to be written, that word
  is filled with a padding entry and the two-word entry starts at the next
  block.
- One-word entries and debug entries may occupy any word.
- Data beyond `length` is not part of the space map, whatever it contains
  (it can hold stale entries from before a truncation, 4.8).

Block sizes used by current writers (readers accept any size):

| Space map | Data block size | Indirect block size |
|---|---:|---:|
| metaslab, pool without `log_spacemap` enabled | 16 KiB | 16 KiB |
| metaslab, pool with `log_spacemap` enabled | 128 KiB | 16 KiB |
| log space map | 128 KiB | 16 KiB |
| checkpoint space map | 128 KiB | 16 KiB |
| dirty-time log | 4 KiB | 16 KiB |

## 3. Constants and enumerations

### 3.1 Field limits

| Quantity | Value |
|---|---|
| entry word size | 8 bytes |
| one-word offset field | 47 bits; largest offset 2⁴⁷ − 1 units |
| one-word run | 1 … 2¹⁵ = 32 768 units |
| two-word offset field | 63 bits; largest offset 2⁶³ − 1 units |
| two-word run | 1 … 2³⁶ units |
| two-word vdev field | 24 bits (top-level vdev 0 … 2²⁴ − 1) |
| debug sync pass field | 10 bits |
| debug txg field | 50 bits |
| short header | 24 bytes |
| full header | 320 bytes |
| histogram buckets | 32 |
| padding entry | 0x8000000000000000 |

### 3.2 Entry types and debug actions

| Value | Entry type (type bit) | Debug action | zdb prints |
|---:|---|---|---|
| 0 | allocation | allocation entries follow | `A` / `ALLOC` |
| 1 | free | free entries follow | `F` / `FREE` |
| 2 | — | not written by current writers | `CONDENSE` |
| 3 | — | invalid | `INVALID` |

The debug action is informative; the type bit of each entry decides its
meaning.

## 4. Algorithms

### 4.1 Decoding one entry

Given word w at word index k (k < length / 8):

1. If bit 63 = 0: one-word entry. offset = bits 16–62, type = bit 15,
   run = bits 0–14 + 1. Next entry at k + 1.
2. If bits 63–62 = 10: debug entry. If its txg field is non-zero, the current
   txg becomes that value and the current sync pass the sync pass field. A
   padding entry (txg 0) changes nothing. Next entry at k + 1.
3. If bits 63–62 = 11: two-word entry. run = bits 24–59 + 1, vdev =
   bits 0–23; read word k + 1 (which must exist below `length` and be in the
   same block): type = its bit 63, offset = its bits 0–62. Next entry at k + 2.

Then (one- and two-word entries) start = base + offset × 2^shift and
length = run × 2^shift (2.4). Each entry is annotated with the current txg
and sync pass from the most recent non-padding debug entry before it (0 if
none).

### 4.2 Validity of an entry

For a metaslab space map, every range entry satisfies:

- start ≥ base and start + length ≤ base + size(m) (the range lies inside the
  metaslab);
- start and length are multiples of 2^shift (always true by construction).

For a log space map, the range lies inside one metaslab of the named vdev
(S15). A reader treats a violation as corruption of that space map.

### 4.3 Reconstructing the allocated set

Let the address space be the range `[base, base + size)` of 2.4. Replay the
entries in word order, starting from the empty set:

```
A₀ = ∅
allocation entry with range R:   A ← A ∪ R
free entry with range R:         A ← A \ R
```

The **free set** is `[base, base + size) \ A`.

In a correctly written metaslab space map every allocation entry's range is
entirely free in the A at that point (R ∩ A = ∅), and every free entry's range
is entirely allocated (R ⊆ A). Replay of such a map never adds an existing
range or removes a missing one; a reader may treat a violation as corruption.

For a metaslab with log space maps in use, the metaslab's allocated set is A
from this replay combined with entries from the log space maps (S15 4.3).

### 4.4 `length` and `alloc`

- `length` = 8 × (number of words of entries), including debug and padding
  entries and both words of each two-word entry.
- `alloc` = Σ (run bytes of allocation entries) − Σ (run bytes of free
  entries) over the entries in `[0, length)`. It is signed; in log and
  checkpoint space maps it can be negative.
- For a metaslab space map, `alloc` = |A| (the byte size of the reconstructed
  allocated set), so 0 ≤ alloc ≤ size(m). Software derives the pool's
  allocated-space statistics from these fields, so a writer must keep them
  exact.
- An empty space map has `length` = 0 and `alloc` = 0. It describes an
  entirely free range.

### 4.5 Writing entries

A writer that records a set of ranges of one type in a txg appends, in this
order:

1. one debug entry: action = the type, sync pass = the current sync pass,
   txg = the txg being synced;
2. the ranges, each encoded as one or more entries of that type.

An empty set appends nothing, not even the debug entry. Allocations and frees
of one sync pass are written as two such groups, allocations first, then
frees. Current writers emit the ranges of a group in increasing offset order;
readers must not rely on any order.

**Choice of encoding.** With offset and run in units of 2^shift:

- If `spacemap_v2` is active and (offset ≥ 2⁴⁷ or run > 32 768 or a vdev
  index must be recorded): two-word entries.
- Otherwise: one-word entries.

**Splitting.** A range longer than the largest run of the chosen encoding is
written as consecutive entries of the same type: the first ones with the
largest run (32 768 or 2³⁶ units), the last with the remainder, each starting
where the previous one ended.

**Block rule.** Before a two-word entry, if exactly one word remains in the
current data block, write a padding entry (2.5).

After appending, `length` and `alloc` (4.4) are updated in the same txg, and
`object` is set to the object number.

### 4.6 Histogram

The full header's histogram describes the **free** segments of the range the
space map covers. Bucket i (0 ≤ i ≤ 31) counts free segments (maximal runs of
free bytes) of size S with

```
2^(i + shift) ≤ S < 2^(i + shift + 1)          for i < 31
```

and the last bucket collects larger segments by weight: a free segment with
`2^(j + shift) ≤ S < 2^(j + shift + 1)` for some j ≥ 31 adds `2^(j − 31)` to
bucket 31. Segments smaller than 2^shift cannot occur.

Status of the histogram:

- It is maintained only for metaslab space maps. In all other space maps
  (log, checkpoint, obsolete, dirty-time log) it stays 0.
- It is **advisory**: no reader needs it to reconstruct allocations, and it
  may be stale. It must not **hide free space**: importing software does
  not try to allocate in a metaslab it has not read when the histogram shows
  no free segment large enough. A writer therefore recomputes it exactly
  whenever it writes a full-header metaslab map after allocating in that
  metaslab; when it has only freed since the last exact value, adding one
  count per freed range is enough. An all-zero histogram is correct only for
  a metaslab without free space (S03 10.4.3). Over-counting is harmless. Current writers recompute it exactly when they sync a
  metaslab whose free set they hold in full (then it also counts free space
  that is still in the deferred-free window, S16, and, with log space maps,
  unflushed frees that are not yet entries of this map). Otherwise they only
  add the segments freed in that sync pass, so it can overcount until the
  next exact recomputation.
- It is reset to 0 whenever the space map is truncated (4.8).
- A short header has no histogram.

### 4.7 Condensed form

A writer may at any time replace the contents of a metaslab space map with an
equivalent shorter form ("condensing"). This happens only in sync pass 1 of a
txg t. The result, before any other entries of txg t, is:

1. a group of **allocation** entries covering the whole metaslab
   `[start(m), start(m) + size(m))` (one entry, or several if the run limit
   requires);
2. a group of **free** entries for the free segments of the metaslab as of
   the end of txg t − 1;
3. optionally, another group of **free** entries for further ranges that were
   free at the end of txg t − 1 but were not listed in step 2 (ranges in the
   deferred-free window, S16, and ranges already handed out for allocation in
   txgs ≥ t whose allocation entries will follow).

Each group starts with its debug entry (txg t, pass 1). The free ranges of
steps 2 and 3 are disjoint. After these, the ordinary entries of txg t follow
(allocation group, then free group). Replaying a condensed map (4.3) gives the
same allocated set as replaying the original map plus any unflushed log
entries for the metaslab (S15): condensing also counts as a flush.

A writer condenses only when the metaslab's free set is fully known. When to
condense is the writer's choice; current writers condense when the map has
become at least about twice as long as its condensed form would be and is
longer than a few blocks, or when the metaslab is completely allocated.

### 4.8 Truncation and object replacement

Condensing first truncates the map:

- If the existing object has the wanted data block size, the wanted indirect
  block size and the wanted header form (current writers want a full header
  while `spacemap_histogram` is enabled; a short header is always allowed),
  the
  object's data is freed, `length` and `alloc` become 0 and the histogram is
  zeroed. The object number stays the same.
- Otherwise the object is freed and a new space map object is created with
  the wanted sizes. The metaslab array entry (S13 2.2) is updated to the new
  object number in the same txg.

A pool whose space maps were created before `spacemap_histogram` was enabled
keeps short headers on those objects until they are replaced this way.

### 4.9 Feature refcounts

- `spacemap_histogram`: the refcount equals the number of space map objects
  (of every use in 2.4) that have a full header (bonus length 320). It is
  incremented when such an object is created and decremented when one is
  freed. Short-header objects never change it.
- `spacemap_v2`: activates on enable (S03); refcount handling is as for
  every activate-on-enable feature.

### 4.10 Worked examples

Computed by the spec author from the definitions above. Words are given as
integers; in a little-endian block the bytes are the integer's bytes from
least significant to most significant.

**Example 1: one-word allocation entry.** Metaslab 3 of a vdev with
`metaslab_shift` 29 and `ashift` 12: base = 3 × 2²⁹ = 0x60000000, unit 4096.
A block at DVA offset 0x60123000 with asize 0x3000:

| Field | Value | Encoded |
|---|---|---|
| offset | (0x60123000 − 0x60000000) / 4096 = 0x123 | 0x123 << 16 = 0x1230000 |
| type | allocation | 0 |
| run | 0x3000 / 4096 = 3 | 3 − 1 = 2 |

Word = `0x0000000001230002`; little-endian bytes `02 00 23 01 00 00 00 00`.
The free of the same block is `0x0000000001238002` (bit 15 set).

**Example 2: debug entries.**

| Action | Pass | Txg | Word |
|---|---:|---:|---|
| allocation | 1 | 4 | `0x8004000000000004` |
| free | 1 | 1441 (0x5A1) | `0x90040000000005A1` |
| allocation | 2 | 100 (0x64) | `0x8008000000000064` |
| padding | 0 | 0 | `0x8000000000000000` |

(Prefix 10 → 0x8000…; action 1 → 0x1000…; pass p → p × 2⁵⁰ =
p × 0x0004000000000000.)

**Example 3: decoding a one-word entry with the largest run.** Word
`0x0000000200017FFF` in metaslab 1 of a vdev with `metaslab_shift` 30 and
`ashift` 12 (base 0x40000000): bit 63 = 0 → one-word; offset = bits 16–62 =
0x20001; type = bit 15 = 0 → allocation; run = 0x7FFF + 1 = 32 768 units.
Range: start = 0x40000000 + 0x20001 × 4096 = 0x60001000, length =
32 768 × 4096 = 0x8000000 (128 MiB), so `[0x60001000, 0x68001000)`.

**Example 4: two-word entry.** Log space map (shift 9, base 0), allocation on
top-level vdev 2 at DVA offset 0x60123000, asize 0x3000:

| Field | Value |
|---|---|
| offset | 0x60123000 / 512 = 0x300918 |
| run | 0x3000 / 512 = 24 → field 23 = 0x17 |
| word 1 | 0xC000000000000000 + 0x17 × 2²⁴ + 2 = `0xC000000017000002` |
| word 2 | `0x0000000000300918` (free: `0x8000000000300918`) |

**Example 5: splitting without `spacemap_v2`.** Allocating a whole 512 MiB
metaslab at `ashift` 12 (131 072 units) needs four one-word entries:
offsets 0, 32 768, 65 536, 98 304, each with run field 0x7FFF:
`0x0000000000007FFF`, `0x0000000080007FFF`, `0x0000000100007FFF`,
`0x0000000180007FFF` (offset × 2¹⁶ plus 0x7FFF). With `spacemap_v2` active a single two-word entry is
written instead: word 1 = 0xC000000000000000 + (131 072 − 1) × 2²⁴ =
`0xC00001FFFF000000`, word 2 = `0x0000000000000000`.

**Example 6: padding at a block boundary.** In a space map with 16 KiB blocks
(2 048 words per block), if `length` = 16 376 (word 2 047 is the next free
word, the last of block 0) and a two-word entry must be written, word 2 047
becomes `0x8000000000000000` and the entry occupies words 2 048–2 049;
`length` becomes 16 400.

**Example 7: a condensed metaslab map and its replay.** Metaslab 2 of a vdev
with `metaslab_shift` 24 and `ashift` 12: base 0x2000000, size 16 MiB =
4 096 units. Allocated at the end of txg 99: `[0x2000000, 0x2010000)` and
`[0x2100000, 0x2101000)`; nothing deferred. Condensed in txg 100, pass 1:

| Word | Value | Meaning |
|---:|---|---|
| 0 | `0x8004000000000064` | debug: allocation, pass 1, txg 100 |
| 1 | `0x0000000000000FFF` | A offset 0, run 4 096 → `[0x2000000, 0x3000000)` |
| 2 | `0x9004000000000064` | debug: free, pass 1, txg 100 |
| 3 | `0x00000000001080EF` | F offset 0x10, run 240 → `[0x2010000, 0x2100000)` |
| 4 | `0x0000000001018EFE` | F offset 0x101, run 3 839 → `[0x2101000, 0x3000000)` |

Then the ordinary entries of txg 100, for an allocation of
`[0x2010000, 0x2012000)`:

| Word | Value | Meaning |
|---:|---|---|
| 5 | `0x8004000000000064` | debug: allocation, pass 1, txg 100 |
| 6 | `0x0000000000100001` | A offset 0x10, run 2 → `[0x2010000, 0x2012000)` |

Header: `length` = 56; `alloc` = (4 096 − 240 − 3 839 + 2) × 4096 = 19 × 4096
= 77 824 (0x13000). Replay: after word 1 A = whole metaslab; after word 4
A = `{[0x2000000, 0x2010000), [0x2100000, 0x2101000)}` (17 units); after
word 6 A = `{[0x2000000, 0x2012000), [0x2100000, 0x2101000)}`, 77 824 bytes.

Histogram after this txg (shift 12), if recomputed exactly: free segments
`[0x2012000, 0x2100000)` = 974 848 bytes (2¹⁹ ≤ S < 2²⁰ → bucket 7) and
`[0x2101000, 0x3000000)` = 15 724 544 bytes (2²³ ≤ S < 2²⁴ → bucket 11):
histogram[7] = 1, histogram[11] = 1, all others 0.

### 4.11 zdb display (test aid)

`zdb -mmmm` prints each word of a space map as `[n] ALLOC: txg T pass P` or
`[n] FREE: txg T pass P` for debug entries, `[n] PADDING` for padding, and
`[n] A range: <start>-<end> size: <len>` (or `F`) for range entries, with
start and end (inclusive) as absolute addresses (base added) and all three in
hexadecimal; two-word entries add `vdev: <v>`. It also prints the header's
`length` and `alloc` fields, and reports an inconsistency if the entries' net
sum differs from `alloc`.

## 5. Invariants and ordering rules

- Only the words in `[0, length)` are entries. `length` is a multiple of 8.
- `alloc` equals the signed net sum of the entries (4.4); for a metaslab map
  it equals the size of the allocated set and lies in `[0, size(m)]`.
- Every range entry of a metaslab map lies inside that metaslab.
- A two-word entry never crosses a data block boundary; the word before such a
  boundary is a padding entry when needed.
- Two-word entries occur only if `spacemap_v2` was active when they were
  written.
- Every allocation entry of a metaslab map covers only free space and every
  free entry only allocated space, at the point of replay (4.3).
- Entries are appended in the txg in which the change is recorded; the debug
  entry before each group carries that txg and sync pass. Entries of later
  txgs follow entries of earlier txgs. The space map header (bonus) and the
  data blocks are written in the same txg.
- A free entry written in txg t does not make the range reusable before the
  end of the deferred-free window (S16); the space map does not record that
  window.
- When the pool has a checkpoint, frees of blocks whose physical birth (S07 4.4) is at
  or before the checkpoint txg are recorded in the vdev's checkpoint space map instead of
  the metaslab map (S32).
- The histogram of a metaslab map counts free segments (4.6) and is zero in
  all other space maps.
- Condensing (4.7) happens in sync pass 1 only and produces a map whose
  replay equals the previous state.

## 6. Examples

To be filled from golden reference pools: hexdumps of a metaslab space map
with short and full headers, a condensed map, a map with two-word entries and
a padding entry at a block boundary, each with the pool image and offset.

## 7. Open questions

| # | Question | Status |
|---|---|---|
| Q1 | Debug action value 2 is displayed as `CONDENSE` by zdb. Did any released writer emit it? Readers ignore debug actions, so only golden-pool comparison depends on it. | open |
| Q2 | Confirm that bits 60–61 of the first word of a two-word entry are always 0 in pools written by every known implementation. | open |
| Q3 | Exact histogram values written by the reference writer (4.6) cannot be predicted without its in-memory state. Confirm that importing software never rejects a pool whose histograms are zero or inexact (they are advisory). | partly answered (rev. 2): not rejected, but a histogram that hides free space makes the importing software's allocator skip it (4.6); confirmation by test is S03 Q5 |
| Q4 | Dirty-time logs (shift 0, txg ranges) and obsolete space maps (shift 0, bytes) use this format with different semantics; the details belong to S22 and S30. | open (M9, M14) |
| Q5 | Debug entries keep only the low 50 bits of the txg. Irrelevant for practical pools; recorded for completeness. | closed |

## 8. Revision history

| Revision | Date | Change |
|---:|---|---|
| 1 | — | initial draft |
| 2 | 2026-12-01 | 2.2: a short header may be created while `spacemap_histogram` is enabled; 4.6: histograms must not hide free space; 4.8: wanted header form; 4.9: refcount counts full headers only; Q3 partly answered |
