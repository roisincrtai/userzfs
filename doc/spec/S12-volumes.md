# S12 — Volume objects

| | |
|---|---|
| Revision | 1 |
| Status | draft |
| Needed by | M1 |

## 1. Scope

A **volume** is a dataset whose object set presents one linear array of bytes
(a block device). This document covers:

- the objects in a volume's object set and their fixed object numbers;
- the volume ZAP and its entries;
- where the volume block size is recorded;
- how a byte range of the volume maps onto the data object;
- the volume-related rules that are visible on disk.

Not covered here:

- how a volume dataset is found and named (S18);
- the object-set root, its type field and its intent-log header (S09);
- dnode fields, block-id mapping and block-tree traversal (S10);
- block pointers, holes and embedded data (S07);
- ZAP encoding (S11);
- intent-log records for volumes (S17);
- volume properties stored in the DSL (`volmode`, `snapdev`, `volthreading`,
  `refreservation`, …): S20.

## 2. Conventions

- Integers are unsigned. Byte order of each block is given by its block pointer
  (S07); ZAP integer values by S11; dnode fields by S10.
- Sizes are in bytes.
- "B" denotes the volume block size; "V" denotes the volume size.

## 3. Structures

### 3.1 Volume object set

| Property | Value |
|---|---|
| Object-set type | 3 (volume) (S09) |
| Reached from | the root block pointer of a DSL dataset (S18 §6.3) |
| Snapshots | a snapshot of a volume has the same layout, read through the snapshot's own root block pointer |

Objects:

| Object | Name in this spec | Object type (S10) | Bonus type | Bonus length | Data |
|---:|---|---|---|---|---|
| 0 | meta-dnode | 10 (dnode) | — | — | S09, S10 |
| 1 | **data object** | 23 (volume data; byteswap class uint8; not metadata) | 0 (none) | 0 | the volume contents |
| 2 | **volume ZAP** | 24 (volume properties; ZAP) | 0 (none) | 0 | ZAP (3.2) |

No other objects are allocated in a volume object set. The object-set root's
user, group and project accounting dnodes are not used by volumes (S09).

### 3.2 Volume ZAP (object 2)

| Entry name | Value form | Meaning |
|---|---|---|
| `size` | uint64 (integer length 8, count 1) | V, the volume size in bytes (the `volsize` property) |

- `size` is the only entry written by current software. Readers ignore
  other entries.
- The ZAP uses no name normalisation.

### 3.3 Volume block size

The volume block size B (the `volblocksize` property) is not stored in any
property object. It is the **data block size of the data object**, as recorded
in that object's dnode (S10: data block size in 512-byte sectors, so
B = sectors × 512).

- B is fixed when the volume is created and never changes.
- The indirect block size of the data object is recorded in its dnode (S10).
  Current writers use 2^17 bytes. Readers must use the dnode value.

## 4. Constants

| Name | Value |
|---|---|
| data object number | 1 |
| volume ZAP object number | 2 |
| volume ZAP entry for the size | `size` |
| object type of the data object | 23 |
| object type of the volume ZAP | 24 |
| object-set type of a volume | 3 |
| minimum B | 512 (2^9) |
| maximum B without `large_blocks` | 131072 (2^17) |
| maximum B with `large_blocks` | 16777216 (2^24) |
| default B used by current writers | 16384 |

## 5. Algorithms

### 5.1 Opening a volume

1. Open the dataset's object set (S18 §6.3) and check that its type is 3
   (S09).
2. Read the dnode of object 1; check object type 23. Take B from its data
   block size (3.3).
3. Read entry `size` of the ZAP in object 2; that is V.
4. Check the invariants of section 6 (V > 0, V mod B = 0).

### 5.2 Mapping a byte range

A volume byte offset `o` with `0 ≤ o < V` is stored in the data object at the
same offset `o`:

- level-0 block ID: `b = ⌊o / B⌋`;
- offset inside that block: `r = o mod B`.

The block pointer of level-0 block `b` is found by walking the data object's
block tree (S10 block-id mapping). A read of `[o, o + n)` with `o + n ≤ V`
covers the blocks `⌊o / B⌋` through `⌊(o + n − 1) / B⌋`.

Each block pointer is then read as specified in S07 (normal, embedded, gang,
compressed, encrypted or deduplicated blocks are all possible).

### 5.3 Holes

The following read as zero bytes:

- a level-0 block whose block pointer is a hole (S07);
- every level-0 block under an indirect block pointer that is a hole;
- every block with `b` greater than the data object's maximum block ID (S10).

A hole is the normal representation of a range that was never written, was
freed by a discard (unmap), or was cut off by shrinking the volume.

### 5.4 Size changes (writer rule, visible on disk)

- The writer first updates `size` and waits until that txg is synced. Then it
  frees every block of the data object at offsets `≥ V` (they become holes),
  in one or more later txgs. This is done for growing and shrinking alike,
  always from the **new** V.
- Growing: the new range `[old V, new V)` reads as holes, unless stale blocks
  survived from an interrupted earlier shrink (see section 6); the reference
  writer does not free that range when growing.
- Shrinking: until the frees are synced, blocks at offsets `≥ V` may still
  exist on disk.

### 5.5 Intent log

The intent log of the volume object set (S09 header, S17) may hold writes,
discards and clones of the data object (object 1) that were committed but are
not yet in the block tree. A reader that presents the volume's latest
contents must replay them (S17). A read-only reader that does not replay
presents the state of the last synced txg.

## 6. Invariants

- V > 0.
- V mod B = 0.
- B is a power of two with 512 ≤ B ≤ 16777216.
- B > 131072 only if feature `large_blocks` is enabled. When a block of
  logical size > 131072 has been written in the volume, its dataset carries
  the per-dataset entry `org.open-zfs:large_blocks` (S03 §5.4, S18 §3.4).
- The data object **may** have blocks at offsets `≥ V`: the frees of 5.4
  happen after the `size` update, so a crash or error between them leaves
  them in place. Readers never return data at offsets `≥ V`. A writer that
  grows a volume must make the range `[old V, new V)` read as zeros, freeing
  any such stale blocks first.
- A volume dataset's DSL directory has no child directories (S18 §7).
- The DSL properties ZAP of a volume does not contain `volsize` or
  `volblocksize`; their values come only from 3.2 and 3.3. (By default a
  non-sparse volume has a local `refreservation` derived from V and B; S20.)

## 7. Examples

To be filled from golden reference pools.

## 8. Open questions

| # | Question | Status |
|---|---|---|
| Q1 | Older writers (other platforms or very old versions) may have stored additional entries in the volume ZAP or `volsize` in the DSL properties ZAP. Confirm on golden pools from other implementations; readers currently use 3.2 and ignore others. | open |
| Q2 | Stale blocks beyond V after an interrupted shrink: the reference writer frees only from the new V to the end on each size change, so a later grow can expose stale data in `[old V, new V)`. libuserzfs should free that range before growing (section 6). Confirm on a golden pool whether such stale blocks occur in practice. | open |
