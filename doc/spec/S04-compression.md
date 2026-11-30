# S04 — Compression

| | |
|---|---|
| Revision | 1 |
| Status | draft |
| Needed by | M0 |

## 1. Scope

This document covers the compression algorithm numbers, the exact byte format
of each compressed block, and the rules a reader needs to decompress a block.
How compressed blocks are described in block pointers (`lsize`, `psize`,
compression field) and **embedded-data** block pointers are in S07. The
`compression` property and its inheritance are in S20.

## 2. Algorithm numbers

The compression field of a block pointer is 7 bits wide (S07). Values:

| Value | Name | Stored in block pointers | Requires |
|---:|---|---|---|
| 0 | inherit | no (property value only) | — |
| 1 | on | no (property value only; see 6) | — |
| 2 | off | yes: block is not compressed, `psize` = `lsize` | — |
| 3 | lzjb | yes (4) | — |
| 4 | empty | no (internal marker for an all-zero block; such blocks become holes, S07) | — |
| 5–13 | gzip-1 … gzip-9 | yes (5); the number is the zlib level (value − 4) | pool version ≥ 5 |
| 14 | zle | yes (6) | pool version ≥ 20 |
| 15 | lz4 | yes (7) | feature `lz4_compress` (pool-wide) |
| 16 | zstd | yes (8) | feature `zstd_compress` (per dataset) |

Values above 16 are unknown. A block that uses one cannot be read.

## 3. General rules

- A compressed block's on-disk bytes are the **compressed stream followed by
  padding** up to `psize` (S07). Each format below carries enough information
  to find the end of its stream. Readers ignore the padding, and writers fill
  it with zeros.
- Decompression must produce **exactly `lsize` bytes**. Fewer or more is an error.
- A writer stores a block compressed only when the result, rounded up to the
  allocation size, is smaller than `lsize`. Otherwise it stores it uncompressed
  with compression = 2 (off). How much saving is required is a writer policy,
  not a format rule.
- **Determinism:** different compressor implementations may produce different
  (equally valid) compressed bytes for the same input. That never breaks
  reading. But dedup (S25) and no-op writes compare checksums of the
  **compressed** bytes, so matches only happen between blocks compressed
  identically. libuserzfs uses the reference libraries (lz4, zstd, zlib)
  with the parameters given below to maximise identical output.

## 4. lzjb (3)

A byte-oriented LZ77 variant. The stream is a sequence of **groups**. Each
group starts with one **control byte**, followed by up to 8 items. Bit *k* of
the control byte (k = 0 is the least significant bit) describes item *k*:

| Bit | Item |
|---|---|
| 0 | **literal:** one byte, copied to the output |
| 1 | **match:** two bytes `b0 b1` |

For a match:

```
length = (b0 >> 2) + 3                      (3 … 66)
offset = ((b0 & 0x03) << 8) | b1            (1 … 1023)
copy `length` bytes, one at a time, from (output position − offset)
```

Overlapping copies (offset < length) repeat the pattern.

Decoding stops as soon as the output holds `lsize` bytes, even in the middle
of a group or a match. Readers must reject:

- an offset of 0;
- a match that would read before the start of the output;
- running out of input before the output is full.

Example: the 6-byte stream `08 61 62 63 18 03` decodes (with `lsize` = 12) to
`abcabcabcabc`: control byte 0x08 = three literals, then one match of
length 9 at offset 3.

## 5. gzip-N (5–13)

A **zlib stream** (RFC 1950: 2-byte header, DEFLATE data per RFC 1951, Adler-32
trailer) at compression level N = value − 4. This is not the gzip file format
of RFC 1952. The stream ends itself; the bytes after it are padding.
Decompression must yield exactly `lsize` bytes.

## 6. Meaning of "on"

The property value `on` (1) is resolved when the block is written:

- **lz4** (15) if the pool has `lz4_compress` enabled;
- **lzjb** (3) otherwise.

Metadata blocks that are compressed use the same rule. The block pointer
always records the concrete algorithm.

## 7. zle (14)

Zero-length encoding with parameter **n = 64**. The stream is a sequence of
runs. Each run starts with one byte `L`, and `len = L + 1`:

| `len` | Run |
|---|---|
| 1 … 64 (L = 0 … 63) | **literal run:** the next `len` bytes are copied to the output |
| 65 … 256 (L = 64 … 255) | **zero run:** `len − 64` zero bytes (1 … 192) are written to the output |

Decoding stops when the output holds `lsize` bytes or the input ends.
Readers must reject:

- a run that would overflow the output;
- a literal run that extends past the input;
- an output that is not exactly `lsize` bytes when decoding stops.

Example: `01 41 42 a3 00 43` decodes to `41 42`, then 100 zero bytes, then
`43` (103 bytes).

## 8. lz4 (15)

| Offset | Size | Field |
|---:|---:|---|
| 0 | 4 | `clen`: length of the LZ4 data, **big-endian** uint32 |
| 4 | `clen` | an LZ4 **block** (raw block format of the LZ4 project: sequences of token, literals, offset, match length; no frame header, no checksums) |
| 4 + `clen` | … | padding to `psize` |

Readers must check that 4 + `clen` ≤ `psize`, and that the block decodes to
exactly `lsize` bytes with no reads or writes out of bounds.

## 9. zstd (16)

| Offset | Size | Field |
|---:|---:|---|
| 0 | 4 | `clen`: length of the zstd data, **big-endian** uint32 |
| 4 | 4 | `version_level`: zstd library version and compression level (9.2) |
| 8 | `clen` | one zstd **frame in magicless format**: a standard Zstandard frame (RFC 8878) without the 4-byte magic number. Writers set no content checksum, no content size field, and no dictionary ID. |
| 8 + `clen` | … | padding to `psize` |

Readers must check that 8 + `clen` ≤ `psize`, and that the frame decodes to
exactly `lsize` bytes. Readers decode a frame whatever its parameters are
(window size, block types). Only the magic number is absent.

### 9.1 Levels

The level recorded in the header (and in the dataset property, S20) is a ZFS
level code. It maps to a zstd library level as follows:

| ZFS level code | zstd level |
|---|---|
| 1 … 19 | 1 … 19 (default 3) |
| 103 … 112 | −1 … −10 ("fast-1" … "fast-10"; default for fast is −1) |
| 113 … 121 | −20, −30, … −100 |
| 122 | −500 |
| 123 | −1000 |

Codes 0 (inherit), 101 (reserved), 102 (generic "fast", resolved before
writing), and 251 (reserved "auto") never appear in a header written by a
correct writer. Other codes are invalid.

### 9.2 version_level field

The four bytes at offset 4. Let `b4 b5 b6 b7` be the bytes in disk order,
and `R` their big-endian value: `R = b4<<24 | b5<<16 | b6<<8 | b7`.

**Writer (canonical) layout:**

```
R = (level << 24) | version
```

`level` is the ZFS level code (9.1). `version` is the zstd library version
number of the writer: major·10000 + minor·100 + patch, which fits in 24 bits.
So the disk bytes are `level, V2, V1, V0`, with V2 the version's high byte
(0 for versions below 6.55.36).

**Reader rule.** Some older writers produced other byte orders. A reader
finds the version's high byte, which is 0 in every observed case: it searches
for the first byte equal to 0, testing in the order `b7`, `b6`, `b5`, `b4`.

| First zero byte | Layout | level | version (high, mid, low) |
|---|---|---|---|
| `b7` | swapped canonical | `b4` | (`b7`, `b6`, `b5`) |
| `b6` | swapped legacy | `b7` | (`b6`, `b5`, `b4`) |
| `b5` | **canonical** | `b4` | (`b5`, `b6`, `b7`) |
| `b4` | legacy big-endian writers | `b7` | (`b4`, `b5`, `b6`) |
| none | unknown | 0 | 0 |

This field is informational. Decompression needs only `clen`. The level is
used to keep the same level when a block is rewritten. A version number whose
low or middle byte is 0 can be misread by this rule. That is a property of the
format, and harmless because the field is not needed to decompress.

## 10. Test vectors

The lzjb and zle examples in sections 4 and 7 were built from these rules.
Vectors for lz4, zstd and gzip blocks will come from golden pools (M0). They
must decode with the reference libraries under the framing rules above.

## 11. Open questions

None yet.
