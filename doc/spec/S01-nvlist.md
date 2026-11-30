# S01 — nvlist encoding

| | |
|---|---|
| Revision | 1 |
| Status | draft |
| Needed by | M0 |

## 1. Scope

An **nvlist** is a list of named, typed values (name–value pairs). Values can
themselves be nvlists. ZFS stores nvlists on disk in packed form, using one of
two encodings:

| Encoding | Value | Where it appears on disk |
|---|---|---|
| XDR | 1 | vdev labels (S05), MOS pool configuration object (S08), boot environment area of labels (S05), send-stream payloads and compound-stream headers (S24), anyRAID headers (S31) |
| native | 0 | pool history records (S08); send-stream payloads from some producers (S24) |

A reader must support both encodings and both byte orders of the native
encoding. libuserzfs writes XDR everywhere except pool history, where the
native encoding is used.

Which nvlist keys mean what is specified in the documents that use them.
This document covers only the encoding.

## 2. Data types

Type codes are signed 32-bit integers.

| Code | Name | Elements (`nelem`) | Value |
|---:|---|---|---|
| 0 | UNKNOWN | — | invalid |
| 1 | BOOLEAN | 0 | none (presence of the name is the value) |
| 2 | BYTE | 1 | unsigned 8-bit |
| 3 | INT16 | 1 | signed 16-bit |
| 4 | UINT16 | 1 | unsigned 16-bit |
| 5 | INT32 | 1 | signed 32-bit |
| 6 | UINT32 | 1 | unsigned 32-bit |
| 7 | INT64 | 1 | signed 64-bit |
| 8 | UINT64 | 1 | unsigned 64-bit |
| 9 | STRING | 1 | NUL-terminated byte string |
| 10 | BYTE_ARRAY | ≥ 0 | unsigned 8-bit × n |
| 11 | INT16_ARRAY | ≥ 0 | signed 16-bit × n |
| 12 | UINT16_ARRAY | ≥ 0 | unsigned 16-bit × n |
| 13 | INT32_ARRAY | ≥ 0 | signed 32-bit × n |
| 14 | UINT32_ARRAY | ≥ 0 | unsigned 32-bit × n |
| 15 | INT64_ARRAY | ≥ 0 | signed 64-bit × n |
| 16 | UINT64_ARRAY | ≥ 0 | unsigned 64-bit × n |
| 17 | STRING_ARRAY | ≥ 0 | strings × n |
| 18 | HRTIME | 1 | signed 64-bit nanoseconds |
| 19 | NVLIST | 1 | nested nvlist |
| 20 | NVLIST_ARRAY | ≥ 0 | nested nvlists × n |
| 21 | BOOLEAN_VALUE | 1 | 32-bit; 0 = false, 1 = true (other values invalid) |
| 22 | INT8 | 1 | signed 8-bit |
| 23 | UINT8 | 1 | unsigned 8-bit |
| 24 | BOOLEAN_ARRAY | ≥ 0 | 32-bit booleans × n |
| 25 | INT8_ARRAY | ≥ 0 | signed 8-bit × n |
| 26 | UINT8_ARRAY | ≥ 0 | unsigned 8-bit × n |
| 27 | DOUBLE | 1 | IEEE-754 binary64; produced only by user-space tools, never in pool metadata |

`nelem` must match the column above, otherwise the pair is invalid. Arrays may
have zero elements.

## 3. Common header (both encodings)

A packed nvlist starts with a 4-byte header:

| Offset | Size | Field | Meaning |
|---:|---:|---|---|
| 0 | 1 | encoding | 0 = native, 1 = XDR |
| 1 | 1 | endian | byte order of the writer: 1 = little-endian, 0 = big-endian. Native encoding uses this order for all following fields. XDR ignores it (XDR is always big-endian), but writers set it to their own order. |
| 2 | 1 | reserved | 0 |
| 3 | 1 | reserved | 0 |

The nvlist body follows immediately (section 4 or 5).

### nvlist flags

A 32-bit flags word is stored with each nvlist:

| Bit | Name | Meaning |
|---|---|---|
| 0x1 | UNIQUE_NAME | names are unique within this nvlist |
| 0x2 | UNIQUE_NAME_TYPE | (name, type) pairs are unique |

ZFS metadata nvlists use UNIQUE_NAME (flags = 1). With UNIQUE_NAME set, a
writer must not emit two pairs with the same name.

The nvlist **version** is a signed 32-bit integer and is always 0. A reader
rejects other values.

Pair order: writers emit pairs in insertion order, and readers keep that order.
No ZFS structure gives meaning to pair order. Readers must not depend on it.

## 4. XDR encoding

All integers are **big-endian**. The basic unit is 4 bytes, and every item is
padded with zero bytes to a multiple of 4.

### 4.1 nvlist body

```
nvlist   := version:int32  flags:uint32  pair*  terminator
terminator := int32 0, int32 0          (8 zero bytes)
```

The same form is used for the top-level list and for every nested list.

### 4.2 Pair

| Field | Encoding | Meaning |
|---|---|---|
| encoded size | int32 | total size in bytes of this pair in XDR form, counting from the start of this field to the end of the value (including nested lists) |
| decoded size | int32 | size of the pair in native in-memory form (section 5.3), *excluding* nested lists' pairs. Never 0 for a real pair. |
| name | XDR string | length (uint32, excluding NUL) then bytes, padded to 4. No NUL is stored. |
| type | int32 | type code (section 2) |
| nelem | int32 | element count |
| value | see 4.3 | absent when `nelem` = 0 |

The list ends at the terminator: a pair whose encoded size and decoded size
are both 0. Readers detect the end from the decoded size being 0.

### 4.3 Values

| Type | XDR value encoding | Size |
|---|---|---|
| BOOLEAN | nothing | 0 |
| BYTE, INT8, UINT8 | one 32-bit word; the value is in the low-order byte (sign-extended for INT8) | 4 |
| INT16, UINT16 | one 32-bit word (sign- or zero-extended) | 4 |
| INT32, UINT32, BOOLEAN_VALUE | one 32-bit word | 4 |
| INT64, UINT64, HRTIME | one 64-bit big-endian word | 8 |
| DOUBLE | XDR double (big-endian IEEE-754) | 8 |
| STRING | XDR string: uint32 length (excl. NUL), bytes, zero padding to 4 | 4 + align4(len) |
| BYTE_ARRAY | XDR fixed opaque: exactly `nelem` bytes, zero padding to 4; **no length word** | align4(nelem) |
| INT8_ARRAY, UINT8_ARRAY, INT16_ARRAY, UINT16_ARRAY, INT32_ARRAY, UINT32_ARRAY, BOOLEAN_ARRAY | XDR variable array: uint32 count (= `nelem`), then each element as a 32-bit word | 4 + 4·nelem |
| INT64_ARRAY, UINT64_ARRAY | uint32 count (= `nelem`), then each element as a 64-bit word | 4 + 8·nelem |
| STRING_ARRAY | `nelem` XDR strings back to back; **no count word** | Σ (4 + align4(lenᵢ)) |
| NVLIST | a nested nvlist body (4.1) including its terminator | 16 + pairs |
| NVLIST_ARRAY | `nelem` nested nvlist bodies back to back; **no count word** | Σ bodies |

The asymmetries are part of the format: BYTE_ARRAY uses fixed opaque, while
INT8/UINT8 arrays use one 32-bit word per element with a count.

### 4.4 Size rules for writers

```
encoded size = 4 (encoded size) + 4 (decoded size)
             + 4 + align4(strlen(name))      (name)
             + 4 (type) + 4 (nelem)
             + value size (table 4.3)
decoded size = native pair size (5.3)
```

where align4(x) = (x + 3) & ~3 and align8(x) = (x + 7) & ~7.

## 5. Native encoding

All integers use the byte order named in the header byte `endian`. The
layout reflects a 64-bit in-memory representation. Pointer slots are 8 bytes
and are written as zero.

### 5.1 Top-level body

```
body := version:int32  flags:uint32  pair*  end:int32 0
```

### 5.2 Pair layout

| Offset | Size | Field | Meaning |
|---:|---:|---|---|
| 0 | 4 | size | total size of this pair, a multiple of 8 (5.3); nested lists' pairs are *not* included |
| 4 | 2 | name_sz | name length **including** the NUL (≥ 1) |
| 6 | 2 | reserved | 0 |
| 8 | 4 | nelem | element count |
| 12 | 4 | type | type code |
| 16 | name_sz | name | name bytes and NUL |
| align8(16 + name_sz) | value_sz | value | 5.4 |
| … | | padding | zero bytes to `size` |

The list ends at a 4-byte zero where the next pair's `size` would be. A reader
seeing `size` = 0 consumes those 4 bytes and stops.

### 5.3 Native pair size

```
native size = align8(16 + name_sz) + align8(value_sz)
```

with `value_sz` from 5.4. The same number is the XDR "decoded size" (4.2).

### 5.4 Native values

| Type | value_sz | Layout |
|---|---|---|
| BOOLEAN | 0 | — |
| BYTE, INT8, UINT8 | 1 | the byte |
| INT16, UINT16 | 2 | integer |
| INT32, UINT32, BOOLEAN_VALUE | 4 | integer |
| INT64, UINT64, HRTIME, DOUBLE | 8 | integer / double |
| STRING | strlen + 1 | bytes and NUL |
| *X*_ARRAY of fixed-size elements (BOOLEAN 4 bytes, BYTE/INT8/UINT8 1, INT16/UINT16 2, INT32/UINT32 4, INT64/UINT64 8) | nelem × element size | elements, packed |
| STRING_ARRAY | 8·nelem + Σ (lenᵢ + 1) | `nelem` 8-byte zero pointer slots, then the strings with their NULs, back to back |
| NVLIST | 24 | a 24-byte nested-list header (5.5) |
| NVLIST_ARRAY | 8·nelem + 24·nelem | `nelem` 8-byte zero pointer slots, then `nelem` 24-byte nested-list headers |

### 5.5 Nested lists

The 24-byte nested-list header inside a pair value:

| Offset | Size | Field | Value |
|---:|---:|---|---|
| 0 | 4 | version | 0 |
| 4 | 4 | flags | nvlist flags (3) |
| 8 | 8 | private | 0 (pointer slot) |
| 16 | 4 | in-memory flags | 0 when writing; ignored when reading |
| 20 | 4 | pad | 0 |

The pairs of a nested list do **not** live inside the parent pair. They follow
the parent pair in the stream:

- **NVLIST:** immediately after the parent pair comes the nested list's
  `pair*` and its 4-byte zero end marker. The nested list's version and flags
  are taken from the header in the value; no separate version/flags words appear.
- **NVLIST_ARRAY:** after the parent pair come `nelem` sequences of
  `pair*` + 4-byte zero, one per element, in element order.

Then the next pair of the parent list follows.

## 6. Reader requirements

A reader must reject:

- an unknown encoding byte, or a nested version ≠ 0;
- a type code outside 1–27, or `nelem` inconsistent with the type;
- a name that is empty, not NUL-terminated within `name_sz` (native), or
  contains a NUL before its end;
- a native `size` smaller than align8(16 + name_sz) + align8(value_sz), or
  larger than the remaining buffer;
- an XDR "decoded size" < 24 (the size of a pair with a one-byte name and no
  value), except the terminator 0;
- strings that are not terminated inside the pair (native) or that extend past
  the buffer (XDR);
- nesting deeper than a fixed limit. Producers stay well under 20 levels;
  libuserzfs uses 32.

Readers must accept both values of the `endian` byte for XDR (it carries no
meaning there).

## 7. Example (XDR)

This example was built from the rules above; checking it against a real
label is a task for M0.

The list `{ version: UINT64 5000, name: STRING "tank", vdev_tree: NVLIST { type: STRING "disk" } }`,
with flags = 1, written by a little-endian host:

```
0000: 01 01 00 00                     header: XDR, writer little-endian
0004: 00 00 00 00 00 00 00 01         version 0, flags UNIQUE_NAME
000c: 00 00 00 24 00 00 00 20         pair: encoded 36, decoded 32
0014: 00 00 00 07 76 65 72 73 69 6f 6e 00   name "version" (len 7, pad 1)
0020: 00 00 00 08 00 00 00 01         type UINT64, nelem 1
0028: 00 00 00 00 00 00 13 88         5000
0030: 00 00 00 20 00 00 00 20         pair: encoded 32, decoded 32
0038: 00 00 00 04 6e 61 6d 65         name "name"
0040: 00 00 00 09 00 00 00 01         type STRING, nelem 1
0048: 00 00 00 04 74 61 6e 6b         "tank"
0050: 00 00 00 50 00 00 00 38         pair: encoded 80, decoded 56
0058: 00 00 00 09 76 64 65 76 5f 74 72 65 65 00 00 00   name "vdev_tree" (len 9, pad 3)
0068: 00 00 00 13 00 00 00 01         type NVLIST, nelem 1
0070: 00 00 00 00 00 00 00 01         nested: version 0, flags 1
0078: 00 00 00 20 00 00 00 20         nested pair: encoded 32, decoded 32
0080: 00 00 00 04 74 79 70 65         name "type"
0088: 00 00 00 09 00 00 00 01         STRING, 1
0090: 00 00 00 04 64 69 73 6b         "disk"
0098: 00 00 00 00 00 00 00 00         nested terminator
00a0: 00 00 00 00 00 00 00 00         top-level terminator
```

The total is 168 bytes.

## 8. Open questions

| # | Question | Status |
|---|---|---|
| Q1 | XDR arrays with `nelem` = 0: §4.2 says the value is absent. Do some producers still write the 4-byte count word for empty variable arrays? Readers tolerate either form (they skip to the end of the pair); writers omit it. Confirm against golden pools. | open (M0) |
