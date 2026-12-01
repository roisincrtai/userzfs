# S21 — raidz

| | |
|---|---|
| Revision | 2 |
| Status | draft |
| Needed by | M1 (reading); M9 (writing) |

## 1. Scope

This document covers the raidz top-level vdev:

- its configuration keys;
- how a block's DVA offset and size map to sectors on the children ("columns");
- the allocation size (DVA asize) and its rounding;
- the parity equations P, Q and R over GF(2^8);
- reconstruction of up to three missing or damaged columns;
- worked examples and test vectors.

M1 needs only the read side. The layout is described in full because a reader
needs it.

Not covered here: raidz expansion (the `raidz_expanding` and
`raidz_expand_txgs` keys, the reflow, and the layout of blocks written before
an expansion), which is in S31. dRAID is in S29. Gang headers on raidz and
DVA fields are in S07. The leaf data-area offset is in S05 2.3.

Notation: all divisions written `⌊x / y⌋` round down, `⌈x / y⌉` round up.
`roundup(x, k)` = `⌈x / k⌉ × k`. Byte offsets and sizes are in bytes unless
stated as sectors.

## 2. Configuration

A raidz vdev is a top-level vdev with `type` = `raidz` (S05 6.5):

| Key | Type | Meaning |
|---|---|---|
| `nparity` | UINT64 | number of parity columns `p`: 1, 2 or 3. Absent in raidz vdevs of pools before version 3, meaning 1. |
| `children` | NVLIST_ARRAY | the child vdevs; the child with `id` = i is child number i. Usually leaves; can also be `replacing` or `spare` vertices (mirror-like, S05 6.5) while a child is being replaced. |
| `ashift` | UINT64 | sector shift of the raidz vdev; sector size `S = 2^ashift`. All children are addressed in units of this sector size. |
| `asize` | UINT64 | size of the raidz vdev's DVA address space |

Rules:

- `n` = number of children; `1 ≤ p ≤ 3`; `n ≥ p + 1`.
- `p` = 2 needs pool version ≥ 3; `p` = 3 needs pool version ≥ 17.
- `asize` ≤ n × (smallest child's allocatable size). Each child contributes
  `asize / n` bytes of its data area.
- If the vdev has `raidz_expand_txgs` or `raidz_expanding`, the layout of a
  block depends on its birth txg (S31). Everything below assumes the vdev has
  never been expanded. Then the "logical width" equals `n` for every block.
- `nparity` absent at pool version ≥ 3 makes the configuration invalid; there
  is no default (S05 6.4).

### 2.1 Children that are `replacing` or `spare` vertices

When child `i` of a raidz vdev is a `replacing` or `spare` vertex, that vertex
takes the child's place in the layout: every column assigned to child `i`
(section 4) is stored on the vertex at the child offset given by section 3.
The vertex behaves as a mirror of that column:

- **Every child of the vertex holds the column at the same offset** (its own
  data area start + the child offset). There is no splitting between them.
- **Which children hold current data.**
  - Child 0 (the original device) holds every column written while it was
    present and healthy. If it was absent for some txgs, its dirty-time log
    (S22) lists them.
  - Child 1 (the new device, or the hot spare) holds the columns of blocks
    written after its attachment took effect. When it is attached in txg
    `t`, its dirty-time log is set to cover every txg from 4 (the first txg
    of a pool) up to `t + 2`. For blocks with an older physical birth it
    holds valid data only once the resilver has copied them; while
    resilvering is incomplete its `resilver_txg` (or `rebuild_txg`) key is
    present (S05 6.3) and its dirty-time log covers the txgs it lacks.
  - After the resilver completes, every readable child of the vertex holds
    the column (a `spare` vertex can remain in that state indefinitely).
- **Choosing a child.** Any readable child (S05 6.3) whose dirty-time log does
  not contain the block's physical birth txg (S07 4.4) supplies a correct
  column; all such children hold identical bytes. A reader that does not
  interpret dirty-time logs may read any readable child, but must be ready to
  find stale bytes on a child that was absent or is being resilvered.
- **Verification.** A column on its own has no checksum. A wrong column from
  one child of the vertex shows up only as a failure of the whole block's
  checksum. The reader can then read the same column from the vertex's other
  child, or treat the column as bad and reconstruct it from parity (section
  7); both give the correct block when enough correct data exists.
- If no child of the vertex is readable, the column is **missing** (section 7).

## 3. Address space

A raidz vdev's DVA address space is divided into sectors of `S` bytes.
Sector number `k` (DVA offset `k × S`) is on

```
child  (k mod n),  at child offset  ⌊k / n⌋ × S
```

That is, consecutive sectors go round the children in order, one sector per
child, row by row. The child offset is relative to the child's data area, so
on a leaf child the physical offset is `⌊k / n⌋ × S + 4 MiB` (S05 2.3).

DVA offsets and asizes on a raidz vdev are multiples of `S`. They do **not**
have to be multiples of `n × S` or of `(p + 1) × S`. A block can start on any
child.

## 4. Block layout

### 4.1 Inputs

For one copy (one DVA) of a block:

- `off` = DVA offset (bytes) on the raidz vdev;
- `psize` = the block's physical size from its block pointer (S07). The size
  used for I/O is `psize` rounded up to a multiple of `S`. The pad bytes are
  written as zeros, and a reader discards them after reconstruction.

### 4.2 Derived quantities

```
d   = n − p                       data columns of a full row
b   = off / S                     first sector (raidz address space)
s   = ⌈psize / S⌉                 data sectors
f   = b mod n                     child that holds the first column
o   = ⌊b / n⌋ × S                 child offset of the first row
q   = ⌊s / d⌋                     full rows of data
r   = s − q × d                   data sectors in the partial row (0 ≤ r < d)
bc  = 0 if r = 0, else r + p      number of "big" columns
tot = s + p × (q + (1 if r > 0 else 0))     data + parity sectors
```

Columns accessed (`acols`) and columns spanned (`scols`):

- if `q ≥ 1`: `acols = scols = n`;
- if `q = 0` (the block is smaller than one full row of data):
  `acols = bc` and `scols = min(n, roundup(bc, p + 1))`.

### 4.3 Columns

Columns are numbered `c = 0 … scols − 1`:

- columns `0 … p − 1` are the parity columns: column 0 is P, column 1 is Q
  (if `p ≥ 2`), column 2 is R (if `p = 3`);
- columns `p … acols − 1` are the data columns, in order: data column
  `j = c − p` (`0 ≤ j < acols − p`);
- columns `acols … scols − 1` (only when `q = 0`) hold no data or parity.
  Each of them has one skip sector (4.5).

Column `c` is stored on child `(f + c) mod n`. Its first sector is at child
offset `o` if `f + c < n`, otherwise at `o + S` (the column wraps into the
next row).

Column sizes:

| Columns | Size |
|---|---|
| `c < bc` ("big columns") | `(q + 1) × S` |
| `bc ≤ c < acols` ("small columns") | `q × S` |
| `acols ≤ c < scols` | 0 |

When `r = 0` there are no big columns and every accessed column is `q × S`.
The parity columns are always the size of column 0: big if `r > 0`.

The sectors of a column are consecutive on its child (child offsets `first`,
`first + S`, `first + 2S`, …).

### 4.4 Data placement

The block's bytes (padded to `s × S`) are placed **column by column**, not row
by row: data column 0 holds the first `size(p)` bytes of the block, data
column 1 the next `size(p + 1)` bytes, and so on, in column order.

Equivalent statement: the block occupies the `tot` consecutive raidz sectors
`b, b + 1, …, b + tot − 1` (section 3). Column `c` consists of those sectors
in that range that lie on child `(f + c) mod n`, in increasing order. Sector
contents are assigned by walking the columns in order, P first, then Q, then
R, then data column 0, 1, …

### 4.5 Skip sectors and allocation size

The allocated size is rounded up to a multiple of `p + 1` sectors:

```
asize_sectors = roundup(tot, p + 1)
asize         = asize_sectors × S
nskip         = asize_sectors − tot        (0 ≤ nskip ≤ p)
```

The `nskip` **skip sectors** are the raidz sectors
`b + tot, …, b + asize_sectors − 1`, directly after the block's last
data or parity sector in the address space. Seen as columns:

- they follow the big columns: one sector at the end of each of columns
  `bc, bc + 1, …` (for `q = 0`, the columns with size 0);
- if they run past the last column, the rest continue at the end of
  columns 0, 1, … (the parity columns) in the next row.

Skip sectors belong to the allocation. They hold no data and no parity, are
not covered by the block checksum or the parity, and their contents are
unspecified. Writers may write zeros there or leave them unwritten. Readers
never read them.

The rounding keeps every free gap between allocations a multiple of `p + 1`
sectors. Any gap is then large enough for at least a one-sector block (which
needs `p + 1` sectors).

### 4.6 The single-parity column swap

For **raidz1 only** (`p = 1`): if bit 20 of `off` is set
(`off mod 2^21 ≥ 2^20`), the storage positions of column 0 (P) and column 1
(data column 0) are exchanged. P is stored on child `(f + 1) mod n` at that
column's offset, and data column 0 on child `f` at offset `o`. The two
columns have the same size (both are big, or both small), so only their
positions are exchanged.

The skip sectors stay at the same physical positions (4.5). The swap never
applies to raidz2 or raidz3.

### 4.7 DVA asize

For a non-gang block on a never-expanded raidz vdev:

```
asize(psize) = roundup( s + p × ⌈s / d⌉ , p + 1 ) × S        with s = ⌈psize / S⌉
```

This equals `asize` from 4.5. The DVA's asize field (S07) of such a block
holds this value. A reader can use it as a consistency check but does not need
it. The layout depends only on `off`, `psize`, `n`, `p` and `S`. Gang blocks:
S07.

**DVA asize smaller than the layout's asize.** For a non-gang DVA on a
never-expanded raidz vdev, every writer stores exactly the value above; no
valid pool has a smaller one (gang DVAs carry the larger tree total, S07 2.2).
A smaller value can only come from damage. Facts for readers:

- the sectors a read touches are determined by `off` and `psize` alone; the
  DVA asize is not needed to locate them;
- a smaller asize means the layout's sectors extend past the allocation the
  DVA claims. Those extra sectors may belong to another block;
- the reference implementation does not compare the two for a never-expanded
  vdev: it reads the layout's sectors and relies on the block checksum. It
  does reject the copy when the vdev has been expanded and the block is a
  dedup block whose layout at its birth width needs more than the DVA's
  asize (S31);
- rejecting such a DVA as an unreadable copy (other DVAs of the block pointer
  may still be read) is consistent with the format, and so is reading it and
  relying on the checksum. Check 9 of S07 4.10 is applied with the DVA's own
  asize in either case.

The largest `psize` that fits an allocation of `A` sectors (the inverse rule,
for writers):

```
rows   = ⌊A / n⌋
A'     = rows × n   if A − rows × n ≤ p,   else A
psize_max = (A' − p × ⌈A' / n⌉) × S
```

## 5. GF(2^8)

Parity is computed byte by byte in the field GF(2^8):

- elements are bytes 0–255; bit `i` is the coefficient of `x^i`;
- addition (and subtraction) is XOR;
- multiplication is polynomial multiplication modulo the primitive polynomial
  `x^8 + x^4 + x^3 + x^2 + 1` (0x11d);
- the generator is `g = 2` (the polynomial `x`). Multiplying by 2 is: shift
  left one bit; if the bit shifted out (bit 7 of the input) was 1, XOR the
  result with 0x1d;
- every non-zero element is `2^e` for exactly one `e` in 0…254, and
  `2^255 = 1`. With `log` and `exp` tables, `a × b = 2^((log a + log b) mod 255)`
  for non-zero `a`, `b`, and `a^(−1) = 2^(255 − log a)` (`= a^254`);
- `4 = 2^2`, so `4^e = 2^(2e mod 255)`.

Powers of 2:

| e | 0 | 1 | 2 | 3 | 4 | 5 | 6 | 7 | 8 | 9 | 10 | 11 | 12 | 13 | 14 | 15 | 16 | 254 |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| 2^e | 01 | 02 | 04 | 08 | 10 | 20 | 40 | 80 | 1d | 3a | 74 | e8 | cd | 87 | 13 | 26 | 4c | 8e |

Powers of 4: `4^0…4^8` = 01, 04, 10, 40, 1d, 74, cd, 13, 4c.

Checks: `2^(−1)` = 8e, `3^(−1)` = f4, `53^(−1)` = 8c, `53 × ca` = 8f
(all hex).

## 6. Parity equations

Let `m = acols − p` be the number of data columns of the block (`m = d` when
`q ≥ 1`; `m = r` when `q = 0`). Let `L` = size of the parity columns in bytes.
Treat every data column `D_j` (`j = 0 … m − 1`) as a byte string of length
`L`, extended with zero bytes past its real size (small columns are one
sector shorter than `L`). For every byte position `t` (`0 ≤ t < L`):

```
P[t] = Σ_{j=0}^{m−1}            D_j[t]
Q[t] = Σ_{j=0}^{m−1}  2^(m−1−j) · D_j[t]
R[t] = Σ_{j=0}^{m−1}  4^(m−1−j) · D_j[t]
```

with Σ and · in GF(2^8). The **last** data column has coefficient 1 in every
parity, and the first has the highest power. In Horner form,
`Q = (…((D_0)·2 + D_1)·2 + …)·2 + D_{m−1}`, and the same for R with 4.

- raidz1 stores P; raidz2 stores P and Q; raidz3 stores P, Q and R.
- Parity depends on byte values only. There is no byte-order dependency.
- If `m = 1` (one data column), every parity column equals the data column.
- Skip sectors and pad beyond `psize` rounded to `S`: skip sectors are not
  part of any column (4.5). The pad up to `s × S` is part of the last data
  column and is zero.

Equivalently, with `x_j = 2^(m−1−j)`, the parity row `i` (0 = P, 1 = Q,
2 = R) has coefficient `x_j^i = 2^(i·(m−1−j) mod 255)` for data column `j`.

## 7. Reconstruction

A column is **missing** if its child is unavailable or its read failed. It is
**bad** if it returned wrong data, found because the block checksum (S02,
S07) fails. Up to `p` missing or bad columns can be rebuilt. Each equation
below is applied independently at every byte position `t`. It is valid for
positions where all the columns involved exist (see 7.5 for short columns).

### 7.1 Missing parity only

Recompute the missing parity columns from the data with section 6. The data
needs no repair.

### 7.2 One missing data column `x`

Use any available parity row. With `x_j = 2^(m−1−j)`:

```
from P:  D_x = P + Σ_{j≠x} D_j
from Q:  D_x = (Q + Σ_{j≠x} 2^(m−1−j) D_j) · 2^(−(m−1−x))
from R:  D_x = (R + Σ_{j≠x} 4^(m−1−j) D_j) · 4^(−(m−1−x))
```

where `2^(−e) = 2^(255 − e)` and `4^(−e) = 2^(255 − (2e mod 255))`.

### 7.3 Two missing data columns `x < y`

Let `i`, `k` be two available parity rows (`i < k`, from {0, 1, 2}) with
stored values `V_i`, `V_k`. Remove the known columns:

```
A = V_i + Σ_{j∉{x,y}} x_j^i D_j       ( = x_x^i D_x + x_y^i D_y )
B = V_k + Σ_{j∉{x,y}} x_j^k D_j       ( = x_x^k D_x + x_y^k D_y )
```

and solve the 2 × 2 system

```
| x_x^i  x_y^i | |D_x|   |A|
| x_x^k  x_y^k | |D_y| = |B|
```

Its determinant is `x_x^i x_y^k + x_y^i x_x^k`, which is non-zero for every
pair of distinct columns (7.6). For the common case P + Q (`i = 0`, `k = 1`),
with `a = 2^(m−1−x)`, `b = 2^(m−1−y)`:

```
S  = P + Σ_{j∉{x,y}} D_j                       ( = D_x + D_y )
Q' = Q + Σ_{j∉{x,y}} 2^(m−1−j) D_j             ( = a·D_x + b·D_y )
D_x = (Q' + b·S) · (a + b)^(−1)
D_y = S + D_x
```

(Dividing through by `a` gives the equivalent form
`D_x = [2^(x−y)·S + 2^(−(m−1−x))·Q'] · (2^(x−y) + 1)^(−1)`, exponents mod 255.)

### 7.4 Three missing data columns `x < y < z` (raidz3)

With all three parity rows, after removing the known columns as in 7.3:

```
| 1      1      1     | |D_x|   |A_P|
| x_x    x_y    x_z   | |D_y| = |A_Q|
| x_x^2  x_y^2  x_z^2 | |D_z|   |A_R|
```

`x_j = 2^(m−1−j)`, `x_j^2 = 4^(m−1−j)`. This is a Vandermonde matrix in the
distinct values `x_x`, `x_y`, `x_z`. It is invertible and can be solved by
Gaussian elimination or Cramer's rule in GF(2^8).

### 7.5 Mixed cases and short columns

- **Data and parity missing together** (e.g. raidz2 with one data column and P
  missing): rebuild the data columns from the remaining parity rows (7.2 or
  7.3 with the available rows), then recompute the missing parity if needed.
- **Short columns:** the missing columns may have different sizes. A data
  column with index greater than the big-column boundary is one sector shorter
  than the parity. At byte positions past a missing column's real size, that
  column is known to be 0. It leaves the unknowns, and the remaining unknowns
  are solved with fewer equations. Example: with `D_x` big and `D_y` small, in
  the last sector of `D_x` use `D_x = P + Σ_{j≠x} D_j` (the other short
  columns count as 0 there).
- A rebuilt column is only as long as its real size. Parity columns are
  always `L` bytes.

### 7.6 Solvability

Every square system built from distinct data columns and distinct parity rows
of {P, Q, R} is invertible for every width supported by the format (at most
255 data columns):

- one row: the coefficient `x_j^i` is a non-zero field element;
- rows {P, Q}: determinant `x_y + x_x ≠ 0`;
- rows {P, R}: `x_y^2 + x_x^2 = (x_x + x_y)^2 ≠ 0`;
- rows {Q, R}: `x_x x_y (x_x + x_y) ≠ 0`;
- rows {P, Q, R}: a Vandermonde determinant `Π (x_a + x_b) ≠ 0`.

All of these hold because the `x_j = 2^(m−1−j)` are distinct non-zero elements
for `m ≤ 255`.

### 7.7 Unidentified bad columns

If every column was read without error but the block checksum fails, the
damaged columns are unknown. A reader may then try each set of up to `p`
columns (data or parity), rebuild them from the others, and accept a result
that passes the block checksum. Parity must be read for this. A result is
accepted only if it passes the checksum, so the procedure cannot return wrong
data unless the checksum itself collides.

### 7.8 Reading (informative)

A normal read reads only the data columns (of all accessed columns, only
`p … acols − 1`) and concatenates them (4.4). If a child is missing or a read
fails, the reader also reads the parity columns and rebuilds the data. The
checksum is verified over the reassembled `psize` bytes. raidz itself stores
no checksums.

## 8. Worked examples

All offsets below are child offsets, relative to the child's data area. Add
4 194 304 for the physical offset on a leaf (S05 2.3).

### 8.1 raidz1, 5 children, ashift 12, psize 128 KiB

`n = 5`, `p = 1`, `S = 4096`, `d = 4`. DVA offset `off = 0x40000` (262 144).

```
s   = 131072 / 4096 = 32
b   = 262144 / 4096 = 64
f   = 64 mod 5 = 4
o   = ⌊64 / 5⌋ × 4096 = 12 × 4096 = 49152
q   = ⌊32 / 4⌋ = 8,   r = 0,   bc = 0
tot = 32 + 1 × 8 = 40
acols = scols = 5
asize_sectors = roundup(40, 2) = 40,  nskip = 0
asize = 40 × 4096 = 163840 (160 KiB)
```

Bit 20 of `off` is 0, so there is no swap.

| Column | Role | Child | Child offset | Size | Block bytes |
|---:|---|---:|---:|---:|---|
| 0 | P | 4 | 49 152 | 32 768 | — |
| 1 | D_0 | 0 | 53 248 | 32 768 | 0 – 32 767 |
| 2 | D_1 | 1 | 53 248 | 32 768 | 32 768 – 65 535 |
| 3 | D_2 | 2 | 53 248 | 32 768 | 65 536 – 98 303 |
| 4 | D_3 | 3 | 53 248 | 32 768 | 98 304 – 131 071 |

Columns 1–4 wrap (`f + c ≥ 5`), so they start one sector later (53 248). In
the address space the block occupies sectors 64 … 103: sector 64 is child 4
row 12, sectors 65–69 are row 13 (children 0–4), …, sector 103 is child 3
row 20. Parity: `P[t] = D_0[t] ⊕ D_1[t] ⊕ D_2[t] ⊕ D_3[t]` for t = 0 … 32 767.

### 8.2 The same block at an offset with bit 20 set

`off = 0x103000` (1 060 864): `b = 259`, `f = 4`, `o = 51 × 4096 = 208 896`.
Before the swap, column 0 (P) would be on child 4 at 208 896 and column 1
(D_0) on child 0 at 212 992. Bit 20 is set, so:

| Column | Role | Child | Child offset | Size |
|---:|---|---:|---:|---:|
| 0 | P | 0 | 212 992 | 32 768 |
| 1 | D_0 | 4 | 208 896 | 32 768 |
| 2 | D_1 | 1 | 212 992 | 32 768 |
| 3 | D_2 | 2 | 212 992 | 32 768 |
| 4 | D_3 | 3 | 212 992 | 32 768 |

`asize` = 163 840.

### 8.3 raidz1, 5 children, ashift 12: small blocks

**psize 12 KiB at `off` = 0x2000:** `s = 3`, `b = 2`, `f = 2`, `o = 0`,
`q = 0`, `r = 3`, `bc = 4`, `tot = 4`, `acols = 4`,
`scols = min(5, roundup(4, 2)) = 4`, `nskip = 0`, asize = 16 384.

| Column | Role | Child | Child offset | Size |
|---:|---|---:|---:|---:|
| 0 | P | 2 | 0 | 4 096 |
| 1 | D_0 | 3 | 0 | 4 096 |
| 2 | D_1 | 4 | 0 | 4 096 |
| 3 | D_2 | 0 | 4 096 | 4 096 |

**psize 8 KiB at `off` = 0x5000:** `s = 2`, `b = 5`, `f = 0`, `o = 4096`,
`q = 0`, `r = 2`, `bc = 3`, `tot = 3`, `acols = 3`,
`scols = min(5, roundup(3, 2)) = 4`, `nskip = 1`, asize = 16 384. Columns 0
(P), 1 (D_0), 2 (D_1) are on children 0, 1, 2 at 4 096, each 4 096 bytes.
Column 3 (child 3, offset 4 096) is the skip sector: raidz sector 8.

### 8.4 raidz2, 6 children, ashift 12, psize 40 KiB

`n = 6`, `p = 2`, `d = 4`, `off = 0x9000` (36 864).

```
s = 10,  b = 9,  f = 3,  o = 1 × 4096 = 4096
q = 2,  r = 2,  bc = 4,  tot = 10 + 2 × 3 = 16
acols = scols = 6
asize_sectors = roundup(16, 3) = 18,  nskip = 2,  asize = 73728 (72 KiB)
```

| Column | Role | Child | Child offset | Size | Block bytes |
|---:|---|---:|---:|---:|---|
| 0 | P | 3 | 4 096 | 12 288 | — |
| 1 | Q | 4 | 4 096 | 12 288 | — |
| 2 | D_0 (big) | 5 | 4 096 | 12 288 | 0 – 12 287 |
| 3 | D_1 (big) | 0 | 8 192 | 12 288 | 12 288 – 24 575 |
| 4 | D_2 (small) | 1 | 8 192 | 8 192 | 24 576 – 32 767 |
| 5 | D_3 (small) | 2 | 8 192 | 8 192 | 32 768 – 40 959 |

Skip sectors: child 1 at 16 384 and child 2 at 16 384 (raidz sectors 25 and
26). The allocation is raidz sectors 9 … 26.

Parity in the last sector of the parity columns (byte positions 8 192 …
12 287): D_2 and D_3 count as zero there, so with `m = 4`,
`P = D_0 + D_1` and `Q = 8·D_0 + 4·D_1`.

### 8.5 Skip sectors that wrap (raidz2, 4 children, ashift 9)

**psize 1 536 (3 sectors) at `off` = 0:** `d = 2`, `s = 3`, `b = 0`, `f = 0`,
`q = 1`, `r = 1`, `bc = 3`, `tot = 3 + 2 × 2 = 7`, `asize_sectors = 9`,
`nskip = 2`, asize = 4 608. Columns: P, Q, D_0 of 1 024 bytes on children 0,
1, 2; D_1 of 512 bytes on child 3. Skip sectors: raidz sectors 7 (child 3,
offset 512) and 8 (child 0, offset 1 024, after P).

**psize 1 024 (2 sectors) at `off` = 0:** `q = 1`, `r = 0`, `bc = 0`,
`tot = 4`, `asize_sectors = 6`, `nskip = 2`. All four columns are 512 bytes.
Skip sectors: raidz sectors 4 and 5 (children 0 and 1 at offset 512, after P
and Q).

### 8.6 raidz3, 5 children, ashift 9, psize 512 at `off` = 0x1000

`b = 8`, `f = 3`, `o = 512`, `s = 1`, `q = 0`, `r = 1`, `bc = 4`, `tot = 4`,
`acols = scols = 4`, `nskip = 0`, asize = 2 048. P, Q, R and D_0 (all 512
bytes) are on children 3, 4 (offset 512), 0 and 1 (offset 1 024). P = Q = R
= D_0.

### 8.7 Allocation sizes

| psize | raidz1, 5 children, ashift 12 | raidz2, 6 children, ashift 12 | raidz3, 8 children, ashift 9 |
|---:|---:|---:|---:|
| 512 | 8 192 | 12 288 | 2 048 |
| 1 024 | 8 192 | 12 288 | 4 096 |
| 4 096 | 8 192 | 12 288 | 8 192 |
| 8 192 | 16 384 | 24 576 | 14 336 |
| 16 384 | 24 576 | 24 576 | 28 672 |
| 131 072 | 163 840 | 196 608 | 210 944 |
| 1 048 576 | 1 310 720 | 1 572 864 | 1 679 360 |

## 9. Test vectors

These vectors were computed from the definitions above, not taken from pools.
All values are hex bytes, at one byte position.

| Data columns D_0 … D_{m−1} | P | Q | R |
|---|---|---|---|
| 01 02 03 04 | 04 | 02 | 68 |
| de ad be ef 55 | 77 | 34 | b7 |

Reconstruction, data `de ad be ef 55` (`m = 5`):

- **D_1 and D_3 missing, P and Q available:** `S` = 42, `Q'` = c2,
  `a = 2^3` = 08, `b = 2^1` = 02, `D_x = (c2 + 02·42)·(08 + 02)^(−1)` = ad,
  `D_y` = 42 + ad = ef.
- **D_0, D_2 and D_4 missing, P, Q and R available:** after removing D_1 and
  D_3, the right-hand side is (35, f6, 24). The matrix is
  `[[01, 01, 01], [10, 04, 01], [1d, 10, 01]]` (`x = 2^4, 2^2, 2^0`; squares
  `4^4 = 1d`, `4^2 = 10`, `4^0 = 01`), and the solution is (de, be, 55).

## 10. Invariants

- A block's data and parity occupy exactly `tot` consecutive sectors of the
  raidz address space, starting at the DVA offset. The allocation is those
  sectors plus `nskip` skip sectors (4.4, 4.5).
- Every DVA asize on a raidz vdev is a multiple of `(p + 1) × S`.
- Every accessed column is at least one sector long. When `q = 0`, a block
  uses `r + p` columns.
- Parity columns are as long as the longest data column.
- The column-to-child assignment depends only on the DVA offset (and, for
  raidz1, bit 20 of it), never on the txg, for a never-expanded vdev.
- The data is in column order (4.4). A reader that reassembles the block row
  by row gets wrong data.
- Skip-sector contents are never relied upon.
- Each child is written only inside its data area. Labels and boot regions
  of the children are never touched by block I/O.

## 11. Examples

To be filled from golden reference pools (raidz1, raidz2 and raidz3 pools,
with hexdumps of one block's columns on each child and a parity check).

## 12. Open questions

| # | Question | Status |
|---|---|---|
| Q1 | Layout of blocks on a raidz vdev that has been expanded (logical width chosen by the block's birth txg, reflow state). Deferred to S31. M1 readers must refuse, or treat as unsupported, a raidz vdev with `raidz_expand_txgs` or `raidz_expanding`. | open (S31) |
| Q2 | Which birth txg (physical or logical) selects the logical width after expansion. Belongs to S31. | open (S31) |
| Q3 | Behaviour for a block pointer whose DVA asize is smaller than 4.7 gives (corruption): readers should reject the block rather than read outside its allocation. Confirm no valid pool has such blocks (gang headers aside). | answered (rev. 2): no valid pool has them; see 4.7, "DVA asize smaller than the layout's asize" |
| Q5 | When a raidz child is a `replacing` or `spare` vertex, which of its children supplies a column? | answered (rev. 2): see 2.1 |
| Q4 | Confirm the column-major data placement (4.4), the raidz1 swap (4.6) and the skip-sector positions (4.5) on golden pools with known contents. | open (M1 golden pools) |

## 13. Revision history

| Revision | Date | Change |
|---:|---|---|
| 1 | — | initial draft |
| 2 | 2026-12-01 | 2: missing `nparity` rule; new 2.1: children that are `replacing` or `spare` vertices; 4.7: DVA asize smaller than the layout's asize; open questions Q3 and Q5 answered |
