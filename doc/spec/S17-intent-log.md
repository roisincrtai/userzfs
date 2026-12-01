# S17 — Intent log

| | |
|---|---|
| Revision | 1 |
| Status | draft |
| Needed by | M4 (volumes, claim, discard), M7 (filesystem records) |

## 1. Scope

Each filesystem and volume head dataset has an **intent log**: a chain of
log blocks, outside the normal block tree, holding records of changes made
in txgs that are not yet committed. Synchronous operations are made durable
by writing their records to the log instead of waiting for the txg to
commit. After a crash, the importer **claims** the log's blocks and the
dataset is brought up to date by **replaying** the records.

This document specifies, so that an implementation either writes a correct
log or none, and correctly claims, replays or discards a log left by stock
ZFS:

- the log header in the object-set root and its life cycle;
- log block pointers, the two block formats (header form and trailer form),
  chaining, sequence numbers and the embedded checksum verifier;
- record header and the exact layout of every record type (volume and
  filesystem), including FUID, ACL and extended-attribute sections;
- reading rules and end-of-chain rules;
- writing rules (allocation, ordering, freeing);
- claim at import, replay, destroy, and discard without replay;
- when a writer may run without a log.

Left to other documents:

- object-set root and the header's position (offset 512, 192 bytes): S09;
- block pointers: S07; embedded checksums (algorithms 5 and 9): S02 6.5;
- allocation classes (log, embedded log): S13; space maps, claims as
  allocations: S14, S15; txg rules, deferred frees: S16;
- dataset interplay (snapshot, clone, rollback, destroy): S18;
- ACE formats and FUIDs: S36; xattrs: S38; SA attributes: S34; directories:
  S35; volumes: S12; block cloning table: S26; encryption of log blocks: S28;
- feature `zilsaxattr`: S03.

Conventions: all integers in a log block are in the byte order of that
block's block pointer (S07); in the header, the byte order of the
object-set root. "Txg" values are 64-bit. Bit 0 is the least significant bit.

## 2. Structures

### 2.1 Log header (object-set root offset 512, 192 bytes)

All fields are uint64 words except the embedded block pointer; the whole
header is byte-swapped as 24 uint64 words (S09 4.3).

| Offset | Size | Field | Meaning |
|---:|---:|---|---|
| 0 | 8 | claim txg | txg number recorded when the log was claimed (5.4); 0 = not claimed |
| 8 | 8 | replay seq | highest record sequence number already replayed (5.5); 0 = none |
| 16 | 128 | log | block pointer to the first log block of the chain; hole = no chain |
| 144 | 8 | claim block seq | sequence number of the last block pointer visited by the claim |
| 152 | 8 | flags | 2.2 |
| 160 | 8 | claim record seq | sequence number of the last record visited by the claim |
| 168 | 24 | padding | zero |

### 2.2 Header flags

| Bit value | Name | Meaning |
|---:|---|---|
| 0x1 | replay needed | set by the claim when the chain holds records (or more than one block); the log must be replayed (or destroyed) before the dataset is modified |
| 0x2 | claim record seq valid | the claim record seq field is valid (logs claimed by very old software lack it) |

Other bits are reserved, written as 0.

### 2.3 Header states

| State | claim txg | log | Meaning |
|---|---|---|---|
| empty | 0 | hole | no log; all 24 words 0 |
| live | 0 | non-hole | chain owned by the writer that has the dataset open, or left by a clean close or a crash; may point to a preallocated block never written |
| claimed | ≠ 0 | non-hole | claimed by an import, awaiting replay (flag 0x1) or a destroy |
| reset | 0 | non-hole, new chain identity | after a destroy that keeps the first block (5.6) |

### 2.4 Log block pointer

Log blocks are referenced only from the header and from the previous block of
the chain. Their block pointers (S07) have:

| Field | Value |
|---|---|
| DVAs | exactly one |
| type | 9 (ZIL intent log) |
| level | 0 |
| compression | off (2); lsize = psize |
| lsize | a multiple of 4096, ≥ 4096 |
| checksum | 9 (zilog2, header form, pool version ≥ 23) or 5 (zilog, trailer form) |
| dedup | 0 |
| byte order | the writer's |
| logical birth | txg in which the block was allocated; physical birth 0 |
| fill | 0 |
| checksum words | the **chain verifier** (2.5), not a checksum of the data |

In encrypted datasets the crypt bit is set and salt/IV are in the pointer as
for other encrypted blocks (S28).

### 2.5 Chain verifier and sequence numbers

The four checksum words of a log block pointer are:

| Word | Content |
|---:|---|
| 0 | G0: random 64-bit value chosen when the chain was created |
| 1 | G1: random 64-bit value chosen when the chain was created |
| 2 | object number of the dataset (the DSL dataset object of the head, S18) |
| 3 | block sequence number |

The first block of a new chain has sequence 1. The pointer to block k + 1
(stored in block k) has the same words 0–2 and word 3 = (word 3 of block k) +
1. The words serve as the verifier of the block's embedded checksum (S02
6.5): a block whose verifier does not match is not part of this chain.

### 2.6 Block format, header form (checksum 9)

| Offset | Size | Field | Meaning |
|---:|---:|---|---|
| 0 | 8 | padding | 0 |
| 8 | 128 | next | block pointer to the next block; hole if none, but its checksum words always hold the next verifier |
| 136 | 8 | nused | bytes used, **counted from the start of the block** (≥ 184) |
| 144 | 40 | embedded checksum record | magic + checksum (S02 6.1) |
| 184 | nused − 184 | records | log records (2.8), packed |

- The checksum covers bytes 0 … C − 1 where C = nused rounded up to a
  multiple of 4096; bytes nused … C − 1 are zero.
- Only C bytes need to be written. The reference writes C bytes, except on
  raidz top-level vdevs (DVA asize larger than psize), where it writes all
  lsize bytes (zero beyond nused). Bytes beyond C are undefined for readers.

### 2.7 Block format, trailer form (checksum 5)

| Offset | Size | Field | Meaning |
|---:|---:|---|---|
| 0 | nused | records | log records, packed |
| nused | … | zero | up to the trailer |
| lsize − 184 | 8 | padding | 0 |
| lsize − 176 | 128 | next | next block pointer, as in 2.6 |
| lsize − 48 | 8 | nused | bytes of records from offset 0 (≤ lsize − 184) |
| lsize − 40 | 40 | embedded checksum record | covers the whole block |

The whole block is written. Pools of version < 23 use only this form; newer
writers use the header form. A chain uses the form named by each block's own
pointer.

### 2.8 Record header (32 bytes)

| Offset | Size | Type | Field | Meaning |
|---:|---:|---|---|---|
| 0 | 8 | uint64 | txtype | record type (3.1) in bits 0–62; bit 63 = case-insensitive name handling requested |
| 8 | 8 | uint64 | reclen | record length in bytes, including this header; multiple of 8 |
| 16 | 8 | uint64 | txg | txg in which the logged change was applied to the dataset |
| 24 | 8 | uint64 | seq | record sequence number: strictly increasing along the chain |

The bytes between the end of a record's content and reclen are zero.

### 2.9 Object-id word with slot count

In create records, the new object's id word holds:

| Bits | Meaning |
|---|---|
| 0–47 | object number |
| 48–55 | 0 |
| 56–63 | number of dnode slots − 1 (0 for a 512-byte dnode) |

Other records hold plain object numbers; readers use bits 0–47.

### 2.10 Times

Times are two uint64 words: seconds, nanoseconds (as in S34).

### 2.11 Record layouts

Offsets are from the start of the record; every record begins with the
32-byte header (2.8). "str" = NUL-terminated byte string.

**Create family** (`TX_CREATE` 1, `TX_MKDIR` 2, `TX_MKXATTR` 3, `TX_SYMLINK`
4, `TX_CREATE_ATTR` 15, `TX_MKDIR_ATTR` 18) — 104-byte fixed part:

| Offset | Size | Field | Meaning |
|---:|---:|---|---|
| 32 | 8 | dir | directory object (for `TX_MKXATTR`: the file owning the new xattr directory) |
| 40 | 8 | object | new object, with slot count (2.9) |
| 48 | 8 | mode | mode of the new object |
| 56 | 8 | uid | owner: POSIX id, or a log FUID (2.12) |
| 64 | 8 | gid | group: POSIX id, or a log FUID |
| 72 | 8 | gen | generation of the new object (S34) |
| 80 | 16 | crtime | creation time |
| 96 | 8 | rdev | device number (S34 encoding), 0 if none |
| 104 | … | variable part | below |

Variable part, in this order:

| Type | Contents |
|---|---|
| 1, 2, 3 | [domain strings (2.12)] name str |
| 15, 18 | xattr section (2.13), [domain strings] name str |
| 4 | name str, link target str (no domain strings; uid/gid are plain) |

`TX_MKXATTR` has an empty name (one NUL byte).

**Create with ACL** (`TX_CREATE_ACL` 14, `TX_MKDIR_ACL` 17, `TX_CREATE_ACL_ATTR`
16, `TX_MKDIR_ACL_ATTR` 19) — the 104-byte create part, then:

| Offset | Size | Field | Meaning |
|---:|---:|---|---|
| 104 | 8 | ACE count | number of ACEs |
| 112 | 8 | domain count | number of domain strings |
| 120 | 8 | FUID count | number of log FUIDs |
| 128 | 8 | ACL bytes | bytes of ACE data |
| 136 | 8 | ACL flags | ACL-wide flags: 0x1 auto-inherit, 0x2 protected, 0x4 defaulted (S36 3.4) |
| 144 | … | variable part | [xattr section (16, 19 only)], ACE data (interface format, S36 2.2) padded with zeros to a multiple of 8, log FUIDs (8 bytes each), domain strings, name str |

The reference software on Linux and FreeBSD never writes these four types;
they come from illumos-derived software. Replayers must accept them.

**`TX_REMOVE` 5, `TX_RMDIR` 6:**

| Offset | Size | Field |
|---:|---:|---|
| 32 | 8 | directory object |
| 40 | … | name str |

**`TX_LINK` 7:**

| Offset | Size | Field |
|---:|---:|---|
| 32 | 8 | directory object |
| 40 | 8 | object to link |
| 48 | … | name str |

**`TX_RENAME` 8, `TX_RENAME_EXCHANGE` 22:**

| Offset | Size | Field |
|---:|---:|---|
| 32 | 8 | source directory |
| 40 | 8 | target directory |
| 48 | … | source name str, target name str |

**`TX_RENAME_WHITEOUT` 23:**

| Offset | Size | Field |
|---:|---:|---|
| 32 | 8 | source directory |
| 40 | 8 | target directory |
| 48 | 8 | whiteout object, with slot count (2.9) |
| 56 | 8 | whiteout mode |
| 64 | 8 | whiteout uid |
| 72 | 8 | whiteout gid |
| 80 | 8 | whiteout gen |
| 88 | 16 | whiteout crtime |
| 104 | 8 | whiteout rdev (always the encoding of device 0,0) |
| 112 | … | source name str, target name str |

**`TX_WRITE` 9** (also used by volumes) — 192-byte fixed part:

| Offset | Size | Field | Meaning |
|---:|---:|---|---|
| 32 | 8 | object | file object (volumes: 1) |
| 40 | 8 | offset | byte offset of the write |
| 48 | 8 | length | bytes written |
| 56 | 8 | flags | bit 63 "more": the next record continues this write; bit 62 "continued": continues the previous record; other bits ignored (older software called the field "block offset"; software of 2007–2009 stored the offset within the block there) |
| 64 | 128 | block pointer | for an indirect write: the data block (5.2.6); otherwise all zero |
| 192 | … | data | for an embedded write: `length` bytes, zero-padded to a multiple of 8 |

- reclen = 192: **indirect** write; the data is in the block pointer's block
  (a hole pointer means zeros).
- reclen > 192: **embedded** write; `length` ≤ reclen − 192.

**`TX_TRUNCATE` 10** (also used by volumes):

| Offset | Size | Field |
|---:|---:|---|
| 32 | 8 | object |
| 40 | 8 | offset |
| 48 | 8 | length (0 = to end of file) |

**`TX_SETATTR` 11** — 112-byte fixed part:

| Offset | Size | Field | Meaning |
|---:|---:|---|---|
| 32 | 8 | object | |
| 40 | 8 | mask | which attributes are set: bits of 3.3, **platform-dependent** |
| 48 | 8 | mode | |
| 56 | 8 | uid | POSIX id or log FUID |
| 64 | 8 | gid | POSIX id or log FUID |
| 72 | 8 | size | |
| 80 | 16 | atime | |
| 96 | 16 | mtime | |
| 112 | … | variable part | [xattr section if the mask has the xvattr bit], [domain strings] |

**`TX_ACL_V0` 12:**

| Offset | Size | Field |
|---:|---:|---|
| 32 | 8 | object |
| 40 | 8 | ACE count n |
| 48 | 12 n | old-format ACEs (S36 2.2) |

**`TX_ACL` 13:**

| Offset | Size | Field |
|---:|---:|---|
| 32 | 8 | object |
| 40 | 8 | ACE count |
| 48 | 8 | domain count |
| 56 | 8 | FUID count |
| 64 | 8 | ACL bytes |
| 72 | 8 | ACL flags (as above) |
| 80 | … | ACE data (interface format, 12- or 44-byte entries) padded to 8, log FUIDs, domain strings |

**`TX_WRITE2` 20** — same 192-byte layout as `TX_WRITE`, never with data or a
block pointer. Written only by old software (when its indirect data was
already in the block of another `TX_WRITE` of the same txg).

**`TX_SETSAXATTR` 21:**

| Offset | Size | Field | Meaning |
|---:|---:|---|---|
| 32 | 8 | object | |
| 40 | 8 | size | value length; 0 = remove the attribute |
| 48 | … | name str, value (size bytes) | |

**`TX_CLONE_RANGE` 24** (also used by volumes):

| Offset | Size | Field |
|---:|---:|---|
| 32 | 8 | object |
| 40 | 8 | offset |
| 48 | 8 | length |
| 56 | 8 | block size of the file |
| 64 | 8 | number of block pointers n |
| 72 | 128 n | block pointers of the cloned blocks, in order |

### 2.12 Log FUIDs and domain strings

Only software that creates FUIDs with a domain (S36 5.3) writes these; on
Linux and FreeBSD domain sections are always empty and all ids are plain.

- A **log FUID** is `(i << 32) | rid` where `i` ≥ 1 indexes the record's own
  domain-string list (1 = first string). It is not a FUID-table index.
- A uid or gid field holds a log FUID when its value is an "ephemeral" id of
  the writer (illumos: greater than 2147483647); otherwise a POSIX id.
- Log FUIDs in the FUID array replace, in order, the "who" of those ACEs
  whose who is ephemeral.
- **Number of domain strings:** in ACL records, the domain count field. In
  create (types 1, 2, 3, 15, 18) and setattr records:
  `(index(uid) ≠ 0 ? 1 : 0) + (index(gid) ≠ 0 and index(gid) ≠ index(uid) ? 1 : 0)`
  where index(x) = x >> 32.
- Domain strings are NUL-terminated, back to back, each listed once.

### 2.13 Xattr section

Holds requested optional attributes (DOS and other flags, creation time,
project id).

| Offset | Size | Type | Field |
|---:|---:|---|---|
| 0 | 4 | uint32 | map size m (3 in all known writers) |
| 4 | 4 m | uint32[m] | requested-attribute bitmap; word 0 uses the bits of 3.4; other words 0 |
| 4 + 4m | 8 | uint64 | attribute values: bits of 3.4 set for attributes whose new value is "on" |
| 12 + 4m | 16 | uint64[2] | creation time (if requested) |
| 28 + 4m | 32 | byte[32] | anti-virus scan stamp (if requested); or, if the project-id bit is requested, the project id as uint64 in the first 8 bytes |

Size = 4m + 60 bytes (72 for m = 3). Readers should accept only m = 3 (the
reference's reader computes the value offset as 8 × (m − 1), which equals
4 + 4m only for m = 3). Byte swapping: the map size and bitmap as 32-bit
words, values and creation time as 64-bit words; the scan stamp area is not
swapped (so a project id from a log of the other byte order is not swapped by
the reference, Q8).

Writer quirk: the reference records the value of the "opaque" attribute in
the append-only bit (0x80) instead of the opaque bit (0x200).

## 3. Constants

### 3.1 Record types

| Value | Name | Volume | Out of order (5.5) | Notes |
|---:|---|:---:|:---:|---|
| 0 | commit | | | marker in memory only; never on disk |
| 1 | create | | | |
| 2 | mkdir | | | |
| 3 | mkxattr | | | create an xattr directory |
| 4 | symlink | | | |
| 5 | remove | | | |
| 6 | rmdir | | | |
| 7 | link | | | |
| 8 | rename | | | |
| 9 | write | ✓ | ✓ | |
| 10 | truncate | ✓ | ✓ | volumes: free a range |
| 11 | setattr | | ✓ | |
| 12 | ACL (old format) | | ✓ | filesystems with ZPL version < 3 |
| 13 | ACL | | ✓ | |
| 14 | create with ACL | | | |
| 15 | create with attributes | | | |
| 16 | create with ACL and attributes | | | |
| 17 | mkdir with ACL | | | |
| 18 | mkdir with attributes | | | |
| 19 | mkdir with ACL and attributes | | | |
| 20 | write2 | | ✓ | old software only |
| 21 | set SA xattr | | ✓ | needs `zilsaxattr` active on the dataset |
| 22 | rename exchange | | | Linux only |
| 23 | rename whiteout | | | Linux only |
| 24 | clone range | ✓ | ✓ | needs `block_cloning` (S26) |

Values ≥ 25 are invalid. Bit 63 of txtype (case-insensitive) may be set on
types 1–8 and 14–19, 22, 23.

### 3.2 Sizes

| Item | Value |
|---|---|
| header (2.1) | 192 bytes |
| chain header / trailer | 184 bytes |
| minimum log block, size unit | 4096 bytes |
| maximum log block (reference default) | min(128 KiB, pool maximum block size); readers accept any lsize the pool allows |
| largest record | maximum block − 184 |
| fixed parts | create 104, create-with-ACL 144, remove 40, link 48, rename 48, rename-whiteout 112, write 192, truncate 56, setattr 112, ACL-v0 48, ACL 80, set-SA-xattr 48, clone-range 72 |

### 3.3 Setattr mask bits

The mask field holds the writer platform's attribute-mask encoding:

| Attribute | Linux writers | FreeBSD, illumos, user-space tools |
|---|---:|---:|
| mode | 0x1 | 0x2 |
| uid | 0x2 | 0x4 |
| gid | 0x4 | 0x8 |
| size | 0x8 | 0x80 |
| atime | 0x10 | 0x100 |
| mtime | 0x20 | 0x200 |
| ctime | 0x40 | 0x400 |
| xvattr (section 2.13 present) | 0x80000000 | 0x10000 |
| other bits seen | 0x2000 (file handle given) | |

Nothing in the record or the log identifies the convention (Q3).

### 3.4 Optional attribute bits (xattr section, both platforms)

| Bit value | Attribute | Bit value | Attribute |
|---:|---|---:|---|
| 0x1 | creation time | 0x400 | AV quarantined |
| 0x2 | archive | 0x800 | AV modified |
| 0x4 | system | 0x1000 | AV scan stamp |
| 0x8 | read-only | 0x2000 | reparse |
| 0x10 | hidden | 0x4000 | generation |
| 0x20 | no unlink | 0x8000 | offline |
| 0x40 | immutable | 0x10000 | sparse |
| 0x80 | append only | 0x20000 | project inherit |
| 0x100 | no dump | 0x40000 | project id |
| 0x200 | opaque | | |

## 4. Reading a chain

### 4.1 Walk

Given a header H. Let `claimed` = (H.claim txg ≠ 0);
`B` = H.claim block seq if claimed, else ∞;
`R` = H.claim record seq if claimed and flag 0x2, else ∞.

```
bp ← H.log ; last_rec ← 0 ; last_blk ← 0
while bp is not a hole:
    s ← word 3 of bp's checksum words
    if s > B: stop
    VISIT-BLOCK(bp)                      (claim, free, count; may stop the walk)
    last_blk ← s
    if last_rec = R and last_blk = B: stop
    read and validate the block (4.2); on failure: stop  (end of chain)
    for each record r in order (4.3):
        if r.seq > R: stop
        VISIT-RECORD(r)                  (may stop the walk)
        last_rec ← r.seq
    bp ← the block's next pointer
```

VISIT-BLOCK is called for a block pointer **before** its block is read, so the
last block pointer of a chain (whose block is invalid or unwritten) is also
visited.

### 4.2 Block validation

1. Read lsize bytes at the DVA (uncompressed).
2. Verify the embedded checksum with algorithm 9 or 5 per the pointer, using
   the pointer's checksum words as the verifier (S02 6.5). The magic gives
   the block's byte order.
3. Let V' = the pointer's checksum words with word 3 + 1.
   - Header form: next.checksum words = V', and 184 ≤ nused ≤ lsize; records
     occupy [184, nused).
   - Trailer form: next.checksum words = V', and nused ≤ lsize − 184; records
     occupy [0, nused).
4. Any failure means the chain ends **before** this block's records: neither
   the block's records nor its next pointer are used. This is the normal end
   of a log (preallocated block never written, stale contents, torn write).

### 4.3 Record walk

At position p in the records area of length L:

- if fewer than 32 bytes remain, or reclen < 32, or reclen > remaining bytes:
  the block is corrupt; the walk ends with an error (records before p are
  valid);
- otherwise the record occupies [p, p + reclen) and the next starts at
  p + reclen.

Record sequence numbers increase strictly along the walk. Record txgs are not
required to be monotonic.

## 5. Life cycle and rules

### 5.1 Overview

1. While a dataset is open read-write, the writer appends records to blocks of
   the live chain and writes the blocks when an operation must become durable.
2. When txg t commits, every block whose records all have txg ≤ t is freed in
   t and the header advances.
3. After a crash, the next read-write import **claims** every head dataset's
   chain in its first txg.
4. When the dataset is next opened read-write, the log is **replayed** and
   **destroyed**.

### 5.2 Writing a log

#### 5.2.1 Creating a chain

Before the first log block of a dataset is written:

- the header must have claim txg = 0 and replay seq = 0 (5.5, 5.6 done);
- in a filesystem of a pool with `zilsaxattr` enabled, the feature must be
  active on the dataset and that activation committed (S03, S18 6.8);
- if the header's log pointer is a hole, or has the other byte order than the
  writer's, allocate a 4096-byte block in an open txg t (freeing the old
  first block in t if present), give it a new chain verifier (random G0, G1;
  word 2 = dataset object; word 3 = 1), set the header's log pointer to it,
  and commit txg t **before** writing that block;
- otherwise the existing first block (a preallocated block, 2.3 "live" or
  "reset") is used as block 1 with its verifier.

#### 5.2.2 Appending blocks

To write block k (pointer P_k, already allocated and reachable from the
header or block k − 1):

1. Allocate the next block P_{k+1} in an open txg u (lsize a multiple of 4096,
   one DVA, from the log class first, S13), set its fields per 2.4 with
   checksum words = V' (2.5), and mark the dataset dirty in u. If allocation
   fails, store a hole pointer that still carries V' in its checksum words:
   the chain then ends after block k.
2. Fill block k: records packed from offset 184 (header form) or 0 (trailer
   form), each reclen a multiple of 8, record seq = previous seq + 1; set
   nused, the next pointer, padding 0, zero the bytes after nused; compute the
   embedded checksum (S02 6.5).
3. Write the block (2.6 or 2.7 for how many bytes).

A record must fit entirely in one block, except for the split writes of
5.2.5.

#### 5.2.3 Durability

An operation logged in block k is durable when:

- block k and every earlier block of the chain from the header are written;
- every data block referenced by an indirect write in those blocks is written
  (5.2.6);
- the write caches of every device written have been flushed.

Only then may the operation be acknowledged as synchronous. Blocks may be
written concurrently, but an operation is never acknowledged before all
earlier blocks are stable.

#### 5.2.4 Freeing and header update in sync

In the sync of txg t, before the object-set root is written:

1. if records were replayed in t, set replay seq (5.5);
2. walking from the head of the chain: while the head block has been written
   and flushed, was allocated in a txg ≤ t, and all its records have txg ≤ t,
   free it in txg t (an ordinary free, S16, with no dataset space accounting)
   and make the header point to the next block;
3. the header keeps pointing at the first block not freed — when everything
   is committed, the preallocated next block, which is allocated but not
   written.

Log blocks are never charged to any DSL record (answering S16 Q3); they
appear only in space maps.

#### 5.2.5 Records for writes

A writer chooses per write:

- **embedded** (reclen > 192): data copied into the record; or
- **indirect** (reclen = 192, 5.2.6).

An embedded write that does not fit in the rest of a block may be split into
**pieces**: consecutive records (consecutive seq, normally the last record of
one block and the first of the next), all with the same txg and object,
contiguous offsets, each with its own data; every piece but the last has
"more" (bit 63 of flags), every piece but the first has "continued" (bit 62).
Software before 2026 split without these flags (each piece an independent
write). A writer may avoid splitting by writing only records that fit.

Volume writers write `TX_WRITE` (object 1), `TX_TRUNCATE` for discard/unmap,
and `TX_CLONE_RANGE` only.

#### 5.2.6 Indirect writes

The data block is written in place as the future block of the file (or
volume) in the txg `lrc_txg` of the record, before the log block that refers
to it, and its pointer (birth = that txg) is put in the record. One record
covers at most one block (records are split at block boundaries). When that
txg commits, the same block (same pointer) must become the file's block in
the block tree; the write must not be done a second time to another location.
A writer that cannot guarantee this must use embedded records only (allowed
for all sizes).

#### 5.2.7 Records the writer must log

For filesystems, the records logged for each operation follow the operation's
nature (create/mkdir/symlink/link/remove/rename/write/truncate/setattr/ACL/
xattr-dir creation/SA-xattr change/clone). Records are logged in the order of
the operations, for the operations whose effect a synchronous request
depends on; a rename must be preceded in the log by the writes of the renamed
file that are not yet committed. Operations on unlinked files and on xattrs
of unlinked files are not logged. During replay nothing is logged.

### 5.3 Datasets and the header

- Snapshot creation copies the head's header into the snapshot (pool version
  ≥ 27; below, the head's log must be empty when snapshotting, S18 6.10). A
  snapshot's header is never claimed, replayed or destroyed; readers and
  checkers ignore it and must not count its blocks (answering S18 Q13, see
  Q6).
- Clone creation and rollback reset the header (S18 6.14, 6.15).
- Destroying a head walks its chain (4.1, with the header's bounds) and frees
  every block pointer visited and, if claimed, the record blocks of 5.6 step
  2.
- Volumes never use `TX_SETSAXATTR`; `zilsaxattr` is never active on them.

### 5.4 Claim at import

An importer that will write to the pool must process every head dataset's
header (filesystems, volumes, clones; not snapshots) in the **first txg F it
syncs**, before any other change. Let `first` = the txg after the txg of the
loaded uberblock (normally F; for a rewind to a checkpoint: checkpoint txg +
1).

For each head with H.log not a hole and H.claim txg = 0:

1. Walk the chain (4.1, unbounded) with:
   - VISIT-BLOCK(bp): if bp's birth ≥ `first` and bp was not already claimed
     in this walk: **claim** it — record its DVA as allocated in txg F (S14,
     S15). If the range is not free, the claim fails and the walk stops there.
     Blocks born before `first` are already allocated.
   - VISIT-RECORD(r):
     - `TX_WRITE` with a non-hole block pointer born ≥ `first`: read the data
       block and verify it; if it cannot be read, stop the walk (this record
       and later ones are not part of the log: they were never acknowledged);
       then claim the block (once per block).
     - `TX_CLONE_RANGE`: if any non-hole, non-embedded pointer has physical
       birth ≥ `first`, stop the walk; otherwise add one block-cloning
       reference per such pointer in txg F (S26).
     - other types: nothing.
2. Set H.claim txg = `first`, H.claim block seq = the last block seq visited
   successfully, H.claim record seq = the last record seq visited, flags |=
   0x2, and flags |= 0x1 if at least one record was visited or more than one
   block pointer was visited. The header change is written with the object-set
   root in F.

Heads with H.claim txg ≠ 0 are left as they are (claimed by an earlier import,
not yet replayed).

After claiming, the importer syncs txgs (with no other changes) until the
last synced txg is ≥ the highest birth txg of all claimed blocks, so that no
claimed block is born in the future of the pool (Q4).

**Discarding instead** (logs on missing log devices, an explicit request, or
an implementation without replay): in F, for each head with H.log not a hole
and H.claim txg = 0, walk the chain freeing each block pointer born before
`first` and stopping at the first one born ≥ `first` (those were never
allocated) or at the end of the chain; then zero the header. Record blocks are
not touched (those born before `first` belong to the dataset; later ones were
never allocated). For heads already claimed, use the destroy of 5.6 instead.
Discarding loses acknowledged synchronous operations of the crashed writer.

A read-only import claims and replays nothing.

### 5.5 Replay

Done when the dataset is first opened read-write after the claim (for a
filesystem: after its delete queue is processed, S33; for a volume: when it is
opened). Until replay or destroy, a dataset whose header has flag 0x1 must
not be modified.

1. If flag 0x1 is clear: destroy keeping the first block (5.6) and finish.
2. Whole-block mode: walk the chain (4.1, bounded) looking at record headers;
   if any `TX_WRITE2` with txg ≥ claim txg exists, or the walk ends with an
   error, use whole-block mode (step 4).
3. Walk the chain (bounded) and for each record r:
   1. skip if r.seq ≤ H.replay seq (already replayed) or r.txg < H.claim txg
      (its txg committed);
   2. type t = txtype without bit 63; t = 0 or t ≥ 25 → replay error;
   3. out-of-order types (3.1): if the object (bits 0–47) no longer exists,
      skip r (not an error);
   4. split writes (5.2.5 flags): gather the pieces; apply the write once
      the last piece has arrived; a piece that does not continue the pending
      write (seq not previous + 1, other txg or object, non-contiguous offset)
      drops the pending write and itself; reaching a record that is not a
      continuation, or the end of the log, drops a pending write; a piece with
      "continued" when nothing is pending and seq = H.replay seq + 1 starts a
      new gathering (resumption). A gathered write larger than 32 MiB may be
      applied in parts ending at 16 MiB-aligned file offsets, each part
      setting replay seq to the last piece it covers completely;
   5. apply r (5.5.1) in some txg x and set H.replay seq = r.seq in the same
      txg x (dirtying the dataset), so that a crash during replay resumes
      after r;
   6. if applying fails, commit all pending txgs and retry once; a second
      failure is a replay error.
4. A replay error ends replay: the remaining records are not applied (the
   reference reports a warning) and the log is destroyed as in step 5.
5. Destroy the log (5.6, not keeping the first block) and commit that txg.

#### 5.5.1 Applying records

No access checks and no new log records are made during replay. Names are
looked up case-insensitively when txtype bit 63 is set.

| Type | Effect |
|---|---|
| create family (1, 2, 4, 14–19) | in directory `dir` create `name` as object number `object` bits 0–47 with the given slot count (fail if that object number is in use), mode, uid/gid (log FUIDs resolved through the record's domain strings and the FUID table, S36), generation = `gen`, all four times = `crtime`, rdev; symlink target; ACL: the logged ACEs and ACL flags for the ACL types, else inheritance as for a new object (S36 4.6); xattr section applied (DOS flags, creation time, project id/inherit) |
| 3 mkxattr | create the xattr directory of file `dir` as object `object` (S38) |
| 5 remove, 6 rmdir | remove `name` from `dir` |
| 7 link | add `name` in `dir` for object `object to link` |
| 8 rename | rename source name in source directory to target name in target directory, replacing an existing target per normal rename rules |
| 22 rename exchange | atomically exchange the two entries (refused on non-Linux replayers) |
| 23 rename whiteout | rename, then create a whiteout (character device 0,0) with the logged object/mode/uid/gid/gen/crtime at the source name (refused on non-Linux replayers) |
| 9 write | embedded: write `length` bytes of data at `offset`. Indirect: read the block (hole = zeros); normally write only [offset, offset + length) taking data from position (offset mod block lsize) in the block — a record extending past the block is an error; in whole-block mode write the whole block at offset rounded down to the block size, without letting the file size grow past offset + length of the record. Writes extend the file size and update mtime/ctime as normal writes |
| 9 write, volumes | embedded: write the data; indirect: always the whole block at offset rounded down to the block size |
| 10 truncate | if offset > file size: extend the size to offset + length; else if length = 0: truncate to offset; else free [offset, offset + length) and extend the size to offset + length if larger |
| 10 truncate, volumes | free [offset, offset + length); the volume size is unchanged |
| 11 setattr | set the attributes named by the mask (3.3): mode, uid, gid (resolved as above), size (truncate or extend), atime, mtime; ctime = the time of replay; xattr section applied |
| 12 ACL v0, 13 ACL | replace the object's ACL with the logged ACEs (ephemeral who values replaced in order by the logged FUIDs), ACL flags from the record (0 for type 12) (S36 4.8) |
| 20 write2 | if offset + length > file size: set the file size to offset + length |
| 21 set SA xattr | set (or with size 0 remove) the named attribute in the SA form, with the limits of S38 2.3 |
| 24 clone range | clone the n block pointers into the file at offset (length, block size given), adding block-cloning references (S26); volumes: offset must be a multiple of the block size |

### 5.6 Destroy

**Keeping the first block** (used when nothing needs replay): in one txg D, set
the header to all zero except log = the old log pointer with new checksum words
(new random G0, G1; word 2 = dataset object; word 3 = 1). No block is freed.

**Full destroy** (after replay, on dataset destroy, or when replay is
disabled):

1. walk the chain (4.1 with the header's bounds) and free every block pointer
   visited;
2. if the header was claimed: for every `TX_WRITE` with a non-hole block
   pointer born ≥ claim txg, free that block once; for every `TX_CLONE_RANGE`,
   free each non-hole pointer (removing the references added by the claim,
   S26);
3. zero the header;
4. deactivate `zilsaxattr` on the dataset if it is active.

All in one txg.

### 5.7 Running without a log

- **sync=disabled** (S20): no records are written; synchronous requests are
  acknowledged without durability. An existing chain is left as is.
- A writer may always choose to write no log if it makes every synchronous
  request durable by committing the txg holding the change before
  acknowledging; this satisfies `sync=standard` and `sync=always`.
- A writer without a log must still, at a read-write import, claim or discard
  every head's log (5.4), and must replay or destroy a claimed log before
  modifying that dataset (5.5). A header in state "live" pointing at a
  preallocated block, or "reset", may be left untouched.
- `logbias=throughput` makes the reference prefer indirect writes;
  `sync=always` makes it log and commit every operation. Neither affects the
  format.

## 6. Invariants

- Header: claim txg = 0 implies claim block seq, claim record seq, replay seq
  and flags are 0 (state "live"/"reset"/"empty"); flag 0x1 implies claim txg
  ≠ 0; an empty header is all zero.
- Every log block pointer has one DVA, type 9, level 0, no compression,
  checksum 5 or 9, lsize a multiple of 4096, fill 0, and checksum words =
  the chain verifier.
- Block sequence numbers along a chain are consecutive from the header's
  block; record sequence numbers strictly increase.
- Log blocks reachable from a head header with birth < the last synced txg +
  1 are allocated in the space maps; blocks born later are allocated only if
  claimed.
- A dataset with flag 0x1 has not been modified since its claim txg.
- Snapshot headers are ignored.
- No log block is charged to a DSL record.

## 7. Examples

To be filled from golden pools: the header of a live filesystem after a clean
export (pointing at a preallocated 4 KiB block); a crashed pool with a volume
log of embedded writes (hexdump of a header-form block); the same after claim
(claim fields and flags 0x3); a trailer-form block from a pool of version 22.

## 8. Open questions

| # | Question | Status |
|---|---|---|
| Q1 | Indirect writes (5.2.6) need the txg sync to adopt the logged block pointer instead of rewriting the data. Specify the exact rules (block pointer fields, checksum, compression, dedup, birth) before libuserzfs writes indirect records; until then writers use embedded records only. | open (M4) |
| Q2 | The reference's discard for missing log devices frees only the first block of an unclaimed chain; later blocks born before `first` would leak. 5.4 frees all of them. Confirm the leak in the reference with a test, and that the full walk is safe. | open |
| Q3 | Setattr masks are platform-dependent (3.3) and unmarked. A replayer must guess the convention, e.g. from the platform named in the pool history's most recent "uts" record (S08), or refuse to replay `TX_SETATTR` from an unknown platform. Decide; and decide which convention libuserzfs writes (or avoid writing `TX_SETATTR` by committing the txg instead). | open (design) |
| Q4 | After claiming, may an importer skip txg numbers (start the next txg after the highest claimed birth) instead of syncing empty txgs? Depends on S16 rules for consecutive txgs. | open (S16) |
| Q5 | Confirm on golden pools: lsize of the first block (4096), lsize distribution of later blocks, that clean export leaves a "live" header, and that a fresh import of a cleanly exported pool sets claim txg with flags 0x2 only, then "reset" at mount. | open |
| Q6 | A snapshot taken between claim and replay (dataset not mounted) copies a claimed header; the reference's scrub traverses log blocks of such a snapshot, which the head frees at replay. Checkers should ignore snapshot headers; confirm scrub behaviour (S22). | open (S22) |
| Q7 | Encrypted datasets: which parts of a log block and of records are encrypted, authenticated, or in clear (the reference scans record headers without decrypting). To be specified in S28. | open (S28) |
| Q8 | The xattr section's project id in the scan-stamp area is not byte-swapped by the reference when replaying a log of the other byte order. Replicate or fix? Only matters for cross-endian replay. | open |
| Q9 | Create-with-ACL records from Linux/FreeBSD are never written; the reference code that would write them stores an ACL byte count of 0. Confirm with an illumos log that ACE data is present in records written there. | open |

## 9. Revision history

| Revision | Date | Change |
|---:|---|---|
| 1 | 2026-12-01 | initial draft: header, block formats, chaining, every record layout, reading, writing, freeing, claim, replay, destroy, discard, running without a log; answers S16 Q3 and S18 Q13 |
