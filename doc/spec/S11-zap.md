# S11 — ZAP objects

| | |
|---|---|
| Revision | 2 |
| Status | draft |
| Needed by | M1 |

## 1. Scope

A **ZAP object** is a DMU object that stores a set of name → value pairs.
Almost every directory-like structure in a pool is a ZAP: the MOS object
directory, feature objects, DSL child and snapshot maps, properties,
filesystem directories, the master node, dedup and block-clone tables.

This document covers:

- how the object's blocks are laid out, in its two forms: **micro ZAP** and
  **fat ZAP**;
- the name hash, the salt, and how normalisation flags change what is hashed;
- how names and values are encoded;
- lookup and iteration;
- the format rules that decide which form an object must use;
- invariants a reader may check and a writer must keep.

Left to other documents:

- which object types are ZAPs (the object type's byte-swap class, S10), and the
  object's block size, levels and holes (S10);
- the byte-order bit of each block (S07);
- the meaning of entries in each particular ZAP (S08, S18, S20, S25, S26, S33,
  S35 and others);
- the exact Unicode text-preparation transform behind the normalisation flags
  (summarised in 5.2; full definition in S35);
- feature-flag mechanics (S03).

## 2. General

### 2.1 Object, blocks, units

A ZAP object's data is read as an array of bytes from offset 0 (S10). Holes
read as zeros. Every structure below lives in the object's data, never in the
bonus buffer.

- A **micro ZAP** uses exactly one data block: block 0. Its size is the
  object's data block size.
- A **fat ZAP** is an array of equal-sized blocks. Its block size `B` is the
  object's data block size and is a power of two. Let `bs = log2(B)`.
  Block number `n` is at byte offset `n · B`. Block 0 is the **header**. Every
  other block in use is a **leaf** or part of an **external pointer table**.

All sizes in this document are in bytes unless stated otherwise. Bit `k` of a
64-bit integer means the bit of value `2^k` (bit 63 is the most significant).

### 2.2 Byte order

Every multi-byte integer field of every ZAP structure is stored in the byte
order of the block that holds it, as given by that block's block pointer (S07).
Each block of a fat ZAP has its own block pointer, so different blocks of one
object may have different byte orders. A reader decides byte order per block.

Two kinds of content have no byte order:

- byte strings (names in micro ZAP entries);
- the payload of **array chunks** in fat ZAP leaves (3.6.2). Integers inside
  array payloads are always stored most significant byte first (big-endian),
  whatever the block's byte order.

### 2.3 Telling the forms apart

Read the first 64-bit word of block 0 (in block 0's byte order):

| First word of block 0 | Meaning |
|---|---|
| `0x8000000000000003` | micro ZAP (section 3.2) |
| `0x8000000000000001` | fat ZAP header; the second word must be the ZAP magic `0x00000002F52AB2AB` (section 3.3) |
| anything else | not a valid ZAP: a reader reports corruption |

The same 64-bit space is used for the first word of other fat ZAP blocks:

| First word | Block kind |
|---|---|
| `0x8000000000000000` | fat ZAP leaf |
| `0x8000000000000001` | fat ZAP header (block 0 only) |
| `0x8000000000000003` | micro ZAP (block 0 only; the object is not fat) |
| any other value | external pointer-table block (its first word is a leaf block number) |

The value `0x8000000000000002` is not used.

A pointer-table block is never identified by its content; it is found only
through the header (3.4).

## 3. Structures

### 3.1 Names and values

Each entry has a **key** (name) and a **value**.

- **String keys** (all ZAPs without the binary-key flag): a byte string with
  no NUL inside, usually UTF-8. It is stored with one terminating NUL byte.
  An empty key (only the NUL) is representable only in a fat ZAP; no known
  consumer uses one.
- **Binary keys** (flag bit 1, section 4.4): an array of `k ≥ 1` unsigned
  64-bit integers. Only fat ZAPs can have binary keys.
- **Value:** an array of `n ≥ 0` unsigned integers, all of one size `s` bytes,
  `s ∈ {1, 2, 4, 8}`. `n = 0` is allowed (presence of the name is the
  information). Micro ZAP values are always exactly one 8-byte integer.

Limits (format rules for writers; readers should accept up to these):

| Item | Limit |
|---|---|
| string key length including the NUL | ≤ 256 bytes (so at most 255 characters before the NUL) |
| string key length including the NUL, in objects of type "directory contents" (S10) on a dataset with the `org.zfsonlinux:longname` feature (S03) | ≤ 1024 bytes |
| binary key | `k · 8 ≤ 256`, so `k ≤ 32` words |
| value | `s · n ≤ 8192` bytes |
| micro ZAP string key | ≤ 49 bytes before the NUL (field of 50 bytes) |

### 3.2 Micro ZAP block

The block is divided into 64-byte slots. Slot 0 is the header. Slots
`1 … B/64 − 1` are entries. The number of entry slots is `B/64 − 1`.

#### 3.2.1 Micro ZAP header (slot 0, offset 0, 64 bytes)

| Offset | Size | Type | Byte order | Field | Meaning |
|---:|---:|---|---|---|---|
| 0 | 8 | uint64 | block | block type | `0x8000000000000003` |
| 8 | 8 | uint64 | block | salt | hash salt (5.1). Non-zero. Writers set bit 0 (OpenZFS always does). |
| 16 | 8 | uint64 | block | normalisation flags | 4.5; 0 = none |
| 24 | 40 | uint64 × 5 | block | reserved | 0 |

There is no flags field: a micro ZAP behaves as flags = 0 (28-bit hash, string
keys).

#### 3.2.2 Micro ZAP entry (slot `i ≥ 1`, offset `64·i`, 64 bytes)

| Offset in slot | Size | Type | Byte order | Field | Meaning |
|---:|---:|---|---|---|---|
| 0 | 8 | uint64 | block | value | the entry's value (one 8-byte integer) |
| 8 | 4 | uint32 | block | cd | collision differentiator (5.3); ≤ 65535 |
| 12 | 2 | uint16 | — | reserved | 0 |
| 14 | 50 | bytes | — | name | the key as stored by the writer (not normalised), NUL-terminated; bytes after the first NUL are not part of the name |

- **Empty slot:** a slot whose first name byte (offset 14) is 0 is free. All
  its other bytes are ignored. Writers zero the whole slot when an entry is
  removed.
- Free and used slots can be in any order. Slot position has no meaning.
- The number of entries is the number of used slots. It is not stored.
- Since an empty name would mark the slot free, an empty name cannot be stored
  in a micro ZAP.

Entry slots by block size:

| Block size | Entry slots |
|---:|---:|
| 512 | 7 |
| 1024 | 15 |
| 4096 | 63 |
| 16384 | 255 |
| 131072 | 2047 |
| 1048576 | 16383 |

The micro ZAP block size can be any multiple of 512 bytes (OpenZFS grows a
full micro ZAP 512 bytes at a time), up to the limits in 5.7.

### 3.3 Fat ZAP header block (block 0)

| Offset | Size | Type | Byte order | Field | Meaning |
|---:|---:|---|---|---|---|
| 0 | 8 | uint64 | block | block type | `0x8000000000000001` |
| 8 | 8 | uint64 | block | magic | `0x00000002F52AB2AB` |
| 16 | 8 | uint64 | block | table block | first block number of the external pointer table; 0 while the table is embedded |
| 24 | 8 | uint64 | block | table blocks | number of blocks of the external pointer table; **0 means the table is embedded** |
| 32 | 8 | uint64 | block | table shift | `t`: the pointer table has `2^t` entries |
| 40 | 8 | uint64 | block | next table block | 0, or the first block of a doubled copy of the table that is being filled (3.4.3) |
| 48 | 8 | uint64 | block | blocks copied | number of source table blocks already copied into the doubled copy |
| 56 | 8 | uint64 | block | free block | the lowest block number not in use and above every block in use; blocks `≥` this are unused |
| 64 | 8 | uint64 | block | leaf count | number of leaf blocks |
| 72 | 8 | uint64 | block | entry count | total number of entries in the ZAP |
| 80 | 8 | uint64 | block | salt | hash salt (5.1) |
| 88 | 8 | uint64 | block | normalisation flags | 4.5 |
| 96 | 8 | uint64 | block | flags | 4.4 |
| 104 | `B/2 − 104` | — | — | reserved | 0 when written by the conversion or creation; ignored by readers |
| `B/2` | `B/2` | uint64 × `B/16` | block | embedded pointer table | 3.4.1; meaningful only while "table blocks" = 0 |

The whole header block, including the embedded table, consists of 64-bit words
in the block's byte order.

### 3.4 Pointer table

The pointer table maps the top `t` bits of a hash to a leaf block number. It
has `2^t` entries; each entry is an unsigned 64-bit **leaf block number**
(not a byte offset). Entry `j` is used for every hash `h` with
`⌊h / 2^(64−t)⌋ = j` (for `t = 0`, `j = 0`).

#### 3.4.1 Embedded table

When "table blocks" = 0, the table is the second half of the header block:
`B/16` entries starting at byte offset `B/2`, entry `j` at offset
`B/2 + 8j`. Then `t = bs − 4` (the embedded table is always full size).

When the table is moved to external blocks, the old embedded entries are left
in place and must be ignored.

#### 3.4.2 External table

When "table blocks" = `m > 0`, the table occupies blocks
`table block … table block + m − 1`. Each block holds `B/8` entries as 64-bit
words in that block's byte order, so `2^t = m · B/8`. Entry `j` is word
`j mod (B/8)` of block `table block + ⌊j / (B/8)⌋`.

The first external table has `m = 1` and `t = bs − 3`. Each later table
doubles `m` and adds 1 to `t`.

#### 3.4.3 Table doubling in progress

When "next table block" ≠ 0, a table of `2m` blocks is being built at blocks
`next table block … next table block + 2m − 1`, and "blocks copied" source
blocks have been copied so far. In the new table, entries `2j` and `2j + 1`
both equal old entry `j`.

**Readers always use the table given by "table block", "table blocks" and
"table shift"** and ignore the copy in progress. When the copy is finished a
writer switches the header to the new table (table block ← next table block,
table blocks ← 2m, table shift ← t + 1, next table block ← 0, blocks copied ← 0)
and frees the old table's blocks.

### 3.5 Leaf block

A leaf is one block of size `B`:

| Offset | Size | Content |
|---:|---:|---|
| 0 | 48 | leaf header (3.5.1) |
| 48 | `2 · B/32` | hash table: `B/32` entries of uint16 (3.5.2) |
| `48 + B/16` | `24 · C` | chunk array: `C = 5B/128 − 2` chunks of 24 bytes (3.6) |

The chunk array ends exactly at the end of the block.

#### 3.5.1 Leaf header

| Offset | Size | Type | Byte order | Field | Meaning |
|---:|---:|---|---|---|---|
| 0 | 8 | uint64 | block | block type | `0x8000000000000000` |
| 8 | 8 | uint64 | block | reserved | 0. Very old writers used this word as a link to a chained next leaf; chained leaves are not part of the current format (Open questions). |
| 16 | 8 | uint64 | block | prefix | `v`: the hash prefix this leaf serves, right-aligned (the value of the top `p` hash bits) |
| 24 | 4 | uint32 | block | magic | `0x02AB1EAF` |
| 28 | 2 | uint16 | block | free chunks | number of chunks of type "free" |
| 30 | 2 | uint16 | block | entries | number of entry chunks in this leaf |
| 32 | 2 | uint16 | block | prefix length | `p`: number of hash bits that identify this leaf |
| 34 | 2 | uint16 | block | free list | chunk index of the first free chunk, or `0xFFFF` if none |
| 36 | 1 | uint8 | — | flags | bit 0: entry chains are sorted by cd (4.6). Other bits 0. |
| 37 | 11 | bytes | — | reserved | 0 |

The header is exactly two chunks long (48 bytes).

#### 3.5.2 Leaf hash table

`B/32` uint16 entries in the block's byte order. Entry `b` is the chunk index
of the first entry chunk in bucket `b`, or `0xFFFF` if the bucket is empty.
The entry chunks of one bucket form a singly linked list through their "next"
field (3.6.1), ending with `0xFFFF`.

Bucket of an entry with hash `h` in a leaf with prefix length `p`
(`w = bs − 5` bits):

```
bucket(h) = ⌊h / 2^(64 − p − w)⌋ mod 2^w
```

That is, the `w` hash bits that follow the leaf's `p` prefix bits. If
`p + w` exceeds the number of hash bits in use (28 or 48, section 5.1), the
low bits of the bucket number are zero for every entry.

### 3.6 Leaf chunks

Each chunk is 24 bytes. Chunks are numbered from 0 at offset `48 + B/16`;
chunk `c` is at offset `48 + B/16 + 24c`. Byte 0 of every chunk is its type:

| Type byte | Chunk kind |
|---:|---|
| 252 (`0xFC`) | entry |
| 251 (`0xFB`) | array |
| 253 (`0xFD`) | free |

Any other type byte is corruption.

#### 3.6.1 Entry chunk (type 252)

| Offset | Size | Type | Byte order | Field | Meaning |
|---:|---:|---|---|---|---|
| 0 | 1 | uint8 | — | type | 252 |
| 1 | 1 | uint8 | — | value integer size | `s ∈ {1, 2, 4, 8}` |
| 2 | 2 | uint16 | block | next | chunk index of the next entry chunk in the same hash bucket, or `0xFFFF` |
| 4 | 2 | uint16 | block | name chunk | index of the first array chunk of the key |
| 6 | 2 | uint16 | block | name length | number of key integers: for string keys, bytes **including** the terminating NUL; for binary keys, number of 64-bit words |
| 8 | 2 | uint16 | block | value chunk | index of the first array chunk of the value, or `0xFFFF` if the value has 0 integers |
| 10 | 2 | uint16 | block | value length | number of value integers `n` |
| 12 | 4 | uint32 | block | cd | collision differentiator (5.3) |
| 16 | 8 | uint64 | block | hash | the entry's hash: the truncated hash of the key (5.1) |

The key's integer size is not stored: it is 1 for string keys and 8 for binary
keys (4.4).

#### 3.6.2 Array chunk (type 251)

| Offset | Size | Type | Byte order | Field | Meaning |
|---:|---:|---|---|---|---|
| 0 | 1 | uint8 | — | type | 251 |
| 1 | 21 | bytes | none | payload | 21 bytes of array data (3.7) |
| 22 | 2 | uint16 | block | next | index of the next array chunk of the same array, or `0xFFFF` |

#### 3.6.3 Free chunk (type 253)

| Offset | Size | Type | Byte order | Field | Meaning |
|---:|---:|---|---|---|---|
| 0 | 1 | uint8 | — | type | 253 |
| 1 | 21 | bytes | — | unused | writers zero it when freeing a chunk; readers ignore it |
| 22 | 2 | uint16 | block | next | index of the next free chunk, or `0xFFFF` |

The free chunks form one list starting at the header's "free list" field.

### 3.7 Array encoding (keys and values in fat ZAPs)

An array of `n` integers of size `s` is turned into a byte string of
`L = n · s` bytes: the integers in order, each written most significant byte
first. This byte string is cut into pieces of 21 bytes, stored in the payloads
of a chain of `⌈L / 21⌉` array chunks linked by their "next" fields; the last
chunk's "next" is `0xFFFF`. An integer may be split across two chunks. The
bytes of the last chunk after byte `L` are unused (normally zero) and ignored.

- String key: `s = 1`, `n` = name length including NUL. The stored bytes are
  the key as given by the writer (not normalised), followed by one NUL.
- Binary key: `s = 8`, `n = k` words, each big-endian in the payload.
- Value: `s` and `n` from the entry chunk. `n = 0` means no chunks and a value
  chunk of `0xFFFF`.

Example: the value `0x0000000000000102` with `s = 8, n = 1` is stored as the
payload bytes `00 00 00 00 00 00 01 02`, followed by 13 unused bytes, in
every block byte order.

Chunks needed by one entry: `1 + ⌈key bytes / 21⌉ + ⌈value bytes / 21⌉`.
All chunks of an entry are in the same leaf as its entry chunk.

## 4. Constants and enumerations

### 4.1 Block types (first 64-bit word)

| Value | Block |
|---|---|
| `0x8000000000000000` | fat ZAP leaf |
| `0x8000000000000001` | fat ZAP header |
| `0x8000000000000003` | micro ZAP |

### 4.2 Magic numbers

| Value | Where | Width |
|---|---|---|
| `0x00000002F52AB2AB` | fat ZAP header, offset 8 | 64-bit |
| `0x02AB1EAF` | fat ZAP leaf header, offset 24 | 32-bit |

### 4.3 Fixed sizes

| Item | Value |
|---|---|
| micro ZAP slot (header or entry) | 64 bytes |
| micro ZAP name field | 50 bytes (≤ 49 name bytes + NUL) |
| leaf chunk | 24 bytes |
| array chunk payload | 21 bytes |
| leaf header | 48 bytes (2 chunks) |
| end-of-chain marker (hash table, next, free list) | `0xFFFF` |

### 4.4 ZAP flags (fat ZAP header, offset 96)

| Bit | Value | Meaning |
|---|---|---|
| 0 | 1 | **64-bit hash:** the hash keeps its top 48 bits (otherwise 28 bits); the cd is limited to 16 bits (5.3, 5.6) |
| 1 | 2 | **binary keys:** keys are arrays of uint64 (3.1); the hash is over the integers (5.1.3). Normalisation flags must be 0. |
| 2 | 4 | **pre-hashed keys:** the first key word is already uniformly distributed and is used directly as the hash (5.1.4). Only with bit 1. |

Other bits are 0. A micro ZAP has no flags field and acts as flags = 0. Any
object that needs a non-zero flag is fat from creation.

Known users (details in the named documents):

| ZAP | Flags |
|---|---|
| dedup table objects whose checksum is dedup-capable (S25) | 1 + 2 + 4 = 7 |
| dedup table objects with other checksums (S25) | 1 + 2 = 3 |
| block-reference (clone) table entries objects (S26) | 1 + 2 = 3 |
| everything else | 0 |

### 4.5 Normalisation flags (micro header offset 16, fat header offset 88)

A 64-bit field. Bits:

| Value | Meaning |
|---|---|
| `0x02` | fold to upper case |
| `0x04` | fold to lower case (5.2 step 2b; not used by any known ZAP) |
| `0x10` | canonical decomposition |
| `0x20` | compatibility decomposition |
| `0x40` | canonical composition (only together with a decomposition bit) |

Valid values: 0, or one of the normalisation forms below, optionally plus
`0x02` or `0x04`. `0x02` and `0x04` together are invalid: the text
preparation refuses that combination, so no name in such a ZAP can be hashed
or matched, and a reader reports the ZAP as corrupt.

| Bits | Form |
|---|---|
| `0x10` | NFD |
| `0x50` | NFC |
| `0x20` | NFKD |
| `0x60` | NFKC |

Known values on disk:

| ZAP | Value |
|---|---|
| snapshot-name maps of datasets (S18) | `0x02` |
| bookmark maps (S18) | `0x02` |
| filesystem directories (S35) | the filesystem's normalisation form bits, plus `0x02` if case sensitivity is "insensitive" or "mixed" |
| everything else | 0 |

Normalisation is fixed when the ZAP is created and copied unchanged when a
micro ZAP becomes fat.

**Bit `0x04`.** It selects the lower-case fold of 5.2 (step 2b): each
character is replaced by its Unicode **simple lowercase** mapping (Unicode
5.0.0 character database); ASCII `A`–`Z` become `a`–`z`. Everything else in
5.2 applies unchanged (order relative to decomposition, invalid bytes copied).
No known writer creates a ZAP with this bit, and the matching mode
"normalised, case-sensitive" (5.4) removes only `0x02` from the flags, never
`0x04`; a ZAP with `0x04` therefore always matches case-insensitively in the
normalised modes.

### 4.6 Leaf flags (leaf header offset 36)

| Bit | Value | Meaning |
|---|---|---|
| 0 | 1 | Every hash-bucket chain in this leaf is in non-decreasing cd order. OpenZFS sets it on every leaf of a ZAP whose normalisation flags are non-zero. |

Writers that keep chains sorted may leave the bit clear. A reader assumes
sorted chains only when the bit is set.

### 4.7 Derived fat ZAP sizes by block size

`B` = block size, `bs = log2 B`.

| `B` | embedded table entries (`t = bs−4`) | entries per external table block | leaf hash entries | chunks per leaf `C` | chunk array offset |
|---:|---:|---:|---:|---:|---:|
| 512 | 32 (`t`=5) | 64 | 16 | 18 | 80 |
| 1024 | 64 (6) | 128 | 32 | 38 | 112 |
| 2048 | 128 (7) | 256 | 64 | 78 | 176 |
| 4096 | 256 (8) | 512 | 128 | 158 | 304 |
| 8192 | 512 (9) | 1024 | 256 | 318 | 560 |
| 16384 | 1024 (10) | 2048 | 512 | 638 | 1072 |
| 32768 | 2048 (11) | 4096 | 1024 | 1278 | 2096 |
| 65536 | 4096 (12) | 8192 | 2048 | 2558 | 4144 |
| 131072 | 8192 (13) | 16384 | 4096 | 5118 | 8240 |
| 262144 | 16384 (14) | 32768 | 8192 | 10238 | 16432 |
| 524288 | 32768 (15) | 65536 | 16384 | 20478 | 32816 |
| 1048576 | 65536 (16) | 131072 | 32768 | 40958 | 65584 |

Block sizes in use by OpenZFS: 16384 for ZAPs converted from micro form;
32768 for dedup tables; 8192 for block-reference tables.

**Maximum fat ZAP block size.** The format has no stored limit on `B`, but the
leaf structure has one: chunk numbers, hash-table entries, the free list and
the "next" links are 16-bit, and `0xFFFF` marks the end of a chain, so a leaf
can have at most 65535 chunks numbered 0 … 65534. `C = 5B/128 − 2 ≤ 65535`
gives `B ≤ 1 677 747`, so the largest power of two is **1048576 (1 MiB)**.
Other limits that apply:

- `B` is the object's data block size, so it is at most the pool's maximum
  block size, and above 131072 only with the feature `large_blocks` enabled
  (S10);
- ZAPs converted from micro form always get 16384 (5.7.1);
- ZAPs created fat (with flags) get their block size at creation; the dedup
  and block-reference table sizes above are writer defaults that an
  administrator can change, and the writer does not check them against the
  leaf limit.

A reader accepts any power of two from 512 to 1048576 (and not above the
pool's maximum block size) and treats a larger `B` as corrupt.

## 5. Algorithms

### 5.1 The hash

#### 5.1.1 CRC-64 table

Let `P = 0xC96C5795D7870F42`: the ECMA-182 CRC-64 polynomial
(`0x42F0E1EBA9EA3693`) in bit-reversed form. The table `T[0..255]` of 64-bit
values is the standard table for the reflected CRC:

- start with `c = i`;
- repeat 8 times: if `c` is odd, `c ← (c >> 1) XOR P`, else `c ← c >> 1`;
- `T[i] = c`.

Checks: `T[0] = 0`, `T[1] = 0xB32E4CBE03A75F6F`, `T[2] = 0xF4843657A840A05B`,
`T[128] = 0xC96C5795D7870F42`, `T[255] = 0xE0ADA17364673F59`.

The step function for one input byte `x` (all 64-bit, `>>` is a logical shift):

```
step(h, x) = (h >> 8) XOR T[(h XOR x) mod 256]
```

This is the CRC-64/XZ update. The ZAP hash differs from CRC-64/XZ only in the
start value (the salt instead of all ones) and in having no final XOR. Table
and step can be checked against the CRC-64/XZ check value: starting from
`0xFFFFFFFFFFFFFFFF`, stepping over the ASCII bytes `123456789` and XOR-ing the
result with `0xFFFFFFFFFFFFFFFF` gives `0x995DC9BBDF1939FA`.

#### 5.1.2 String keys

Let `salt` be the header's salt (never 0) and `x_1 … x_m` the bytes of the
**hashed form** of the key without its terminating NUL:

- if the ZAP's normalisation flags are 0, the hashed form is the key itself;
- otherwise it is the key transformed by the text-preparation rules for the
  ZAP's normalisation flags (5.2), always the full stored flags.

Then:

```
h_0 = salt
h_i = step(h_{i−1}, x_i)        for i = 1 … m
H_raw = h_m
```

The NUL is not hashed.

#### 5.1.3 Binary keys (flag bit 1, without bit 2)

The key words `w_1 … w_k` are processed in order. Each word is fed as 8 bytes,
**least significant byte first**, as integers (independent of any storage byte
order):

```
h_0 = salt
for each word w_j, for each byte x = (w_j >> 8r) mod 256, r = 0 … 7 in that order:
    h ← step(h, x)
H_raw = final h
```

#### 5.1.4 Pre-hashed keys (flag bits 1 and 2)

`H_raw = w_1`, the first key word as an integer. The salt is not used. The
other key words do not affect the hash.

#### 5.1.5 Truncation

The ZAP uses only the top `N` bits of `H_raw`:

| ZAP | `N` |
|---|---|
| micro ZAP, or fat ZAP with flag bit 0 clear | 28 |
| fat ZAP with flag bit 0 set | 48 |

```
H = H_raw AND NOT (2^(64−N) − 1)
```

i.e. the low `64 − N` bits are cleared. `H` is the entry's hash: it is stored
in fat ZAP entry chunks, and it selects the pointer-table entry and the leaf
bucket. There is no 32-bit mode: without flag bit 0, 28 bits are kept.

#### 5.1.6 Pointer-table index and bucket

```
pointer index  j = ⌊H / 2^(64−t)⌋        (j = 0 if t = 0)
leaf           = block number in pointer-table entry j
bucket         b = ⌊H / 2^(64−p−(bs−5))⌋ mod 2^(bs−5)   (p = leaf's prefix length)
```

### 5.2 Normalisation (text preparation)

When the normalisation flags are non-zero, the hashed form of a string key is
obtained by transforming the key bytes (with the terminating NUL) as follows,
then dropping everything from the first NUL:

1. The input is split into UTF-8 characters. A byte that cannot start a UTF-8
   sequence is taken as a one-byte character and copied unchanged. An
   incomplete sequence at the end of the input is copied unchanged.
2. If `0x02` is set, each character is replaced by its Unicode **simple
   uppercase** mapping (Unicode 5.0.0 character database). ASCII `a`–`z`
   become `A`–`Z`. The UTF-8 length of a character may change.

   **Step 2b.** If `0x04` is set instead (never together with `0x02`, 4.5),
   each character is replaced by its Unicode **simple lowercase** mapping.
   ASCII `A`–`Z` become `a`–`z`.
3. If a decomposition bit is set, the result is put into the selected
   normalisation form (NFD, NFC, NFKD or NFKC; Unicode 5.0.0 data). Case
   folding (step 2) is applied to each character before decomposition.
4. If no normalisation-form bit is set, step 3 is skipped (case folding only).

If the transformed key plus its NUL would exceed the name limit (256 bytes, or
1024 for long names), the key cannot be used in that ZAP.

The full transform, including Unicode tables and composition details, is
defined in S35. ZAPs used in M1 (the MOS) only use flags 0 and `0x02`;
for ASCII keys with `0x02`, step 2 alone applies: every `a`–`z` becomes
`A`–`Z`, every other byte is unchanged.

The **stored** name is always the original key, never the transformed one.

**ASCII keys.** A key whose bytes are all in `0x01`–`0x7F` is unchanged by
every normalisation form (NFD, NFC, NFKD, NFKC): ASCII characters have no
decompositions and do not compose with each other. With `0x02` only `a`–`z`
change (to `A`–`Z`); with `0x04` only `A`–`Z` change (to `a`–`z`). This holds
for whole keys that are pure ASCII. It does **not** hold character by
character in mixed keys: an ASCII letter followed by a combining character
can compose under NFC or NFKC (for example `e` followed by U+0301 becomes
U+00E9), so the ASCII byte does not survive unchanged there.

### 5.3 Collision differentiator (cd)

Several entries of one ZAP can have the same truncated hash `H` (hash
collisions, or names that normalise to the same form). The cd tells them apart:

- Within one ZAP, the pair `(H, cd)` is unique.
- A writer gives a new entry the **lowest cd not used by any existing entry
  with the same `H`**, starting at 0.
- Range: micro ZAP ≤ 65535; fat ZAP with flag bit 0 clear: 0 … 2^32 − 2; fat
  ZAP with flag bit 0 set: 0 … 65534.
- When a micro ZAP is converted to fat, every entry keeps its cd.

### 5.4 Lookup

Three matching modes exist; which one a consumer uses is specified by that
consumer (S35 for directories):

| Mode | Hash from | Match rule |
|---|---|---|
| exact | hashed form of the query (5.1.2; the normalised form when the ZAP has normalisation flags) | stored name bytes = query bytes exactly (same length) |
| normalised | same | text-prepared stored name = text-prepared query, both using the ZAP's normalisation flags |
| normalised, case-sensitive | same (full flags, including `0x02`) | as "normalised", but with `0x02` removed from the flags used for matching |

The normalised modes need non-zero normalisation flags. Binary-key ZAPs use
exact matching of the key words.

If more than one entry matches in a normalised mode, the result is the
matching entry with the **lowest cd**.

#### 5.4.1 Micro ZAP

1. Compute `H` (28 bits) for the query.
2. Consider each used slot. Its hash is computed from its stored name in the
   same way. The candidates are the slots with that `H`.
3. Take the candidates in ascending cd order. The first that matches under the
   chosen mode is the result. Its value is the slot's 8-byte value.

Since the block is small, a reader may compare names of all used slots
directly; for exact lookups this gives the same result without computing
hashes.

#### 5.4.2 Fat ZAP

1. Check block 0: block type `0x8000000000000001` and magic
   `0x00000002F52AB2AB`.
2. Compute `H` (28 or 48 bits by flag bit 0) from the key (5.1).
3. Read pointer-table entry `j = ⌊H / 2^(64−t)⌋` (3.4; embedded or external,
   ignoring any copy in progress). It gives a leaf block number `L`. `L = 0`
   is invalid (block 0 is the header).
4. Read block `L`. Check block type `0x8000000000000000` and magic
   `0x02AB1EAF`. Check that the top `p` bits of `H` equal the leaf's prefix
   (`⌊H / 2^(64−p)⌋ = v`; trivially true for `p = 0`).
5. Compute the bucket `b` (5.1.6). Follow the chain from hash-table entry `b`
   through the entry chunks' "next" fields.
6. Skip entries whose stored hash ≠ `H`. For the others, read the key from its
   array chain (3.7) and compare under the chosen mode. For binary keys,
   compare `k` and every word.
7. On a match, the value is the array (3.7) of "value length" integers of
   "value integer size" bytes, starting at "value chunk". If several entries
   match (normalised modes), choose the lowest cd: on leaves with flag bit 0
   set, the first match in the chain has the lowest cd; otherwise compare cds.
8. If the chain ends without a match, the key is absent.

#### 5.4.3 Reading values

A value of integer size `s` can be read into integers of any size `≥ s`; each
integer is zero-extended. Reading into smaller integers is an error. Micro ZAP
values are integer size 8, count 1.

### 5.5 Entry count

- Micro ZAP: the number of used slots.
- Fat ZAP: the header's "entry count" (equal to the sum of the leaves'
  "entries" fields).

### 5.6 Iteration order and cursors

Iteration visits all entries in ascending order of the pair `(H, cd)`
(compare `H` first, then cd), for micro and fat ZAPs alike.

For a **micro ZAP** this is also the order observed with the reference tools
(object dumps and every listing that iterates a ZAP): `H` is the 28-bit
truncated hash of each used slot's name (normalised first if the ZAP has
normalisation flags), computed with the header's salt, and ties are broken by
the slot's stored cd. The position of a slot in the block has no influence on
the order; two micro ZAPs with the same entries but different slot positions
iterate identically, and two with different salts iterate differently. For a fat ZAP this
is the same as visiting leaves by ascending prefix and, inside each leaf,
entries by ascending `(H, cd)`. The order depends on the salt, so it differs
between ZAPs holding the same names.

A position can be stored as a 64-bit **cursor value** (used, for example, as
directory offsets in S35 and by tools that list snapshots page by page):

```
cursor = ⌊H / 2^(64−N)⌋ + cd · 2^N        (N = 28 or 48, section 5.1.5)
```

Resuming from a cursor value `c` continues with the first entry whose
`(H, cd)` is `≥ (⌊c mod 2^N⌋ · 2^(64−N), ⌊c / 2^N⌋)`. With `N = 28` the cursor
fits in 32 bits while cd < 16. A cursor value with a cd at or above the
maximum for the ZAP (5.3) is treated as cd 0. The value `2^64 − 1` means "past
the end".

### 5.7 Which form an object must use

A ZAP must be fat if any of these hold:

1. any value is not exactly one 8-byte integer (including values with 0
   integers);
2. any string key is 50 bytes or longer before the NUL, or is empty;
3. any ZAP flag (4.4) is needed;
4. the entries do not fit in the largest allowed micro ZAP block:
   - without the large-micro-ZAP feature: block size ≤ 131072 bytes,
     i.e. at most 2047 entries;
   - with the feature `com.klarasystems:large_microzap` (S03; per-dataset,
     read-only compatible, depends on `extensible_dataset` and `large_blocks`):
     block size ≤ min(1048576, pool maximum block size), i.e. at most 16383
     entries. The feature becomes active on a dataset the first time a micro
     ZAP in it grows beyond 131072 bytes.

Writer rule (OpenZFS behaviour, kept for compatibility of later conversions):
before adding an entry to a micro ZAP, if the number of existing entries with
the same `H` plus one, times 4, is at least the chunk count of a 16384-byte
leaf (638), the ZAP is converted to fat first. That is, at most 159 entries of
a micro ZAP share one hash. This guarantees that all entries of one hash fit in
one fat leaf after conversion.

A writer may use the fat form even when none of these hold. A fat ZAP is never
converted back to micro form.

#### 5.7.1 Conversion from micro to fat (resulting state)

Conversion happens in place: the object number stays the same. After it:

- the object's block size is 16384 (for ZAPs created with flags, the block
  size chosen at creation is kept);
- block 0 is a header with: table block 0, table blocks 0, table shift
  `bs − 4`, next table block 0, blocks copied 0, free block 2, leaf count 1,
  salt and normalisation flags copied from the micro header, flags as
  requested (0 for a plain conversion); reserved space zero;
- every embedded pointer-table entry is 1;
- block 1 is a leaf with prefix 0, prefix length 0, leaf flag bit 0 set if the
  normalisation flags are non-zero, all hash-table entries `0xFFFF`, and the
  old entries re-added with their original names, values (integer size 8,
  count 1) and cds;
- "entry count" equals the number of entries.

A newly created flagged ZAP is a micro header converted at once: the same
state with no entries.

### 5.8 Leaf prefixes and splitting (structure, as seen on disk)

A leaf with prefix `v` and prefix length `p` holds exactly the entries whose
top `p` hash bits equal `v`. It is referenced by the `2^(t−p)` consecutive
pointer-table entries `v · 2^(t−p) … (v+1) · 2^(t−p) − 1`, and by no others.

When a leaf with `p < t` is split, its entries with hash bit `63 − p` set move
to a new leaf with prefix `2v + 1`; the old leaf becomes prefix `2v`; both get
prefix length `p + 1`; the upper half of the old leaf's pointer-table range is
pointed at the new leaf. When `p = t`, the pointer table is doubled first.
The pointer table is not doubled beyond `t = N − 2` (26 or 46 bits).

Two sibling leaves (same `p`, prefixes differing only in the last bit) that are
both empty may be merged: the leaf with the odd prefix is freed, its pointer
range is pointed at the even one, which gets prefix `v/2` and length `p − 1`.
Freed blocks become holes; "free block" may then be lowered to one above the
highest block still in use (leaves and pointer tables, including a copy in
progress). Readers therefore see holes below "free block".

### 5.9 Hexadecimal integer names

Many ZAPs use a 64-bit integer as their key by writing it as a string: the
integer in lowercase hexadecimal, without prefix and without leading zeros
("0" for zero). Example: 4660 → `1234`. In some of these ZAPs the value is the
same integer; which ZAPs use this convention is stated in their documents.

### 5.10 Test vectors

Computed by the spec author from the definitions in 5.1 with an independent
implementation; not yet checked against a reference pool (to be confirmed with
golden pools). All values hexadecimal. Bucket numbers are for a 16384-byte
leaf with prefix length 0; pointer index for `t = 10` (embedded table of a
16384-byte fat ZAP).

**String keys, salt = `0x0000000000000001`:**

| Key (ASCII) | `H_raw` | `H` (28-bit) | `H` (48-bit) | ptr index (`t`=10), 28-bit | bucket, 28-bit |
|---|---|---|---|---:|---:|
| (empty) | `0000000000000001` | `0000000000000000` | `0000000000000000` | 0 | 0 |
| `a` | `9F8169BA49A54B33` | `9F8169B000000000` | `9F8169BA49A50000` | 638 | 319 |
| `abc` | `F92AB7C6FB94C0AA` | `F92AB7C000000000` | `F92AB7C6FB940000` | 996 | 498 |
| `ROOT` | `A1AB3E3E0A69BA5C` | `A1AB3E3000000000` | `A1AB3E3E0A690000` | 646 | 323 |
| `root_dataset` | `39DF210C83C648B6` | `39DF210000000000` | `39DF210C83C60000` | 231 | 115 |
| `SNAP1` | `C87E9C2BFA1CD8E7` | `C87E9C2000000000` | `C87E9C2BFA1C0000` | 801 | 400 |
| `hello world` | `B7377FE73739E906` | `B7377FE000000000` | `B7377FE737390000` | 732 | 366 |

**String keys, salt = `0x123456789ABCDEF1`:**

| Key (ASCII) | `H_raw` | `H` (28-bit) | `H` (48-bit) | ptr index (`t`=10), 28-bit | bucket, 28-bit |
|---|---|---|---|---:|---:|
| (empty) | `123456789ABCDEF1` | `1234567000000000` | `123456789ABC0000` | 72 | 36 |
| `a` | `B4E5C2FBFE2ED5D5` | `B4E5C2F000000000` | `B4E5C2FBFE2E0000` | 723 | 361 |
| `abc` | `0CE5CB912FF334DE` | `0CE5CB9000000000` | `0CE5CB912FF30000` | 51 | 25 |
| `ROOT` | `3894FA44BAA4AEE1` | `3894FA4000000000` | `3894FA44BAA40000` | 226 | 113 |
| `root_dataset` | `E72AB4DD56B6ED7C` | `E72AB4D000000000` | `E72AB4DD56B60000` | 924 | 462 |
| `SNAP1` | `B8781F01A7480D50` | `B8781F0000000000` | `B8781F01A7480000` | 737 | 368 |
| `hello world` | `22D3417EB9105E71` | `22D3417000000000` | `22D3417EB9100000` | 139 | 69 |

The empty key is listed only as a check of the start value; it cannot be
stored in a micro ZAP.

**Normalisation:** in a ZAP with normalisation flags `0x02` and salt
`0x0000000000000001`, the key `snap1` (and `Snap1`, `SNAP1`, …) has hashed form
`SNAP1`, so `H` (28-bit) = `C87E9C2000000000`. The stored name stays `snap1`.

**Other positions:** key `hello world`, salt `0x123456789ABCDEF1`, 48-bit
`H = 22D3417EB9100000`: top 3 bits = 1; bucket in a 16384-byte leaf with
prefix length 3 = 45; bucket in a 4096-byte leaf with prefix length 0 = 17.
Key `a`, salt 1, 28-bit `H = 9F8169B000000000`: pointer index for `t = 5`
(512-byte fat ZAP) = 19; bucket in a 512-byte leaf with prefix length 0 = 9.

**Binary keys (flag bit 1, bit 2 clear):**

| Salt | Key words | `H_raw` | `H` (48-bit) |
|---|---|---|---|
| `0000000000000001` | `0123456789ABCDEF` | `3FF6073CD0E9D7F6` | `3FF6073CD0E90000` |
| `0000000000000001` | `0000000000000001`, `0000000000000002` | `27A584742000A005` | `27A5847420000000` |
| `123456789ABCDEF1` | `0123456789ABCDEF` | `4AD3A62C2F638B31` | `4AD3A62C2F630000` |
| `123456789ABCDEF1` | `0000000000000001`, `0000000000000002` | `666565A6E33D6AF4` | `666565A6E33D0000` |

**Pre-hashed keys (flag bits 1 and 2):** first key word
`FEDCBA9876543210` → 48-bit `H = FEDCBA9876540000`, for any salt.

**Cursor values:** key `abc`, salt `0x123456789ABCDEF1`, 28-bit
`H = 0CE5CB9000000000`: cursor with cd 0 = `0CE5CB9`; with cd 1 =
`10CE5CB9`.

## 6. Invariants

General:

- Block 0's first word is `0x8000000000000003` (micro) or
  `0x8000000000000001` with magic `0x00000002F52AB2AB` at offset 8 (fat).
- The salt is non-zero (except that it is unused by pre-hashed ZAPs; writers
  still store a non-zero salt).
- Normalisation flags are one of the valid values in 4.5. With binary keys
  they are 0.
- Within a ZAP, `(H, cd)` pairs are unique, and original names are unique
  byte-for-byte (binary keys: unique word arrays).
- `H` has its low `64 − N` bits zero.

Micro ZAP:

- The object has one data block, block 0, whose size is a multiple of 512.
  Its size is ≤ 131072, or ≤ 1048576 when the dataset's `large_microzap`
  feature is active.
- Each used slot's name is 1–49 bytes followed by NUL within the 50-byte field.
- Used slots' cds are ≤ 65535 and, with `H` computed from the names, follow
  5.3.
- The 2-byte reserved field of each entry and the header's reserved words are
  0.

Fat ZAP header:

- Block size `B` is a power of two, ≥ 512; all blocks have this size.
- "table blocks" = 0 ⇒ "table block" = 0 and `t = bs − 4`.
- "table blocks" = `m > 0` ⇒ `2^t = m · B/8`, `t ≥ bs − 3`, and blocks
  `table block … table block + m − 1` are below "free block".
- "next table block" ≠ 0 ⇒ blocks `next … next + 2m − 1` are below "free
  block" and "blocks copied" ≤ `m`. "next table block" = 0 ⇒ "blocks copied"
  = 0.
- `t ≤ N − 2`.
- Every pointer-table entry is a leaf block number `L` with
  `1 ≤ L < free block`.
- The number of distinct leaf blocks referenced by the pointer table equals
  "leaf count".
- The sum of the leaves' "entries" equals "entry count".
- The pointer table, the leaves and any table copy never overlap.

Fat ZAP leaf:

- Block type `0x8000000000000000`, magic `0x02AB1EAF`, reserved word at
  offset 8 = 0.
- `p ≤ t`, and `v < 2^p`. The leaf is referenced by exactly the pointer-table
  range `v · 2^(t−p) … (v+1) · 2^(t−p) − 1` (5.8).
- Every entry in the leaf has `⌊H / 2^(64−p)⌋ = v` and is in bucket
  `bucket(H)` (3.5.2).
- Every chunk index in hash-table entries, "next" fields, "name chunk",
  "value chunk" and "free list" is `< C` or `0xFFFF`.
- Every chunk is in exactly one of: one bucket chain (entry chunks), one key
  or value array chain (array chunks), the free list (free chunks).
  Chains have no cycles.
- "free chunks" = number of free chunks = length of the free list.
- "entries" = number of entry chunks.
- `entries + (array chunks) + free chunks = C`.
- For each entry: "name length" ≥ 1; the key chain has exactly
  `⌈key bytes / 21⌉` chunks; the value chain has exactly `⌈s · n / 21⌉` chunks
  (none when `n = 0`, then "value chunk" = `0xFFFF`); `s ∈ {1, 2, 4, 8}`;
  `s · n ≤ 8192`.
- For string keys: the last key byte is NUL and no earlier byte is NUL; the key
  length including NUL is within the limits of 3.1.
- If leaf flag bit 0 is set, each bucket chain is in non-decreasing cd order.

## 7. Examples

To be filled from golden reference pools: an annotated micro ZAP block (MOS
object directory of a new pool), a fat ZAP header with embedded pointer table,
a leaf with a multi-chunk name and an array value, and a header with an
external pointer table.

## 8. Open questions

1. **Chained leaves.** The leaf header word at offset 8 is reserved and must be
   0 in the current format. Very old writers may have used it to chain leaves
   whose prefix could not be split further. It is not known whether any pool
   still in use contains a non-zero value. Current rule: a reader treats a
   non-zero value as unsupported/corrupt.
2. **Unsorted leaves.** Leaves without flag bit 0 may come from older writers
   whose bucket chains were not cd-sorted. Current writers insert in cd order
   on every leaf. Readers must not depend on order without the flag.
3. **Header block type check.** OpenZFS also accepts a header whose first word
   is the leaf value `0x8000000000000000` when the magic matches, on one of its
   read paths. Whether such headers exist on disk is unknown; libuserzfs
   should accept only `0x8000000000000001` and report anything else.
4. **Exact text preparation.** Section 5.2 summarises the transform. The
   complete definition (Unicode 5.0.0 tables, treatment of invalid UTF-8 in
   the normalisation-form path, composition exclusions) is deferred to S35.
   Until then, M1 needs only flags 0 and `0x02` with ASCII names.
5. **Pointer-table entry 0.** *Answered (rev. 2).* A writer never stores 0 in
   the pointer table of a live ZAP (block 0 is the header). An entry reads as
   0 when the block holding it has been freed and reads as a hole. That
   happens in an object whose data was being freed when the pool was last
   written: the blocks of an object are freed from its end towards block 0,
   so the external pointer-table blocks can already be holes while the header
   (block 0) is still intact. Such objects are on a delete queue (S33) and
   are about to be destroyed. Meaning for readers: every hash whose entry is
   0 has **no entries**; a lookup through it finds nothing and an iteration
   that reaches it ends there. The reference implementation behaves this way
   (it reports "not found", not an I/O error). If the header itself has been
   freed, its block type and magic are zero and the object is not a valid
   ZAP (2.3).
6. **Large micro ZAPs in the MOS.** *Answered (rev. 2).* No. The permission
   for a micro ZAP above 131072 bytes is recorded only as the per-dataset
   entry of `com.klarasystems:large_microzap` on a dataset (S03 5.4); the MOS
   belongs to no dataset, so the format has no place to record it for MOS
   objects. Writers keep MOS micro ZAPs at or below 131072 bytes and convert
   them to fat form instead of growing them further; the reference writer
   never produces a larger one. A MOS micro ZAP above 131072 bytes is
   therefore invalid; a reader may reject it. Writers must convert MOS ZAPs
   to fat before 131072 bytes.
7. **Test vectors** in 5.10 are computed from the definitions, not read from a
   pool. They must be confirmed against golden pools (M0/M1).
8. **Bit `0x04`, maximum fat block size, ASCII and normalisation, micro ZAP
   iteration order.** *Answered (rev. 2):* see 4.5 ("Bit `0x04`"), 4.7
   ("Maximum fat ZAP block size"), 5.2 ("ASCII keys") and 5.6.

## 9. Revision history

| Revision | Date | Change |
|---:|---|---|
| 1 | — | initial draft |
| 2 | 2026-12-01 | 4.5: lower-case fold (`0x04`), invalid `0x02`+`0x04`; 4.7: rows for 256 KiB–1 MiB, maximum fat ZAP block size; 5.2: lower-case step, ASCII keys under normalisation; 5.6: micro ZAP iteration order as observed; 8: questions 5 and 6 answered, question 8 added as answered |
