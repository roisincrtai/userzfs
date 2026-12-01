# S02 — Checksums

| | |
|---|---|
| Revision | 2 |
| Status | draft |
| Needed by | M0 |

## 1. Scope

This document covers the checksum algorithms ZFS uses: their numbering, their
exact definitions, how their output maps to the 256-bit checksum value, how
byte order affects them, and how **embedded checksums** work (labels, gang
headers, intent-log blocks). Where checksums are stored is in S05, S06, S07
and S17. Encryption MACs are in S28.

## 2. The checksum value

A checksum value is four unsigned 64-bit words, `w[0..3]` (32 bytes). In
every on-disk structure that holds one (block pointer, embedded checksum), the
words are at offsets 0, 8, 16, 24 and stored in the byte order of that structure.

The algorithms below define `w[0..3]` as **integers**. Section 5 explains how
byte order enters.

## 3. Algorithm numbers

The checksum field in block pointers and dataset properties is an 8-bit number:

| Value | Name | Kind | Metadata-capable | Dedup-capable | No-op-write capable | Salted |
|---:|---|---|:---:|:---:|:---:|:---:|
| 0 | inherit | property value only | | | | |
| 1 | on | property value only; means the default (fletcher4) | | | | |
| 2 | off | no checksum; `w` is all zero and never verified | | | | |
| 3 | label | embedded SHA-256, verifier = offset (6.3) | ✓ | | | |
| 4 | gang_header | embedded SHA-256, verifier = DVA + birth (6.4) | ✓ | | | |
| 5 | zilog | embedded fletcher2, trailer form (6.5) | | | | |
| 6 | fletcher2 | fletcher-2 (4.1) | | | | |
| 7 | fletcher4 | fletcher-4 (4.2) | ✓ | | | |
| 8 | sha256 | SHA-256 (4.3) | ✓ | ✓ | ✓ | |
| 9 | zilog2 | embedded fletcher4, header form (6.5) | | | | |
| 10 | noparity | no checksum (as `off`); RAID parity of these blocks is not checked on read (used for preallocated dump volumes) | | | | |
| 11 | sha512 | SHA-512/256 (4.4) | ✓ | ✓ | ✓ | |
| 12 | skein | Skein-512-256, keyed with the salt (4.5) | ✓ | ✓ | ✓ | ✓ |
| 13 | edonr | Edon-R-512, salt prefix, truncated (4.6) | ✓ | | ✓ | ✓ |
| 14 | blake3 | BLAKE3 keyed with the salt (4.7) | ✓ | ✓ | ✓ | ✓ |

The capability columns are format rules for writers:

- **Metadata-capable:** a writer uses this algorithm for metadata blocks only
  if it is marked metadata-capable. Otherwise metadata gets fletcher4.
- **Dedup-capable:** only dedup-capable algorithms may key the dedup table
  (S25). The default dedup checksum is sha256.
- **No-op write:** skipping a write because the checksum is unchanged
  ("no-op write") is only allowed with these algorithms.
- **Salted:** the algorithm depends on the pool's 32-byte **checksum salt**,
  stored in the MOS object directory under the name
  `org.illumos:checksum_salt`: a ZAP entry of 32 one-byte integers (S08).
  Writers generate the salt randomly when the pool is created (or when the
  entry is absent at first use).

The checksum covers the block's **physical** contents: `psize` bytes after
compression and encryption, before RAID parity (S07).

Using algorithms 11–14 requires the per-dataset features `sha512`, `skein`,
`edonr` and `blake3` (S03).

## 4. Algorithm definitions

Notation: all additions are modulo 2⁶⁴. `n` is the input length in bytes.

### 4.1 fletcher-2 (algorithm 6; also inside 5)

The input is read as 64-bit words `x[0..n/8−1]` in the block's byte order
(section 5); `n` is a multiple of 16. Starting from `a0 = a1 = b0 = b1 = 0`,
for each pair of words `(x[2k], x[2k+1])`, k = 0, 1, …:

```
a0 ← a0 + x[2k]
a1 ← a1 + x[2k+1]
b0 ← b0 + a0
b1 ← b1 + a1
```

Result: `w = (a0, a1, b0, b1)`.

### 4.2 fletcher-4 (algorithms 7, 9)

The input is read as 32-bit words `x[0..n/4−1]` in the block's byte order;
`n` is a multiple of 4. Each word is zero-extended to 64 bits. Starting from
`a = b = c = d = 0`, for each word:

```
a ← a + x[i]
b ← b + a
c ← c + b
d ← d + c
```

Result: `w = (a, b, c, d)`.

Faster implementations (parallel lanes, SIMD) are allowed as long as the
result is identical.

### 4.3 SHA-256 (algorithms 3, 4, 8)

SHA-256 as defined in FIPS 180-4, over the `n` input bytes. The 32-byte digest
`D` maps to the value as **big-endian** words, whatever the block's byte order:

```
w[i] = big-endian integer of D[8i .. 8i+7]       (i = 0..3)
```

### 4.4 SHA-512/256 (algorithm 11)

SHA-512/256 as defined in FIPS 180-4 (SHA-512 with its own initial values,
truncated to 256 bits), over the input bytes. The 32-byte digest `D` maps to
words in the **block's byte order**:

```
w[i] = integer of D[8i .. 8i+7] read in the block's byte order
```

So a little-endian writer stores the digest bytes unchanged in a
little-endian block pointer.

### 4.5 Skein (algorithm 12)

Skein-512 from the Skein specification version 1.3, with:

- output length 256 bits;
- the **key** set to the pool's 32-byte checksum salt (Skein-MAC: key block
  processed before the configuration block, as defined in the specification);
- sequential (non-tree) mode: tree parameters 0;
- message = the input bytes.

The 32-byte output `D` maps to words in the block's byte order, as in 4.4.

### 4.6 Edon-R (algorithm 13)

Edon-R-512 as in the SHA-3 first-round submission (512-bit double pipe,
128-byte blocks, little-endian word order for message and output). The
padding:

- a single 1 bit (byte value `0x80 >> (bitlen mod 8)` placed in the current
  byte), then zero bits;
- the total message bit length as a 64-bit little-endian integer in the last
  8 bytes of the final block;
- a second block is added when fewer than 64 bits remain.

Salting: let `S` be the 32-byte salt and `H` the plain Edon-R-512 function
(64-byte output). Then:

```
P = H(S) ‖ H(H(S))                      (128 bytes = one Edon-R block)
D = H(P ‖ input)                        (64 bytes)
w[i] = integer of D[8i .. 8i+7] read in the block's byte order   (i = 0..3; D[32..63] unused)
```

**Known divergence:** the existing implementation's cross-endian Edon-R path
does not byte-swap correctly. Edon-R blocks written on a host of the other
endianness may fail verification there. libuserzfs follows the definition
above. Open question Q1 tracks confirming interoperability on golden pools.

### 4.7 BLAKE3 (algorithm 14)

BLAKE3 in **keyed hash** mode, with the 32-byte key equal to the pool's
checksum salt, default 32-byte output, over the input bytes. The output `D`
maps to words in the block's byte order, as in 4.4.

## 5. Byte order

Every block has a byte order: the byte-order bit of its block pointer (S07),
or the magic of its embedded checksum (6.2). It is the native order of the
host that wrote the block.

- **fletcher-2 and fletcher-4** read their input words in the block's byte order.
- **SHA-512/256, Skein, Edon-R, BLAKE3** read input as bytes. Their output
  words are formed in the block's byte order (4.4–4.7).
- **SHA-256** reads input as bytes. Its output words are always big-endian (4.3).

A reader computes `w` using the block's byte order and compares it with the
stored value. The stored value is decoded in the byte order of the structure
holding it.

## 6. Embedded checksums

Some blocks carry their own checksum instead of having it in a parent block
pointer. Their algorithm table entries are 3, 4, 5 and 9.

### 6.1 Embedded checksum record

40 bytes:

| Offset | Size | Field | Meaning |
|---:|---:|---|---|
| 0 | 8 | magic | `0x0210da7ab10c7a11`, in the writer's byte order |
| 8 | 32 | checksum | `w[0..3]` |

### 6.2 Computing and verifying

Write the record at its position (6.3–6.5) with the magic, and with the
checksum field temporarily set to a **verifier** value `v` (four words). Then
compute the algorithm over the covered bytes and store the result in the
checksum field.

To verify, a reader:

1. reads the magic. Equal to the constant → writer had the reader's byte
   order. Byte-swapped → writer had the other order. Anything else → the
   checksum is bad;
2. saves the stored checksum, writes the verifier `v` into the field (in the
   writer's byte order), and computes the algorithm in the writer's byte order;
3. compares the result with the saved value (decoded in the writer's byte order).

### 6.3 Label checksum (algorithm 3)

- Used for vdev label regions (nvlist area, uberblock slots, boot-environment
  area: S05/S06), the persistent cache-device header (S27), and anyRAID
  headers (S31).
- The record occupies the **last 40 bytes** of the checksummed region, and
  the whole region is covered.
- Verifier: `v = (offset, 0, 0, 0)`, where `offset` is the absolute byte
  offset of the region's first byte on the leaf device.

### 6.4 Gang header checksum (algorithm 4)

- Used for gang header blocks (S07). The record occupies the **last 40
  bytes** of the gang header, and the whole header is covered.
- Verifier: `v = (vdev, offset, birth, 0)`, where:
  - `vdev` and `offset` are the vdev number and the byte offset of the gang
    block pointer's first DVA;
  - `birth` is that block pointer's physical birth txg, or its logical birth
    txg when the physical birth field is 0.

### 6.5 Intent-log block checksums (algorithms 5 and 9)

- **zilog (5), older form:** the log block ends with a trailer whose last 40
  bytes are the embedded checksum record. The whole block is covered.
  fletcher-2.
- **zilog2 (9), current form:** the log block begins with a 184-byte header:
  8 bytes padding, a 128-byte next-block pointer, an 8-byte `nused`, then the
  40-byte record at offset 144. The covered length is `nused` rounded up to
  a multiple of 4096 bytes, and `nused` is read in the writer's byte order
  (from the magic). fletcher-4.
- For both forms, the verifier `v` is the checksum value stored in the block
  pointer that refers to the log block. That value identifies the block in
  the chain (S17).

## 7. Encrypted and authenticated blocks

When a block pointer has the "uses crypt" bit set (S07, S28) and the block
type is not an object set:

- Only `w[0]` and `w[1]` are the checksum; `w[2]` and `w[3]` hold part of the
  MAC, as described in S28.
- For algorithms that are **not** dedup-capable (fletcher2, fletcher4, edonr,
  and the embedded forms built on them), the 256-bit result is folded before
  truncation: `w[0] ← w[0] XOR w[2]`, `w[1] ← w[1] XOR w[3]`.
- Comparison uses only `w[0]` and `w[1]`.

The same rule applies to embedded-checksum blocks of encrypted datasets
(intent-log blocks). The folded words go into the record, and the stored
words 2–3 are kept.

### 7.1 What the checksum covers in crypt variants

For every crypt variant (S07 2.7) the checksum is computed by the algorithm in
the block pointer's checksum field over **exactly the psize bytes stored on
disk**, as for any other block, and then truncated (and folded) as above. It
is computed after compression and after encryption, so:

| Variant | Stored bytes the checksum covers | MAC (words 14–15) |
|---|---|---|
| encrypted (level 0, encrypted type) | the ciphertext (for dnode blocks: the block with encrypted bonus areas, S28) | MAC of the encryption; needs the dataset key |
| authenticated (level 0, type not encrypted) | the block contents in clear (compressed if compression is on) | keyed MAC over the same stored bytes; needs the dataset key |
| indirect-MAC (level > 0) | the indirect block in clear (compressed if compression is on), i.e. its block pointers | a keyless checksum of the child block pointers' MACs and authenticated fields (S28); can be recomputed without the key |
| object set (type DMU objset) | the object-set root in clear | full 256-bit checksum in words 12–15; the MACs are inside the root (S09) |

Consequences for a reader that does not (yet) verify MACs:

- Matching the truncated (and, for non-dedup-capable algorithms, folded)
  words `w[0]`, `w[1]` is the complete **integrity** check the format defines
  for authenticated and indirect-MAC blocks: it covers every stored byte of
  the block, with 128 bits of checksum instead of 256. No other check of the
  stored bytes exists apart from the MAC.
- The checksum gives no **authenticity**: anyone can recompute it. Only the
  MAC (S28) shows that the block was written by a holder of the key.
- For indirect-MAC blocks, the checksum-of-MACs in words 14–15 is an extra
  check of the child pointers' MAC fields and can be verified without the
  key once S28 is available. It is not needed for integrity of the indirect
  block itself.
- Encrypted blocks can be checksum-verified without the key (the checksum is
  over the ciphertext), but their contents cannot be used without
  decryption (S28).

## 8. Test vectors

These vectors were computed from the definitions above, not taken from
existing pools. Checking them against golden pools is part of M0.

Input `X`: 4096 bytes with `X[i] = i mod 256`.

| Algorithm | Byte order | w[0] | w[1] | w[2] | w[3] |
|---|---|---|---|---|---|
| fletcher4 | little | 0000020601fdf800 | 0003f79d9385a800 | 053e7f19ab335400 | 3422b083068a4c00 |
| fletcher4 | big | 000001f9fe020400 | 0003df8f999fae00 | 051e5c6dd1f75800 | 13e7eaa8e7a14f00 |
| fletcher2 | little | 7e7d7c7b7a797800 | 8685848382818000 | a8a7a6a5a4a36800 | b0afaeadacab6c00 |
| fletcher2 | big | 797a7b7c7d7e7f00 | 8182838485868700 | a4a5a6a7a8a96b80 | acadaeafb0b16f80 |
| sha256 | any | c8f5d0341d54d951 | a71b136e6e2afcb1 | 4d11ed8489a7ae12 | 6a8fee0df6ecf193 |
| sha512 (SHA-512/256) | little | bcd59d0dfbbe88c5 | f2916d30d172f099 | 5778128f1717b099 | 5c1a86c361e410c3 |
| sha512 (SHA-512/256) | big | c588befb0d9dd5bc | 99f072d1306d91f2 | 99b017178f127857 | c310e461c3861a5c |

For reference, the digests of `X` are:

- SHA-256: `c8f5d034…f6ecf193`, which is the sha256 row read as bytes.
- SHA-512/256: `c588befb0d9dd5bc99f072d1306d91f299b017178f127857c310e461c3861a5c`.

The fletcher checksum of an empty input is all zeros.

Vectors for Skein, Edon-R and BLAKE3 need a salt and an independent reference
implementation. They will be added from golden pools (M12).

## 9. Open questions

| # | Question | Status |
|---|---|---|
| Q1 | Confirm the Edon-R cross-endian behaviour (4.6) on golden pools written by hosts of both byte orders. | open (M12) |
| Q2 | For authenticated and indirect-MAC blocks, is matching the folded checksum words alone enough as an integrity check before MAC verification is implemented? | answered (rev. 2): yes for integrity, not for authenticity; see 7.1 |

## 10. Revision history

| Revision | Date | Change |
|---:|---|---|
| 1 | — | initial draft |
| 2 | 2026-12-01 | new 7.1: what the checksum covers in crypt variants; open question Q2 answered |
