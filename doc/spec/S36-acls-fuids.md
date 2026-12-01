# S36 — ACLs and FUIDs

| | |
|---|---|
| Revision | 1 |
| Status | draft |
| Needed by | M7 |

## 1. Scope

Every ZPL object (file, directory, symbolic link, device node, extended
attribute file or directory) carries an **access control list** (ACL) in the
NFSv4 style: an ordered list of **access control entries** (ACEs). User and
group identities in ACEs and in the owner/group attributes are 64-bit
**FUIDs** (file-system unique identifiers), which can name a POSIX id or a
Windows-style SID through a per-filesystem **FUID table**.

This document covers:

- the two on-disk ACE formats (old fixed-size and FUID-based, with object
  ACEs), every ACE type, flag and access-mask bit;
- where an ACL is stored: SA attributes `ZPL_DACL_COUNT`/`ZPL_DACL_ACES`, the
  legacy ACL record embedded in a legacy znode, and the external ACL object;
- the ACL-related object flags (`pflags`);
- the effect of `aclmode`, `aclinherit` and `acltype`;
- the ACL built from a mode (the trivial ACL), the mode derived from an ACL,
  inheritance at creation, the chmod rules;
- the access-check rules a filesystem implementation must apply to behave
  like the reference;
- POSIX ACL storage for `acltype=posix` (Linux);
- FUID encoding, the FUID table object, and how SMB SIDs map to FUIDs.

Left to other documents:

- the master node entry that names the FUID table (`FUID`) and the
  filesystem version: S33;
- the SA registry, layouts, `ZPL_FLAGS`, `ZPL_UID`, `ZPL_GID`, `ZPL_MODE` and
  the legacy znode layout: S34;
- extended attributes, which hold POSIX ACLs on Linux: S38;
- ACL-carrying intent-log records (`TX_ACL`, `TX_CREATE_ACL`, ...): S17;
- user/group quota keys that use FUIDs: S37;
- property encodings of `aclmode`, `aclinherit`, `acltype`: S20.

Conventions: bit 0 is the least significant bit. "Mode" is the POSIX mode
word (`ZPL_MODE`, S34): permission bits `0o7777` and the file-type bits
`0o170000`. Masks are written in hexadecimal.

## 2. Structures

### 2.1 FUID-format ACE (ACL version 1)

The current format. ACEs are packed back to back without padding; each
ACE's size depends on its type and flags (4.1). All integers are in the byte
order of the containing block or SA (2.5).

**Header (all ACEs), 8 bytes:**

| Offset | Size | Type | Field | Meaning |
|---:|---:|---|---|---|
| 0 | 2 | uint16 | type | ACE type (3.1) |
| 2 | 2 | uint16 | flags | inheritance, audit and "who" flags (3.2) |
| 4 | 4 | uint32 | mask | access mask (3.3) |

**Abstract ACE** — header only (8 bytes). Used for `owner@`, `group@` and
`everyone@` entries of type 0 (allow) or 1 (deny). There is no "who" field;
the entry applies to the file's owner, owning group, or everyone.

**Standard ACE** — 16 bytes:

| Offset | Size | Type | Field | Meaning |
|---:|---:|---|---|---|
| 0 | 8 | header | header | as above |
| 8 | 8 | uint64 | who | FUID of the user or group (5.1) |

**Object ACE** — 48 bytes, only for types 5–8:

| Offset | Size | Type | Field | Meaning |
|---:|---:|---|---|---|
| 0 | 16 | standard ACE | | header and who |
| 16 | 16 | byte[16] | object type | GUID, opaque bytes, never byte-swapped |
| 32 | 16 | byte[16] | inherited object type | GUID, opaque bytes, never byte-swapped |

Object ACEs come only from SMB clients (Windows directory-service style
ACEs). The two GUIDs are copied unchanged on inheritance.

### 2.2 Old-format ACE (ACL version 0)

Used by filesystems with ZPL version 1 or 2 (S33) and in some intent-log
records (S17). Fixed 12 bytes; note the field order differs from 2.1.

| Offset | Size | Type | Field | Meaning |
|---:|---:|---|---|---|
| 0 | 4 | uint32 | who | POSIX uid or gid (meaningless for `owner@`/`group@`/`everyone@`) |
| 4 | 4 | uint32 | mask | access mask (3.3) |
| 8 | 2 | uint16 | flags | flags (3.2) |
| 10 | 2 | uint16 | type | ACE type (3.1) |

Old-format ACLs have no object ACEs.

The same 12-byte layout is the **interface ACE** used inside intent-log
records, with a 44-byte object variant (12-byte ACE followed by the two
16-byte GUIDs) (S17).

### 2.3 Legacy ACL record (in a legacy znode)

Objects whose bonus type is 17 (legacy znode, S34) keep an 88-byte ACL
record at znode offset 176 (SA attribute `ZPL_ZNODE_ACL` in the legacy
layout).

| Offset | Size | Type | Field | Meaning |
|---:|---:|---|---|---|
| 0 | 8 | uint64 | external object | object number of the external ACL object (2.4); 0 = ACEs are embedded below |
| 8 | 4 | uint32 | size / count | version 1: total ACE bytes; version 0: number of ACEs |
| 12 | 2 | uint16 | version | 0 (old format, 2.2) or 1 (FUID format, 2.1) |
| 14 | 2 | uint16 | count / size | version 1: number of ACEs; version 0: the reference writes the total byte count here; readers ignore it |
| 16 | 72 | byte[72] | embedded ACEs | the ACE bytes when external object = 0; unused bytes zero |

Rules:

- ACE bytes (version 1) or 12 × count (version 0) ≤ 72: embedded, external
  object = 0.
- Larger: stored in an external ACL object; the embedded area is not used.
- Byte order: the record is byte-swapped as uint64, uint32, uint16, uint16
  followed by the embedded ACEs swapped per their version (2.5).

### 2.4 External ACL object

| Version | Object type | Bonus type | Bonus length | Data |
|---|---|---|---|---|
| 1 | 33 (ZFS ACL, byteswap class `acl`) | 34 (ZFS SYSACL) | 320 | FUID-format ACEs at offset 0, total length = size field of 2.3 |
| 0 | 18 (ZFS V0 ACL, byteswap class `oldacl`) | 0 | 0 | old-format ACEs at offset 0, 12 × count bytes |

- The object has a single data block whose size the reference sets to the
  ACL byte count (rounded up by the block-size rules of S10).
- The bonus of a version-1 object is unused (zero).
- An external object exists only for legacy-znode objects. SA-based objects
  never have one.

### 2.5 SA storage (ZPL version ≥ 5 objects, bonus type 44)

| SA attribute (S34) | Length | Byteswap class | Contents |
|---|---|---|---|
| `ZPL_DACL_COUNT` | 8 | uint64 | number of ACEs |
| `ZPL_DACL_ACES` | variable (= total ACE bytes) | `ACL` | FUID-format ACEs (2.1), packed |

- SA-based objects always use the FUID format.
- Both attributes are present on every SA-based ZPL object created by the
  reference. An object without them (written by some third-party
  implementations, e.g. an early macOS implementation) has no ACL
  information: the reference still allows chown/chgrp on it and can check
  access only through the mode (trivial-flag path, 4.10); reading its ACL
  fails (Q1).
- An empty ACL (count 0, length 0) is legal on disk but the reference never
  writes one; chmod and creation always produce at least the three
  owner/group/everyone allow entries (4.4).

**Byte-swapping FUID-format ACEs.** Walk the ACEs from the start; for each,
swap `type` and `flags` (16-bit) and `mask` (32-bit); determine the kind from
the swapped flags; if it is not `owner@`/`group@`/`everyone@`, swap `who`
(64-bit); advance by the ACE size; GUIDs are never swapped. Note that the
reference's swap routine treats every `owner@`/`group@`/`everyone@` ACE as
8 bytes regardless of type, while the size rule of 4.1 gives 16 bytes to such
ACEs of types other than 0 and 1. Writers must therefore not create
`owner@`/`group@`/`everyone@` ACEs of types 2–16 (Q3).

## 3. Constants and enumerations

### 3.1 ACE types (16 bits)

The numbers coincide with the Windows ACE types.

| Value | Name | Stored by | Size class (FUID format) |
|---:|---|---|---|
| 0 | access allowed | all | abstract or standard |
| 1 | access denied | all | abstract or standard |
| 2 | system audit | accepted, not acted on | standard |
| 3 | system alarm | accepted, not acted on | standard |
| 4 | access allowed compound | accepted | standard |
| 5 | access allowed object | SMB only | object |
| 6 | access denied object | SMB only | object |
| 7 | system audit object | SMB only | object |
| 8 | system alarm object | SMB only | object |
| 9 | access allowed callback | accepted | standard |
| 10 | access denied callback | accepted | standard |
| 11 | access allowed callback object | accepted | standard |
| 12 | access denied callback object | accepted | standard |
| 13 | system audit callback | accepted | standard |
| 14 | system alarm callback | accepted | standard |
| 15 | system audit callback object | accepted | standard |
| 16 | system alarm callback object | accepted | standard |

Values above 16 are invalid. Types 9–16 that carry "object" in their name are
still stored with the 16-byte standard size (only 5–8 use 48 bytes).

### 3.2 ACE flags (16 bits)

| Bit value | Name | Meaning |
|---:|---|---|
| 0x0001 | file inherit | inherited by files created in this directory |
| 0x0002 | directory inherit | inherited by subdirectories |
| 0x0004 | no propagate inherit | inherited one level only (children get no inheritance flags) |
| 0x0008 | inherit only | the ACE does not apply to this object, only to children |
| 0x0010 | successful access | audit flag (stored, not acted on) |
| 0x0020 | failed access | audit flag (stored, not acted on) |
| 0x0040 | identifier group | "who" is a group |
| 0x0080 | inherited | the ACE was inherited from the parent |
| 0x1000 | owner | `owner@` |
| 0x2000 | group | `group@` (always together with 0x0040) |
| 0x4000 | everyone | `everyone@` |

Other bits are reserved, written as 0.

**Entry kind** = flags AND 0x7040:

| Kind value | Entry | "who" field |
|---:|---|---|
| 0x1000 | `owner@` | none (abstract) for types 0–1 |
| 0x2040 | `group@` (owning group) | none (abstract) for types 0–1 |
| 0x4000 | `everyone@` | none (abstract) for types 0–1 |
| 0x0000 | named user | FUID of a user |
| 0x0040 | named group | FUID of a group |

For types 0–3 any other kind value makes the ACE invalid.

The inheritance flags are 0x0001, 0x0002, 0x0004, 0x0008; "all inheritance
bits" below means these four plus 0x0080.

### 3.3 Access mask bits (32 bits)

The values are the Windows file access rights; the second name applies to
directories.

| Bit value | Name | Directory meaning |
|---:|---|---|
| 0x00000001 | read data | list directory |
| 0x00000002 | write data | add file |
| 0x00000004 | append data | add subdirectory |
| 0x00000008 | read named attributes | |
| 0x00000010 | write named attributes | |
| 0x00000020 | execute | traverse |
| 0x00000040 | delete child | |
| 0x00000080 | read attributes | |
| 0x00000100 | write attributes | |
| 0x00010000 | delete | |
| 0x00020000 | read ACL | |
| 0x00040000 | write ACL | |
| 0x00080000 | write owner | |
| 0x00100000 | synchronize | |

All defined bits together: `0x001F01FF`. The reference does not reject other
bits in a mask; an SMB server must translate Windows generic rights
(`0x10000000`–`0x80000000`), `MAXIMUM_ALLOWED` and `ACCESS_SYSTEM_SECURITY`
into specific rights or drop them before storing.

### 3.4 ACL-related object flags (`ZPL_FLAGS`, S34)

| Bit value | Name | Meaning |
|---:|---|---|
| 0x0001 | xattr | the object is an extended attribute file or directory (S38) |
| 0x0002 | inheritable ACEs | directory whose ACL has at least one ACE with file-inherit or directory-inherit; creation consults the parent ACL only if this bit is set (4.6) |
| 0x0004 | trivial | the ACL is trivial (4.3); access checks may use the mode alone |
| 0x0008 | object ACEs | the ACL contains object ACEs (types 5–8) |
| 0x0010 | ACL protected | ACL-wide flag "protected" (SMB `SE_DACL_PROTECTED`) |
| 0x0020 | ACL defaulted | ACL-wide flag "defaulted" (SMB `SE_DACL_DEFAULTED`) |
| 0x0040 | ACL auto-inherit | ACL-wide flag "auto-inherited" (SMB `SE_DACL_AUTO_INHERITED`) |
| 0x0100 | no execs denied | every class (owner, group, other) has execute allowed and no named entry denies execute; a fast-path hint (4.5) |

The six bits 0x0004, 0x0002, 0x0008, 0x0010, 0x0020, 0x0040 are the
**ACL-wide bits**: whenever an ACL is replaced they are all recomputed (4.8).

### 3.5 Property values (S20)

| Property | Values |
|---|---|
| `aclmode` | 0 discard, 2 groupmask, 3 passthrough, 4 restricted |
| `aclinherit` | 0 discard, 1 noallow, 3 passthrough, 4 restricted, 5 passthrough-x |
| `acltype` | 0 off, 1 posix, 2 nfsv4 |

### 3.6 Limits and versions

| Item | Value |
|---|---|
| maximum ACEs in an ACL set through the interface | 1024 |
| minimum ACEs in an ACL set through the interface | 1 |
| embedded legacy ACE area | 72 bytes (six old-format ACEs) |
| FUID-format ACLs | ZPL version ≥ 3 and pool version ≥ 9 |
| SA storage of ACLs | ZPL version ≥ 5 and pool version ≥ 24 |

On a filesystem with ZPL version ≥ 3 an old-format ACL is converted to the
FUID format the next time the object's ACL is written (an external version-0
object is then freed and, if still needed, a version-1 object allocated).

## 4. Algorithms

### 4.1 ACE size (FUID format)

```
size(ace) = 48  if type ∈ {5, 6, 7, 8}
          =  8  if type ∈ {0, 1} and kind ∈ {0x1000, 0x2040, 0x4000}
          = 16  otherwise
```

A reader walking `count` ACEs stops (treats the ACL as ending) if an ACE
would extend past the stored byte length.

### 4.2 Validity of an ACE

An ACE is **valid** when:

- type ≤ 16; and
- for types 0–3, kind is one of the five values of 3.2.

When an ACL is set (by a user or SMB client), in addition:

- object types 5–8 are refused unless the ACL is FUID format;
- an ACE with inherit-only (0x0008) or no-propagate (0x0004) must also have
  file-inherit or directory-inherit, otherwise the ACL is refused;
- the number of ACEs is 1 … 1024.

Readers skip invalid ACEs in every algorithm below (they neither allow nor
deny and do not contribute to the mode).

### 4.3 Trivial ACL and the ACL derived from a mode

Let the mode bits be `r_u w_u x_u` (owner), `r_g w_g x_g` (group), `r_o w_o
x_o` (other). Define

- R = read data (0x1);
- W = write data | append data (0x6), plus delete child (0x40) for a directory;
- X = execute (0x20).

For each permission P ∈ {R, W, X} with bits p_u, p_g, p_o:

| Mask | Gets P when |
|---|---|
| `allow0` (owner@ allow) | p_u and not p_g and p_o |
| `deny1` (owner@ deny) | not p_u and (p_g or p_o) |
| `deny2` (group@ deny) | not p_g and p_o |

and the three closing allow masks:

| Mask | Base bits | Plus |
|---|---|---|
| `owner` | write attributes, write owner, write ACL, write named attributes, read ACL, read attributes, read named attributes, synchronize (`0x001E0198`) | R if r_u, W if w_u, X if x_u |
| `group` | read ACL, read attributes, read named attributes, synchronize (`0x00120088`) | R if r_g, W if w_g, X if x_g |
| `everyone` | same base as group (`0x00120088`) | R if r_o, W if w_o, X if x_o |

The **mode ACL** for mode m is, in order:

1. `owner@` allow `allow0` — only if `allow0` ≠ 0;
2. `owner@` deny `deny1` — only if ≠ 0;
3. `group@` deny `deny2` — only if ≠ 0;
4. (the preserved entries of 4.6 or 4.7, if any);
5. `owner@` allow `owner`;
6. `group@` allow `group`;
7. `everyone@` allow `everyone`.

All are abstract ACEs (8 bytes each) with flags = kind only (0x1000, 0x2040,
0x4000).

**Trivial.** An ACL is trivial when every ACE satisfies all of:

- kind is `owner@`, `group@` or `everyone@`;
- no inheritance flags (0x0001, 0x0002, 0x0004, 0x0008);
- not (type = deny and mask has read ACL or read attributes);
- mask has no delete (0x10000);
- if mask has delete child, it also has write data;
- if type = allow and kind ≠ `owner@`, mask has none of write owner, write
  ACL, write attributes, write named attributes.

Every mode ACL is trivial.

**Worked examples** (FUID format, little-endian SA):

Regular file, mode `0644`: `allow0 = deny1 = deny2 = 0`; three ACEs, 24 bytes,
`ZPL_DACL_COUNT` = 3:

```
00 00 00 10 9f 01 1e 00   type 0, flags 0x1000 (owner@), mask 0x001E019F
00 00 40 20 89 00 12 00   type 0, flags 0x2040 (group@), mask 0x00120089
00 00 00 40 89 00 12 00   type 0, flags 0x4000 (everyone@), mask 0x00120089
```

Directory, mode `0755`: owner `0x001E01FF`, group `0x001200A9`, everyone
`0x001200A9`.

File, mode `0604` (owner rw, group none, other r): for R, `allow0` and
`deny2` both get R; W and X give nothing to the leading masks. Five ACEs, 40
bytes:

```
owner@    allow 0x00000001      (allow0)
group@    deny  0x00000001      (deny2)
owner@    allow 0x001E019F      (base | R | W)
group@    allow 0x00120088      (base)
everyone@ allow 0x00120089      (base | R)
```

Deriving the mode back (4.4) gives `0604`.

### 4.4 Mode derived from an ACL

Given an ACL, the file's owner FUID `u` and group FUID `g`, and the current
mode `m`:

1. Start with `mode = m AND (file type | setuid | setgid | sticky)`; permission
   bits clear. `seen` = empty set of the nine permission bits.
   `named_exec_denied` = false.
2. For each valid ACE in order, skipping ACEs with inherit-only:
   - **owner class** if kind = `owner@`, or kind = named user and who = u;
   - **group class** if kind = `group@`, or kind = named group and who = g;
   - **all classes** if kind = `everyone@`;
   - otherwise: if the ACE is a deny with execute, set `named_exec_denied`;
     nothing else.
   For each class selected and each of read data → r, write data → w,
   execute → x present in the mask: if that class bit is not yet in `seen`,
   add it to `seen`, and set it in `mode` if the type is allow (0). (Any
   other type, including deny, only marks it seen.)
3. Return `mode`.

The **no execs denied** flag (0x0100) is set when `named_exec_denied` is false
and all three execute bits are both seen and set; otherwise cleared.

The derived mode is written to `ZPL_MODE` whenever an ACL is set (4.8) and at
creation (4.6). chown/chgrp also recompute the mode from the ACL with the new
owner/group (for `acltype` ≠ posix).

### 4.5 Fast paths (informative)

- If the trivial flag (0x0004) is set, the reference evaluates permission from
  the mode as a POSIX filesystem would (4.10).
- If "no execs denied" is set, traverse permission on a directory is granted
  without walking the ACL.

Both flags must therefore be exact; a writer that cannot compute them must
clear them (clearing is always safe: it only disables the fast path), except
that inheritance at creation depends on 0x0002, which must be exact.

### 4.6 ACL of a new object (inheritance)

Inputs: the parent directory P (its ACL and flags), the new object's type
(regular, directory, symlink, other), the requested mode `m` (after the
platform's umask/setgid rules), the properties `aclinherit` (I) and `aclmode`
(A), and optionally an ACL supplied by the creator (SMB create with a
security descriptor).

**Supplied ACL.** If the creator supplies an ACL, it is used as is (validated
by 4.2); the ACL-wide flags come from the supplied descriptor; then the mode
is derived (4.4) and the trivial flag computed. No inheritance and no mode
ACL are added.

**Otherwise:**

1. **Inherit or not.** Inheritance is attempted only when P's flags have
   0x0002 (inheritable ACEs), P is not an extended-attribute directory, and
   the new object is not the filesystem root. If not attempted: the new ACL
   is empty, the result is the mode ACL of m (step 4), and the trivial flag is
   set.
2. **Copy inheritable entries.** Start with an empty ACL and
   `need_mode_acl` = true. If I = discard, or the object is a symbolic link,
   copy nothing. Otherwise, for each valid ACE `e` of P in order:
   1. skip it if I = noallow and e is an allow (type 0);
   2. skip it unless it is **usable**: the new object is a directory and e has
      directory-inherit; or e has file-inherit and not (the new object is a
      directory and e has no-propagate);
   3. if I ∈ {passthrough, passthrough-x}, e's kind is `owner@`, `group@` or
      `everyone@`, and (the object is a regular file, or it is a directory and
      e has directory-inherit): set `need_mode_acl` = false;
   4. mask adjustments, for allow entries only:
      - I = passthrough-x, the object is not a directory, and m has no execute
        bit: remove execute;
      - I = restricted: remove write ACL and write owner;
   5. append a copy of e (same size class, same who, same GUIDs) with the
      adjusted mask and flags `e.flags | inherited (0x0080)`;
   6. fix the copy's inheritance flags:
      - if the object is not a directory, or e has no-propagate: clear all
        inheritance bits, keep inherited (flags = (e.flags AND NOT 0x008F)
        OR 0x0080);
      - otherwise (a directory, propagating): the new ACL has inheritable
        ACEs (set 0x0002 on the new object); if e has file-inherit but not
        directory-inherit, set inherit-only; otherwise clear inherit-only.
   After the loop: if A = restricted and at least one entry was copied, set
   `need_mode_acl` = false.
3. **Directory flag.** If `need_mode_acl` and the object is a directory, set
   the ACL-wide auto-inherit flag (0x0040) on the new object.
4. **Mode ACL.** If `need_mode_acl`: build the mode ACL of m (4.3) with the
   copied entries as step 4 ("preserved entries"), kept in order. If A =
   groupmask and I is neither passthrough nor passthrough-x, every preserved
   entry that is an allow (type 0) without inherit-only has its mask ANDed
   with the `group` mask of 4.3 ("trim").
5. **Mode and flags.** If entries were inherited (step 2 ran), the stored mode
   is derived from the final ACL (4.4) and the trivial flag set iff the ACL is
   trivial. If nothing was attempted (step 1), the mode is m and the flag is
   set. The object-ACE flag (0x0008) is set iff the ACL has object ACEs.

The new object's flags receive: trivial, inheritable ACEs, auto-inherit,
defaulted, protected as computed; "no execs denied" from 4.4.

**Owner and group of the new object** (not ACL storage, but they feed 4.4):
the owner is the creator's FUID; the group is the requested group if given and
permitted, else P's group if P has setgid, else the creator's primary group.
A new directory in a setgid directory gets setgid. Extended-attribute
directories take the owner and group of the file they belong to (S38).

### 4.7 chmod and `aclmode`

When the mode of an existing object is changed (chmod, or an SMB/NFS set that
changes the mode):

| `aclmode` | Effect |
|---|---|
| restricted (4) | if the object's trivial flag is clear, the change is refused (EPERM); otherwise as passthrough |
| discard (0) | the ACL is replaced by the mode ACL of the new mode (no preserved entries) |
| groupmask (2) | as passthrough, with trimming |
| passthrough (3) | the ACL is rebuilt as below, without trimming |

**Rebuild** (passthrough, groupmask, restricted-on-trivial) of the existing ACL
for new mode m:

1. Emit the leading `allow0`/`deny1`/`deny2` entries of the mode ACL of m.
2. For each existing ACE in order:
   - if its kind is `owner@`, `group@` or `everyone@`: drop it, unless the
     object is a directory and the ACE has file-inherit or directory-inherit;
     in that case keep it with inherit-only added (so it keeps acting on
     children but no longer on this object);
   - other ACEs are kept;
   - groupmask only: a kept ACE of type allow without inherit-only has its
     mask ANDed with the `group` mask of m.
3. Emit the three closing allow entries of the mode ACL of m.

The ACL-wide flags protected/defaulted/auto-inherit keep their previous
values; the other ACL-wide bits are recomputed (4.8). Mode is then derived
from the new ACL (4.4), which yields m for the permission bits in all cases.

With `acltype=posix` (Linux) the POSIX access ACL is additionally adjusted
(4.11).

### 4.8 Writing an ACL (common rules)

Whenever an object's ACL is replaced (set ACL, chmod, creation):

1. Derive the mode (4.4) and store it in `ZPL_MODE`; update "no execs
   denied".
2. Store the ACEs:
   - SA object: `ZPL_DACL_ACES` = the ACE bytes, `ZPL_DACL_COUNT` = count;
   - legacy znode: as 2.3/2.4 (embedded if ≤ 72 bytes, freeing an external
     object that is no longer needed; otherwise external, freeing and
     reallocating it when the version changes).
3. Clear all six ACL-wide bits, then set:
   - protected/defaulted/auto-inherit: from the new descriptor if it carries
     ACL-wide flags, otherwise their previous values;
   - inheritable ACEs (0x0002): for a directory, iff any ACE has file-inherit
     or directory-inherit;
   - object ACEs (0x0008): iff any ACE has type 5–8;
   - trivial (0x0004): iff the ACL is trivial (4.3).
4. Update ctime (S34).

### 4.9 Reading an ACL (for display or SMB)

- Version-1 ACLs are returned with each `who` converted from its FUID (5.4);
  abstract ACEs report who = −1 (no identity).
- The ACL-wide flags are reported from the object flags (3.4).
- Readers that cannot represent object ACEs may filter them out; the count
  they report excludes them.

### 4.10 Access checking

A filesystem implementation decides whether a requester (uid, set of group
memberships, and for SMB the SID list) may perform an operation needing access
mask `want`. The reference rules:

1. **Dataset and flag checks**, before the ACL:
   - read-only dataset and `want` has any of write data, append data, write
     named attributes, write ACL, write owner, write attributes, delete,
     delete child → refused (EROFS) (devices are exempt for data writes);
   - object immutable (S34 flag) and `want` has write data, append data or
     write named attributes → EPERM;
   - object "no unlink" and `want` has delete or delete child → EPERM;
   - object "AV quarantined" and `want` has read data or execute → EACCES;
   - object DOS read-only, not a directory, and `want` has write data,
     append data or write named attributes → EPERM (even for the owner).
2. **Trivial objects** (flag 0x0004): map `want` to POSIX r/w/x (read data →
   r; any of write data, append data, write named attributes, write ACL,
   write owner, write attributes, delete, delete child → w; execute → x) and
   apply the usual owner/group/other mode check. Write owner, write ACL and
   delete cannot be granted by the mode; they are decided by step 4.
3. **ACL walk** (non-trivial objects). `pending = want`, `denied = 0`. For
   each valid ACE in order:
   - skip it if the object is a directory and the ACE has inherit-only (the
     reference does not skip inherit-only ACEs on non-directories; such ACEs
     can only exist if set explicitly);
   - `hit = ace.mask AND pending`; skip if 0;
   - the ACE **matches** the requester when: `owner@` and requester uid =
     owner; `group@` and the requester is a member of the owning group; named
     group and the requester is a member of that group; `everyone@` always;
     named user and the requester's uid = who (a who whose mapped id is
     2147483648, CREATOR OWNER, never matches);
   - on a match: if the type is deny (1), `denied |= hit`; for every other
     type, the bits count as allowed (see Q4); then `pending &= NOT hit`;
   - stop when `pending` = 0.
   Result: if `denied` ≠ 0 → refused (EACCES, final; privileges may still
   override per platform policy); if `pending` = 0 → granted; otherwise the
   remaining bits go to step 4.
4. **Implicit rights and privilege.** The owner always has read ACL and read
   attributes. Remaining bits need privilege, except that the owner may
   change the mode/ACL (write ACL, write attributes) and, per platform policy,
   ownership. Any bit outside `0x001F01FF` that is still pending → refused.
5. **Delete** of entry E from directory D (unlink, rmdir, the source of a
   rename):
   - E immutable or "no unlink" → EPERM;
   - check delete on E's ACL: denied → refused; granted → allowed;
   - otherwise check D for delete child or write data (the reference treats
     write data on the directory as implying delete child): a deny on either
     → refused; if either is granted → allowed, subject to the sticky rule;
     otherwise refused unless privileged;
   - sticky rule (D has the sticky bit): allowed only if the requester owns D,
     owns E, or has write data on E, or is privileged.
6. **Rename**: delete permission on the source (5), delete permission on an
   existing target, then add file (for a non-directory) or add subdirectory
   (for a directory) on the target directory.
7. **Extended attributes** (S38): access to an extended-attribute directory
   is checked against the file it belongs to, with write data/append data
   replaced by write named attributes and read data/execute replaced by read
   named attributes.

During intent-log replay (S17) no access checks are made.

### 4.11 POSIX ACLs (`acltype=posix`, Linux)

With `acltype=posix` the reference (Linux only) stores POSIX.1e draft ACLs in
two extended attributes (S38), in addition to the FUID-format ACL of 2.5:

| Extended attribute name (stored exactly) | Present on | Contents |
|---|---|---|
| `system.posix_acl_access` | any object except symbolic links | the access ACL; absent when the ACL is equivalent to the mode |
| `system.posix_acl_default` | directories only | the default ACL inherited by new children |

Value format (the Linux kernel's extended-attribute ACL format), **always
little-endian** regardless of the pool byte order:

| Offset | Size | Field | Meaning |
|---:|---:|---|---|
| 0 | 4 | version | 2 |
| 4 + 8i | 2 | tag | 0x01 user owner, 0x02 named user, 0x04 group owner, 0x08 named group, 0x10 mask, 0x20 other |
| 6 + 8i | 2 | perm | bit 2 read, bit 1 write, bit 0 execute (values 4, 2, 1) |
| 8 + 8i | 4 | id | uid or gid for tags 0x02 and 0x08; 0xFFFFFFFF otherwise |

Entries are sorted by tag, then by id; ids are filesystem (on-disk) ids.

Rules followed by the reference:

- Setting an access ACL that is equivalent to a mode stores no attribute (an
  existing one is removed) and updates the mode instead; otherwise the mode
  is set to the ACL's equivalent (owner, mask-or-group, other bits).
- A new object in a directory with a default ACL: a new directory copies the
  default ACL as its own default ACL; the access ACL is derived from the
  default ACL masked by the create mode, the umask is not applied, and the
  access attribute is stored only if not equivalent to a mode. Without a
  default ACL, the umask is applied.
- chmod updates the mask (or group) and the owner/other entries of an existing
  access ACL and rewrites it.
- The FUID-format ACL is still maintained as the trivial mode ACL (chmod rules
  of 4.7); its trivial flag stays set, so access checks use the mode, and the
  Linux kernel applies the POSIX ACL on top.
- With `acltype` = off or nfsv4 on Linux, the two attributes are neither read
  nor written (existing ones are kept).

### 4.12 `acltype` summary

| Value | Linux | FreeBSD / illumos |
|---|---|---|
| off (0) | no POSIX ACLs; the FUID ACL is still stored, maintained and, if non-trivial, enforced | not used |
| posix (1) | POSIX ACLs in extended attributes (4.11) | not supported |
| nfsv4 (2) | treated as off | native NFSv4 ACLs (the FUID ACL is the ACL) |

The default differs by platform (S20 Q6).

## 5. FUIDs

### 5.1 Encoding

A FUID is a 64-bit unsigned integer:

```
FUID = (index << 32) | rid          index, rid: 32-bit unsigned
```

- `index` = 0: `rid` is a POSIX uid or gid; no domain.
- `index` ≥ 1: the identity is (domain string of entry `index` in the FUID
  table, `rid`); typically a Windows SID (5.3).

FUIDs appear in: `ZPL_UID`, `ZPL_GID` (S34), the `who` of standard and object
ACEs, the keys of user/group used and quota ZAPs (as hexadecimal, S37), and
(with log-local indexes) intent-log records (S17).

On Linux and FreeBSD only index 0 is ever created. Linux interprets a FUID
with index ≠ 0 as the POSIX id equal to its low 32 bits; FreeBSD maps it to
the "nobody" user/group.

On illumos, POSIX ids above 2147483647 are ephemeral (assigned at run time to
unmapped SIDs) and are never stored: they are converted to FUIDs with index ≥ 1
before storing.

### 5.2 FUID table object

- Named by the master node entry `FUID` (S33): uint64 object number. Absent
  until the first FUID with index ≥ 1 is created.
- Object type 35 (FUID table, byteswap class `uint8`), bonus type 36 (FUID
  table size), bonus length 8.
- Bonus: one uint64 = byte length L of the packed nvlist; 0 = empty table.
- Data: an XDR-encoded packed nvlist (S01) of exactly L bytes at offset 0. The
  reference creates the object with a 16384-byte data block size; a larger
  table simply occupies more blocks.

Packed nvlist contents (flags UNIQUE_NAME):

| Name | Type | Value |
|---|---|---|
| `fuid_nvlist` | NVLIST_ARRAY (20) | one element per domain |

Each element (flags UNIQUE_NAME), pairs in this order:

| Name | Type | Value |
|---|---|---|
| `fuid_idx` | UINT64 (8) | the domain's index, ≥ 1 |
| `fuid_offset` | UINT64 (8) | always 0 (unused) |
| `fuid_domain` | STRING (9) | the domain string, non-empty |

Rules:

- Indexes are unique; a new domain gets index = (number of entries) + 1.
  Entries are never removed or renumbered (FUIDs in files refer to them).
- The reference writes the elements sorted by domain string in byte-wise
  ascending order. Readers must accept any order.
- Adding a domain rewrites the whole nvlist and the bonus in the same txg as
  the change that first uses the new index. Creating the table also adds the
  master node entry in that txg.
- An index with no entry resolves to the empty domain.

### 5.3 SMB SIDs and FUIDs

The convention used by the illumos SMB server (the only reference
implementation that creates index ≥ 1 FUIDs):

- A SID `S-1-A-S1-…-Sn` (n ≥ 1) is split into the **domain** `S-1-A-S1-…-S(n−1)`
  (the SID text without its last sub-authority, in canonical text form:
  decimal numbers, "S-1-" prefix) and the **rid** `Sn`.
- If the SID maps (through the platform's identity mapping) to a POSIX uid or
  gid, the POSIX id is stored with index 0.
- Otherwise the domain is looked up in (or added to) the FUID table and the
  FUID `(index << 32) | rid` is stored.
- The well-known CREATOR OWNER and CREATOR GROUP SIDs (domain `S-1-3`) only
  have meaning in inheritable ACEs; an ACE whose who is in domain `S-1-3`
  never matches a requester in access checks.
- Group membership for a FUID with index ≥ 1 is decided by comparing (domain,
  rid) with the requester's SID list; otherwise by POSIX group membership of
  the mapped id.

Owner, group and ACE identities from SMB are all stored this way. Quotas set
for a SID use the same FUID as the key (S37).

### 5.4 Resolving a FUID

```
index = FUID >> 32;  rid = FUID AND 0xFFFFFFFF
index = 0  → POSIX id rid
index ≥ 1  → SID text = domain(index) + "-" + decimal(rid)
```

A FUID whose index has no table entry resolves to the empty domain; such
FUIDs must not be produced by writers.

## 6. Invariants

- SA-based objects use FUID-format ACEs only; `ZPL_DACL_COUNT` equals the
  number of ACEs and `ZPL_DACL_ACES` length equals the sum of their sizes
  (4.1).
- Legacy records: version 0 or 1; embedded iff the ACL fits in 72 bytes;
  external object type matches the version (2.4).
- Abstract ACEs are used exactly for `owner@`/`group@`/`everyone@` of types
  0 and 1; writers do not create these kinds with other types.
- `group@` always has both 0x2000 and 0x0040.
- The trivial flag is set only if the ACL is trivial (4.3); the
  inheritable-ACE flag of a directory is set iff its ACL has an ACE with
  file-inherit or directory-inherit; the object-ACE flag iff it has types
  5–8.
- The permission bits of `ZPL_MODE` equal the mode derived from the ACL
  (4.4) after every ACL change.
- Every FUID with index ≥ 1 stored anywhere in the filesystem has an entry in
  the FUID table.
- FUID table indexes are unique, ≥ 1, never reused.
- Inherited ACEs carry 0x0080; ACEs of non-directories carry no inheritance
  bits unless set explicitly.

## 7. Examples

To be filled from golden pools: an SA-based file with the default mode ACL; a
directory with an inheritable named-user ACE and a file created in it under
each `aclinherit` value; a legacy-znode file with an embedded ACL; an illumos
pool with a FUID table (hexdump of the packed nvlist and of the bonus).

## 8. Open questions

| # | Question | Status |
|---|---|---|
| Q1 | Confirm on golden pools that the reference never writes an empty ACL (count 0) on SA objects, and decide whether libuserzfs readers must treat an object without `ZPL_DACL_ACES` as "mode only" (the reference does so for chown and access). | open |
| Q2 | 5.3 is based on the illumos SMB server's behaviour; no implementation in the reference tree creates index ≥ 1 FUIDs. Confirm the domain text form and CREATOR OWNER handling with an illumos-written golden pool. Decide (design) how smbfs maps SIDs for POSIX ids (e.g. a Unix-SID scheme) and when it creates FUIDs, given that Linux shows such FUIDs as their rid and FreeBSD as nobody. | open (design, golden pool) |
| Q3 | The reference byte-swap routine and its size rule disagree for `owner@`/`group@`/`everyone@` ACEs of types 2–16 (2.5). Such ACEs can be set through the interface. Confirm no golden pool has them; writers must not create them. | open |
| Q4 | In the reference access check every matching ACE whose type is not deny (1) counts as allowing, including audit, alarm and denied-object types. An SMB server storing object or audit ACEs would thereby grant access. Decide whether smbfs refuses to store types other than 0, 1 (and 5 as allow) and whether libuserzfs replicates this quirk for compatibility. | open (design) |
| Q5 | Inherit-only ACEs on non-directories are evaluated by the reference access check (4.10 step 3). Replicate or skip? Skipping is semantically correct and only differs for ACLs set explicitly with inherit-only on files. | open (design) |
| Q6 | POSIX ACL value format (4.11) is the Linux kernel's; confirm byte order (little-endian) on a big-endian Linux golden pool, and confirm the reference stores `system.posix_acl_*` names in the SA nvlist with xattr=sa. | open |
| Q7 | The worked examples of 4.3 are derived from the rules, not read from golden pools; confirm them with `zdb` output (including that a chmod-created ACL and a creation-time ACL are byte-identical for the same mode). | open |
| Q8 | `aclmode=restricted`: the reference refuses chmod on non-trivial ACLs; confirm the SMB-side behaviour expected by smbfs (SMB never sends chmod, so only POSIX clients are affected). | open |

## 9. Revision history

| Revision | Date | Change |
|---:|---|---|
| 1 | 2026-12-01 | initial draft |
