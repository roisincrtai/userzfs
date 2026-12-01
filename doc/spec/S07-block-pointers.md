# S07 — Block pointers

| | |
|---|---|
| Revision | 2 |
| Status | draft |
| Needed by | M1 |

## 1. Scope

This document covers the **data virtual address** (DVA), the 128-byte
**block pointer**, and the block forms a block pointer can describe: normal
blocks, holes, embedded-data block pointers, redacted block pointers, gang
blocks (classic and dynamic gang headers), and the encrypted variants. It
also gives the validity checks a reader applies before following a block
pointer.

Left to other documents:

- device layout, label region and vdev configuration: S05;
- mapping a DVA offset to child devices for raidz, dRAID, anyRAID and
  removed (indirect) vdevs: S21, S29, S31, S30;
- checksum algorithms, embedded checksums and crypt truncation: S02;
- compression formats: S04;
- object types, levels and block trees: S10;
- dedup table and block-reference table semantics: S25, S26;
- encryption keys, IV/salt generation and MAC computation: S28.

Bit numbering: bit 0 is the least significant bit of a 64-bit word.
A field written "bits a–b" occupies bits a to b inclusive.

## 2. Structures

### 2.1 Byte order of a block pointer

A block pointer is sixteen unsigned 64-bit words. The words are stored in
the byte order of the **structure that contains the block pointer**, not in
the byte order named by the block pointer's own byte-order bit:

| Container | Byte order of the words |
|---|---|
| indirect block | byte-order bit of the block pointer that points to the indirect block |
| dnode (in a dnode block or an object-set root) | byte order of the block holding the dnode (S10) |
| object-set root (intent-log header) | byte order of the object-set block (S09) |
| uberblock root pointer | byte order of the uberblock (S06) |
| gang header | byte-order bit of the gang block's block pointer (2.8) |
| intent-log block header | as defined in S17 |

All field definitions below apply to the 64-bit **integer values** of the
words after they have been decoded in the container's byte order.

### 2.2 DVA

A DVA is two words (16 bytes).

**Word 0:**

| Bits | Width | Field | Meaning |
|---|---:|---|---|
| 0–23 | 24 | asize | allocated size in units of 512 bytes, **no bias**: bytes = asize × 512. 0 means "this DVA is unused". |
| 24–31 | 8 | reserved | written as 0. (The 2006 specification called this field GRID.) Readers ignore it. |
| 32–55 | 24 | vdev | top-level vdev index (position of the child in the root vdev, S05) |
| 56–63 | 8 | reserved | written as 0; readers ignore it |

**Word 1:**

| Bits | Width | Field | Meaning |
|---|---:|---|---|
| 0–62 | 63 | offset | offset in units of 512 bytes, **no bias**: bytes = offset × 512. Counted from the start of the top-level vdev's allocatable space (4.2). |
| 63 | 1 | G (gang) | 1 = this DVA addresses a gang header (2.8) |

**asize** is the space allocated on the vdev for this copy, including raidz
parity and padding sectors (S21). For a gang DVA it is the total allocated for
the whole gang tree under that DVA (the header plus all members, 4.8).
Maximum representable asize: (2²⁴ − 1) × 512 bytes.

### 2.3 Block pointer (normal form)

| Word | Byte offset | Field | Meaning |
|---:|---:|---|---|
| 0–1 | 0 | DVA[0] | first copy (2.2) |
| 2–3 | 16 | DVA[1] | second copy, or all zero |
| 4–5 | 32 | DVA[2] | third copy, or all zero; salt and IV in the encrypted form (2.7) |
| 6 | 48 | properties | bit fields (2.4) |
| 7 | 56 | properties 2 | bit 63 = R (rewrite) flag (2.5); bits 0–62 written as 0 |
| 8 | 64 | padding | written as 0 |
| 9 | 72 | physical birth txg | txg in which the data at the DVAs was written; **0 means "equal to the logical birth"** (4.4) |
| 10 | 80 | logical birth txg | txg in which the block was logically born |
| 11 | 88 | fill count | 4.5; in the encrypted form, bits 32–63 hold IV2 (2.7) |
| 12–15 | 96 | checksum | `w[0..3]` of the block's checksum (S02); in crypt forms words 14–15 hold a MAC (2.7) |

Total: 128 bytes.

### 2.4 Property word (word 6), normal form

| Bits | Width | Field | Meaning |
|---|---:|---|---|
| 0–15 | 16 | lsize | logical size in units of 512 bytes, **bias +1**: bytes = (lsize + 1) × 512 |
| 16–31 | 16 | psize | physical size in units of 512 bytes, bias +1: bytes = (psize + 1) × 512 |
| 32–38 | 7 | compression | algorithm number (S04) |
| 39 | 1 | E (embedded) | 0 in the normal form; 1 = embedded form (2.6) |
| 40–47 | 8 | checksum | algorithm number (S02) |
| 48–55 | 8 | type | object type of the block (S10) |
| 56–60 | 5 | level | indirection level: 0 = data, n > 0 = indirect block whose children are at level n − 1 (S10) |
| 61 | 1 | X (crypt) | 1 = the block uses encryption parameters (2.7) |
| 62 | 1 | D (dedup) | 1 = the block is referenced from the dedup table (S25) |
| 63 | 1 | B (byte order) | byte order of the block's **contents**: 1 = little-endian, 0 = big-endian (4.9) |

- **lsize** is the size of the block's contents after decompression
  (and decryption).
- **psize** is the size of the block as stored, after compression and
  encryption, before raidz parity. The checksum covers exactly psize bytes
  (S02).
- Representable range of lsize and psize: 512 bytes to 32 MiB. The largest
  valid value is 16 MiB (3).

### 2.5 Word 7: rewrite flag

| Bits | Width | Field | Meaning |
|---|---:|---|---|
| 0–62 | 63 | reserved | written as 0 |
| 63 | 1 | R (rewrite) | 1 = the block was physically rewritten (relocated) in its physical birth txg while keeping its logical birth (feature `physical_rewrite`, S03). |

Word 7 has this meaning only when E = 0; in the embedded form it is payload
(2.6) and R is taken as 0.

### 2.6 Embedded form (E = 1)

The block's (usually compressed) contents are stored inside the block
pointer. Nothing on disk is pointed to.

| Word | Byte offset | Content |
|---:|---:|---|
| 0–5 | 0 | payload words 0–5 |
| 6 | 48 | property word (below) |
| 7–9 | 56 | payload words 6–8 |
| 10 | 80 | logical birth txg |
| 11–15 | 88 | payload words 9–13 |

So there are **14 payload words = 112 bytes**: every word except word 6
(properties) and word 10 (logical birth). There is no DVA, physical birth,
fill count or checksum.

**Property word, embedded form:**

| Bits | Width | Field | Meaning |
|---|---:|---|---|
| 0–24 | 25 | lsize | logical size in **bytes**, bias +1: bytes = lsize + 1 |
| 25–31 | 7 | psize | payload size in **bytes**, bias +1: bytes = psize + 1 (valid 1 … 112) |
| 32–38 | 7 | compression | algorithm applied to the payload (S04); 2 (off) means the payload is the contents |
| 39 | 1 | E | 1 |
| 40–47 | 8 | etype | embedded type (3) |
| 48–55 | 8 | type | object type (S10) |
| 56–60 | 5 | level | indirection level (always 0 in practice, 5) |
| 61 | 1 | X | 0 (encrypted blocks are never embedded) |
| 62 | 1 | D | 0 |
| 63 | 1 | B | byte order of the decompressed contents |

Note the difference in units: the normal form stores sizes in 512-byte units,
the embedded form in bytes. 25 bits are enough for any normal block's lsize.

### 2.7 Encrypted and authenticated forms (X = 1)

Which variant applies depends on the level and on whether the type is an
encrypted type (S10: the "encrypted" property of the object type):

| Condition | Variant | Called (zdb) |
|---|---|---|
| X = 1, level 0, type is an encrypted type | **encrypted** | `encrypted` |
| X = 1, level 0, type is not an encrypted type | **authenticated** (contents in clear, protected by a MAC) | `authenticated` |
| X = 1, level > 0 | **indirect MAC checksum** (contents in clear; words 14–15 hold a checksum of the children's MACs) | `indirect-MAC` |
| X = 0 | normal | `unencrypted` |

Layout of the **encrypted** variant (differences from 2.3 only):

| Word | Bits | Field | Meaning |
|---:|---|---|---|
| 4 | 0–63 | salt | 8-byte salt used to derive the block key (S28) |
| 5 | 0–63 | IV1 | first 8 bytes of the 12-byte IV |
| 11 | 0–31 | fill count | truncated to 32 bits |
| 11 | 32–63 | IV2 | last 4 bytes of the IV |
| 12–13 | | checksum | `w[0]`, `w[1]` only (S02 section 7) |
| 14–15 | | MAC | 16-byte MAC |

Consequences: an encrypted block pointer has **at most two DVAs** (DVA[0],
DVA[1]); DVA[2] is never an address.

Layout of the **authenticated** and **indirect-MAC** variants: as 2.3 (three
DVAs possible, 64-bit fill count), except that words 12–13 hold `w[0]`,
`w[1]` of the checksum and words 14–15 hold the 16-byte MAC (or the
checksum-of-MACs). Exception: for blocks of type **DMU objset**, words 12–15
hold the full 256-bit checksum and the MACs are in the object-set root (S09).

**Byte strings in words.** The salt, IV and MAC are byte strings. They are
stored so that the bytes of the string are the bytes of the word's integer
value laid out **in byte order B** of the block pointer:

- salt bytes 0–7 = word 4 serialised in byte order B;
- IV bytes 0–7 = word 5 serialised in byte order B;
- IV bytes 8–11 = the 32-bit value in bits 32–63 of word 11, serialised in
  byte order B (4 bytes);
- MAC bytes 0–7 = word 14 serialised in byte order B; MAC bytes 8–15 =
  word 15 serialised in byte order B.

("Serialised in little-endian" means byte k = bits 8k … 8k+7; in big-endian,
byte k = bits 8(7−k) … 8(7−k)+7, and correspondingly for 32-bit values.)

### 2.8 Gang header

A gang block stores one logical block as several smaller blocks (the
**members**) listed in a **gang header**. The gang block's block pointer (the
**gang leader** pointer) has the G bit set in its DVAs.

Gang header layout, for header size `S` bytes:

| Offset | Size | Content |
|---:|---:|---|
| 0 | 128 × n | `n` member block pointers, `n = floor((S − 40) / 128)` |
| 128 × n | S − 40 − 128n | padding, written as 0 (88 bytes for every S used in practice) |
| S − 40 | 40 | embedded checksum record (S02 6.1), algorithm 4 (gang_header) |

The whole header is a sequence of 64-bit words in byte order B of the leader
block pointer. The embedded checksum is verified as in S02 6.4.

Header sizes:

| Form | S | n |
|---|---:|---:|
| classic | 512 | 3 |
| dynamic, 4 KiB minimum allocation | 4096 | 31 |
| dynamic, 8 KiB | 8192 | 63 |
| dynamic, general | `S` = minimum allocation size (4.8) | (S − 40) / 128, rounded down |

Unused member slots are holes (all zero).

Member block pointers, as written:

| Field | Value |
|---|---|
| type | 0 (unallocated / none) |
| level | 0 |
| compression | 2 (off): lsize = psize |
| checksum | the leader's checksum algorithm; covers the member's own psize bytes |
| B | same as the leader |
| G | 1 if the member is itself a gang block (nesting is allowed) |
| DVAs | at most as many as the leader has |

## 3. Constants and enumerations

| Name | Value |
|---|---|
| block pointer size | 128 bytes (2⁷) |
| DVAs per block pointer | 3 (2 in the encrypted variant) |
| size unit (normal form) | 512 bytes (2⁹) |
| largest valid lsize / psize | 16 MiB (2²⁴) |
| largest lsize before feature `large_blocks` | 128 KiB (2¹⁷) |
| embedded payload maximum | 112 bytes (14 words) |
| classic gang header size | 512 bytes |
| embedded checksum record | 40 bytes |
| data area start on a leaf device | 4 MiB = 0x400000 bytes (S05) |

**Byte-order bit B:**

| B | Byte order | zdb prints |
|---:|---|---|
| 0 | big-endian | `BE` |
| 1 | little-endian | `LE` |

**Embedded types (etype):**

| Value | Name | Meaning |
|---:|---|---|
| 0 | data | the payload is the block's contents (compressed with the compression field). Requires feature `embedded_data` (S03). |
| 1 | reserved | never written. A reader treats it as unreadable. |
| 2 | redacted | the block's contents are absent (redacted receive, feature `redacted_datasets`). No payload. lsize field = block size. Reading it is an error (below). |

Values ≥ 3 are invalid.

**Reading a redacted block pointer.** A block pointer with E = 1 and
etype = 2 marks a block whose contents were deliberately left out when the
dataset was received from a redacted stream (S24). The condition is:

- the contents are **not on disk anywhere** and are **not zeros**: a reader
  must not return zeros for it (unlike a hole, 4.6);
- any request that needs the block's contents fails. The reference
  implementation reports it as an I/O error; which error code a reader
  returns is the reader's API choice, not a format fact;
- a traversal that does not need the contents (space accounting, listing
  block pointers, send of a redacted dataset) skips it like a hole: there is
  no DVA, so nothing is read;
- such block pointers occur only in datasets that carry the per-dataset entry
  of feature `com.delphix:redacted_datasets` (S03 5.4, S18 3.4). A dataset
  without that entry never contains them; finding one there means
  corruption.

## 4. Algorithms

### 4.1 Decoding sizes

Normal form, with `p` = word 6:

```
lsize_bytes = (bits 0–15 of p  + 1) × 512
psize_bytes = (bits 16–31 of p + 1) × 512
asize_bytes = (bits 0–23 of DVA word 0) × 512
offset_bytes = (bits 0–62 of DVA word 1) × 512
```

Embedded form:

```
lsize_bytes = bits 0–24 of p  + 1
psize_bytes = bits 25–31 of p + 1
```

The total allocated size of a block pointer is the sum of the asize values of
its DVAs (DVA[2] excluded in the encrypted variant). The number of copies is
the number of those DVAs with asize ≠ 0. zdb prints the copies as
`single`, `double`, `triple`.

### 4.2 Physical location of a DVA

The DVA offset is an address in the address space of the top-level vdev named
by the vdev field:

- **Top-level vdev is a leaf device** (single disk or file): the data is at
  byte `offset_bytes + 0x400000` from the start of the device. The first
  4 MiB of every leaf device hold two labels and the boot region (S05).
- **Mirror:** every child holds the data at the same position:
  `offset_bytes + 0x400000` from the start of that child.
- **raidz, dRAID, anyRAID:** the offset is first mapped to columns or tiles
  on the children by S21, S29 or S31; each resulting child offset is then
  increased by 0x400000.
- **Indirect vdev** (after device removal): remapped by S30 before the
  rules above apply. A reader without S30 support treats the DVA as an
  unreadable copy (S05 6.7).

The asize bytes starting at the DVA offset are the allocation.
For a normal (non-gang) block, a reader reads psize bytes from that location
(rounded up to the vdev's sector size 2^ashift; the extra bytes are ignored).

### 4.3 Classification

A reader classifies each block pointer, in this order:

1. **Embedded:** E = 1. Then by etype: data (4.7), redacted (contents
   unavailable), reserved or invalid (error).
2. **Hole:** E = 0 and both words of DVA[0] are zero. Contents are zeros
   (4.6). Other fields may still carry hole-birth information (4.6).
3. **Gang:** E = 0 and the G bit of DVA[0] is 1 (4.8).
4. **Normal:** everything else.

### 4.4 Birth times

- **Logical birth** (word 10): the txg in which the block's contents were
  last logically modified. Incremental send, snapshots and traversal by txg
  use it.
- **Physical birth**: word 9 if it is non-zero, else the logical birth.
  The txg in which the data at the DVAs was written. It differs from the
  logical birth in these cases:

  | Case | Relation |
  |---|---|
  | dedup hit (S25) | physical = birth of the existing dedup-table copy ≤ logical |
  | block clone (S26) | logical = txg of the clone; physical = physical birth of the source ≤ logical |
  | device removal remap (S30) | physical = txg recorded for the new location > logical |
  | physical rewrite (R = 1) | logical kept; physical = rewrite txg > logical |

  Writers store 0 in word 9 when physical = logical.
- **Allocation birth** (used for space accounting: deadlists, S19): the
  physical birth if R = 1, else the logical birth. For embedded block
  pointers it is the logical birth.
- Embedded block pointers have only a logical birth (word 9 holds payload).
- The **gang header verifier** uses the physical birth (S02 6.4).

### 4.5 Fill count

| Block pointer | fill |
|---|---|
| hole | 0 |
| embedded | not stored (word 11 is payload); counts as 1 |
| level 0, type DMU dnode (S10) | number of **allocated dnodes** in the block (a dnode occupying several slots counts once) |
| level 0, any other type | 1 |
| level > 0 | sum of the fills of the non-hole block pointers in the indirect block |
| object-set root (type DMU objset) | sum of the fills of the meta-dnode's block pointers = number of allocated objects in the object set (S09) |
| encrypted variant | the low 32 bits only |

Because fill must be stored, blocks of type DMU dnode and DMU objset are never
embedded.

Block pointers stored as entries of block-pointer lists (bpobj, livelists,
S16/S19) have fill 0, except that bit 0 of the fill word is a **freed** flag
in livelist entries.

### 4.6 Holes and hole birth

A hole is a block pointer that describes no stored data. A reader returns
zeros for it: the object's data block size for level 0, or, for a hole at
level n > 0, zeros for every level-0 block it would cover (S10).

Hole contents:

| Situation | Fields |
|---|---|
| never written, or freed before feature `hole_birth` was active | all 128 bytes zero |
| freed, or rewritten as all zeros, while `hole_birth` is active | lsize, type and level set as they were; logical birth = txg of the free; every other field 0 (including B, compression, checksum, psize, physical birth, fill, checksum words) |

Rules:

- A hole whose logical birth is 0 has unknown birth: it may have been a hole
  since the object was created, or freed before `hole_birth` was active.
- A writer writes a hole with birth information only when the feature
  `hole_birth` is active (it activates on enable, S03). It does so when it
  frees a block, and when a block that previously existed (non-zero logical
  birth) is rewritten with all-zero contents and compression is on (all-zero
  contents compress to nothing, S04 value 4).
- An all-zero block that was never written before stays an all-zero hole.
- A reader must not depend on the lsize of a hole (it decodes as 512 bytes
  when the field is 0).
- The feature's enabled txg is recorded (S03). Hole births are trustworthy
  only for frees in later txgs.

### 4.7 Embedded payload decoding

To obtain the payload bytes `b[0 .. psize−1]` (psize from 4.1, embedded form):

1. Take the payload words in order: words 0, 1, 2, 3, 4, 5, 7, 8, 9, 11, 12,
   13, 14, 15 (as integers, decoded in the container's byte order, 2.1).
2. Byte `b[i]` is byte number `i mod 8` of payload word `floor(i / 8)`, where
   byte number k of a word is bits 8k … 8k+7 (the least significant byte
   first).
3. Bytes of the last word beyond psize, and unused payload words, are written
   as 0.

Then:

- compression = 2 (off): the contents are `b`, and psize = lsize.
- otherwise: decompress `b` (psize bytes, exact length, no padding) with the
  algorithm of the compression field, following S04 framing; the result must
  be exactly lsize bytes.

The resulting contents are in byte order B, like any block's contents (4.9).
Because packing is defined on word values, the payload byte string does not
depend on the byte order of the container.

Writers create an embedded block pointer (etype data) only when all hold:
feature `embedded_data` is enabled; the block is level 0; it is not encrypted;
its type is neither DMU dnode nor DMU objset; compression is on and the
compressed size is at most 112 bytes and less than lsize. Embedded block
pointers with compression off can also arrive through a received stream
(S24).

### 4.8 Gang blocks

**Header size.**

- If the feature `dynamic_gang_header` is not active (and, while the pool is
  being opened, is not listed in the label's `features_for_read`): S = 512.
- If it is active: S = the smallest **minimum allocation size** among the
  top-level vdevs named by the leader's DVAs that have asize ≠ 0. The minimum
  allocation size of a top-level vdev is 2^ashift, except dRAID, where it is
  (number of data disks per group) × 2^ashift (S29).
- Because the feature can become active after gang blocks were written, a
  reader that verifies the embedded checksum at S > 512 and fails retries
  with S = 512. If that verifies, the header is a classic header.
- A writer uses S = 512 while the feature is not active. When it is active,
  it allocates the header with a requested size of 512 bytes and uses the
  smallest size actually allocated among the header's DVAs (which equals the
  minimum allocation size).

**Reading a gang block.**

1. Read the header (S bytes) at a DVA of the leader (4.2). Every DVA of the
   leader holds a copy of the header; any may be used.
2. Verify the embedded checksum (S02 6.4). The verifier uses the vdev and
   offset of **DVA[0]** and the leader's physical birth, whichever copy was
   read.
3. Decode the header as 64-bit words in the leader's byte order B.
4. Walk the member block pointers in slot order, skipping holes. For each
   member, obtain its contents: psize bytes of a normal block, or the
   assembled contents of a nested gang block.
5. Concatenate the members' contents in slot order. The result must be
   exactly the leader's psize bytes.
6. Verify the **leader's** checksum (algorithm from its checksum field) over
   that concatenation. The leader's checksum covers the data, not the header.
7. Continue as for a normal block: decryption, decompression from psize to
   lsize (using the leader's compression field), byte order B.

**Allocated sizes.** For each DVA index d, the leader's asize at DVA[d] is
the header's allocated size on that vdev plus the asize at DVA[d] of every
member (recursively). The header itself occupies `asize of S bytes` on the
vdev of DVA[d], starting at that DVA's offset (for S = 512 on a vdev with
2^ashift = 4096, 4096 bytes).

The leader may have more DVAs than its members (gang headers can be written
with more copies than the data). DVA[d] of the leader and DVA[d] of the
members are on independent vdevs.

### 4.9 Byte order of block contents

A block's contents (after decryption and decompression, or after embedded
payload decoding) are encoded in byte order B of its block pointer. To
interpret them, a reader whose native order differs from B converts:

- level > 0 (indirect blocks): every 64-bit word;
- level 0: according to the **byteswap class** of the block's type (S10):
  bytes, 16/32/64-bit integers, ZAP rules (S11), dnode rules (S10), object-set
  rules (S09), znode rules (S34), or ACL rules (S36);
- gang headers: every 64-bit word, using the leader's B.

The checksum of a block is computed over the stored bytes, using byte order
B where the algorithm reads words (S02 section 5).

### 4.10 Validity checks

Before using a block pointer, a reader checks the following. Any failure
makes the block pointer invalid (treated as a checksum error, never
followed), with the per-DVA exception for check 9 described below.

All block pointers:

1. **type** is valid: either below 54, or bit 7 set with bits 0–4 below 10
   (S10).
2. **compression** is below 17 (S04).
3. **lsize** (4.1, in the form that applies) is at most 16 MiB.

Embedded (E = 1), additionally:

4. etype is 0, 1 or 2 (and only 0 has readable contents);
5. payload psize is at most 112 bytes.

No further checks apply to embedded block pointers and holes.

**Holes and checks 1–3.** Checks 1–3 are defined for holes too. Every hole
a writer produces passes them: an all-zero hole has type 0, compression 0 and
lsize field 0; a hole with birth (4.6) has a valid type, compression 0 and the
lsize of a real block. A hole that fails check 1, 2 or 3 is therefore corrupt.
The reference implementation applies the checks to holes when it traverses a
pool to verify it (import verification, scrub) and counts a failing hole as a
metadata error; its ordinary read path returns zeros for a hole without
examining these fields. Rejecting such a hole is consistent with the format;
so is reading it as zeros, since a hole has no contents to verify.

Normal and gang block pointers, additionally:

6. DVA[0] has asize ≠ 0;
7. **checksum** is below 15 (S02);
8. **psize** is at most 16 MiB;
9. for each DVA with asize ≠ 0 (DVA[2] excluded in the encrypted variant):
   - vdev is below the number of top-level vdevs in the configuration;
   - that top-level vdev is not a hole vdev (S05);
   - offset_bytes + size ≤ the top-level vdev's allocatable size (`asize` in
     its configuration, S05), where size is asize_bytes for a normal DVA and
     the header's allocated size for a gang DVA. (A vdev that is missing
     during import cannot be checked.)

**Gang DVAs in check 9.** The asize field of a gang DVA is the total for the
whole gang tree (2.2) and is not what lies at the DVA's offset. Check 9 uses
instead the allocated size of a **512-byte** block on that top-level vdev,
which depends only on the vdev's configuration and is known before the header
is read:

| Top-level vdev | Size used for a gang DVA |
|---|---|
| leaf, mirror (and `replacing`/`spare` inside them) | 2^ashift |
| raidz with parity p | (p + 1) × 2^ashift (S21 4.7 with psize 512) |
| dRAID, anyRAID | S29, S31 |

This is the allocated size of the smallest possible block on the vdev. A
dynamic gang header has S ≤ the vdev's minimum allocation size (4.8: 2^ashift,
except dRAID), so it occupies exactly the same allocation as a 512-byte
header; the check covers classic and dynamic headers alike. The value is the
same for every txg (raidz expansion does not change it, since a one-sector
block always takes p + 1 sectors).

**Scope of a check-9 failure.**

- With the **trusted** configuration (after the MOS configuration has
  replaced the label configuration, S05 8.5), a failure of check 9 for any
  one DVA makes the **whole block pointer** invalid. No DVA of it is read.
- While the configuration is still **untrusted** (reading the MOS during
  import, before step 3 of S05 8.5), the reference implementation does not
  apply check 9 to the block pointer as a whole. Instead, each DVA that would
  fail check 9 against the configuration in use is skipped, and the block is
  read from the remaining DVAs; if none remain, the block is unreadable. The
  block checksum still decides whether the data read is correct.

Further consistency checks a reader may apply (all hold for correctly
written pools):

- the type of a non-hole block pointer in an object's tree equals the
  object's type (S10); the spill block pointer's type equals the bonus type;
- the level of a block pointer is one less than that of the indirect block
  containing it; block pointers in a dnode have level = number of levels − 1;
- level-0 lsize equals the object's data block size; level > 0 lsize equals
  the indirect block size;
- compression 2 (off) implies psize = lsize;
- the encrypted variant has level 0.

### 4.11 Worked examples

**Example 1: a normal property word.** A level-0 block of a regular file
(type 19, "ZFS plain file"), logical size 128 KiB, compressed with lz4 (15)
to 4 KiB, fletcher4 (7), little-endian, not dedup, not encrypted:

| Field | Value | Field value | Shifted |
|---|---|---|---|
| lsize | 131072 = 256 × 512 | 255 = 0xFF | 0x00000000000000FF |
| psize | 4096 = 8 × 512 | 7 | 0x0000000000070000 |
| compression | lz4 | 15 = 0xF | 0x0000000F00000000 |
| checksum | fletcher4 | 7 | 0x0000070000000000 |
| type | ZFS plain file | 19 = 0x13 | 0x0013000000000000 |
| B | little-endian | 1 | 0x8000000000000000 |

Word 6 = `0x8013070F000700FF`. Stored in a little-endian container, its bytes
at offset 48 are `FF 00 07 00 0F 07 13 80`.

**Example 2: a DVA.** vdev 0, byte offset 0x2A000, asize 4096:

- word 0 = asize 8 → `0x0000000000000008`;
- word 1 = 0x2A000 / 512 = 0x150 → `0x0000000000000150`;
- on a single-disk top-level vdev the data is at byte 0x2A000 + 0x400000 =
  `0x42A000` of the disk;
- zdb prints it as `DVA[0]=<0:2a000:1000>` (vdev, byte offset and asize in
  hexadecimal);
- the same DVA addressing a gang header has word 1 = `0x8000000000000150`.

**Example 3: an embedded block pointer.** A 6-byte file containing
`hello\n` with data block size 512 bytes. Its 512-byte block is
`68 65 6C 6C 6F 0A` followed by 506 zero bytes. One valid lz4 encoding of the
block (S04 section 8; a writer's compressor may produce other valid bytes) is
the 4-byte big-endian length 18 followed by an 18-byte LZ4 block:

```
00 00 00 12                       clen = 18
7F 68 65 6C 6C 6F 0A 00 01 00 FF E2
                                  token 0x7F: 7 literals "hello\n\0",
                                  match offset 1, length 15+4+255+226 = 500
50 00 00 00 00 00                 token 0x50: 5 final literals (zeros)
```

Payload psize = 22 bytes, lsize = 512 bytes.

- Property word: lsize field 511 = 0x1FF (bits 0–24); psize field 21 → 21 ×
  2²⁵ = 0x2A000000; compression 15 and E → byte 4 = 0x8F; etype 0; type 0x13;
  level 0; B = 1. Word 6 = `0x8013008F2A0001FF`.
- Payload words: word 0 = `0x6C65687F12000000` (bytes 0–7: `00 00 00 12 7F
  68 65 6C`, the first byte in the low bits), word 1 = `0xE2FF0001000A6F6C`
  (bytes 8–15: `6C 6F 0A 00 01 00 FF E2`), word 2 = `0x0000000000000050`
  (bytes 16–21 then two zero bytes). Words 3–5, 7–9 and 11–15 are 0.
  (Revision 1 printed word 1 incorrectly as `0xE2FF00010A006F6C`.)
- Word 10 = logical birth, e.g. 100 = 0x64.
- zdb prints `EMBEDDED [L0 ZFS plain file] et=0 lz4 size=200L/16P birth=100L`.

**Example 4: a hole with birth.** A 128 KiB level-0 block of a regular file
freed in txg 0x5A1 with `hole_birth` active: word 6 = `0x00130000000000FF`,
word 10 = `0x00000000000005A1`, all other words 0. It is a hole (DVA[0] is
zero); zdb prints `HOLE [L0 ZFS plain file] size=20000L birth=1441L`.

**Example 5: gang header size.** A gang leader with two DVAs on top-level
vdevs of ashift 12 and 9, in a pool where `dynamic_gang_header` is active:
S = min(4096, 512) = 512, so n = 3. If both vdevs have ashift 12: S = 4096,
n = (4096 − 40) / 128 = 31 (rounded down), padding 4096 − 40 − 3968 = 88
bytes, embedded checksum record at offset 4056.

**Example 6: encrypted fields.** An encrypted little-endian block pointer
with word 4 = `0x0807060504030201` has salt bytes `01 02 03 04 05 06 07 08`.
If word 11 = `0xDDCCBBAA00000001`, the fill count is 1 and IV bytes 8–11 are
`AA BB CC DD`.

### 4.12 zdb display (test aid)

zdb prints a normal block pointer as the DVAs (`DVA[d]=<vdev:offset:asize>`,
hexadecimal bytes), the salt and IV for encrypted blocks, then
`[L<level> <type name>] <checksum> <compression> <crypt variant> <LE|BE>
<gang|contiguous> <dedup|unique> <copies>`, then
`size=<lsize>L/<psize>P birth=<logical>L/<physical>P fill=<fill>` and
`cksum=<w0>:<w1>:<w2>:<w3>` (sizes and checksum words in hexadecimal, births
and fill in decimal; physical printed as the effective physical birth).
These strings are useful for comparing decoders against golden pools.

## 5. Invariants

- A block pointer is exactly one of: hole, embedded, gang, normal (4.3).
- Every non-hole, non-embedded block pointer has DVA[0] with asize ≠ 0.
  DVAs in use are DVA[0], then DVA[1], then DVA[2] (at most two when
  encrypted).
- All copies (DVAs) of a block hold identical bytes. All DVAs of one block
  pointer are on different top-level vdevs when the pool has enough of them
  (writer policy; a reader must not rely on it).
- Embedded block pointers: level 0, X = 0, D = 0, type not DMU dnode or DMU
  objset, psize ≤ 112.
- Physical birth ≠ logical birth only in the cases of 4.4. Word 9 is never
  equal to word 10 when written (0 is stored instead).
- The logical birth of an indirect block pointer is ≥ the logical birth of
  every block pointer in the indirect block. A traversal looking for blocks
  born after txg t can therefore skip any subtree whose block pointer has
  logical birth ≤ t (holes with birth 0 are the exception, 4.6).
- Gang: the leader's checksum covers the concatenated member data; the
  header is self-checksummed; members have type 0, level 0, compression off.
- The B bit of a block pointer is the native order of the host that wrote
  the block. Hole block pointers written with hole birth have B = 0
  regardless.
- Reserved bits (DVA word 0 bits 24–31 and 56–63, word 7 bits 0–62, word 8)
  are written as 0.

## 6. Examples

To be filled from golden reference pools: annotated hexdumps of a normal,
an embedded, a hole-with-birth, an encrypted and a gang block pointer (classic
and dynamic header), each with the pool image and offset.

## 7. Open questions

| # | Question | Status |
|---|---|---|
| Q1 | Confirm on golden pools that the reserved DVA bits (word 0 bits 24–31, 56–63) are always 0 in pools written by all known implementations, including very old ones that named bits 24–31 GRID. | open |
| Q2 | Dynamic gang headers on raidz and dRAID: confirm that the header size a writer obtains (smallest allocated size, converted back to a data size) always equals the reader's rule (smallest minimum allocation size), including after raidz expansion. | open (M9, M14) |
| Q3 | Example 3's lz4 encoding was built by hand from the LZ4 block format. Confirm that it decodes with the reference lz4 library, and record the bytes an actual writer produces for the same input. | open (M1) |
| Q4 | Gang blocks in encrypted datasets: which of the gang header and members carry crypt parameters. To be specified with S28. | open (M13) |
| Q5 | Do checks 1–3 of 4.10 apply to holes (should corrupt holes be rejected)? | answered (rev. 2): yes; see 4.10, "Holes and checks 1–3" |
| Q6 | Check 9 for gang DVAs: the header's allocated size seems unknown before reading. | answered (rev. 2): it is the allocated size of a 512-byte block on the vdev; see 4.10, "Gang DVAs in check 9" |
| Q7 | Is a check-9 failure per DVA or for the whole block pointer? | answered (rev. 2): whole pointer with the trusted configuration; per DVA while it is untrusted; see 4.10, "Scope of a check-9 failure" |
| Q8 | Example 3, payload word 1: the bytes `6C 6F 0A 00 01 00 FF E2` pack to `0xE2FF0001000A6F6C`, not the printed value. | answered (rev. 2): confirmed and corrected in 4.11 |
| Q9 | Which error does reading a redacted embedded block produce? | answered (rev. 2): see section 3, "Reading a redacted block pointer"; the error code is the API's choice |

## 8. Revision history

| Revision | Date | Change |
|---:|---|---|
| 1 | — | initial draft |
| 2 | 2026-12-01 | 3: reading a redacted block pointer; 4.2: indirect DVAs without S30 support; 4.10: holes and checks 1–3, gang DVAs in check 9, scope of a check-9 failure; 4.11 example 3: payload word 1 corrected to `0xE2FF0001000A6F6C`; open questions Q5–Q9 answered |
