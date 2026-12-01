# S35 — Directories

| | |
|---|---|
| Revision | 1 |
| Status | draft |
| Needed by | M7 |

## 1. Scope

A **directory** of a filesystem (S33) is an object of type 20 whose data is a
ZAP (S11) mapping entry names to the objects they name, and whose bonus holds
the directory's own attributes (S34). This document covers:

- the directory object and the encoding of an entry's value (object number
  plus type bits);
- name rules: length limits (including the `longname` feature), allowed
  bytes, UTF-8 validation, reserved names;
- the complete text-preparation transform used by normalising and
  case-insensitive directories (deferred here from S11 5.2);
- which ZAP matching mode each lookup, insertion and removal uses, for each
  `casesensitivity` / `normalization` combination;
- `.` and `..`, listing order and positions;
- the directory size attribute and link counts;
- link, unlink, rmdir and rename as on-disk changes;
- extended-attribute directories as far as they are directories.

Left to other documents:

- ZAP encoding, hash, collision differentiator, iteration and cursors: S11;
- master node, name-rule entries and filesystem-wide write rules (object
  allocation, generation, delete queue, `.zfs`): S33;
- attribute encodings (`ZPL_SIZE`, `ZPL_LINKS`, `ZPL_PARENT`, times, flags):
  S34;
- access checks (ACLs, sticky bit): S36; extended-attribute naming: S38;
- intent-log records for directory operations: S17.

## 2. Conventions

- Bit 0 is the least significant bit of a 64-bit value.
- **dirflags**: the normalisation flags of the filesystem's directories,
  computed from the master node (S33 4.2). Every directory ZAP of the
  filesystem has normalisation flags = dirflags.
- Name lengths are in bytes, **excluding** the terminating NUL (S11 counts
  the NUL; the two are related by +1).
- Match modes "exact", "normalised", "normalised, case-sensitive" are those
  of S11 5.4.

## 3. Structures

### 3.1 Directory object

| Property | Value |
|---|---|
| object type | 20 (ZFS directory) |
| bonus type | 44 (SA) or 17 (legacy znode) (S34) |
| data | a ZAP (S11): micro at creation with data block size 512; converted to fat by the S11 5.7 rules (any name of 50 bytes or longer forces fat form) |
| ZAP normalisation flags | dirflags (S33 4.2), fixed at creation |
| ZAP flags (fat form) | 0 |
| entries | one per name in the directory; `.` and `..` are never stored |
| mode | file type directory (S34 4.2) |

### 3.2 Entry value

Each entry's value is one 64-bit integer (integer length 8, count 1):

| Bits | Field | Meaning |
|---|---|---|
| 0–47 | object | object number of the named object |
| 48–59 | — | zero (reserved) |
| 60–63 | type | entry type (4.2); 0 in filesystems below ZPL version 2 |

```
value  = object + type · 2^60
object = value mod 2^48
type   = ⌊value / 2^60⌋
```

Reader rules:

- A value with integer length other than 8 or with count 0 is invalid. A
  value with count > 1 is accepted: the first integer is the entry and the
  rest is ignored (some non-POSIX consumers of the format store extra data
  there). Writers store exactly one integer.
- Bits 48–59 are ignored by readers and written as zero.
- The type is a hint for listings. The object's mode (S34) is
  authoritative; when they disagree, the mode wins. Type 0 means unknown
  (the reader must read the object's mode).

## 4. Constants and enumerations

### 4.1 Name limits

| Item | Value |
|---|---|
| minimum name length | 1 byte |
| maximum name length, normal | 255 bytes |
| maximum name length, long names | 1023 bytes, only in directories (object type 20) of a dataset where long names are allowed (5.9) |
| bytes allowed | any byte except 0x00 (NUL) and 0x2F (`/`) |
| reserved names (never stored) | `.`, `..`; and `.zfs` in the root directory (S33 5.5) |
| names forcing a fat ZAP | length ≥ 50 bytes (S11 5.7) |

### 4.2 Entry types (bits 60–63)

The value is the file-type field of the mode shifted right by 12 (S34 4.2):

| Type | Object |
|---:|---|
| 0 | unknown (ZPL version 1) |
| 1 | FIFO |
| 2 | character device |
| 4 | directory |
| 6 | block device |
| 8 | regular file |
| 10 | symbolic link |
| 12 | socket |

Other values do not occur. Example values: regular file object 0x80 →
`0x8000000000000080`; directory object 0x81 → `0x4000000000000081`;
symbolic link object 0x82 → `0xA000000000000082`.

### 4.3 Match-mode table

`form` = the `normalization` value (0, 0x10, 0x20, 0x50, 0x60). The hash of
every name is always computed with the full dirflags (S11 5.4); only the
comparison differs.

| `casesensitivity` | dirflags | Request | Mode | Flags used to compare |
|---|---|---|---|---|
| 0 sensitive | 0 | any | exact | — (bytes) |
| 0 sensitive | form | any | normalised | form |
| 1 insensitive | form \| 0x02 | ordinary | normalised | form \| 0x02 |
| 1 insensitive | form \| 0x02 | exact-case | normalised, case-sensitive | form |
| 2 mixed | form \| 0x02 | ordinary (case-sensitive) | normalised, case-sensitive | form |
| 2 mixed | form \| 0x02 | case-insensitive | normalised | form \| 0x02 |

"Ordinary", "exact-case" and "case-insensitive" are kinds of request made by
the layer above (for example an SMB server asks for case-insensitive lookups
on a mixed filesystem). When the compare flags are 0 (mixed, no form, ordinary
request), the comparison is byte equality after the ZAP's invalid-byte rule
(5.2.1), that is plain byte equality.

## 5. Algorithms

### 5.1 Validating a name before storing it

A writer stores a new name (create, link, rename target) only if:

1. its length is 1 … 255, or 1 … 1023 when long names are allowed (5.9);
2. it contains no NUL and no `/`;
3. it is not `.` or `..`, and not `.zfs` when the directory is the root;
4. when `utf8only` = 1 (S33), it is well-formed UTF-8: each character is a
   1-byte sequence 00–7F; or C2–DF followed by one byte 80–BF; or E0 followed
   by A0–BF; E1–EC or EE–EF followed by 80–BF; ED followed by 80–9F; each of
   those followed by one more byte 80–BF; or F0 followed by 90–BF; F1–F3
   followed by 80–BF; F4 followed by 80–8F; each of those followed by two more
   bytes 80–BF. (No overlong forms, no surrogates, nothing above U+10FFFF.)
   Otherwise the request fails with an "illegal byte sequence" error;
5. its prepared form (5.2) fits the ZAP name limit (S11 3.1): a name whose
   prepared form plus NUL exceeds 256 bytes (1024 for long names) cannot be
   stored in a normalising directory.

Readers accept stored names that violate 3 or 4 (written by other software);
see 5.6 for `.zfs`.

### 5.2 Text preparation

This is the complete definition of the transform `prep(name, flags)` that
S11 5.2 summarises. It is applied to the name's bytes **including the
terminating NUL**, and the result is cut at its first NUL. `flags` is a
combination of 0x02 (fold to upper case), 0x04 (fold to lower case; never
used by directories) and a normalisation form (0x10 NFD, 0x50 NFC, 0x20 NFKD,
0x60 NFKC). 0x02 and 0x04 together, or a form bit pattern not in that list,
make every name unpreparable (S11 4.5).

All Unicode data is that of **Unicode 5.0.0**: simple case mappings
(UnicodeData.txt fields 12 and 13), decomposition mappings (field 5,
canonical and compatibility), canonical combining classes (field 3), and the
composition exclusions (CompositionExclusions.txt). Hangul syllables
decompose and compose algorithmically (L = U+1100 … U+1112,
V = U+1161 … U+1175, T = U+11A8 … U+11C2; syllable =
U+AC00 + (L·21 + V)·28 + T, with T = 0 for no trailing consonant).

#### 5.2.1 Splitting into characters

The input is scanned left to right. The length of a character is decided by
its first byte only:

| First byte | Length |
|---|---|
| 00–7F | 1 |
| C2–DF | 2 |
| E0–EF | 3 |
| F0–F4 | 4 |
| 80–C1, F5–FF | invalid: a 1-byte unit, copied unchanged |

Continuation bytes are not checked. If fewer bytes remain than the length,
the remaining bytes are copied unchanged as one unit. Units whose bytes are
not a well-formed UTF-8 character are never found in the Unicode tables and
are therefore copied unchanged; they also end a combining sequence (5.2.3).
(Names in filesystems with a normalisation form are always well-formed,
because a form forces `utf8only`, 5.1.)

#### 5.2.2 Case folding only (no normalisation form)

Each character is replaced by its simple uppercase mapping (0x02) or simple
lowercase mapping (0x04); characters without a mapping are unchanged. ASCII
`a`–`z` ↔ `A`–`Z`. The UTF-8 length of a character may change. Nothing else
is done.

#### 5.2.3 With a normalisation form

The input is processed as a sequence of **combining sequences**:

1. If the current byte is ASCII and the next byte is ASCII or the end of
   input, the byte is case-folded (if requested) and output; continue with
   the next byte.
2. Otherwise collect one sequence:
   1. Take one character (5.2.1). Invalid or incomplete units are output
      unchanged and form a sequence by themselves.
   2. Case-fold it (if requested), then decompose it fully: canonical
      decomposition for NFD/NFC, compatibility decomposition for NFKD/NFKC.
      Hangul syllables decompose to L V (T).
   3. Append following characters while each is a well-formed multi-byte
      character with a non-zero combining class, or a Hangul jamo that
      conjoins with the preceding jamo (V after L, T after LV). Each
      appended combining character is decomposed (not case-folded), except
      that U+0345 (combining ypogegrammeni) becomes U+0399 when folding to
      upper case. Stop at a starter (combining class 0), an ASCII byte, an
      invalid or incomplete unit, or the end.
   4. **Stream-safe limit:** if the sequence reaches 31 characters, append
      U+034F (combining grapheme joiner) and end the sequence there; the
      remaining combining characters start the next sequence.
   5. Put the non-starters of the sequence into canonical order: a stable
      sort by combining class, never moving a character across a starter.
   6. For NFC and NFKC, compose the sequence canonically: Hangul L V (T)
      into syllables; then, from its first starter, combine each following
      character that is not blocked with the current starter when a primary
      composite exists (excluded compositions are never formed). If the
      sequence ends in a starter, also try to combine that starter with the
      characters that follow in the **input** (as stored, before folding or
      decomposition), consuming each one that combines, until one does not.
   7. Output the sequence.

For well-formed names in ordinary use (no sequence longer than 30
non-starters, no unusual starter–starter compositions), the result equals
case folding followed by the standard Unicode 5.0.0 normalisation form. The
departures from the standard (the stream-safe joiner of step 2.4, the raw
look-ahead of step 2.6, and possibly the order in which blocking is evaluated
when several combining marks of equal class follow a composed starter) affect
the hashed form of the rare names that contain them; a writer must reproduce
them to stay hash-compatible (Q1).

#### 5.2.4 Examples

| Name (UTF-8 bytes) | dirflags | Prepared |
|---|---|---|
| `Readme.TXT` | 0x02 | `README.TXT` |
| `é` as `C3 A9` (U+00E9) | 0x10 (NFD) | `65 CC 81` (e + U+0301) |
| `e` + U+0301 = `65 CC 81` | 0x50 (NFC) | `C3 A9` |
| `é` as `C3 A9` | 0x12 (NFD, upper) | `45 CC 81` (E + U+0301) |
| `ﬁ` (U+FB01) = `EF AC 81` | 0x60 (NFKC) | `fi` = `66 69` |
| `ﬁ` (U+FB01) | 0x50 (NFC) | unchanged (canonical forms keep it) |
| `straße` | 0x02 | `STRAßE` (ß has no simple uppercase mapping) |
| `ǆ` (U+01C6) | 0x02 | `Ǆ` (U+01C4) |
| byte `FF` in a name | 0x02 | `FF` unchanged |

### 5.3 Lookup

To look up `name` in directory D:

1. If `name` is `.` or empty: the result is D. If `name` is `..`: the result
   is D's `ZPL_PARENT` (5.6).
2. If D is the root and `name` is `.zfs`: the virtual control directory
   (S33 5.5), unless it is disabled.
3. Otherwise choose the mode from 4.3 and search D's ZAP (S11 5.4). With
   several matches (possible in normalised modes) the result is the match
   with the lowest collision differentiator; the layer above may be told
   that the match was ambiguous (a "case conflict").
4. The result is the object number of the entry's value (3.2).

### 5.4 Inserting an entry

A writer adds `name` → object `X` to directory D (in the txg of the
operation) as follows:

1. Validate the name (5.1).
2. **Duplicate check in the request's mode.** Look `name` up in D with the
   mode of 4.3 for this request. If any entry matches, the operation fails
   with "exists" (or, for rename, that entry is the target, 5.8.4).
3. Add the entry with the exact name bytes as given (the stored name is
   never the prepared form): hash with the full dirflags, collision
   differentiator = the lowest value not used by entries of the same hash
   (S11 5.3), value = `X + type(X) · 2^60` (with type 0 below ZPL version 2).
   The ZAP insertion itself rejects only an exact byte-for-byte duplicate.
4. If the name is longer than 255 bytes, mark the dataset's
   `org.zfsonlinux:longname` feature active (5.9).

Consequences of step 2:

| Filesystem | Names that cannot coexist in one directory |
|---|---|
| sensitive, no form | identical byte strings only |
| sensitive, form F | names with equal F-normalised forms |
| insensitive | names equal after upper-case folding and F |
| mixed (ordinary requests) | names with equal F-normalised forms; case variants coexist (they share one hash and differ in collision differentiator) |

### 5.5 Removing an entry

Find the entry by the lookup of 5.3 with the request's mode (for mixed
filesystems, an ordinary request removes only the case-exact match; a
case-insensitive request removes the lowest-cd match) and remove it from the
ZAP. Directory and object updates are in 5.8.

### 5.6 `.` and `..`, listing

- `.` and `..` are never stored. `..` of a directory is its `ZPL_PARENT`
  attribute. The root's `ZPL_PARENT` is itself, so the root's `..` is the
  root. (A presentation layer may map the root of a snapshot's `..` to
  `.zfs/snapshot`; nothing on disk records it.)
- A directory listing presents `.`, then `..`, then (root only, when the
  control directory is visible) `.zfs`, then the ZAP entries in ZAP
  iteration order (S11 5.6), each with its stored name, object number and
  type (3.2). The reference Linux implementation uses listing positions 0, 1
  and 2 for the three virtual entries and the ZAP cursor value (S11 5.6) for
  the rest; positions are not stored.
- A stored entry named `.zfs` in the root is hidden by the reference
  implementation while the control directory is presented. libuserzfs
  presents the stored entry when it does not present the control directory,
  and never creates one.

### 5.7 Directory size and link count

| Attribute | Value kept by the reference writer |
|---|---|
| `ZPL_SIZE` | 2 + number of ZAP entries (2 at creation, +1 per entry added, −1 per entry removed) |
| `ZPL_LINKS` | 2 + number of entries naming directories (S33 5.6.8) |

- Emptiness is decided by the ZAP entry count (S11 5.5), never by
  `ZPL_SIZE`: some writers of the format do not maintain `ZPL_SIZE`.
- A reader reporting a directory's size may use `ZPL_SIZE` as stored.

### 5.8 On-disk changes of link, unlink, rmdir and rename

All changes of one operation are in one txg. "Now" is the operation's time;
timestamp and flag details are in S34 5.9.

#### 5.8.1 Link (new name for an existing non-directory X in directory T)

Preconditions: X is not a directory; X and T are both outside, or both
inside, extended-attribute directories (S34 flag `xattr`); X is not inside
the shares directory (S33 3.4); X is not on the delete queue (link count 0);
5.4 step 2 finds no match.

| Object | Change |
|---|---|
| X | `ZPL_LINKS` + 1; `ZPL_PARENT` = T; `ctime` = now |
| T | entry added (5.4); `ZPL_SIZE` + 1; `mtime` = `ctime` = now |

#### 5.8.2 Unlink (name N of non-directory X in directory D)

| Object | Change |
|---|---|
| D | entry N removed; `ZPL_SIZE` − 1; `mtime` = `ctime` = now |
| X | `ZPL_LINKS` − 1; if still > 0: `ctime` = now; if 0: added to the delete queue (S33 5.4) |

`ZPL_PARENT` of X is not changed.

#### 5.8.3 Rmdir (name N of directory X in directory D)

Preconditions: X's ZAP has no entries; X is not the root.

| Object | Change |
|---|---|
| D | entry N removed; `ZPL_SIZE` − 1; `ZPL_LINKS` − 1; `mtime` = `ctime` = now |
| X | `ZPL_LINKS` = 0 (from 2); added to the delete queue |

#### 5.8.4 Rename (name SN in directory SD to name TN in directory TD)

Preconditions:

- SN exists in SD (5.3 with the request's mode); call its object S.
- SD and TD are in the same filesystem and in the same namespace (both or
  neither are extended-attribute directories).
- If S is a directory, TD is not S and not inside S (walk `ZPL_PARENT` from
  TD up to the root).
- Neither name is `.` or `..`; TN is valid (5.1).
- If TD has project inheritance (flag `projinherit`) and TD ≠ SD, S's
  project ID must equal TD's (S37).
- **No-op cases:** if SD = TD and SN and TN are equal after preparation with
  dirflags minus 0x02 (that is, the same name up to normalisation), nothing
  changes. If the target lookup finds S itself (another link to the same
  object), nothing changes.
- **Case-only rename:** on an insensitive filesystem (or a mixed one with a
  case-insensitive request), when SN and TN are equal under the full
  dirflags, the source must match exactly and the target lookup is made
  case-exact, so `tim` → `Tim` renames the entry instead of finding itself.
- If TN exists (object T): T and S must both be directories or both not;
  a directory T must be empty. A "no replace" request fails instead.

Changes:

| Step | Object | Change |
|---:|---|---|
| 1 | S | flags `av_modified` set; `projinherit` set if TD has it |
| 2 | SD | entry SN removed; `ZPL_SIZE` − 1; `ZPL_LINKS` − 1 if S is a directory; `mtime` = `ctime` = now. S's link count is **not** changed |
| 3 | T (if TN existed) | removed as by unlink or rmdir (5.8.2, 5.8.3) from TD: entry TN removed, TD `ZPL_SIZE` − 1 (and `ZPL_LINKS` − 1 if T is a directory), T's link count decreased (a directory to 0), T queued when it reaches 0 |
| 4 | TD | entry TN → S added (value with S's type); `ZPL_SIZE` + 1; `ZPL_LINKS` + 1 if S is a directory; `mtime` = `ctime` = now |
| 5 | S | `ZPL_PARENT` = TD; `ctime` = now |

A moved directory's `..` changes through step 5 only; nothing inside S is
rewritten. When SD = TD the size and link changes of steps 2 and 4 cancel
out, but `mtime`/`ctime` are still updated.

**Exchange** (atomic swap of two existing names): steps 2 and 4 are done
for both objects without removing either; each object gets `ZPL_PARENT` =
its new directory, `ctime` = now and `av_modified`, and `projinherit` from
its new directory. Neither object's link count changes. Directory link
counts change only when one object is a directory and the other is not and
SD ≠ TD.

**Whiteout** (Linux overlay support): after a rename, a new character device
with permission bits 0 and device number 0 is created under SN in SD
(S33 5.6.3).

### 5.9 Long names

- The dataset property `longname` (S20) allows names of 256 … 1023 bytes. It
  can be set only when the pool feature `org.zfsonlinux:longname` is enabled.
- When a name of 256 bytes or more is first added in a dataset, the
  per-dataset feature `org.zfsonlinux:longname` becomes active for it
  (S18 6.8, S03).
- Only ZAPs of object type 20 may hold names longer than 255 bytes (S11 3.1);
  such a directory is necessarily fat.
- If `longname` is later turned off, existing long names remain valid and
  can be looked up and removed; no new long name may be created or used as a
  rename target.
- A reader must accept names up to 1023 bytes in any directory of a dataset
  whose `org.zfsonlinux:longname` feature is active, and should reject longer
  ones as corrupt.

### 5.10 Extended-attribute directories

An extended-attribute directory (S38) is an ordinary directory object (type
20, ZAP with dirflags) with flag `xattr` set, mode directory with sticky bit
and permissions 0777, `ZPL_PARENT` = the owning object, link count 2. It is
named by no directory entry: the owner's `ZPL_XATTR` attribute points to it.
Its entries name regular files (the attribute values), each with flag
`xattr`; the reference writer creates no other kinds of entries in it. Its
`ZPL_SIZE` and link count follow 5.7. It is removed with its owner (S33
5.6.7).

## 6. Invariants

- Every directory ZAP has normalisation flags = dirflags; ZAP flags 0.
- Every entry value has integer length 8 and count ≥ 1 (= 1 for writers);
  bits 48–59 are zero; the object number names an allocated object of type
  19 or 20 that is not on the delete queue; the type bits (version ≥ 2)
  equal the object's mode file type ≫ 12.
- No entry is named `.` or `..`; the root has no entry `.zfs` (written by
  conforming writers).
- Every name is 1 … 255 bytes, or ≤ 1023 bytes with the per-dataset longname
  feature active; it contains no `/`.
- With `utf8only` = 1, every name is well-formed UTF-8.
- In an insensitive filesystem, no two entries of one directory have equal
  prepared forms under dirflags; in a sensitive or mixed filesystem, no two
  entries have equal prepared forms under dirflags without 0x02 (for
  entries created through the rules of 5.4).
- A directory's `ZPL_LINKS` = 2 + the number of its entries whose type is
  directory.
- For every directory X other than the root, the shares directory and
  extended-attribute directories, exactly one entry in the whole
  filesystem names X, and that entry is in the directory named by X's
  `ZPL_PARENT`.
- An object named by an entry of directory D and having link count 1 has
  `ZPL_PARENT` = D. (With several links, `ZPL_PARENT` names the directory of
  the most recent link or rename, which may no longer contain a link.)

## 7. Examples

### 7.1 Directory with three entries (worked)

Case-sensitive filesystem, no form (dirflags 0). Directory object 0x40 with
entries `a.txt` (regular file 0x41), `sub` (directory 0x42), `ln` (symlink
0x43). Micro ZAP entries:

| Name | Value |
|---|---|
| `a.txt` | `0x8000000000000041` |
| `sub` | `0x4000000000000042` |
| `ln` | `0xA000000000000043` |

Directory attributes: `ZPL_SIZE` = 5, `ZPL_LINKS` = 3. Object 0x42 has
`ZPL_PARENT` = 0x40 and `ZPL_LINKS` = 2.

After renaming `sub` into the root (object 4): directory 0x40 has
`ZPL_SIZE` 4, `ZPL_LINKS` 2; root `ZPL_SIZE` + 1, `ZPL_LINKS` + 1; 0x42 has
`ZPL_PARENT` 4.

### 7.2 Mixed filesystem

Mixed, no form (dirflags 0x02). Creating `Makefile` and then `makefile`
(ordinary requests): the second duplicate check compares bytes, finds no
match, and the entry is added. Both names hash as `MAKEFILE`, so they get
the same hash with collision differentiators 0 and 1. A case-insensitive
lookup of `MAKEFILE` matches both and returns `Makefile` (cd 0) with a
conflict indication.

### 7.3 Golden pools

To be filled from golden reference pools: a micro and a fat directory ZAP,
a case-insensitive formD directory, a directory with a long name, and an
extended-attribute directory, each with pool image and offset.

## 8. Open questions

| # | Question | Status |
|---|---|---|
| Q1 | Text preparation (5.2.3): confirm by test vectors generated with the reference implementation (a test program, not by reading code) the behaviour for (a) sequences of more than 30 non-starters, (b) starter–starter compositions across sequences, (c) several equal-class combining marks after a composed starter, (d) malformed UTF-8 in case-folding-only directories. Until confirmed, libuserzfs implements 5.2 as written and refuses to create names containing (a)–(c) in normalising directories. | open |
| Q2 | Should libuserzfs (macOS, where users expect case-insensitive behaviour) default new filesystems to `casesensitivity=mixed` or `insensitive`, and which request kind should its own lookups use on mixed filesystems? Format-wise all are valid. | open (design) |
| Q3 | A stored name containing `/` (possible only through a foreign writer): reject the directory as corrupt, or present the name escaped? Proposal: present it, refuse to create such names. | open (design) |
| Q4 | Rename preconditions involving `immutable`, `nounlink` and `appendonly` flags, sticky directories and ACL permissions are policy (S36); confirm that nothing on disk depends on them. | open |
| Q5 | S11 open question 4 (exact text preparation) is answered by 5.2 here; S11 should point to it in its next revision. | open (S11 edit) |

## 9. Revision history

| Revision | Date | Change |
|---:|---|---|
| 1 | 2026-12-01 | initial draft |
