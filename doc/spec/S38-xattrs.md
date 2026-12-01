# S38 — Extended attributes and streams

| | |
|---|---|
| Revision | 1 |
| Status | draft |
| Needed by | M7 |

## 1. Scope

A ZPL object can carry named **extended attributes** (xattrs): name/value
pairs with binary values. They are stored in one or both of two forms:

- **directory form**: a hidden directory object belonging to the file, whose
  entries are ordinary files holding one value each;
- **SA form**: a packed nvlist in the object's system attribute `ZPL_DXATTR`.

This document covers both forms, the `xattr` property, the placement and
fallback rules, size limits, and the naming conventions different
implementations use (Linux and FreeBSD namespaces, POSIX ACLs, SMB alternate
data streams and DOS attributes, macOS resource forks and Finder info).

Left to other documents:

- SA attributes `ZPL_XATTR`, `ZPL_DXATTR`, `ZPL_FLAGS`, the spill block and
  SA layouts: S34;
- directory ZAP entries and name limits: S35;
- ACL inheritance and access checks for xattr objects, POSIX ACL values: S36;
- intent-log records for xattrs (`TX_MKXATTR`, `TX_SETSAXATTR`): S17;
- the delete queue: S33; nvlist encoding: S01; property encoding: S20.

## 2. Structures

### 2.1 Directory form

| Item | Value |
|---|---|
| owner's pointer | `ZPL_XATTR` (SA, uint64) or legacy znode offset 104 (S34): object number of the xattr directory; 0 or absent = no xattr directory |
| xattr directory object | object type 20 (ZFS directory, a ZAP with directory entries, S35), ZPL bonus like any directory |
| its `ZPL_PARENT` | the owner's object number |
| its flags | `ZPL_FLAGS` bit 0 (0x1, "xattr") set |
| its mode (reference) | `0o041777` (directory, sticky, 0777) |
| its owner / group | the owner object's owner and group |
| its link count / size | 2 / 2, as for a new directory |
| its name | none: no directory references it; it is reached only through the owner's pointer |
| entries | one per attribute: name = attribute name, value = directory entry for a regular file (S35) |
| attribute file | object type 19 (plain file), `ZPL_PARENT` = the xattr directory, flags bit 0 set, link count 1, contents = the attribute value, size = value length |
| attribute file mode (Linux reference) | `0o100644`, owner/group of the process that created it |

Rules:

- The xattr directory is created on the first directory-form attribute and is
  not removed when it becomes empty; it lives until the owner is freed.
- When the owner object is freed (last link gone and delete queue processed,
  S33), its xattr directory is placed in the delete queue in the same txg;
  processing it removes all attribute files and then the directory.
- Attribute objects never have xattrs of their own (no `ZPL_XATTR`), and
  xattr directories contain only regular files.
- An xattr directory's ACL is computed as for a new directory created in the
  owner (S36 4.6, the owner acting as the parent); attribute files are created
  without inheritance (their parent carries the xattr flag), i.e. with the mode
  ACL of their mode.
- Access to an xattr directory is checked against the owner (S36 4.10 step 7).

### 2.2 SA form

| Item | Value |
|---|---|
| SA attribute | `ZPL_DXATTR` (variable length, byteswap class uint8, S34) |
| contents | XDR-encoded packed nvlist (S01), flags UNIQUE_NAME (1) |
| pairs | one per attribute: name = attribute name, type BYTE_ARRAY (10), value = attribute value (possibly 0 bytes) |
| pair order | insertion order of the writer; readers must not depend on it |

Rules:

- The SA form exists only on SA-based objects (bonus type 44). Legacy-znode
  objects use the directory form only.
- After the last SA attribute is removed, the reference keeps `ZPL_DXATTR`
  holding an empty nvlist. An absent `ZPL_DXATTR` and an empty nvlist both
  mean "no SA attributes".
- `ZPL_DXATTR` is placed in the bonus area or the spill block by the normal SA
  rules (S34); large values normally end up in the spill block.
- Any pair of a type other than BYTE_ARRAY is invalid (readers report an
  error for the object's xattrs).

### 2.3 Size limits

| Limit | Value | Applies to |
|---|---:|---|
| value of one SA attribute | ≤ 32768 bytes | SA form |
| packed nvlist before an addition | ≤ 65536 bytes | SA form (otherwise the addition goes to the directory form) |
| packed nvlist after a change | ≤ 65535 bytes (SA attribute maximum) | SA form |
| attribute name | ≤ 255 bytes plus NUL (the directory entry limit of S35); Linux and FreeBSD interfaces limit names to 255 bytes including any namespace prefix | both forms |
| value of a directory-form attribute | any file size; Linux interfaces limit values to 65536 bytes | directory form |

## 3. Constants

### 3.1 `xattr` property (S20)

| Stored value | Name | New attributes go to |
|---:|---|---|
| 0 | off | nowhere: xattr operations are refused; existing attributes are kept untouched |
| 1 | dir | directory form |
| 2 | sa | SA form if the object is SA-based and the limits of 2.3 allow; otherwise directory form |

`on` means 1 in software 2.2 and 2 from 2.3; an absent property takes the
reader's default (S20). Reading is the same for `dir` and `sa` (4.1).

### 3.2 Namespace prefixes stored in names

| Prefix | Written by | Meaning |
|---|---|---|
| `user.` | Linux reference (default) | Linux user namespace |
| `trusted.` | Linux | Linux trusted namespace |
| `security.` | Linux | Linux security namespace (e.g. `security.selinux`, `security.capability`) |
| `system.` | Linux | only `system.posix_acl_access` and `system.posix_acl_default` (S36 4.11) |
| `freebsd:` | FreeBSD | `freebsd:system:` + name for the FreeBSD system namespace |
| (none) | FreeBSD (default), illumos, other platforms; Linux with a non-default setting | user-level attributes |

The five prefixes `user.`, `trusted.`, `security.`, `system.`, `freebsd:` are
**forbidden** at the start of an unprefixed (user-level) name: Linux and
FreeBSD refuse to create a bare name that begins with one of them.

## 4. Algorithms

### 4.1 Lookup and listing

For object O and stored name N:

1. If O is SA-based: look N up in the `ZPL_DXATTR` nvlist; if present, that is
   the value.
2. Otherwise, if O has an xattr directory: look N up there; the value is the
   contents of the attribute file.
3. Otherwise N does not exist.

Listing returns the SA names followed by the directory names. A name present
in both forms is an inconsistency (the reference warns); the SA value wins.

### 4.2 Setting and removing

For stored name N on object O:

- **Set, `xattr=sa`, O SA-based:** add or replace N in the nvlist, subject to
  2.3. On success, remove N from the xattr directory if present. If the
  limits are exceeded, store N in the directory form instead and remove N from
  the nvlist if present.
- **Set otherwise (`dir`, or O legacy):** write N in the xattr directory
  (creating the directory if needed; creating or truncating and rewriting the
  attribute file), then remove N from the nvlist if present.
- **Remove:** remove N from whichever form holds it (both if both).
- Every change updates O's ctime (and, on Linux, the change counter `ZPL_SEQ`,
  S34) in the same txg.

The two forms are never left holding the same name after a successful
operation.

### 4.3 Linux naming (reference)

The Linux reference stores attributes with their full Linux name, prefix
included (`user.foo` is stored as `user.foo`). For the user namespace it also
accepts the bare form written by other platforms:

- get `user.foo`: look up stored name `user.foo`; if absent, `foo`;
- set `user.foo`: remove stored name `foo` if present, then store `user.foo`
  (with the non-default setting `xattr_compat=1`: remove `user.foo`, store
  `foo`);
- list: a stored name with a recognised Linux prefix is shown as is; a name
  beginning with `freebsd:` is hidden; any other stored name `n` is shown as
  `user.n`.

### 4.4 FreeBSD naming (reference)

FreeBSD stores user-namespace attributes bare (`foo`) by default and system
namespace attributes as `freebsd:system:foo`. Get and remove of a user
attribute try `foo` then `user.foo`; set stores `foo` and removes `user.foo`.
Listing of the user namespace omits names that begin with a forbidden prefix.
In the directory form only entries of regular-file type (or of unknown type,
for very old filesystems) are listed.

### 4.5 Cross-platform recommendation for writers

Store user-level names **bare**, never beginning with a forbidden prefix
(3.2); on lookup also try the `user.`-prefixed form; on set remove the
`user.`-prefixed form. This is the form the reference documents as the
cross-platform one, is shown by Linux as `user.<name>`, and is the native form
on FreeBSD and illumos.

### 4.6 SMB and macOS conventions

None of these is defined by the format; they are conventions of the software
that writes them. The reference tree does not contain a macOS port, so no
macOS behaviour is documented in it. Implementations of an SMB server or a
macOS filesystem on ZFS should choose names compatible with the others:

| Data | Convention | Written by |
|---|---|---|
| DOS attributes read-only, hidden, system, archive (and reparse, offline, sparse) | object flags in `ZPL_FLAGS` (S34): 0x1_0000_0000 read-only, 0x2_0000_0000 hidden, 0x4_0000_0000 system, 0x8_0000_0000 archive, 0x800_0000_0000 reparse, 0x1000_0000_0000 offline, 0x2000_0000_0000 sparse; creation time in `ZPL_CRTIME` | illumos SMB server; recommended for smbfs |
| DOS attributes (alternative) | xattr `user.DOSATTRIB` (Linux form) / `DOSATTRIB` (bare) holding a Samba-defined blob | Samba with its default settings |
| SMB alternate data stream `S` | xattr whose name starts with `SUNWsmb` followed by the stream name (directory form; exact form to be confirmed, Q2) | illumos SMB server |
| SMB alternate data stream `S` (alternative) | xattr `user.DosStream.S:$DATA` (Linux form) / `DosStream.S:$DATA` (bare) | Samba `streams_xattr` |
| macOS resource fork | xattr `com.apple.ResourceFork` (bare), usually in directory form because of its size | macOS xattr interface names; believed to be used as is by the macOS ZFS port (Q3) |
| macOS Finder info | xattr `com.apple.FinderInfo` (bare), exactly 32 bytes | as above |
| macOS other metadata | bare names as given by macOS (e.g. `com.apple.quarantine`) | as above |

Names reserved by illumos for virtual system-attribute views
(`SUNWattr_ro`, `SUNWattr_rw`) are never stored.

Recommendation for libuserzfs/smbfs (design decision, Q4): DOS attributes in
`ZPL_FLAGS`; streams and macOS metadata as bare-named xattrs; stream values
larger than the SA limits automatically use the directory form (4.2).

## 5. Invariants

- `ZPL_XATTR` ≠ 0 ⇒ it names an allocated directory object with flag 0x1 whose
  `ZPL_PARENT` is the owner.
- Every entry of an xattr directory names a plain file with flag 0x1 whose
  `ZPL_PARENT` is that directory; xattr objects have no `ZPL_XATTR`.
- No xattr directory is referenced from any directory entry.
- `ZPL_DXATTR` is a valid packed nvlist with unique names and BYTE_ARRAY
  values, packed size ≤ 65535, each value ≤ 32768 bytes when written by the
  reference.
- No name is present in both forms.
- Legacy-znode objects have no `ZPL_DXATTR`.

## 6. Examples

To be filled from golden pools: a file with `user.a` in SA form (hexdump of
`ZPL_DXATTR`); a file with a 100 KiB attribute in directory form (owner's
`ZPL_XATTR`, the xattr directory's flags, mode and parent, the attribute
file); the same names written on FreeBSD.

## 7. Open questions

| # | Question | Status |
|---|---|---|
| Q1 | Confirm on golden pools the reference's xattr directory mode (`0o041777`), link count and size, and the attribute file mode on FreeBSD and illumos (Linux: `0o100644`). | open |
| Q2 | Exact stored name of illumos SMB alternate data streams (prefix `SUNWsmb` and separator): confirm with an illumos-written golden pool. | open (golden pool) |
| Q3 | The macOS ZFS port is not in the reference tree. Confirm with that port as a black box: whether it stores `com.apple.*` names bare, its default `xattr` value, and how it represents the resource fork and Finder info (including whether Finder flags are mirrored anywhere else). | open (black-box test) |
| Q4 | Design: which DOS-attribute and stream conventions smbfs uses (4.6), and whether it should also read the Samba forms so that pools served earlier by Samba keep their streams and DOS attributes. Samba may be used only as a black-box peer. | open (design) |
| Q5 | 2.3: the reference checks the 65536-byte limit on the nvlist size *before* adding a value and the 65535-byte SA limit after; confirm the exact boundary behaviour on a golden pool before relying on it for byte-identical placement decisions. | open |
| Q6 | Does `longname` (S35) raise the 255-byte limit for directory-form attribute names? Linux and FreeBSD interfaces cap names at 255 bytes anyway. | open (S35) |

## 8. Revision history

| Revision | Date | Change |
|---:|---|---|
| 1 | 2026-12-01 | initial draft |
