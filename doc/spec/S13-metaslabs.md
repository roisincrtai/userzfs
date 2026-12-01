# S13 — Metaslabs and allocation classes

| | |
|---|---|
| Revision | 1 |
| Status | draft |
| Needed by | M3 |

## 1. Scope

The DVA address space of every concrete top-level vdev (S05, S07) is divided
into equal **metaslabs**. Each metaslab has its own space map (S14) that
records which of its bytes are allocated. Top-level vdevs belong to
**allocation classes**.

This document covers:

- the metaslab array object and its contents;
- metaslab geometry: size, count, the unused tail, the dRAID adjustment;
- the rule writers use to choose `metaslab_shift` for a new top-level vdev;
- where the allocatable range of a top-level vdev starts and ends;
- allocation classes (normal, special, dedup, log, embedded log) and how a
  top-level vdev's class is recorded on disk;
- the top-level vdev ZAP entries that concern allocation;
- deflated space accounting (the `deflate` object directory entry);
- the slop-space rule;
- minimum allocation sizes and when a DVA is a valid allocation with respect
  to metaslabs;
- which per-metaslab records are persistent.

Other documents hold the related details:

- vdev tree keys (`metaslab_array`, `metaslab_shift`, `ashift`, `asize`,
  `is_log`, `non_allocating`, `removing`, `min_alloc`), data area and label
  region: S05;
- DVA layout, gang headers and block pointer validity: S07;
- object directory entries (`deflate`, `com.delphix:log_spacemap_zap`,
  `com.delphix:vdev_zap_map`): S08;
- object types and the generic ZAP type: S10, S11;
- space map objects, entry encoding, condensing: S14;
- log space maps and the per-metaslab unflushed txg: S15;
- the deferred-free window and txg ordering: S16;
- raidz allocation size rounding: S21; dRAID: S29; device removal and
  indirect vdevs: S30; raidz expansion and anyRAID: S31; checkpoint: S32;
- the full list of per-vdev ZAP entries: S23.

Sizes are in bytes. KiB = 2¹⁰, MiB = 2²⁰, GiB = 2³⁰, TiB = 2⁴⁰ bytes.
`⌊x⌋` is rounding down, `log2` the base-2 logarithm.

## 2. Structures

### 2.1 Top-level vdev keys used here

From the vdev tree nvlist of each top-level vdev (S05 6.2), as stored in the
MOS configuration (S08), which is authoritative:

| Key | Meaning here |
|---|---|
| `asize` | size A of the vdev's DVA address space; DVA offsets are in `[0, A)` |
| `ashift` | allocation unit `2^ashift` |
| `metaslab_shift` | `s`; metaslab size `M = 2^s` |
| `metaslab_array` | MOS object number of the metaslab array (2.2); 0 if none |
| `is_log` | 1 = the vdev is in the log class (2.5) |
| `non_allocating` | present (1): no new allocations on this vdev |
| `removing` | present (1): device removal in progress (S30); no new allocations |
| `min_alloc` | smallest allocation unit, in bytes (S05; 2.7 below) |
| `com.delphix:vdev_zap_top` | MOS object number of the top-level vdev ZAP (2.4) |

A top-level vdev has metaslabs only if it is concrete (not `hole`, not
`indirect`, not `missing`), `metaslab_shift` ≠ 0 and `metaslab_array` ≠ 0.

### 2.2 Metaslab array object

| Property | Value |
|---|---|
| Location | MOS object named by `metaslab_array` of the top-level vdev |
| Object type | 2 (object array) |
| Bonus | none (bonus type 0, length 0) |
| Byteswap class | uint64 |
| Contents | array of uint64, one entry per metaslab |

| Byte offset | Size | Type | Meaning |
|---|---:|---|---|
| 8 × m | 8 | uint64 | MOS object number of the space map of metaslab m (S14), or 0 |

- Entries are in metaslab order: entry m belongs to metaslab m (2.3).
- Only entries 0 … N − 1 are meaningful (N from 2.3).
- **0 means the metaslab has no space map yet: it is entirely free.** A
  writer creates a metaslab's space map in the first txg in which something
  is allocated or freed in that metaslab, and stores the new object number in
  the entry in the same txg.
- Entries that were never written read as 0: a part of the object beyond its
  end or in a hole (S10 4.4) gives 0.
- An entry changes when the metaslab's space map object is replaced (S14
  4.8). The old object is freed in the same txg.
- The integers are in the byte order of the block that holds them (S07 B
  bit).
- The reference writer creates the object with the default data block size
  of 512 bytes (64 entries per block); readers must accept any block size.

### 2.3 Metaslab geometry

For a top-level vdev with `asize` A and `metaslab_shift` s, M = 2^s:

| Quantity | Value |
|---|---|
| metaslab size | M |
| number of metaslabs | N = ⌊A / M⌋ |
| metaslab m (0 ≤ m < N) | DVA offsets `[m × M, (m + 1) × M)` |
| covered range | `[0, N × M)` |
| unused tail | `[N × M, A)`, size `A − N × M` (< M); never allocated |

There is no partial last metaslab: the tail beyond the last whole metaslab is
not part of any metaslab and holds no allocations.

**dRAID adjustment.** On a `draid` top-level vdev, with
`G = (group width) × 2^ashift` (group width = data plus parity columns of a
redundancy group, S29), metaslab m has

```
start(m) = ⌈m × M / G⌉ × G
size(m)  = ⌊(M − (start(m) − m × M)) / G⌋ × G
```

and covers `[start(m), start(m) + size(m))`, which lies inside
`[m × M, (m + 1) × M)`. Every other vdev type has `start(m) = m × M` and
`size(m) = M`. Space maps of metaslabs use `start(m)` and `size(m)` (S14).

**anyRAID:** the metaslab size is limited to the tile size (S31); geometry is
otherwise as above.

### 2.4 Top-level vdev ZAP entries that concern allocation

The top-level vdev ZAP (type 0xC4, S08 4.4, S23) may contain:

| Entry name | Value | Meaning | Spec |
|---|---|---|---|
| `org.zfsonlinux:allocation_bias` | string: array of 1-byte integers, the characters followed by one NUL byte | allocation class: `log`, `special` or `dedup` (2.5) | here |
| `com.delphix:ms_unflushed_phys_txgs` | uint64 object number | per-metaslab unflushed txgs | S15 |
| `com.delphix:pool_checkpoint_sm` | uint64 object number | space map of space freed since the checkpoint | S32 |
| `com.delphix:indirect_obsolete_sm` | uint64 object number | obsolete space map of an indirect vdev | S30 |
| `com.delphix:obsolete_counts_are_precise` | uint64 | obsolete counts flag | S30 |

The allocation bias string is at most 63 characters plus the NUL (readers
may reject longer values).

### 2.5 Allocation classes

| Class | How it is recorded | Blocks a writer places there (policy) |
|---|---|---|
| normal | `is_log` = 0 and no `org.zfsonlinux:allocation_bias` entry (or a value other than `special`/`dedup`) | everything not placed in another class; fallback for all classes |
| log | `is_log` = 1 in the vdev tree. Current writers also store bias `log` in the top-level ZAP; older pools lack it. | intent-log blocks (S17) |
| special | bias `special` | metadata (types marked metadata in S10), indirect blocks of user data, level-0 user blocks no larger than the dataset's `special_small_blocks` (S20); dedup table blocks when there is no dedup class |
| dedup | bias `dedup` | dedup table blocks (S25) |
| embedded log | **not recorded** | intent-log blocks, in one metaslab of a normal top-level vdev (4.8) |
| special embedded log | **not recorded** | as embedded log, in one metaslab of a special top-level vdev |

The class of a top-level vdev is determined by (4.7): `is_log` first, then the
bias entry. The placement column describes writer policy; nothing on disk
records why a block is on a given vdev, and a reader reads every block through
its DVAs regardless of class.

Feature interaction:

- A writer records bias `special` or `dedup` only while feature
  `allocation_classes` (S03) is enabled. Each time it records such a bias
  (vdev added with that class, or the bias set later), it increments the
  feature's refcount. The refcount is never decremented, so the feature stays
  active once a special or dedup vdev has existed.
- Log vdevs need pool version ≥ 7 (separate intent logs); `allocation_classes`
  is not needed for them.

### 2.6 Persistent and non-persistent metaslab records

| Record | Persistent | Where |
|---|---|---|
| space map object of each metaslab | yes | metaslab array (2.2) |
| allocated ranges | yes | the metaslab's space map (S14), plus log space maps (S15) |
| net allocated bytes | yes | space map header `alloc` field (S14) |
| free-segment histogram | yes, advisory | space map header (S14 2.2) |
| unflushed txg | yes (feature `log_spacemap`) | per-vdev object (S15) |
| metaslab weight, fragmentation, group and class histograms | **no** | computed by software at run time |
| which metaslab is the embedded log metaslab | **no** | chosen at each pool load (4.8) |

### 2.7 Minimum allocation size

| Top-level vdev type | Allocation unit | Notes |
|---|---|---|
| disk, file, mirror | 2^ashift | |
| raidz | 2^ashift | allocated sizes are further rounded to multiples of (nparity + 1) × 2^ashift (S21 4.7) |
| draid | (data columns per group) × 2^ashift | S29 |

Every DVA offset and asize on a top-level vdev is a multiple of 2^ashift
(S05). The allocated size of a block is `asize(psize)` of the vdev: for disk,
file and mirror, psize rounded up to a multiple of 2^ashift; for raidz, S21
4.7; for dRAID, S29.

## 3. Constants and enumerations

### 3.1 Allocation bias strings

| String | Class |
|---|---|
| `log` | log |
| `special` | special |
| `dedup` | dedup |

### 3.2 Metaslab sizing parameters (writer policy, 4.1)

| Parameter | Value |
|---|---|
| default metaslab size | 2²⁹ (512 MiB) |
| minimum metaslab count aimed for | 16 |
| target metaslab count for mid-size vdevs | 200 |
| metaslab count limit for very large vdevs | 2¹⁷ (131 072) |
| smallest `metaslab_shift` | 24 (16 MiB: the largest block size, S07) |
| largest `metaslab_shift` before the count limit applies | 34 (16 GiB) |

### 3.3 Other constants

| Name | Value |
|---|---|
| metaslab array entry size | 8 bytes |
| reference size for the deflate ratio | 2¹⁷ = 131 072 bytes |
| deflate ratio of a non-raidz vdev | 512 |
| slop shift | 5 (1/32 of the pool) |
| minimum slop | 2²⁷ = 134 217 728 (128 MiB) |
| maximum slop | 2³⁷ = 137 438 953 472 (128 GiB) |
| embedded log: minimum metaslab count of the vdev | more than 64 metaslabs |

## 4. Algorithms

### 4.1 Choosing `metaslab_shift` (writer policy)

`metaslab_shift` is chosen once, when the top-level vdev's metaslab array is
first created (pool creation, vdev add, or the first configuration update of
a vdev that has no metaslab array yet), from the vdev's `asize` A at that
time. It is never changed afterwards; readers always use the stored value.
The rule below reproduces current writers so that new pools match golden
pools; other values are valid as long as the invariants of section 5 hold.

Let `hb(x) = ⌊log2 x⌋ + 1` for x ≥ 1 (the 1-based position of the highest set
bit), and `c = ⌊A / 2²⁹⌋`. Integer divisions round down.

1. If c < 16: `s = hb(⌊A / 16⌋) − 1`.
2. Else if c > 200: `s = hb(⌊A / 200⌋)`.
3. Else: `s = 29`.
4. If s < 24: s = 24.
   Else if s > 34: s = 34, and then, if `⌊A / 2³⁴⌋ > 131072`,
   `s = hb(⌊A / 131072⌋)`.
5. anyRAID only: `s = min(s, ⌊log2(tile size)⌋)` (S31).

Approximate effect: vdevs under 8 GiB get about 16 metaslabs (but never
smaller than 16 MiB), 8–100 GiB one per 512 MiB, 100 GiB–3 TiB about 200,
3 TiB–2 PiB one per 16 GiB, larger vdevs up to 131 072 metaslabs.

### 4.2 Metaslab count and vdev expansion

- N = ⌊A / M⌋ with the current `asize` (2.3).
- When the vdev grows (`asize` increases), new metaslabs N_old … N_new − 1
  are appended with the same shift. Their array entries are 0 until they are
  first used. Existing metaslabs never move or change size.
- `asize` may later decrease (for example when a device is replaced by a
  smaller one) but never below `N × M`: a vdev's minimum acceptable size is
  its `asize` rounded down to a multiple of M. So N never decreases while the
  vdev exists.

### 4.3 Allocatable range of a top-level vdev

- DVA offset 0 is the first byte of the vdev's allocatable space. For a disk,
  file or mirror top-level vdev it is byte 4 MiB of each leaf (start of the
  data area, S05 2.3). For raidz, dRAID and anyRAID, offset 0 is mapped to
  children by S21, S29, S31.
- The address space is `[0, asize)` (S07 4.10 check 9).
- Allocations are made only in `[start(0), start(N − 1) + size(N − 1))`,
  inside metaslabs. For non-dRAID vdevs that is `[0, N × M)`.
- The ranges `[N × M, asize)` (tail) and, on dRAID, the gaps between
  `m × M` and `start(m)` and after `start(m) + size(m)` are never allocated.

### 4.4 Metaslab of an offset

For a DVA offset o (bytes) on a top-level vdev with shift s:
`m = ⌊o / 2^s⌋` (equivalently `o >> s`). The offset is inside metaslab m's
range only if `m < N` and `start(m) ≤ o < start(m) + size(m)`.

### 4.5 When a DVA is a valid allocation

A DVA `<v, o, a, G>` (vdev v, byte offset o, allocated bytes a, gang bit G;
S07 2.2) is a correctly allocated DVA when all of these hold:

1. Top-level vdev v is concrete and has metaslabs (2.1).
2. The DVA's own allocation is the range `[o, o + L)` where
   - L = a for a normal DVA (G = 0);
   - L = the allocated size of a **512-byte** block on v (`asize(512)`, 2.7)
     for a gang DVA (G = 1): only the gang header is allocated at the DVA;
     the members are separate allocations with their own DVAs (S07 4.8).
3. o and L are multiples of 2^ashift of v (raidz: L also a multiple of
   (nparity + 1) × 2^ashift, S21).
4. The range lies inside **one** metaslab: with m = ⌊o / M⌋, m < N and
   `start(m) ≤ o` and `o + L ≤ start(m) + size(m)`. An allocation never
   crosses a metaslab boundary.
5. The range is allocated in metaslab m: it is contained in the allocated
   set reconstructed from the metaslab's space map (S14 4.3) and the log space
   maps (S15 4.3).
6. Distinct live allocations do not overlap. (The same DVA may be referenced
   by several block pointers through dedup or block cloning, S25, S26; that is
   one allocation.)

A new allocation by a writer additionally requires that v is not
`non_allocating`, not `removing`, and that the range was free and is not
within the deferred-free window (S16).

### 4.6 Deflated space accounting

The object directory entry `deflate` (S08) says how dataset space accounting
converts allocated bytes:

- `deflate` = 1: space charged for a DVA is its **deflated size**;
- `deflate` absent or 0: the allocated size itself.

Pools created at version ≥ 3 have `deflate` = 1. A pool upgraded across
version 3 gets `deflate` = 1 only if none of its top-level vdevs had a deflate
ratio other than 512 at the time.

**Deflate ratio** of a top-level vdev v (a constant of the vdev):

```
ratio(v) = ⌊ 131072 / (asize_v(131072) / 512) ⌋
```

where `asize_v(131072)` is the allocated size of a 128 KiB block on v at its
original geometry (for an expanded raidz vdev, the layout before any
expansion, S31). For disk, file and mirror vdevs the ratio is 512.

**Deflated size** of a DVA with allocated size a on vdev v:

```
dsize = (a / 512) × ratio(v)
```

The deflated size of a block pointer is the sum over its DVAs. These sizes are
the values summed into dataset and dnode space fields (S10 4.8, S18).

### 4.7 Determining the class of a top-level vdev

1. If `is_log` = 1: log class.
2. Else, look up `org.zfsonlinux:allocation_bias` in the top-level vdev ZAP
   (`com.delphix:vdev_zap_top`; only when `com.delphix:has_per_vdev_zaps` is
   present in the configuration, S08):
   - `special` → special class;
   - `dedup` → dedup class;
   - absent, or any other value → normal class.
3. Holes and indirect vdevs belong to no class.

A non-log vdev never carries bias `log`; a log vdev never carries `special`
or `dedup`.

### 4.8 Embedded log metaslab (writer policy)

Not recorded on disk. Current writers, each time they load a pool or add
metaslabs, take one metaslab of every normal-class and special-class
top-level vdev that has more than 64 metaslabs, and use it only for
intent-log blocks. They choose, among the metaslabs added in that step, the
one with the smallest allocated byte count (the lowest index on ties). Because
the choice is not stored, intent-log blocks of earlier imports may be in any
metaslab, and a reader must not infer anything from their position.

### 4.9 Class space and slop space (policy)

These values are not stored. They define the space a writer reports as
available and the point at which it refuses ordinary writes.

- **Normal class space** D_n: the sum, over the metaslabs of all normal-class
  top-level vdevs except the embedded log metaslabs, of `size(m)` converted to
  deflated bytes (4.6, `size(m) / 512 × ratio`; raw bytes if `deflate` is not
  set), minus the space of `non_allocating` normal vdevs.
- **Embedded log space** E: the same sum over the embedded log metaslabs
  (normal and special vdevs).
- **Slop:**

  ```
  s1   = min( ⌊D_n / 32⌋ , 128 GiB )
  s2   = s1 − min( E , ⌊s1 / 2⌋ )
  slop = max( s2 , min( ⌊D_n / 2⌋ , 128 MiB ) )
  ```

- Ordinary writes fail with "no space" when they would leave less than `slop`
  free. Certain administrative operations and removals may use up to half the
  slop (limit `slop/2`), operations that are expected to free space up to
  three quarters (limit `slop/4`), and a few critical operations ignore it.
- Space reported as available is computed from the pool's deflated space
  (normal class space, plus the allocated space of the special and dedup
  classes and dedup/clone savings) minus checkpointed space, minus deferred
  frees (S16), minus the applicable slop limit.

### 4.10 Worked examples

Computed by the spec author from the rules above.

**Example 1: metaslab shift and count.** Single-disk top-level vdevs, so
`asize` = A_dev − 4.5 MiB (S05 2.3, 8.1):

| Device size | `asize` A | c = ⌊A/2²⁹⌋ | Rule | s | N = ⌊A/2^s⌋ | Unused tail A − N·2^s |
|---|---:|---:|---|---:|---:|---:|
| 64 MiB | 62 390 272 | 0 | 1: hb(3 899 392) − 1 = 21 → raised to 24 | 24 | 3 | 12 058 624 |
| 1 GiB | 1 069 023 232 | 1 | 1: hb(66 813 952) − 1 = 25 | 25 | 31 | 28 835 840 |
| 10 GiB | 10 732 699 648 | 19 | 3 | 29 | 19 | 532 152 320 |
| 100 GiB + 4.5 MiB | 107 374 182 400 | 200 | 3 | 29 | 200 | 0 |

For A = 2⁴⁰ (1 TiB): c = 2048 > 200, ⌊2⁴⁰/200⌋ = 5 497 558 138, hb = 33, so
s = 33 and N = 128. For A = 2⁴²: hb(21 990 232 555) = 35 > 34 → s = 34,
⌊2⁴²/2³⁴⌋ = 256 ≤ 131 072, N = 256. For A = 2⁵²: s would be 45 → 34, then
⌊2⁵²/2³⁴⌋ = 262 144 > 131 072, so s = hb(2³⁵) = 36 and N = 65 536.

**Example 2: metaslab of a DVA.** vdev with s = 29, DVA offset 0x60123000:
m = 0x60123000 >> 29 = 3; metaslab 3 covers [0x60000000, 0x80000000). An
asize of 0x3000 ends at 0x60126000 ≤ 0x80000000: inside one metaslab. A DVA at
offset 0x7FFFF000 with asize 0x2000 would cross into metaslab 4 and is
invalid.

**Example 3: metaslab array.** A little-endian metaslab array whose first 24
bytes are
`2A 01 00 00 00 00 00 00  00 00 00 00 00 00 00 00  31 01 00 00 00 00 00 00`
says: metaslab 0 uses space map object 298 (0x12A), metaslab 1 has no space
map (entirely free), metaslab 2 uses object 305 (0x131).

**Example 4: deflate ratios** (ashift 12, sizes from S21 4.7):

| Vdev | asize(128 KiB) | asize / 512 | ratio | dsize of a 196 608-byte DVA |
|---|---:|---:|---:|---:|
| disk or mirror | 131 072 | 256 | 512 | 196 608 |
| raidz1, 3 children | 196 608 | 384 | 341 | 384 × 341 = 130 944 |
| raidz1, 5 children | 163 840 | 320 | 409 | 384 × 409 = 157 056 |
| raidz2, 6 children | 196 608 | 384 | 341 | 130 944 |

**Example 5: dRAID metaslab bounds.** Group width 10, ashift 12
(G = 40 960), s = 29 (M = 536 870 912):

| m | m × M | start(m) | size(m) | end |
|---:|---:|---:|---:|---:|
| 0 | 0 | 0 | 536 862 720 (13 107 × G) | 536 862 720 |
| 1 | 536 870 912 | 536 903 680 (13 108 × G) | 536 821 760 (13 106 × G) | 1 073 725 440 |

**Example 6: slop.** Single-disk pools (ratio 512, so deflated = raw):

| Vdev | Metaslabs | Embedded log | D_n | E | s1 | s2 | slop |
|---|---|---|---:|---:|---:|---:|---:|
| 1 GiB disk | 31 × 32 MiB | no (31 ≤ 64) | 1 040 187 392 | 0 | 32 505 856 | 32 505 856 | 134 217 728 |
| 10 GiB disk | 19 × 512 MiB | no | 10 200 547 328 | 0 | 318 767 104 | 318 767 104 | 318 767 104 |
| A = 2⁴⁰ | 128 × 8 GiB | yes, one | 127 × 2³³ = 1 090 921 693 184 | 8 589 934 592 | 34 091 302 912 | 25 501 368 320 | 25 501 368 320 |

## 5. Invariants and ordering rules

- `metaslab_shift` of a top-level vdev never changes while the vdev exists,
  and is at least 24 in pools written by current software.
- N = ⌊asize / 2^metaslab_shift⌋ never decreases; `asize ≥ N × M`.
- The metaslab array is created in the first txg in which the top-level vdev
  is synced, and `metaslab_array` in the configuration is updated in the same
  txg (the configuration, and the labels of that vdev, are rewritten, S05,
  S06).
- Every non-zero metaslab array entry names a distinct space map object
  (type 8, S14); no space map object is shared between metaslabs or with any
  other user.
- A metaslab's space map entry is written in the same txg as the first
  entries of that space map.
- Every allocation lies inside one metaslab (4.5). Nothing is allocated in
  the unused tail or, on dRAID, outside `[start(m), start(m) + size(m))`.
- `is_log` = 1 exactly for log-class vdevs. Bias `special`/`dedup` exists only
  if feature `allocation_classes` was enabled when it was written, and the
  feature's refcount is at least the number of times such a bias was
  recorded.
- When a log vdev is removed it becomes a `hole`; its metaslab array, space
  maps and top-level ZAP are freed in the txg that completes the removal. When
  a normal vdev is removed it becomes `indirect`; its metaslab array and space
  maps are freed (S30).
- The embedded log choice, weights and fragmentation are not stored; two
  imports of the same pool may make different choices.

## 6. Examples

To be filled from golden reference pools: the vdev tree of a single-disk, a
mirror, a raidz1 and a pool with log, special and dedup vdevs (with the
`org.zfsonlinux:allocation_bias` entries of their top-level ZAPs), and a
hexdump of a metaslab array, each with the pool image and offset.

## 7. Open questions

| # | Question | Status |
|---|---|---|
| Q1 | The sizing rule in 4.1 is the current writers' rule. Older releases used other constants (for example a fixed target of about 200 metaslabs without the 512 MiB floor). The format does not depend on it; record, for golden-pool comparison, which rule each reference pool was created with. | open |
| Q2 | Can a pool written by older software have `metaslab_shift` < 24? Readers should accept any shift ≥ ashift; confirm whether writers must handle such vdevs (blocks up to 16 MiB could then not fit a metaslab). | open |
| Q3 | dRAID group width (data + parity columns) and `asize` for dRAID: to be confirmed and specified in S29. | open (M14) |
| Q4 | anyRAID tile size and its cap on `metaslab_shift`: S31. | open (M14) |
| Q5 | Confirm on golden pools that log vdevs created by current tools carry `org.zfsonlinux:allocation_bias` = `log`, and that pools created before per-vdev ZAPs have no bias entries. | open |
| Q6 | The deflate ratio of an expanded raidz vdev: confirm that "original geometry" (4.6) is the width before the first expansion, to be cross-checked with S31. | open (M9) |
| Q7 | Slop and embedded log rules (4.8, 4.9) changed between releases (older releases had no maximum slop and no embedded log class). They are policy only; libuserzfs follows the current rule unless a compatibility need appears. | open |
| Q8 | Confirm on golden pools that the metaslab array uses 512-byte data blocks (informative for byte-exact comparison only). | open |
