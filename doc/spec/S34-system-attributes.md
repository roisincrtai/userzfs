# S34 — System attributes and znodes

| | |
|---|---|
| Revision | 1 |
| Status | draft |
| Needed by | M7 |

## 1. Scope

Every file, directory, symbolic link, device node, FIFO and socket of a
filesystem (S33) keeps its POSIX attributes (mode, owner, size, times, link
count, ...) in the **bonus area** of its dnode (S10), optionally continued in
a **spill block**. Two encodings exist:

- **system attributes (SA)**, bonus type 44: a self-describing header names a
  **layout** (an ordered list of attribute numbers); attribute numbers are
  mapped to names, sizes and byte-swap rules by a per-filesystem
  **registry**. Used by ZPL version 5 (S33 4.1).
- **legacy znode**, bonus type 17: a fixed 264-byte structure. Used by ZPL
  versions 1 … 4 and kept by files created before an upgrade to 5.

This document covers the SA master node, registry and layouts objects; the SA
buffer format; layout selection and the bonus/spill split; every ZPL
attribute and its encoding; the legacy znode layout; the flags word; symbolic
link and SA extended-attribute storage; and how file data is stored (data
block size selection, holes, size).

Left to other documents:

- dnode fields, bonus area and spill pointer placement: S10; block pointers:
  S07;
- filesystem objects, master node and versions, creation and delete queue:
  S33;
- directories (entry encoding, names, lookup): S35;
- ACE formats and contents of the DACL attributes, FUID encoding of owner
  and group: S36;
- user/group/project accounting that reads some attributes: S37;
- extended-attribute naming and directories: S38;
- XDR nvlist encoding (SA extended attributes): S01.

## 2. Conventions

- Integers are unsigned unless stated. Bit 0 is the least significant bit.
- Offsets inside an SA buffer are relative to the start of the buffer (the
  bonus area, or the spill block's data).
- `round8(x)` = smallest multiple of 8 ≥ x; `round512(x)` likewise for 512.
- Times are pairs of 64-bit integers (2.1).
- "Reference writer": behaviour of the reference implementation that a writer
  must follow for compatibility.

### 2.1 Time encoding

A time attribute is 16 bytes: two 64-bit integers.

| Offset | Size | Meaning |
|---:|---:|---|
| 0 | 8 | seconds since 1970-01-01 00:00:00 UTC, a signed 64-bit value stored in two's complement |
| 8 | 8 | nanoseconds, 0 … 999 999 999 |

## 3. Structures

### 3.1 SA objects of a filesystem

| Object | Type | Found by | Contents |
|---|---|---|---|
| SA master node | 45 (ZAP) | master-node entry `SA_ATTRS` (S33) | entries `REGISTRY` and `LAYOUTS`, each a uint64 object number |
| SA registry | 46 (ZAP) | SA master node entry `REGISTRY` | one entry per registered attribute (3.2) |
| SA layouts | 47 (ZAP) | SA master node entry `LAYOUTS` | one entry per layout (3.3) |

All three are ZAPs without normalisation, bonus type 0, in 512-byte dnodes.
`REGISTRY` and `LAYOUTS` are absent until the first SA write that needs them
(5.4.1). Unknown entries in the SA master node are ignored and preserved.

### 3.2 Registry entries

| Name | Value |
|---|---|
| attribute name, for example `ZPL_MODE` | uint64 encoding of the attribute (below) |

Value encoding:

| Bits | Field | Meaning |
|---|---|---|
| 0–15 | attribute number | the number used in layouts; unique within the filesystem |
| 16–23 | byte-swap kind | 0 array of uint64, 1 array of uint32, 2 array of uint16, 3 bytes (no conversion), 4 ACL entries (S36) |
| 24–39 | length | the attribute's length in bytes; **0 = variable length** (the length is in each buffer header, 3.4) |
| 40–63 | — | zero |

Names are case-sensitive. The registry may hold attributes the reader does
not know (registered by other software); their length and byte-swap kind are
still given, so a reader can step over them and a writer preserves them.

### 3.3 Layout entries

| Name | Value |
|---|---|
| layout number in decimal, without leading zeros (`2`, `3`, …) | array of uint16 attribute numbers (integer length 2, count = number of attributes), in the order the attributes are stored |

- Since every value is an array of 16-bit integers, the layouts object is
  always a **fat ZAP** (S11 5.7 rule 1), and the integers are stored
  big-endian inside the array chunks (S11 2.2).
- Layout numbers 0 and 1 are **implicit** and never stored:
  - layout 0: the legacy znode (3.5), used only for bonus type 17;
  - layout 1: the empty layout (no attributes).
- Stored layout numbers start at 2. The header field holding a layout number
  is 10 bits wide, so layout numbers are 0 … 1023.
- A layout entry is never changed or removed once written.
- The same attribute list may appear under only one number (writers reuse an
  existing layout whose list is identical, 5.4.3).

### 3.4 SA buffer (bonus area or spill block, bonus type 44)

| Offset | Size | Type | Field | Meaning |
|---:|---:|---|---|---|
| 0 | 4 | uint32 | magic | `0x002F505A` |
| 4 | 2 | uint16 | layout info | bits 0–9: layout number; bits 10–15: header size H in units of 8 bytes |
| 6 | 2·V | uint16[V] | lengths | length in bytes of each variable-length attribute of the layout, in layout order (V = number of attributes in the layout whose registered length is 0) |
| 6 + 2·V | H − 6 − 2·V | — | padding | zero |
| H | … | — | attributes | the layout's attributes in order (3.4.1) |

Header size:

```
H = round8(6 + 2 · max(V, 1))      (so H = 8 for V ≤ 1, 16 for V = 2 … 5, 24 for V = 6 … 9, …)
```

The stored H must equal this value for the layout; a reader treats a mismatch
as corruption.

**Empty header.** If the first 8 bytes of an SA bonus area are all zero
(magic 0, layout info 0) the bonus holds no attributes (layout 1). The
reference writer does not leave such a bonus on disk for a ZPL object; a
reader accepts it.

#### 3.4.1 Attribute placement

Attributes follow the header in layout order. Each starts at an offset that
is a multiple of 8:

```
off(0)   = H
off(i+1) = round8(off(i) + len(i))
```

`len(i)` is the registered length, or, for a variable-length attribute, the
next unused entry of the lengths array. Bytes between attributes are padding.
Writers should write padding as zero; the reference writer does not always
clear it, so readers must ignore it.

The **used size** of a buffer is `off(n−1) + len(n−1)` for the last attribute
(H when the layout is empty).

### 3.5 Legacy znode (bonus type 17)

264 bytes at the start of the bonus area. Equivalent to layout 0, whose
attribute list is the 16 legacy attributes 0 … 15 of 3.6 in order, with no
SA header.

| Offset | Size | Field (attribute) | Meaning |
|---:|---:|---|---|
| 0 | 16 | atime (`ZPL_ATIME`) | 2.1 |
| 16 | 16 | mtime (`ZPL_MTIME`) | 2.1 |
| 32 | 16 | ctime (`ZPL_CTIME`) | 2.1 |
| 48 | 16 | crtime (`ZPL_CRTIME`) | 2.1 |
| 64 | 8 | gen (`ZPL_GEN`) | 4.3 |
| 72 | 8 | mode (`ZPL_MODE`) | 4.2 |
| 80 | 8 | size (`ZPL_SIZE`) | 4.3 |
| 88 | 8 | parent (`ZPL_PARENT`) | 4.3 |
| 96 | 8 | links (`ZPL_LINKS`) | 4.3 |
| 104 | 8 | xattr (`ZPL_XATTR`) | extended-attribute directory, 0 = none |
| 112 | 8 | rdev (`ZPL_RDEV`) | 5.10; 0 for non-devices |
| 120 | 8 | flags (`ZPL_FLAGS`) | 4.4 |
| 128 | 8 | uid (`ZPL_UID`) | 4.3 |
| 136 | 8 | gid (`ZPL_GID`) | 4.3 |
| 144 | 32 | pad (`ZPL_PAD`) | four uint64; the first was once reserved for an "extra attributes" object; all zero |
| 176 | 88 | ACL (`ZPL_ZNODE_ACL`) | embedded ACL header and entries (below; S36) |
| 264 | … | — | optional trailing data: symbolic-link target (5.5) or anti-virus scanstamp (4.4 bit 7) |

Embedded ACL (88 bytes at offset 176):

| Offset (in ACL) | Size | Field | Meaning |
|---:|---:|---|---|
| 0 | 8 | external object | object of type 33 or 18 holding the ACL when it does not fit; 0 = embedded |
| 8 | 4 | size | ACL bytes (ACL version 1); in version-0 ACLs this field is the entry count |
| 12 | 2 | version | 0 = V0 (old ACEs), 1 = FUID format (S36) |
| 14 | 2 | count | number of entries (version 1) |
| 16 | 72 | entries | up to 72 bytes of entries (six 12-byte V0 entries, or version-1 entries) |

**Byte order.** A legacy znode is converted by the dnode's byte-swap class
"znode" (S10 3.2): the 22 words at 0 … 175 as uint64; in the ACL, the
external object as uint64, size as uint32, version and count as uint16, and
the 72 entry bytes by the ACL rules of S36 for that version. Bytes from 264
on are not converted.

Bonus length of a legacy znode is 264, or 264 + n when n trailing bytes are
present (5.5, 4.4 bit 7). It never exceeds 320 (legacy files only use
512-byte dnodes, S10 2.2).

### 3.6 ZPL attributes

The ZPL attributes, with the values a writer registers. "Legacy number"
attributes have fixed numbers 0 … 15 in **every** filesystem (they are the
layout-0 list). The other numbers are assigned per filesystem at
registration (5.4.1); the "usual number" is what the reference writer assigns
in a filesystem whose registry it creates itself. **Readers must take every
number other than 0 … 15 from the registry, by name.**

| Name | Legacy number | Usual number | Length | Swap | Registry value (usual) | Meaning |
|---|---:|---:|---:|---:|---|---|
| `ZPL_ATIME` | 0 | | 16 | 0 | `0x10000000` | last access time |
| `ZPL_MTIME` | 1 | | 16 | 0 | `0x10000001` | last content modification |
| `ZPL_CTIME` | 2 | | 16 | 0 | `0x10000002` | last attribute change |
| `ZPL_CRTIME` | 3 | | 16 | 0 | `0x10000003` | creation (birth) time |
| `ZPL_GEN` | 4 | | 8 | 0 | `0x08000004` | generation (S33 5.6.2) |
| `ZPL_MODE` | 5 | | 8 | 0 | `0x08000005` | file type and permissions (4.2) |
| `ZPL_SIZE` | 6 | | 8 | 0 | `0x08000006` | size (4.3) |
| `ZPL_PARENT` | 7 | | 8 | 0 | `0x08000007` | parent object (4.3) |
| `ZPL_LINKS` | 8 | | 8 | 0 | `0x08000008` | link count (S33 5.6.8) |
| `ZPL_XATTR` | 9 | | 8 | 0 | `0x08000009` | extended-attribute directory object; absent or 0 = none (S38) |
| `ZPL_RDEV` | 10 | | 8 | 0 | `0x0800000A` | device number (5.10) |
| `ZPL_FLAGS` | 11 | | 8 | 0 | `0x0800000B` | flags word (4.4) |
| `ZPL_UID` | 12 | | 8 | 0 | `0x0800000C` | owner (4.3) |
| `ZPL_GID` | 13 | | 8 | 0 | `0x0800000D` | group (4.3) |
| `ZPL_PAD` | 14 | | 32 | 0 | `0x2000000E` | legacy padding; never in an SA layout written by current writers |
| `ZPL_ZNODE_ACL` | 15 | | 88 | 3 | `0x5803000F` | legacy embedded ACL (3.5); never in an SA layout |
| `ZPL_DACL_COUNT` | — | 16 | 8 | 0 | `0x08000010` | number of ACL entries (S36) |
| `ZPL_SYMLINK` | — | 17 | variable | 3 | `0x00030011` | symbolic-link target (5.5) |
| `ZPL_SCANSTAMP` | — | 18 | 32 | 3 | `0x20030012` | anti-virus scan stamp, regular files only |
| `ZPL_DACL_ACES` | — | 19 | variable | 4 | `0x00040013` | ACL entries (S36) |
| `ZPL_DXATTR` | — | 20 | variable | 3 | `0x00030014` | SA extended attributes, packed nvlist (5.6) |
| `ZPL_PROJID` | — | 21 | 8 | 0 | `0x08000015` | project ID (4.3) |
| `ZPL_SEQ` | — | 22 | 8 | 0 | `0x08000016` | change counter (below) |

Notes:

- The reference writer registers every attribute it knows at the first
  registration, in this table's order, so a new filesystem's registry
  normally has all 22 (or 23) entries even though most files use only 14.
- Filesystems whose registry was created by older software may number the
  non-legacy attributes differently (for example a registry created without
  `ZPL_DXATTR` or `ZPL_PROJID`, which are registered later with the next free
  numbers).
- `ZPL_SEQ` is written only by development versions of the reference
  implementation newer than release 2.4: a 64-bit counter incremented on each
  change to the file, appended to a file's layout on the first change after
  that software is used. It needs no feature flag. A reader may ignore it; a
  writer that does not maintain it must preserve it unchanged (Q5).
- Legacy numbers 14 and 15 appear only in layout 0.

## 4. Constants and enumerations

### 4.1 Constants

| Name | Value |
|---|---|
| SA magic | `0x002F505A` |
| legacy layout | 0 |
| empty layout | 1 |
| first stored layout number | 2 |
| largest layout number | 1023 |
| largest attribute length | 65535 (16-bit length fields) |
| largest attribute set of one object (bonus + spill) | 131072 bytes of attribute data |
| legacy znode size | 264 (0x108) |
| legacy bonus maximum | 320 |
| spill block size | multiple of 512, 512 … 131072 |
| SA bonus space `F` of a dnode of size Z | `Z − 192` (nblkptr 1; includes the 128 bytes the spill pointer takes when present) |
| SA extended attributes: largest single value | 32768 bytes |
| SA extended attributes: largest packed nvlist before an addition | 65536 bytes |

### 4.2 Mode

`ZPL_MODE` holds a POSIX mode in its low 16 bits; bits 16–63 are zero.

| Bits (octal mask) | Meaning |
|---|---|
| 0170000 | file type: 0010000 FIFO, 0020000 character device, 0040000 directory, 0060000 block device, 0100000 regular file, 0120000 symbolic link, 0140000 socket |
| 04000 | set-user-ID |
| 02000 | set-group-ID |
| 01000 | sticky |
| 0777 | permissions (owner, group, other) |

The object type must agree with the file type: directories are type 20,
everything else type 19.

### 4.3 Other scalar attributes

| Attribute | Meaning and values |
|---|---|
| `ZPL_SIZE` | regular file: length in bytes; directory: 2 + number of entries (S35 5.7); symbolic link: target length; device, FIFO, socket: 0 |
| `ZPL_GEN` | txg of creation, ≥ 1 (S33 5.6.2) |
| `ZPL_PARENT` | object number of the directory that most recently received a link to this object (S33 5.6.4); for the root and shares directories, their own number; for an extended-attribute directory, the file it belongs to; for a file inside an extended-attribute directory, that directory |
| `ZPL_LINKS` | S33 5.6.8 |
| `ZPL_UID`, `ZPL_GID` | values < 2³² are plain POSIX IDs; larger values are FUIDs (domain index in bits 32–63, relative ID in bits 0–31; S36). FUIDs appear only when the filesystem uses FUIDs (S33 4.1) |
| `ZPL_PROJID` | project ID, default 0; present (SA only) exactly when flag bit 47 is set |
| `ZPL_XATTR` | object number of the hidden extended-attribute directory (type 20), or 0 / absent |
| `ZPL_SCANSTAMP` | 32 opaque bytes |

### 4.4 Flags word (`ZPL_FLAGS`)

The low half holds internal state; the high half holds the file attributes
that SMB and the `chattr`-style interfaces show. Bits not listed are
reserved: writers write 0 and preserve unknown set bits.

| Bit | Value | Name | Meaning |
|---:|---|---|---|
| 0 | `0x1` | xattr | the object is an extended attribute or an extended-attribute directory (S38) |
| 1 | `0x2` | inherit_ace | the directory's ACL has inheritable entries (hint for creation, S36) |
| 2 | `0x4` | acl_trivial | the ACL is exactly equivalent to the mode bits (hint) |
| 3 | `0x8` | acl_obj_ace | the ACL contains object-type entries (S36) |
| 4 | `0x10` | acl_protected | the ACL is protected from inheritance (SMB) |
| 5 | `0x20` | acl_defaulted | the ACL was defaulted (SMB) |
| 6 | `0x40` | acl_auto_inherit | the ACL takes part in automatic inheritance (SMB/NFSv4) |
| 7 | `0x80` | bonus_scanstamp | legacy znodes only: a 32-byte scan stamp follows the znode at bonus offset 264 |
| 8 | `0x100` | no_execs_denied | hint: execute permission is granted to owner, group and everyone and no ACL entry denies execute |
| 32 | `0x1_0000_0000` | readonly | DOS read-only |
| 33 | `0x2_0000_0000` | hidden | DOS hidden |
| 34 | `0x4_0000_0000` | system | DOS system |
| 35 | `0x8_0000_0000` | archive | DOS archive: set on every change when FUIDs are in use (5.9) |
| 36 | `0x10_0000_0000` | immutable | no change to data or attributes, no removal or rename |
| 37 | `0x20_0000_0000` | nounlink | no removal or rename |
| 38 | `0x40_0000_0000` | appendonly | data may only be appended |
| 39 | `0x80_0000_0000` | nodump | excluded from backups |
| 40 | `0x100_0000_0000` | opaque | opaque directory (union mounts) |
| 41 | `0x200_0000_0000` | av_quarantined | quarantined by an anti-virus scanner; access refused |
| 42 | `0x400_0000_0000` | av_modified | modified since the last anti-virus scan: set on creation, content change and rename when FUIDs are in use (5.9) |
| 43 | `0x800_0000_0000` | reparse | SMB reparse point |
| 44 | `0x1000_0000_0000` | offline | SMB offline |
| 45 | `0x2000_0000_0000` | sparse | SMB sparse marker; cleared when the file is truncated to 0. It does not describe the block tree: holes exist with or without it |
| 46 | `0x4000_0000_0000` | projinherit | new children inherit this directory's project ID (5.4.2) |
| 47 | `0x8000_0000_0000` | projid | the object has a `ZPL_PROJID` attribute |

Bits 32–46 are only set when the filesystem version is ≥ 3. Bit 47 is only
set on SA objects.

## 5. Algorithms

### 5.1 Building the attribute table (reader)

1. If `REGISTRY` exists in the SA master node: read every entry; the
   attribute number is bits 0–15 of the value, the length bits 24–39, the
   byte-swap kind bits 16–23. Two entries with the same number are
   corruption. An empty registry (0 entries) is corruption.
2. Numbers 0 … 15 that are not in the registry take the legacy definitions
   of 3.6 (names `ZPL_ATIME` … `ZPL_ZNODE_ACL`).
3. Find the ZPL attributes by name. A ZPL attribute missing from the
   registry is simply not present in any object of this filesystem.
4. If `LAYOUTS` exists: read every entry; the name is the decimal layout
   number, the value its attribute list. An empty layouts object is
   corruption. Every attribute number in a layout must be known (step 1 or
   2).
5. Add layout 0 (the 16 legacy attributes) and layout 1 (empty).

### 5.2 Reading an object's attributes

1. Read the dnode (S10). Bonus type 17 → the bonus is a legacy znode (3.5,
   layout 0). Bonus type 44 → SA (continue). Any other bonus type for a ZPL
   object is corruption. A legacy bonus shorter than 264 bytes is
   corruption.
2. SA bonus: read the header (3.4). If magic is the byte-swapped value, the
   buffer is in the other byte order (5.3). If magic is 0 and layout info is
   0, the layout is 1 (empty). Otherwise magic must equal `0x002F505A`.
3. Look up the layout; check H (3.4). Walk the attributes (3.4.1). Each must
   end within the bonus length.
4. If dnode flag bit 2 is set (S10 2.3), read the spill block (a single
   level-0 block of type 44). It has its own SA header and layout, decoded the
   same way, independently of the bonus. An attribute is in the bonus or in
   the spill, never both.
5. Attributes required for every ZPL object: `ZPL_MODE`, `ZPL_GEN` (≠ 0),
   `ZPL_SIZE`, `ZPL_LINKS`, `ZPL_FLAGS`, `ZPL_PARENT`, `ZPL_UID`, `ZPL_GID`,
   `ZPL_ATIME`, `ZPL_MTIME`, `ZPL_CTIME`, `ZPL_CRTIME`; and `ZPL_PROJID` when
   flag bit 47 is set. The reference reader refuses an object lacking any of
   them.

### 5.3 Byte order

- The SA bonus is **not** converted by the generic dnode-block conversion:
  type 44 has byte-swap class "bytes" (S10 3.4). The same holds for the
  spill block. The SA header's magic tells the order.
- To convert an SA buffer: the layout info and every lengths entry as
  uint16 (the header holds `(H − 6) / 2` such entries, padding included);
  then each attribute by its registered byte-swap kind: arrays of 8-, 4- or
  2-byte integers element by element, bytes unchanged, ACL entries by S36.
- Legacy znodes: 3.5.

### 5.4 Writing attributes

#### 5.4.1 Registration and layout objects

- Before the first SA write in a filesystem whose registry lacks some
  attribute the writer uses, the writer creates the registry if absent
  (micro ZAP, type 46; entry `REGISTRY` in the SA master node) and adds an
  entry for **every** attribute in its table that is not registered yet.
- New numbers: the legacy names always get 0 … 15. Every other unregistered
  attribute gets the next number after the highest in use: when the
  registry is absent, 16, 17, … in table order (3.6); otherwise the current
  registry entry count, then count + 1, …. (Registry entries count includes
  the legacy names once registered.)
- When an object needs a layout that does not exist, the writer creates the
  layouts object if absent (type 47, entry `LAYOUTS`; it becomes a fat ZAP
  on its first entry) and adds the layout under the next number: the number
  of layouts known including 0 and 1, so 2, 3, 4, ….
- In the txg that creates a filesystem, the first SA write (the root
  directory) creates the registry and then the layouts object (S33 5.2).

#### 5.4.2 Attribute set and order of a new object

A writer creating an SA object stores, in this order:

| # | Attribute | Offset after header | Present |
|---:|---|---:|---|
| 1 | `ZPL_MODE` | 0 | always |
| 2 | `ZPL_SIZE` | 8 | always |
| 3 | `ZPL_GEN` | 16 | always |
| 4 | `ZPL_UID` | 24 | always |
| 5 | `ZPL_GID` | 32 | always |
| 6 | `ZPL_PARENT` | 40 | always |
| 7 | `ZPL_FLAGS` | 48 | always |
| 8 | `ZPL_ATIME` | 56 | always |
| 9 | `ZPL_MTIME` | 72 | always |
| 10 | `ZPL_CTIME` | 88 | always |
| 11 | `ZPL_CRTIME` | 104 | always |
| 12 | `ZPL_LINKS` | 120 | always |
| 13 | `ZPL_PROJID` | 128 | when project accounting is enabled for the object set (feature `project_quota` enabled and a V3 root, S09); the object then also gets flag bit 47 |
| 14 | `ZPL_RDEV` | — | block and character devices only |
| 15 | `ZPL_DACL_COUNT` | — | always (SA objects always use the version-1 ACL format) |
| 16 | `ZPL_DACL_ACES` | — | always |

**Fixed offsets are part of the format.** Space and object accounting of the
reference implementation reads `ZPL_UID`, `ZPL_GID`, `ZPL_GEN`, `ZPL_FLAGS`
and, when flag bit 47 is set, `ZPL_PROJID` at the fixed offsets above
(relative to the end of the SA header of the **bonus**), without consulting
the layout. Therefore every SA object a writer produces must have attributes
1–12 as the first twelve attributes of its bonus layout, in this order, and
`ZPL_PROJID` as the 13th whenever flag bit 47 is set.

Values at creation:

| Attribute | Value |
|---|---|
| mode | requested mode (with set-group-ID inherited by new directories from a set-group-ID parent), after ACL computation (S36) |
| size, links, parent, gen, times | S33 5.6.3 |
| uid, gid | the creator's, or the inherited group per set-group-ID rules (S36) |
| flags | `archive` and `av_modified` when FUIDs are in use (S33 4.1), else 0; `xattr` when the parent is an extended-attribute directory or the object is one; `projid` per row 13; `projinherit` for a regular file or directory whose parent has `projinherit`; the ACL hints `acl_trivial`, `inherit_ace`, `acl_auto_inherit`, `acl_defaulted`, `acl_protected` produced by the ACL computation, and `no_execs_denied` per 4.4 (S36) |
| projid | the parent's project ID when the parent has `projinherit`, else 0 |
| rdev | 5.10 |
| DACL count / entries | the computed ACL (S36) |

#### 5.4.3 Changing attributes of an existing object

- **Same length** (every fixed-length attribute; a variable one whose new
  length equals the old): overwrite in place.
- **Adding** an attribute: append it at the end of the object's attribute
  list (after the spill's attributes if a spill exists); rebuild the buffers
  with the existing attributes in their existing order (5.4.4).
- **Removing** an attribute: drop it from the list, keep the order of the
  rest, rebuild.
- **Changing the length** of a variable attribute: keep its position,
  rebuild.
- A rebuild uses an existing layout number when one has the identical list;
  otherwise it registers a new layout.
- A writer must not reorder attributes, except in the following canonical
  rewrite: **adding a project ID** to an object without one rewrites the whole
  set in the order MODE, SIZE, GEN, UID, GID, PARENT, FLAGS, ATIME, MTIME,
  CTIME, CRTIME, LINKS, PROJID, then RDEV (devices), DACL_COUNT and DACL_ACES,
  XATTR (if non-zero), SCANSTAMP, DXATTR, and any other attributes present,
  and sets flag bit 47. (The reference writer's version of this rewrite omits
  attributes other than those listed; libuserzfs must carry all of them, Q4.)
- Typical additions: `ZPL_SYMLINK` right after creation (symlinks),
  `ZPL_XATTR` when an extended-attribute directory is created, `ZPL_DXATTR`
  on the first SA extended attribute, `ZPL_SCANSTAMP`, `ZPL_SEQ`. Typical
  removal: `ZPL_XATTR` when the extended-attribute directory is destroyed
  with the file still linked.

#### 5.4.4 Bonus size and spill decision

Inputs: the ordered attribute list `a(0) … a(n−1)` with lengths `len(i)`;
the dnode size Z; `F = Z − 192`. Let `end(i)` be the end offset of `a(i)` in
a buffer whose data starts at 0 (3.4.1 without H): `start(0) = 0`,
`end(i) = start(i) + len(i)`, `start(i+1) = round8(end(i))`. Let `H(i)` be
the header size if the bonus held `a(0) … a(i)` (3.4, counting their
variable-length attributes).

1. **No spill** if `H(n−1) + end(n−1) ≤ F`. The bonus holds every attribute;
   bonus length = `H(n−1) + end(n−1)`; any existing spill block is removed
   (spill pointer cleared, dnode flag bit 2 cleared).
2. Otherwise **spill**. The split index `s` is the smallest `i` with
   `H(i) + end(i) > F − 128` (the attribute that would overlap the spill
   pointer). The reference writer also places the split at a second or later
   variable-length attribute `a(i)` for which `6 + 2·v(i) + end(i) ≥ F`
   (`v(i)` = number of variable-length attributes among `a(0) … a(i)`, header
   not rounded), if that comes first.
   - The bonus holds `a(0) … a(s−1)` with its own layout; the reference
     writer sets the bonus length to `F − 128` (the whole space before the
     spill pointer), not to the used size.
   - The spill block holds `a(s) … a(n−1)` with its own header and layout.
     Its size is `max(current spill size, round512(H_spill + used))`, at
     least 512; it never shrinks while it exists. If `H_spill + used`
     exceeds 131072, the change is refused (too many attribute bytes).
3. With the canonical order of 5.4.2 the first twelve attributes (and
   PROJID) always stay in the bonus: they end at offset 128 (136 with
   PROJID) after a header of at most 16 bytes in practice, below `F − 128`
   for every dnode size (`F − 128` = 192 for 512-byte dnodes).

The split rule only affects writers. Readers accept any split in which the
bonus content ends at or before `F − 128` whenever a spill pointer is
present.

### 5.5 Symbolic-link targets

The target is stored without a terminating NUL; `ZPL_SIZE` is its length.
The ZPL refuses targets longer than the platform's path limit (the reference
writer accepts up to 4096 bytes on Linux and FreeBSD).

| Encoding | Where the target is |
|---|---|
| SA | the `ZPL_SYMLINK` attribute (length = target length). It is appended after the creation set (5.4.2), so a symlink's layout ends with `ZPL_SYMLINK`; long targets move to the spill block by 5.4.4 |
| legacy, `264 + length ≤ 320` | the bonus, at offset 264; bonus length = 264 + length |
| legacy, longer | data block 0 of the object (type 19); the object's data block size is grown to `round512(length)` |

Reader rule for legacy symlinks: if `size + 264 ≤` bonus length, the target
is at bonus offset 264; otherwise it is the first `size` bytes of block 0.
Legacy symlinks are never converted to SA (5.7).

### 5.6 SA extended attributes (`ZPL_DXATTR`)

- The value is an nvlist with unique names, packed in XDR encoding (S01).
- Each pair is one extended attribute: the pair's name is the attribute name
  as stored (naming conventions per platform in S38) and its value is a byte
  array (nvlist data type "byte array") holding the attribute's value.
- The reference writer refuses a value larger than 32768 bytes, and refuses
  an addition when the packed nvlist is already larger than 65536 bytes. The
  attribute itself cannot exceed 65535 bytes (4.1). Larger attributes are
  stored in the extended-attribute directory instead (S38).
- Removing the last pair may leave an attribute holding an empty nvlist; an
  absent attribute and an empty nvlist both mean "no SA extended attributes".
- Every change rewrites the whole attribute and updates `ctime`.

### 5.7 Legacy to SA conversion

In a filesystem at version 5 (S33 5.3) the reference writer converts a legacy
object when it next rewrites the object's attributes:

1. Read every legacy field; read the ACL (embedded or external) and convert a
   version-0 ACL to version 1 (S36).
2. Change the dnode's bonus type to 44 and write the attribute set of 5.4.2
   with the legacy values (PROJID only when project accounting is enabled;
   RDEV only for devices), followed by `ZPL_XATTR` when non-zero and
   `ZPL_SCANSTAMP` when flag bit 7 was set (bit 7 is then cleared).
3. Free the external ACL object, if any.

Symbolic links are skipped. All of it happens in the txg of the triggering
change. Readers must handle legacy and SA objects mixed in one filesystem.

### 5.8 File data storage

A regular file's data is the data of its object (type 19), read through the
block tree (S10). Let `B` be the object's data block size, `Z` its
`ZPL_SIZE`, and `R` the dataset's `recordsize` at the time of the write (S20;
at most 131072 without `large_blocks`).

**At creation** B = 512, max block id 0, 1 level, no blocks.

**Growth of the block size.** Only while the file has at most one block,
that is while `Z ≤ B`. When a write or an extension makes the end of file
`E > B` and either B is not a power of two or `B < R`, the writer changes B
in the same txg, before writing the data:

```
cap = 2^(⌊log₂ B⌋ + 1)    if B > R and B is not a power of two
cap = R                   otherwise
B'  = max(B, min(cap, round512(E)))
```

- Once `Z > B`, B never changes again, whatever later happens to `R`.
- If B is a power of two and `B ≥ R`, B does not change.
- Truncation never reduces B.
- B is a multiple of 512. B can be a non-power of two only while the file has
  a single block (S10 4.2): for example a file written once with 1500 bytes
  has B = 1536.
- B > 131072 requires `large_blocks` (S20).

**Blocks.** Every level-0 block has logical size B (S10 4.2), including the
last one; there are no partial tail blocks or fragments. Data beyond Z in the
last block reads as zero: a writer keeps it zero (truncation clears the part
of the last block beyond the new size).

**Holes.** A range never written, or freed (truncation, hole punching), is a
hole (S07, S10 4.4) and reads as zeros. Holes need no flag; the `sparse` flag
(4.4) is unrelated.

**Size.** Readers return at most Z bytes; blocks beyond Z are not part of the
file (they can exist briefly, for example before a truncation's frees have
synced). Max block id (S10) is not the file size.

**Worked example** (`R` = 131072):

| Step | Z after | B after | Blocks |
|---|---:|---:|---|
| create | 0 | 512 | none |
| write 100 bytes at 0 | 100 | 512 (E ≤ B) | block 0 (512 bytes) |
| append to 1000 bytes | 1000 | 1024 (= round512(1000)) | block 0 |
| append to 200000 bytes | 200000 | 131072 (cap R) | blocks 0, 1 |
| set `recordsize` to 1 MiB, append | — | 131072 (Z > B: fixed) | blocks 0 … |

A 6144-byte single-block file whose dataset later gets `R` = 4096: the next
extension past 6144 grows B to 8192 (next power of two), not to 4096.

Directories store a ZAP (S11, S35); their block size follows S11. Symlinks
store data only in the legacy long-target case (5.5).

### 5.9 Timestamp and flag updates

What the reference writer changes in the same txg as each operation (S33
5.6, S35 5.8):

| Operation | Object | Directory (each affected) |
|---|---|---|
| create (any type) | all four times = now (atime/mtime may be supplied) | mtime, ctime |
| write, extend, truncate | mtime, ctime | — |
| attribute change (chmod, chown, utimes, flags, xattr, ACL) | ctime | — |
| hard link | ctime; parent = target directory | mtime, ctime |
| unlink, rmdir | ctime (skipped when the count reaches 0) | mtime, ctime |
| rename | ctime; parent = target directory; flag `av_modified` | mtime, ctime of source and target |
| read, readdir | atime, when the `atime`/`relatime` properties call for it (S20); may be written in a later txg | — |

Whenever `mtime` is set and FUIDs are in use, the writer also sets `archive`
and `av_modified`; whenever only `ctime` is set and FUIDs are in use, it sets
`archive`.

### 5.10 Device numbers (`ZPL_RDEV`)

Present for block and character devices (always present, 0 for others, in
legacy znodes). The encoding is platform-dependent in the reference
implementation:

| Writer | Stored value |
|---|---|
| illumos, FreeBSD | major in bits 32–63, minor in bits 0–31 |
| Linux | the Linux kernel's internal device number: major in bits 20–31, minor in bits 0–19; bits 32–63 zero |

A reader can tell the two apart only heuristically (Q3). Whiteouts created
by Linux renames are character devices with device number 0.

## 6. Invariants

- Every allocated object of type 19 or 20 in a filesystem has bonus type 44
  or 17. Bonus type 44 only when the filesystem's version is ≥ 5 and pool
  version ≥ 24.
- SA bonus: magic `0x002F505A` (or byte-swapped), layout number known,
  H consistent with the layout, attributes within the bonus length.
- The first twelve attributes of every SA bonus layout of a ZPL object are
  MODE, SIZE, GEN, UID, GID, PARENT, FLAGS, ATIME, MTIME, CTIME, CRTIME,
  LINKS; if flag bit 47 is set, the 13th is PROJID.
- An attribute appears at most once in the union of an object's bonus and
  spill layouts.
- With dnode flag bit 2 set, the bonus content ends at or before
  `F − 128`.
- Spill block: type 44, level 0, lsize a multiple of 512 between 512 and
  131072.
- Variable-length attributes appear in no legacy layout. Layout 0 is only
  used with bonus type 17.
- `ZPL_GEN` ≥ 1; time nanoseconds < 10⁹.
- Data block size changes only while `Z ≤ B` and the object has no block
  beyond block 0.
- Mode file type matches object type (4.2); `ZPL_SIZE` of a directory =
  2 + its ZAP entry count, unless the directory was written by software that
  does not maintain it (S35 5.7).

## 7. Examples

### 7.1 Root directory bonus (worked from the definitions)

New filesystem of S33 7.1 (512-byte dnodes, no project accounting), root
object 4 created in txg 0x10 (illustrative), uid 0, gid 0. Layout 2 =
`[5, 6, 4, 12, 13, 7, 11, 0, 1, 2, 3, 8, 16, 19]` (MODE, SIZE, GEN, UID,
GID, PARENT, FLAGS, ATIME, MTIME, CTIME, CRTIME, LINKS, DACL_COUNT,
DACL_ACES); one variable-length attribute (DACL_ACES, 24 bytes: three 8-byte
entries, S36), so H = 8.

| Bonus offset | Bytes (little-endian) | Meaning |
|---:|---|---|
| 0 | `5A 50 2F 00` | magic |
| 4 | `02 04` | layout info 0x0402: layout 2, H = 1 × 8 |
| 6 | `18 00` | length of DACL_ACES = 24 |
| 8 | `ED 41 00 00 00 00 00 00` | mode 040755 |
| 16 | `02 00 …` | size 2 |
| 24 | `10 00 …` | gen 0x10 |
| 32 | `00 …` | uid 0 |
| 40 | `00 …` | gid 0 |
| 48 | `04 00 …` | parent 4 (itself) |
| 56 | `44 01 00 00 08 04 00 00` | flags 0x0000_0408_0000_0144: av_modified, archive, no_execs_denied, acl_auto_inherit, acl_trivial |
| 64 | 16 bytes | atime |
| 80 | 16 bytes | mtime |
| 96 | 16 bytes | ctime |
| 112 | 16 bytes | crtime |
| 128 | `02 00 …` | links 2 |
| 136 | `03 00 …` | DACL_COUNT 3 |
| 144 | 24 bytes | DACL_ACES (S36) |

Bonus length 168 = 8 + 160; the dnode has type 20, bonus type 44, nblkptr 1,
data block size 512 (S10 4.9 example 1 shows a file dnode of the same bonus
length). With project accounting enabled, the layout gains 21 after 8,
flags gain bit 47 (`0x0000_8408_0000_0144`), PROJID 0 sits at offset 136, and
the bonus length is 176.

### 7.2 Registry and layouts of a new filesystem

Registry (object 5): the 22 names of 3.6 up to `ZPL_PROJID` (23 with
`ZPL_SEQ`), values as in the "registry value" column. Layouts (object 6, fat
ZAP): entry `2` → the list of 7.1. A regular file created next (mode 0644)
uses the same layout 2; a symlink adds layout 3 = layout 2 + `17`
(SYMLINK, so H = 16 with two variable lengths); a character device adds
`[5, 6, 4, 12, 13, 7, 11, 0, 1, 2, 3, 8, 10, 16, 19]`.

### 7.3 Spill (worked)

512-byte dnode (F = 320), layout 2 attributes (end 160 incl. DACL of 24
bytes) plus `ZPL_DXATTR` of 200 bytes appended: H(n−1) = 16, end = 360,
376 > 320 → spill. Split: DACL_ACES ends at 160, 160 + 8 ≤ 192; DXATTR ends
at 360 > 192 → s = DXATTR. Bonus: layout 2, H = 8, bonus length 192. Spill
block: its own layout `[20]`, H = 8, 200 bytes → 512-byte spill block.

### 7.4 Golden pools

To be filled from golden reference pools: annotated bonus areas of a file,
directory, symlink (short and spilled), device, a file with SA xattrs and a
spill block, a legacy znode with embedded and external ACL, and the registry
and layouts ZAPs; each with the pool image and offset.

## 8. Open questions

| # | Question | Status |
|---|---|---|
| Q1 | Exact split rule of 5.4.4 for unusual attribute lists (several variable-length attributes near the boundary): confirm against golden pools; readers are unaffected. | open |
| Q2 | What does the reference implementation do when more than 1022 distinct layouts would be needed in one filesystem (10-bit field)? libuserzfs should refuse the change (or reuse a canonical order) rather than overflow. | open |
| Q3 | `ZPL_RDEV` encoding differs between Linux and illumos/FreeBSD writers (5.10). Which encoding should libuserzfs write (macOS uses a 32-bit dev_t with major in bits 24–31), and how should it present foreign values? | open (design) |
| Q4 | The reference "add project ID" rewrite (5.4.3) lists only the attributes it knows; on a symlink or a file with `ZPL_SEQ` it would drop `ZPL_SYMLINK`/`ZPL_SEQ`. Confirm, and keep libuserzfs carrying all attributes. | open |
| Q5 | `ZPL_SEQ` exists only in development versions after 2.4. Should libuserzfs maintain it (increment on every change) once it appears in a release? Its semantics may still change upstream. | open |
| Q6 | Are there legacy znodes with bonus length > 264 that carry both a scanstamp and a symlink target? (The two uses of offset 264 are exclusive by file type: scanstamps are for regular files.) | open |
| Q7 | Padding bytes between SA attributes may be non-zero in pools written by the reference writer. Confirm on golden pools; readers already ignore them. | open |

## 9. Revision history

| Revision | Date | Change |
|---:|---|---|
| 1 | 2026-12-01 | initial draft |
