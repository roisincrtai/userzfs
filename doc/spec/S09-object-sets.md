# S09 — Object sets

| | |
|---|---|
| Revision | 2 |
| Status | draft |
| Needed by | M1 |

## 1. Scope

An **object set** is a numbered collection of objects (dnodes). The MOS,
every filesystem, volume and snapshot is an object set. This document covers
the **object-set root block** (its layout in each size class), the
**meta-dnode** and how object N is located through it, the object-set types,
the object-set flags, the MAC fields, and the user/group/project accounting
dnodes held in the root.

Left to other documents:

- where the root block pointer is stored: uberblock for the MOS (S06),
  dataset for filesystems, volumes and snapshots (S18);
- block pointers: S07;
- dnode layout, block trees and object types: S10;
- intent-log header fields: S17;
- contents of the accounting objects: S37;
- MAC computation and key handling: S28;
- MOS contents: S08; filesystem contents: S33; volume contents: S12.

Bit numbering: bit 0 is the least significant bit.

## 2. Structures

### 2.1 Object-set root

The root block is pointed to by a block pointer of type 11 ("DMU objset"),
level 0 (S07). Its logical size is one of three **size classes**:

| Size class | lsize | Contains |
|---|---:|---|
| V1 (original) | 1024 | meta-dnode, intent-log header, type, flags, MACs |
| V2 (user/group accounting) | 2048 | V1 + user-used and group-used dnodes |
| V3 (project accounting) | 4096 | V2 + project-used dnode |

All multi-byte integer fields are in the byte order B of the root's block
pointer (S07 4.9).

| Offset | Size | Type | Field | Meaning | In classes |
|---:|---:|---|---|---|---|
| 0 | 512 | dnode | meta-dnode | the dnode whose data is the array of all dnodes of the object set (2.2, S10) | V1, V2, V3 |
| 512 | 192 | intent-log header | intent-log header | head of the intent log (S17); all zero when there is no log (always for the MOS) | V1, V2, V3 |
| 704 | 8 | uint64 | type | object-set type (3.2) | V1, V2, V3 |
| 712 | 8 | uint64 | flags | object-set flags (3.3) | V1, V2, V3 |
| 720 | 32 | byte[32] | portable MAC | MAC over the portable parts of the object set (encrypted datasets, S28); zero otherwise | V1, V2, V3 |
| 752 | 32 | byte[32] | local MAC | MAC over the local (non-portable) parts (encrypted datasets, S28); zero otherwise | V1, V2, V3 |
| 784 | 240 | — | padding | zero | V1, V2, V3 |
| 1024 | 512 | dnode | user-used dnode | user space accounting object, object number 2⁶⁴ − 1 (3.4) | V2, V3 |
| 1536 | 512 | dnode | group-used dnode | group space accounting object, object number 2⁶⁴ − 2 | V2, V3 |
| 2048 | 512 | dnode | project-used dnode | project space accounting object, object number 2⁶⁴ − 3 | V3 |
| 2560 | 1536 | — | padding | zero | V3 |

Notes:

- The flags and MAC fields lie inside what was padding in the earliest
  format. In pools written before they existed, these bytes are zero.
- The MAC fields are byte strings: they are never byte-swapped.
- The three accounting dnodes are 512-byte dnodes (no extra slots, S10).
  When accounting is not in use they are all zero (type 0).

### 2.2 Meta-dnode

The meta-dnode is a dnode (S10) at offset 0 of the root. Its fields have
these values in object sets written by the reference implementation:

| Field | Value |
|---|---|
| type | 10 ("DMU dnode") |
| data block size | 16384 bytes (data block size field = 32 sectors) |
| indirect block shift | 17 (128 KiB indirect blocks) |
| number of block pointers | 3 |
| bonus type / bonus length | 0 / 0 |
| levels | 6 for object sets of datasets (enough for 2⁴⁸ objects from creation); for the MOS, starts at 1 and grows as needed |
| extra slots | 0 |

A reader must use the field values actually present, not these defaults.
(Pools written by other or older implementations may use other data block
sizes or indirect block shifts.)

The meta-dnode's data, viewed as a byte array, is the **dnode array**: the
dnode of object N starts at byte N × 512 (2.3). Its level-0 blocks are
**dnode blocks** of type 10. Their block pointers have type 10 (at every
level), and the fill count of a level-0 dnode block is its number of
allocated dnodes (S07 4.5).

## 3. Constants and enumerations

### 3.1 Sizes

| Name | Value |
|---|---|
| root size classes | 1024, 2048, 4096 bytes |
| dnode slot size | 512 bytes |
| dnode block size (written) | 16384 bytes = 32 slots |
| largest object number | 2⁴⁸ − 1 |
| intent-log header | offset 512, 192 bytes |

### 3.2 Object-set types (field at offset 704)

| Value | Name | Meaning |
|---:|---|---|
| 0 | none | invalid in a stored root |
| 1 | meta | the MOS (S08) |
| 2 | ZFS | filesystem (and its snapshots) (S33) |
| 3 | zvol | volume (and its snapshots) (S12) |
| 4 | other | used only by test tools |
| 5 | any | never stored (an "any type" wildcard used by tools) |

Values ≥ 5 are invalid in a stored root.

### 3.3 Object-set flags (field at offset 712)

| Bit | Meaning when set |
|---:|---|
| 0 | user/group **space** accounting is complete: the user-used and group-used objects are up to date for every object |
| 1 | user/group/project **object-count** accounting is complete (feature `userobj_accounting`) |
| 2 | **project** accounting is complete: the project-used object is up to date (feature `project_quota`) |
| 3–63 | reserved, written as 0 |

None of these flags is portable: none is covered by the portable MAC.
When a flag is clear, the corresponding accounting objects exist but may be
incomplete; S37 defines the upgrade (rescan) that sets them.

**Flags = 0 with a non-zero type is valid.** The flags only report the state
of accounting; they never affect how the object set is read. Flags are 0 in:

- the MOS (type 1), always;
- every volume object set (type 3) and its snapshots: accounting is kept only
  for filesystems;
- filesystems (type 2) of pools below version 15, filesystems created before
  their pool had user accounting and not yet upgraded, and filesystems
  created by a raw (encrypted) receive until their accounting is rebuilt.

A reader must not reject a root because its flags are 0, and must not infer
anything about the contents from the flags except the completeness of
accounting.

### 3.4 Special object numbers

| Object number | Object |
|---|---|
| 0 | the meta-dnode itself (stored in the root, not in the dnode array). Slot 0 of the dnode array is never an allocated object. |
| 2⁶⁴ − 1 (0xFFFFFFFFFFFFFFFF) | user-used object (dnode at root offset 1024) |
| 2⁶⁴ − 2 (0xFFFFFFFFFFFFFFFE) | group-used object (dnode at root offset 1536) |
| 2⁶⁴ − 3 (0xFFFFFFFFFFFFFFFD) | project-used object (dnode at root offset 2048) |
| 1 … 2⁴⁸ − 1 | ordinary objects, in the dnode array |

zdb prints the three accounting objects as objects −1, −2 and −3. Their
object type is 39 ("ZFS user/group/project used", a ZAP).

## 4. Algorithms

### 4.1 Determining the size class

The size class is the logical size of the root block, from the root block
pointer: lsize = 1024 → V1, 2048 → V2, 4096 → V3. Any other lsize is invalid.
(The physical size may be smaller if the root is compressed; the class
depends only on lsize.)

A reader treats every byte beyond the root's lsize, up to 4096, as zero. So a
V1 root has all accounting dnodes of type 0, and a V2 root has a project-used
dnode of type 0.

A root block pointer that is a hole describes an **empty object set**: all
fields zero.

**A non-hole root always has an allocated meta-dnode.** Writers allocate the
meta-dnode (type 10, at least one block pointer, at least one level) in the
same txg in which they first write the root, and never free it. So:

| Root | Meta-dnode | Meaning |
|---|---|---|
| hole | — | empty object set (no objects) |
| not a hole | type 10, every block pointer a hole | valid; an object set with no allocated objects |
| not a hole | type 10, some block pointers not holes | normal |
| not a hole | type 0 (free), or nblkptr = 0, or levels = 0 | **corrupt**: no writer produces it. A reader reports the object set as damaged rather than treating it as empty. |

The type field (3.2) of a non-hole root is likewise never 0.

### 4.2 Size class a writer uses

When a writer writes a root, it uses the largest class allowed by the pool,
extending a smaller root with zeros:

| Pool | Class written |
|---|---|
| pool version below 15 (no user accounting) | V1 |
| version ≥ 15 (and version 5000) without feature `project_quota` enabled | V2 |
| feature `project_quota` enabled | V3 |

A root is never shrunk.

### 4.3 Byte-order conversion of the root

If B of the root's block pointer differs from the reader's native order,
the integer fields are interpreted in the other order as follows:

- the meta-dnode: dnode rules (S10 4.7);
- the intent-log header: all 24 words as 64-bit integers;
- type and flags: 64-bit integers;
- MAC fields and padding: unchanged (byte strings);
- user-used and group-used dnodes (V2, V3): dnode rules;
- project-used dnode (V3): dnode rules.

### 4.4 Locating object N

For an ordinary object number N (1 ≤ N < 2⁴⁸):

1. Let `D` = data block size of the meta-dnode in bytes (data block size
   field × 512) and `E = D / 512` the number of slots per dnode block.
2. The dnode of object N starts at byte `N × 512` of the dnode array. Its
   level-0 block id is `b = floor(N × 512 / D) = floor(N / E)`, and its slot in
   that block is `s = N mod E` (byte offset `s × 512` in the block).
3. Read level-0 block `b` of the meta-dnode through its block tree (S10 4.3).
   If any block pointer on the path is a hole, object N is not allocated.
4. Determine the slot map of the block (4.5). Object N is allocated only if
   slot s is the **first slot** of an allocated dnode. Its dnode occupies
   slots `s … s + extra slots` (S10).
5. If slot s is free, or is an interior slot of a larger dnode, object N does
   not exist.

The accounting objects (3.4) are read from the root instead. Object 0 is the
meta-dnode.

### 4.5 Slot map of a dnode block

The bytes of an interior slot belong to the dnode that covers it and cannot
be interpreted on their own. A reader classifies the E slots of a dnode
block by scanning from slot 0:

1. At slot i, read the type byte (offset 0 of the slot).
2. If it is non-zero: slot i is the start of an allocated dnode with
   `x` = extra slots (byte at offset 12 of the slot). Slots i+1 … i+x are
   interior slots. Continue at slot i + x + 1.
3. If it is zero: slot i is free. Continue at slot i + 1.

The type byte and the extra-slots byte are single bytes, so the scan works in
either byte order.

### 4.6 Worked examples

**Example 1: object 1000.** Meta-dnode with data block size 16384 bytes
(E = 32 slots), indirect block shift 17 (1024 block pointers per indirect
block, S10), 6 levels, 3 block pointers:

- byte offset in the dnode array: 1000 × 512 = 512000;
- level-0 block id b = floor(1000 / 32) = 31; slot s = 1000 − 31 × 32 = 8;
  the dnode is at byte 8 × 512 = 4096 of block 31;
- path through the tree (S10 4.3, 10 bits per indirect level): level-1 block
  id = 31 >> 10 = 0, entry 31 in it (byte 31 × 128 = 3968); level 2, 3, 4:
  block id 0, entry 0; level 5 (top) block id 0 → the meta-dnode's block
  pointer 0.

**Example 2: slot map.** A dnode block whose slot type bytes and extra-slot
bytes are: slot 0 (type 0), slot 1 (type 19, extra 1), slot 2 (data), slot 3
(type 20, extra 0), slot 4 (type 0), ... Then object 32·b+0 is free,
32·b+1 is a 1 KiB dnode covering slots 1–2, 32·b+2 does not exist (interior),
32·b+3 is a 512-byte dnode, 32·b+4 is free. The fill count of this block's
block pointer counts objects 32·b+1 and 32·b+3 as two.

**Example 3: offsets in a V3 root.** For a little-endian root, the object-set
type is the little-endian uint64 at bytes 704–711; for a filesystem these
bytes are `02 00 00 00 00 00 00 00`. The flags of a dataset with complete
space, object and project accounting are `07 00 00 00 00 00 00 00` at
bytes 712–719.

## 5. Invariants

- The root block pointer has type 11, level 0, and is never embedded. For
  object sets of encrypted datasets it is an authenticated block pointer
  (S07 2.7, S28) and is not compressed; its checksum words are a full 256-bit
  checksum.
- The root block pointer's fill count = sum of the fill counts of the
  meta-dnode's block pointers = number of allocated objects in the dnode
  array. The meta-dnode and the accounting objects are not counted.
- The meta-dnode has type 10, and every block of its tree has type 10.
- Slot 0 of the dnode array (object 0) is always free.
- A dnode never spans two dnode blocks: a dnode starting in slot s with x
  extra slots satisfies s + x < E.
- In a stored root, type is 1, 2, 3 or 4. The MOS has type 1; it has no
  intent log and does not use accounting dnodes (they are zero).
- The MAC fields are zero unless the object set belongs to an encrypted
  dataset.
- lsize of the root is 1024, 2048 or 4096, and never decreases over time for
  the same object set.

## 6. Examples

To be filled from golden reference pools: annotated hexdump of a V3 root
of a filesystem (meta-dnode, intent-log header, type, flags, accounting
dnodes), of the MOS root, and of a dnode block containing a large dnode, each
with the pool image and offset.

## 7. Open questions

| # | Question | Status |
|---|---|---|
| Q1 | Do pools written by older implementations use meta-dnode data block sizes other than 16 KiB, or indirect block shifts other than 17 (for example 14)? The reading rules handle any value; golden pools from old versions would confirm what occurs. | open |
| Q2 | Confirm that a writer extends a V1 or V2 root to the current class on its first write after import (4.2), and that no implementation writes a class smaller than an existing root. | open (M6) |
| Q3 | Is a non-zero object-set type with flags 0 valid? Is a free meta-dnode in a non-hole root valid (an empty object set)? | answered (rev. 2): flags 0 is valid (3.3); a free meta-dnode in a non-hole root is corrupt (4.1) |

## 8. Revision history

| Revision | Date | Change |
|---:|---|---|
| 1 | — | initial draft |
| 2 | 2026-12-01 | 3.3: flags 0 with a non-zero type is valid; 4.1: a non-hole root always has an allocated meta-dnode; open question Q3 answered |
