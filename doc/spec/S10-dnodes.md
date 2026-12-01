# S10 — Dnodes and block trees

| | |
|---|---|
| Revision | 2 |
| Status | draft |
| Needed by | M1 |

## 1. Scope

A **dnode** describes one object: its type, its block size, and the root of
its **block tree** (block pointers to data blocks, possibly through
indirect blocks), plus a **bonus area** for small type-specific data and
optionally a **spill block pointer**. This document covers:

- the dnode layout, including large (multi-slot) dnodes;
- where the block pointers, bonus area and spill pointer sit;
- the mapping from a byte offset in an object to a level-0 block and the path
  of indirect blocks leading to it, and what holes mean at each level;
- the complete object-type enumeration, the "new-style" type encoding, the
  bonus types in use, and the **byteswap class** of each type.

Left to other documents:

- block pointers, holes and fill counts: S07;
- where dnodes live (dnode array, meta-dnode, object-set root): S09;
- contents of each object type: the documents named in 3.6;
- ZAP format and its byte-order rules: S11;
- system attributes stored in the bonus area and spill block: S34;
- user/group/project accounting: S37; encryption of dnode blocks: S28.

Bit numbering: bit 0 is the least significant bit.

## 2. Structures

### 2.1 Dnode core (first 64 bytes)

A dnode is 512 × (1 + extra slots) bytes. All multi-byte integers are in the
byte order of the block that holds the dnode (the dnode block, or the
object-set root, S09).

| Offset | Size | Type | Field | Meaning |
|---:|---:|---|---|---|
| 0 | 1 | uint8 | type | object type (3.4, 3.5); 0 = free slot |
| 1 | 1 | uint8 | indirect block shift | log₂ of the indirect block size in bytes (10 … 17 on disk; current writers 12 … 17; 3.1) |
| 2 | 1 | uint8 | levels | number of levels of the block tree, ≥ 1 for an allocated dnode; 1 = the dnode's block pointers point at data blocks |
| 3 | 1 | uint8 | nblkptr | number of block pointers in the dnode, 1 … 3 |
| 4 | 1 | uint8 | bonus type | object type describing the bonus area (3.7); 0 = none |
| 5 | 1 | uint8 | checksum | per-object checksum algorithm (S02); 0 = inherit from the dataset |
| 6 | 1 | uint8 | compression | per-object compression algorithm (S04); 0 = inherit from the dataset |
| 7 | 1 | uint8 | flags | bit flags (2.3) |
| 8 | 2 | uint16 | data block size | data (level-0) block size in units of 512 bytes, **no bias**: bytes = value × 512 |
| 10 | 2 | uint16 | bonus length | number of valid bytes in the bonus area |
| 12 | 1 | uint8 | extra slots | number of 512-byte slots used after the first: dnode size = 512 × (1 + extra slots) |
| 13 | 3 | — | padding | zero |
| 16 | 8 | uint64 | max block id | largest level-0 block id that may hold data (4.3) |
| 24 | 8 | uint64 | used | space allocated to the object: in bytes if flag bit 0 is set, else in units of 512 bytes (4.8) |
| 32 | 32 | — | padding | zero (four uint64; covered by the MAC in encrypted datasets, S28) |
| 64 | … | — | tail | block pointers, bonus area, spill pointer (2.2) |

### 2.2 Tail: block pointers, bonus area, spill pointer

Let `n` = nblkptr, `k` = 1 + extra slots (number of slots), and
`Z = 512 × k` (dnode size in bytes).

| Region | Offset | Size | Present |
|---|---:|---:|---|
| block pointer i (i = 0 … n−1) | 64 + 128 i | 128 | always |
| bonus area | 64 + 128 n | bonus length (valid bytes); the region extends to the spill pointer or to the end of the dnode | if bonus length > 0 |
| spill block pointer | Z − 128 | 128 | if flag bit 2 is set |

Maximum bonus length:

```
max_bonus = Z − (64 + 128 n)            without spill pointer
max_bonus = Z − (64 + 128 n) − 128      with spill pointer
```

Bytes of the bonus region beyond bonus length are zero.

For a 512-byte dnode:

| nblkptr | bonus offset | max bonus (no spill) | max bonus (spill) |
|---:|---:|---:|---:|
| 1 | 192 | 320 | 192 (spill at 384) |
| 2 | 320 | 192 | 64 (spill at 384) |
| 3 | 448 | 64 | spill not possible |

For a dnode of k slots with nblkptr 1: bonus offset 192, max bonus
512k − 192 (512k − 320 with spill, spill at 512k − 128). The largest dnode
(k = 32, 16384 bytes) allows 16192 bonus bytes.

The **spill block** is a single level-0 block (pointed to by the spill block
pointer) that holds system-attribute data which does not fit in the bonus
area (S34). Its block pointer has type = the dnode's bonus type and level 0.

### 2.3 Dnode flags (offset 7)

| Bit | Meaning when set |
|---:|---|
| 0 | the used field is in bytes (otherwise in units of 512 bytes) |
| 1 | the object's space usage has been charged to the user-used and group-used objects (S37) |
| 2 | a spill block pointer is present at Z − 128 |
| 3 | the object has been counted in the user/group/project object-count accounting (S37) |
| 4–7 | reserved, written as 0 |

Only bit 2 is **portable** (preserved by raw encrypted send and covered by
the dnode block's authentication as a portable field, S28).

### 2.4 Large dnodes

- A dnode may use 1 to 32 slots (512 to 16384 bytes); extra slots 0 … 31.
  Values above 0 require the dataset feature `large_dnode` (S03).
- A dnode never crosses a dnode-block boundary (S09).
- Slots covered by a dnode after its first slot are **interior slots**. Their
  bytes are part of that dnode (tail region) and have no meaning on their own.
  How a reader distinguishes first, interior and free slots is in S09 4.5.
- Dnodes of different sizes can be mixed in one dnode block.
- nblkptr is at most 3 for every dnode size; the extra space goes to the
  bonus area.

## 3. Constants and enumerations

### 3.1 Sizes and limits

| Name | Value |
|---|---|
| slot (minimum dnode) size | 512 bytes |
| maximum dnode size | 16384 bytes (32 slots) |
| dnode core size | 64 bytes |
| block pointer size | 128 bytes |
| maximum nblkptr | 3 |
| indirect block shift | 10 (1 KiB) … 17 (128 KiB) can occur on disk; current writers use 12 … 17 (below) |
| block pointers per indirect block | 2^(indirect block shift − 7): 8 … 1024 |
| data block size | 512 bytes … 16 MiB, multiple of 512 (above 128 KiB requires `large_blocks`) |
| maximum levels | 12 for indirect block shift ≥ 12; up to 20 for shifts 10 and 11 (4.5) |
| largest object number | 2⁴⁸ − 1 |
| largest object size | 2⁶⁴ bytes |

**Indirect block shifts found in real pools.** The shift is chosen per object
when it is allocated, clamped by the writing software to its supported range.

| Writers | Range the software allows | Default shift | Other shifts the software itself uses |
|---|---|---|---|
| current writers (since about 2016) | 12 … 17 | 17 | 14 for space-map objects (S14; before about 2018 they used the default); 15 for dedup-table ZAPs (S25); 13 for block-reference-table ZAPs (S26) |
| writers of about 2015–2016 | 12 … 14 | 14 | — |
| original format and early writers | 10 … 14 | 14 | — |

- Pools created by older writers keep their objects' shifts: an object
  allocated with shift 14 keeps 14 after the pool is imported by a newer
  writer (the shift can change only while the object has one level).
- Shifts other than the defaults appear when an administrator changed the
  default (all writers allow it, within their range) or set the dedup/clone
  table shifts; the range limits above still apply. A received stream (S24)
  carries each object's shift, and current writers accept 12 … 17 from it.
- So the minimum seen over all writers and versions is **10**, the maximum
  **17**. No known writer of pool versions 1–28 or 5000 writes a shift above 17 or below 10. Readers
  accept 10 … 17 and treat other values as corrupt.

### 3.2 Byteswap classes

A byteswap class says how the multi-byte integers of a block are laid out, so
that a reader of the other byte order can decode it (4.7). zdb prints the
class name for new-style types.

| Value | zdb name | Contents |
|---:|---|---|
| 0 | uint8 | bytes only; no conversion |
| 1 | uint16 | array of 16-bit integers |
| 2 | uint32 | array of 32-bit integers |
| 3 | uint64 | array of 64-bit integers |
| 4 | zap | ZAP block; conversion depends on the block kind (S11) |
| 5 | dnode | array of dnodes (4.7) |
| 6 | objset | object-set root (S09 4.3) |
| 7 | znode | legacy znode structure (S34) |
| 8 | oldacl | array of old-format ACEs (S36) |
| 9 | acl | new-format ACL (S36) |

Values 10 … 31 are invalid.

### 3.3 Type properties

Each object type has three properties:

- **byteswap class** (3.2);
- **metadata:** blocks of the type are metadata. A block counts as metadata
  if its level is > 0 or its type is metadata. Writers apply metadata
  policies to it (metadata checksum and compression rules, S02/S04; extra
  copies, S20; special allocation class, S13). Readers do not need it.
- **encrypted:** in an encrypted dataset, level-0 blocks of the type are
  encrypted; level-0 blocks of other types are only authenticated (S07 2.7,
  S28).

### 3.4 Object types (legacy numbering, 0 … 53)

The name column is the name zdb prints. M = metadata, E = encrypted.

| Value | zdb name | Byteswap | M | E | Notes |
|---:|---|---|:---:|:---:|---|
| 0 | unallocated | uint8 | ✓ | | free dnode; gang members (S07) |
| 1 | object directory | zap | ✓ | | MOS object 1 (S08) |
| 2 | object array | uint64 | ✓ | | S08, S13 |
| 3 | packed nvlist | uint8 | ✓ | | XDR nvlist (S01), e.g. MOS config |
| 4 | packed nvlist size | uint64 | ✓ | | bonus of type 3 |
| 5 | bpobj | uint64 | ✓ | | block-pointer list (S16) |
| 6 | bpobj header | uint64 | ✓ | | bonus of type 5 |
| 7 | SPA space map header | uint64 | ✓ | | bonus of type 8 |
| 8 | SPA space map | uint64 | ✓ | | S14 |
| 9 | ZIL intent log | uint64 | ✓ | ✓ | intent-log blocks (S17) |
| 10 | DMU dnode | dnode | ✓ | ✓ | dnode blocks of the meta-dnode (S09) |
| 11 | DMU objset | objset | ✓ | | object-set root block (S09) |
| 12 | DSL directory | uint64 | ✓ | | S18 (also its bonus type) |
| 13 | DSL directory child map | zap | ✓ | | S18 |
| 14 | DSL dataset snap map | zap | ✓ | | S18 |
| 15 | DSL props | zap | ✓ | | S20 |
| 16 | DSL dataset | uint64 | ✓ | | S18 (also its bonus type) |
| 17 | ZFS znode | znode | ✓ | | legacy file attributes, as bonus type (S34) |
| 18 | ZFS V0 ACL | oldacl | ✓ | ✓ | S36 |
| 19 | ZFS plain file | uint8 | | ✓ | regular file data |
| 20 | ZFS directory | zap | ✓ | ✓ | S35 |
| 21 | ZFS master node | zap | ✓ | | S33 |
| 22 | ZFS delete queue | zap | ✓ | ✓ | S33 |
| 23 | zvol object | uint8 | | ✓ | volume data (S12) |
| 24 | zvol prop | zap | ✓ | | S12 |
| 25 | other uint8[] | uint8 | | ✓ | test tools only |
| 26 | other uint64[] | uint64 | | ✓ | test tools only |
| 27 | other ZAP | zap | ✓ | | test tools only |
| 28 | persistent error log | zap | ✓ | | S22 |
| 29 | SPA history | uint8 | ✓ | | pool history ring (S08) |
| 30 | SPA history offsets | uint64 | ✓ | | bonus of type 29 |
| 31 | Pool properties | zap | ✓ | | S20 |
| 32 | DSL permissions | zap | ✓ | | S20 |
| 33 | ZFS ACL | acl | ✓ | ✓ | S36 |
| 34 | ZFS SYSACL | uint8 | ✓ | ✓ | S36 |
| 35 | FUID table | uint8 | ✓ | ✓ | packed nvlist (S36) |
| 36 | FUID table size | uint64 | ✓ | | bonus of type 35 |
| 37 | DSL dataset next clones | zap | ✓ | | S18 |
| 38 | scan work queue | zap | ✓ | | S22 |
| 39 | ZFS user/group/project used | zap | ✓ | ✓ | S37 |
| 40 | ZFS user/group/project quota | zap | ✓ | ✓ | S37 |
| 41 | snapshot refcount tags | zap | ✓ | | user holds (S18) |
| 42 | DDT ZAP algorithm | zap | ✓ | | S25 |
| 43 | DDT statistics | zap | ✓ | | S25 |
| 44 | System attributes | uint8 | ✓ | ✓ | SA bonus and spill blocks (S34) |
| 45 | SA master node | zap | ✓ | ✓ | S34 |
| 46 | SA attr registration | zap | ✓ | ✓ | S34 |
| 47 | SA attr layouts | zap | ✓ | ✓ | S34 |
| 48 | scan translations | zap | ✓ | | S22 |
| 49 | deduplicated block | uint8 | | ✓ | never the type of a stored object; appears in block pointers reconstructed from dedup-table entries (S25) |
| 50 | DSL deadlist map | zap | ✓ | | S19 |
| 51 | DSL deadlist map hdr | uint64 | ✓ | | bonus of type 50 |
| 52 | DSL dir clones | zap | ✓ | | S18 |
| 53 | bpobj subobj | uint64 | ✓ | | S16 |

No value from 54 to 127 is valid. New object types are never added to this
table; they use the new-style encoding (3.5).

### 3.5 New-style object types (128 … 255)

A type byte with bit 7 set encodes its properties directly:

| Bits | Meaning |
|---|---|
| 7 | 1 = new-style type |
| 6 | metadata |
| 5 | encrypted |
| 0–4 | byteswap class (3.2); must be < 10 |

The named combinations (only byteswap classes 0–4 are used):

| Value | Class | M | E | zdb name |
|---:|---|:---:|:---:|---|
| 0x80 | uint8 | | | uint8 |
| 0x81 | uint16 | | | uint16 |
| 0x82 | uint32 | | | uint32 |
| 0x83 | uint64 | | | uint64 |
| 0x84 | zap | | | zap |
| 0xA0 | uint8 | | ✓ | uint8 |
| 0xA1 | uint16 | | ✓ | uint16 |
| 0xA2 | uint32 | | ✓ | uint32 |
| 0xA3 | uint64 | | ✓ | uint64 |
| 0xA4 | zap | | ✓ | zap |
| 0xC0 | uint8 | ✓ | | uint8 |
| 0xC1 | uint16 | ✓ | | uint16 |
| 0xC2 | uint32 | ✓ | | uint32 |
| 0xC3 | uint64 | ✓ | | uint64 |
| 0xC4 | zap | ✓ | | zap |
| 0xE0 | uint8 | ✓ | ✓ | uint8 |
| 0xE1 | uint16 | ✓ | ✓ | uint16 |
| 0xE2 | uint32 | ✓ | ✓ | uint32 |
| 0xE3 | uint64 | ✓ | ✓ | uint64 |
| 0xE4 | zap | ✓ | ✓ | zap |

The meaning of a new-style object is given by where it is referenced (for
example a MOS directory entry or a feature's document), not by its type.
Commonly used: 0xC4 (metadata ZAP: feature objects, vdev ZAPs, ...), 0xC3
(metadata uint64 array, and as a bonus type for several MOS objects), 0xC2.

### 3.6 Validity of a type value

A type byte t is valid if t < 54, or t ≥ 128 and (t mod 32) < 10. All other
values are invalid in block pointers and allocated dnodes (S07 4.10).

### 3.7 Bonus types

The bonus type is an object-type value (3.4, 3.5). It determines how the
bonus area is interpreted and converted (4.7). Bonus types in use:

| Bonus type | Used with object type | Bonus contents |
|---|---|---|
| 0 (none) | most ZAP and data objects | bonus length 0 |
| 4 packed nvlist size | 3 packed nvlist | size of the packed nvlist (S08) |
| 6 bpobj header | 5 bpobj | S16 |
| 7 SPA space map header | 8 SPA space map | S14 |
| 12 DSL directory | 12 DSL directory | S18 |
| 16 DSL dataset | 16 DSL dataset | S18 |
| 17 ZFS znode | 19 ZFS plain file, 20 ZFS directory, ... | legacy znode (S34) |
| 30 SPA history offsets | 29 SPA history | S08 |
| 36 FUID table size | 35 FUID table | S36 |
| 44 System attributes | ZPL objects | SA header and attributes (S34) |
| 51 DSL deadlist map hdr | 50 DSL deadlist map | S19 |
| 0xC3 (metadata uint64) | several MOS objects (indirect births, dedup log, block-reference table, ...) | S25, S26, S30 |

Objects with bonus type 44 are written with nblkptr = 1 to maximise the
bonus area.

## 4. Algorithms

### 4.1 Tail layout

Given nblkptr n, slots k, flags:

- block pointer i at 64 + 128 i (i < n);
- bonus area at B₀ = 64 + 128 n;
- spill pointer at 512 k − 128 if flag bit 2 is set;
- bonus region end = spill offset if present, else 512 k.

### 4.2 Data block size

`D` = data block size field × 512 bytes.

- If max block id > 0, D is a power of two.
- If D is not a power of two, max block id is 0 and the object has at most
  one data block: block id 0 covers bytes 0 … D − 1, and every byte offset
  maps to block 0 (this can occur with any number of levels).
- Every level-0 block pointer of the object (non-hole, non-redacted) has
  lsize = D. Every indirect block has size 2^(indirect block shift), which is
  the lsize of every block pointer at level > 0.

### 4.3 Byte offset to block, and the indirect path

Let `D` be the data block size, `I` the indirect block shift,
`e = I − 7` (so each indirect block holds 2^e block pointers), `L` the
number of levels, `n` = nblkptr.

1. **Level-0 block id** of byte offset o: `b₀ = floor(o / D)`; offset inside
   the block: `o − b₀ × D`. (With D a power of two 2^d: `b₀ = o >> d`.
   If D is not a power of two, only o < D is meaningful and b₀ = 0.)
2. **Block id at level l** (0 ≤ l ≤ L − 1) of the block containing b₀:
   `b_l = floor(b₀ / 2^(l·e))`.
3. **Entry in the parent:** the level-l block b_l is referenced from the
   level-(l+1) block b_(l+1) at entry `b_l mod 2^e`, which is the block
   pointer at byte `128 × (b_l mod 2^e)` of that indirect block.
4. **Top:** the blocks at level L − 1 are referenced by the dnode's block
   pointers: block b_(L−1) is the dnode's block pointer number b_(L−1). It
   must be < n; otherwise the offset is beyond the tree (reads as zeros).
   With L = 1, the dnode's block pointer b₀ points at the data block.

A reader descends from the dnode's block pointer b_(L−1), through levels
L − 2 … 1, to the level-0 block pointer, taking entry `b_l mod 2^e` at each
indirect block.

Capacity: the tree addresses `n × 2^((L−1)·e)` level-0 blocks. A block
pointer at level l covers `2^(l·e)` level-0 blocks, i.e. `D × 2^(l·e)` bytes.

**Max block id:** the largest level-0 block id that may be non-hole. Blocks
beyond it read as zeros. The field does not give the object's size in bytes
(for files that comes from S34, for volumes from S12). For an object that was
never written it is 0.

### 4.4 Holes in the tree

- A hole block pointer at level 0 (S07 4.6): that data block reads as D zero
  bytes.
- A hole block pointer at level l > 0: every one of the `2^(l·e)` level-0
  blocks it covers reads as zeros. The indirect block is not stored.
- A non-hole indirect block may contain holes (for unwritten or freed
  children). Unused entries are holes.
- An indirect block whose children are all holes **without** birth
  information is all zeros and is written as a hole itself (it compresses to
  nothing). With hole births it is stored, because the children carry birth
  txgs.
- A redacted block pointer (S07) reads as an error, not as zeros.

### 4.5 Levels

- A newly allocated object has L = 1. A writer increases L when it writes a
  block id beyond the capacity of 4.3: the old top-level block pointers
  become entries 0 … n−1 of a new indirect block, and the dnode then holds
  that block's pointer in block pointer 0 (block pointers 1 … n−1 become
  holes). L never decreases while the object exists.
- The data block size can change only while max block id is 0 (at most one
  level-0 block). The indirect block shift can change only while, in
  addition, L = 1.
- Invariant: max block id < n × 2^((L−1)·e).
- The maximum of 12 levels comes from the smallest data block (2⁹), the
  smallest indirect block current writers use (e = 5) and the 2⁶⁴-byte
  object size limit: ceil((64 − 9) / 5) + 1 = 12. In general the bound is
  ceil((64 − 9) / (I − 7)) + 1: 15 for I = 11 and 20 for I = 10. Objects
  written by old writers with I = 10 or 11 can in principle need more than 12
  levels; readers accept levels up to that bound.

### 4.6 Decoding a type byte

- t < 54: properties from table 3.4.
- t ≥ 128 with (t mod 32) < 10: byteswap class = t mod 32, metadata = bit 6,
  encrypted = bit 5.
- otherwise: invalid.

### 4.7 Byte-order conversion

A reader whose native byte order differs from the block's byte order B
(S07 4.9) decodes the integers of a level-0 block by the byteswap class of
the block's type:

| Class | Rule |
|---|---|
| uint8 | none |
| uint16 / uint32 / uint64 | every 2-, 4- or 8-byte element is an integer in byte order B (the block size is a multiple of the element size) |
| zap | S11 (the first 64-bit word identifies the ZAP block kind) |
| dnode | the block is a sequence of dnodes (below) |
| objset | S09 4.3 |
| znode | S34 |
| oldacl, acl | S36 |

Indirect blocks (level > 0) are arrays of 64-bit words.

**Dnode rules.** A dnode block (or a dnode inside an object-set root) is
decoded slot by slot from slot 0:

1. If the type byte is 0, the slot is free and is treated as all zero.
   Advance one slot.
2. Otherwise:
   - single-byte fields (offsets 0–7, 12) need no conversion;
   - offsets 8 and 10 are 16-bit integers; offsets 16 and 24 are 64-bit
     integers; the padding at 13–15 and 32–63 is not converted;
   - the n block pointers (16 n words starting at offset 64) are 64-bit
     words;
   - if bonus length > 0, the **whole bonus region** (from the bonus offset to
     the spill pointer or the end of the dnode, not just bonus length bytes)
     is converted by the byteswap class of the **bonus type**;
   - if flag bit 2 is set, the spill block pointer (16 words) is 64-bit
     words;
   - advance 1 + extra slots slots.

### 4.8 Used space

```
used_bytes = used                  if flag bit 0 is set
used_bytes = used × 512            otherwise
```

The value is the sum, over every block of the object at every level
(including the spill block), of the block's allocated size as charged to the
dataset: the sum of its DVAs' asize, each scaled by the vdev's deflation ratio
when the pool uses deflated accounting (S13). In pools of version ≥ 3
(including 5000), a writer that updates the used field stores it in bytes and
sets flag bit 0. In pools of version 1 and 2 the field is in 512-byte units
and flag bit 0 is clear. Dnodes whose used field was never updated since an
upgrade may still be in 512-byte units.

### 4.9 Worked examples

**Example 1: dnode core.** A little-endian 512-byte dnode of a regular file
with SA bonus (illustrative values): type 19, indirect block shift 17,
2 levels, nblkptr 1, bonus type 44, checksum 0, compression 0, flags 0x0B
(bits 0, 1, 3), data block size 128 KiB (256 sectors), bonus length 168,
extra slots 0, max block id 9, used 0x151000 bytes. Its first 32 bytes:

```
offset 0:  13 11 02 01 2C 00 00 0B  00 01 A8 00 00 00 00 00
offset 16: 09 00 00 00 00 00 00 00  00 10 15 00 00 00 00 00
```

Bytes 32–63 are zero; block pointer 0 is at 64–191; the bonus area is at
192–359 (168 bytes); bytes 360–511 are zero (no spill pointer).
Capacity: n = 1, e = 10, L = 2 → 1024 level-0 blocks = 128 MiB; max block
id 9 means at most 10 blocks (1.25 MiB) hold data.

**Example 2: indirect path.** D = 128 KiB (d = 17), I = 17 (e = 10),
L = 3, n = 1. Byte offset o = 0x123456789:

- b₀ = o >> 17 = 0x91A2 (37282); offset in block = 0x16789;
- b₁ = 37282 >> 10 = 36 (0x24); entry in the level-1 block:
  37282 mod 1024 = 418 (0x1A2), block pointer at byte 418 × 128 = 53504;
- b₂ = 36 >> 10 = 0; entry in the level-2 block: 36, at byte 4608;
- level 2 is the top (L − 1): the dnode's block pointer 0.

Path: dnode block pointer 0 → level-2 block, entry 36 → level-1 block,
entry 418 → level-0 block 37282, byte 0x16789.

**Example 3: tail of a large dnode.** A 1024-byte dnode (extra slots 1) with
nblkptr 1 and a spill pointer: block pointer at 64, bonus area at 192, spill
pointer at 896, maximum bonus length 1024 − 192 − 128 = 704.

**Example 4: new-style type.** Type byte 0xC4 = 1100 0100: new style,
metadata, not encrypted, byteswap class 4 (zap); zdb prints `zap`. Type byte
0x9A has class 26 and is invalid.

## 5. Invariants

- A free slot (type 0) is all zero. A freed dnode is zeroed over all its
  slots.
- Allocated dnodes have levels ≥ 1, 1 ≤ nblkptr ≤ 3, indirect block shift in
  10 … 17 (12 … 17 for objects allocated by current writers), data block
  size ≥ 512 bytes.
- 64 + 128 n + bonus length ≤ 512 k, minus 128 when a spill pointer is
  present; the bonus area never overlaps the spill pointer or a block pointer.
- Every non-hole block pointer in an object's tree has type = the dnode's
  type; the spill block pointer has type = bonus type and level 0.
- Block pointers in the dnode have level L − 1; block pointers inside a
  level-l indirect block have level l − 1.
- max block id < n × 2^((L−1)·(I−7)).
- The logical birth of a parent block pointer is ≥ that of each child (S07).
- Padding fields are zero.

## 6. Examples

To be filled from golden reference pools: annotated hexdumps of a dnode
block with 512-byte and 1 KiB dnodes, a file dnode with SA bonus, a dnode with
a spill pointer, and a 3-level object's indirect path, each with the pool
image and offset.

## 7. Open questions

| # | Question | Status |
|---|---|---|
| Q1 | Can pools written by other or older implementations contain indirect block shifts outside 12 … 17? Proposal: readers accept 10 … 17 (an indirect block must hold at least 8 block pointers) and reject the rest. | answered (rev. 2): yes, 10 … 17 over all writers and versions; see 3.1, "Indirect block shifts found in real pools" |
| Q2 | Confirm on golden pools that every allocated dnode written at pool version ≥ 3 has flag bit 0 set (dnodes with no blocks may never have had their used field updated). | open |
| Q3 | Bonus types in 3.7 come from surveying which writers create which objects; list the exact bonus type of every MOS object as S08 is written. | open (M1) |

## 8. Revision history

| Revision | Date | Change |
|---:|---|---|
| 1 | — | initial draft |
| 2 | 2026-12-01 | 2.1, 3.1, 4.5, 5: indirect block shift range 10 … 17 with the values found in real pools, level bound for small shifts; open question Q1 answered |
