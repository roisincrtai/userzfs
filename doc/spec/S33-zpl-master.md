# S33 — Filesystem master node and versions

| | |
|---|---|
| Revision | 1 |
| Status | draft |
| Needed by | M7 |

## 1. Scope

A **filesystem** is an object set of type 2 (S09 3.2). Its objects implement
the POSIX file layer (called the **ZPL** in this spec): files, directories,
symbolic links, device nodes, FIFOs, sockets, and the bookkeeping objects that
tie them together. This document covers:

- the objects every filesystem object set contains, their object numbers and
  types;
- the **master node** (object 1) and every entry it can hold;
- the **ZPL versions** 1 … 5, what each adds, and how the version relates to
  the pool version;
- how a filesystem is created: every object, its type, its initial contents,
  and the attributes of the root directory;
- the **delete queue** (also called the unlinked set) and its crash
  semantics;
- the shares directory;
- the `.zfs` control directory, which is virtual (never stored);
- the rules a writer follows so that creating and removing files leaves the
  object set consistent: object allocation, link counts, generation numbers,
  parent pointers and timestamps.

Left to other documents:

- object-set root, meta-dnode, accounting dnodes: S09; dnodes: S10;
  ZAP encoding: S11;
- the system attributes of each file (layouts, bonus and spill storage, every
  attribute, legacy znode layout, flags, file data and block size): S34;
- directory entries, name rules, normalisation and lookup, and the per-entry
  details of link, unlink and rename: S35;
- ACL formats and the FUID table contents: S36;
- user/group/project accounting and quota objects: S37;
- extended attributes (directories and SA nvlist naming): S38;
- intent-log records that replay these operations: S17;
- DSL-side properties (`recordsize`, `dnodesize`, `xattr`, `acltype`,
  `snapdir`, `longname`, ...): S20; the dataset case-insensitive flag: S18.

## 2. Conventions

- Integers are unsigned. Bit 0 is the least significant bit.
- "Object" means an object number in the filesystem's object set.
- ZAP value forms are written as in S08 §2: **uint64** means integer length 8,
  count 1.
- **Hex key** (S11 5.9): a ZAP name formed from a 64-bit integer in lowercase
  hexadecimal, no prefix, no leading zeros.
- "Reference writer" means the behaviour of the reference implementation,
  given where a writer must follow it for compatibility.
- `txg` is the transaction group number (S16).

## 3. Structures

### 3.1 Objects of a filesystem object set

| Object | Name in this spec | Object type (S10) | Bonus type | Present |
|---:|---|---|---|---|
| 0 | meta-dnode | 10 | — | always (S09) |
| 1 | **master node** | 21 (ZFS master node; ZAP) | 0 | always; the number 1 is fixed |
| any | **SA master node** | 45 (SA master node; ZAP) | 0 | ZPL version ≥ 5 (S34) |
| any | **SA registry** | 46 (SA attr registration; ZAP) | 0 | once any SA attribute has been written (S34) |
| any | **SA layouts** | 47 (SA attr layouts; ZAP) | 0 | once any SA layout has been written (S34) |
| any | **delete queue** | 22 (ZFS delete queue; ZAP) | 0 | always |
| any | **root directory** | 20 (ZFS directory; ZAP) | 44 (SA) or 17 (znode) | always |
| any | **shares directory** | 20 | 44 or 17 | only if created (3.4) |
| any | **FUID table** | 35 (FUID table; packed nvlist) | 36 (FUID table size) | once a FUID has been assigned (S36) |
| any | quota objects | 40 (ZFS user/group/project quota; ZAP) | 0 | once a quota of that kind has been set (S37) |
| any | files and directories | 19 (plain file) or 20 (directory) | 44 or 17 | — |
| any | external ACL objects | 33 (ZFS ACL) or 18 (ZFS V0 ACL) | 0 | legacy files only (S34, S36) |
| 2⁶⁴ − 1, −2, −3 | accounting objects | 39 | — | in the root, S09/S37 |

Only object 1 has a fixed number. Every other object is found through the
master node (or, for files, through directories). Object numbers of the other
objects are the allocator's choice (5.6.1); readers must not assume them.

All regular files, symbolic links, device nodes, FIFOs and sockets are objects
of type 19. All directories (including the root, extended-attribute
directories and the shares directory) are objects of type 20. The kind of a
type-19 object is given by its mode attribute (S34).

### 3.2 Master node entries (object 1)

The master node is a ZAP (S11) with **no normalisation** (flags 0). Every
value is a uint64. Names are case-sensitive and are exactly as written.

| Entry name | Value | Meaning | Written |
|---|---|---|---|
| `VERSION` | ZPL version, 1 … 5 (4.1) | version of the filesystem layout | at creation; raised by upgrade (5.3) |
| `ROOT` | object number | the root directory | at creation |
| `DELETE_QUEUE` | object number | the delete queue (3.3) | at creation |
| `SA_ATTRS` | object number | the SA master node (S34) | at creation when the version is ≥ 5, or by the upgrade to 5 |
| `SHARES` | object number | the shares directory (3.4) | at creation by some platforms; absent otherwise |
| `FUID` | object number | the FUID table (S36) | when the first FUID entry is created |
| `normalization` | 0, 16 (formD), 32 (formKD), 80 (formC), 96 (formKC) | Unicode normalisation of names (S35); the value is also the ZAP normalisation-form bits of S11 4.5 | at creation by every current writer, whatever the version (non-zero values need version ≥ 3) |
| `utf8only` | 0 or 1 | names must be valid UTF-8 (S35) | as `normalization` |
| `casesensitivity` | 0 sensitive, 1 insensitive, 2 mixed | name case rules (S35) | as `normalization` |
| `defaultuserquota`, `defaultgroupquota`, `defaultprojectquota` | bytes; 0 = none | default per-ID space quotas (S37) | at creation by writers of release 2.4 and later; changed by property set; a set to 0 removes the entry |
| `defaultuserobjquota`, `defaultgroupobjquota`, `defaultprojectobjquota` | objects; 0 = none | default per-ID object quotas (S37) | as above |
| `userquota@`, `groupquota@`, `projectquota@`, `userobjquota@`, `groupobjquota@`, `projectobjquota@` | object number | the quota ZAP of that kind (S37) | when the first quota of that kind is set (version ≥ 4) |
| `FSID` | — | reserved name; no known writer stores it | never |

Reader rules:

- An absent `VERSION` means version 5 (the reference reader's default); a
  writer always stores it, so absence indicates damage or a foreign writer.
- An absent `normalization`, `utf8only` or `casesensitivity` means 0 (none,
  off, sensitive). These entries are absent in filesystems created by
  writers that predate ZPL version 3; current writers store them (as 0 when
  the version is below 3).
- An absent default-quota entry means 0.
- `ROOT` and `DELETE_QUEUE` are required. If either is missing the filesystem
  cannot be opened.
- `SA_ATTRS` is required when `VERSION` ≥ 5 and the pool version is ≥ 24
  (5.1). Filesystems at version 5 always have it.
- Entries with other names (including names written by newer software) are
  ignored by readers and preserved by writers.

Two quirks of the reference reader, recorded so that implementers are not
surprised:

- it also looks up entries named `xattr` and `acltype` in the master node.
  No known writer stores them; when absent, the platform default is used and
  the DSL property (S20) decides at mount time. A writer must not store them.
- the three name-rule entries (`normalization`, `utf8only`,
  `casesensitivity`) cannot be changed after creation (S20 "one-time"
  properties); the reference writer never rewrites them.

### 3.3 Delete queue (unlinked set)

A ZAP of type 22, no normalisation, found by the master-node entry
`DELETE_QUEUE`.

| Entry | Name | Value |
|---|---|---|
| one per object awaiting deletion | hex key of the object number | uint64, the object number |

An object is on the delete queue when it has no remaining directory entry
(link count 0, S34) but its storage has not yet been freed. Semantics: 5.4.

### 3.4 Shares directory

A directory object (type 20) whose number is the master-node entry `SHARES`.
It is used by the SMB/NFS share subsystem of some platforms to store share
definitions as regular files.

| Property | Value |
|---|---|
| created by | the FreeBSD and illumos writers, in the same txg as the filesystem (5.2 step 7); the Linux writer never creates it |
| mode | directory, permissions 0555 |
| owner / group | the kernel credential (0 / 0) |
| parent attribute | its own object number (like the root) |
| linked from | nothing: no directory entry names it |
| link count | 2 |
| visible as | `.zfs/shares` (5.5), where supported |

Files inside it are ordinary regular files whose parent attribute is the
shares directory. Writers must not create hard links to them from elsewhere.
A reader that does not serve shares may ignore the directory entirely.

## 4. Constants and enumerations

### 4.1 ZPL versions

| Version | Adds | Minimum pool version |
|---:|---|---:|
| 1 | initial layout: legacy znodes (bonus type 17, S34), V0 ACLs, directory entries with object number only | 1 |
| 2 | directory entries carry the entry type in their top 4 bits (S35 3.2) | 1 |
| 3 | FUIDs (64-bit owner/group values that can name Windows SIDs, S36) and the FUID table; the FUID ACL format (ACL version 1, S36); the name-rule entries `normalization`, `utf8only`, `casesensitivity`; system attribute flags in the upper half of the flags word (S34 3.6) | 9 |
| 4 | user/group space accounting and quotas (`userquota@` etc., S37) | 15 |
| 5 | system attributes (SA): bonus type 44, the SA master node, registry and layouts (S34); SA extended attributes become possible (S38) | 24 |

The pool versions here are the SPA versions of S03; pool version 5000
(feature flags) allows every ZPL version.

**Maximum ZPL version for a pool version** `p` is the largest version whose
minimum pool version is ≤ `p`:

| Pool version | Maximum ZPL version |
|---|---:|
| 1 … 8 | 2 |
| 9 … 14 | 3 |
| 15 … 23 | 4 |
| 24 … 28, 5000 | 5 |

A filesystem whose `VERSION` exceeds the maximum for its pool cannot be used
(the reference implementation refuses to mount it).

**Derived usage rules** (the reference implementation decides these per
filesystem when it is opened):

| Rule | Condition |
|---|---|
| owner/group values may be FUIDs, the FUID table may exist, new ACLs use the FUID format, new files get the `archive` and `av_modified` flags | ZPL version ≥ 3 **and** pool version ≥ 9 |
| new files are written with system attributes (bonus type 44) | ZPL version ≥ 5 **and** pool version ≥ 24 |
| user/group quotas may be set | ZPL version ≥ 4 |

### 4.2 Name-rule values

| Entry | Value | Name |
|---|---:|---|
| `casesensitivity` | 0 | sensitive |
| | 1 | insensitive |
| | 2 | mixed |
| `normalization` | 0 | none |
| | 16 (0x10) | formD |
| | 32 (0x20) | formKD |
| | 80 (0x50) | formC |
| | 96 (0x60) | formKC |
| `utf8only` | 0, 1 | off, on |

`normalization` ≠ 0 forces `utf8only` = 1 at creation.

The **directory normalisation flags** of the filesystem (the S11 4.5 flags
given to every directory ZAP it creates) are:

```
dirflags = normalization            if casesensitivity = 0
dirflags = normalization | 0x02     if casesensitivity = 1 or 2
```

So a case-insensitive or mixed filesystem without a normalisation form has
dirflags 0x02 (upper-case folding only).

### 4.3 Fixed values used at creation

| Item | Value |
|---|---|
| master node object number | 1 |
| root directory mode | directory, permissions 0755 (octal 040755 = 0x41ED) |
| shares directory mode | directory, permissions 0555 (octal 040555 = 0x416D) |
| new directory link count | 2 |
| new directory size attribute | 2 |
| default project ID | 0 |

## 5. Algorithms

### 5.1 Opening a filesystem (reader)

1. Open the object set (S18 6.3); check its type is 2 (S09).
2. Read the master node (object 1). Check its object type is 21.
3. Read `VERSION` (default 5). If it exceeds the maximum ZPL version for the
   pool version (4.1), refuse.
4. Read `normalization`, `utf8only`, `casesensitivity` (defaults 0) and
   compute dirflags (4.2).
5. Determine whether the filesystem uses system attributes: version ≥ 5 and
   pool version ≥ 24. If so, read `SA_ATTRS` (required) and set up the SA
   attribute table from the SA master node (S34 5.1). If not, only legacy
   znodes can exist; the reader still uses the legacy attribute table of
   S34 3.5.
   (Even a filesystem below version 5 may be read through the SA mechanism:
   legacy znodes are layout 0 of S34.)
6. Read `ROOT` and `DELETE_QUEUE` (required). Read `FUID`, `SHARES` and the
   quota entries if present.
7. Check the root object: type 20, bonus type 44 or 17, mode is a directory.

A read-only reader does not process the delete queue (5.4); it simply never
reaches the queued objects through directories.

### 5.2 Creating a filesystem (writer)

The filesystem contents are written in the txg in which the dataset and its
object set are created (S18 6.6 step 5). Inputs: the pool version, the
requested ZPL version (default: the maximum for the pool, 4.1; a lower value
may be requested, a higher one is refused), the name-rule values and default
quotas (each either requested or inherited from the parent filesystem's
master node, else 0), the creating user's uid and gid, and the dataset's
`dnodesize` property.

Steps, in the order the reference writer performs them (the order determines
the object numbers it gets, 5.6.1):

1. **Master node.** Allocate object 1 (it must be free: the object set is
   new) as a micro ZAP of type 21, bonus type 0, no normalisation, 512-byte
   dnode, initial data block size 512.
2. **Master node entries.** Add `normalization`, `utf8only`,
   `casesensitivity` and the six `default…quota` entries with their values.
   The name-rule entries are written whatever the version (non-zero values
   are refused below version 3); writers of release 2.4 and later store all
   six default-quota entries, value 0 included. Then add `VERSION`.
3. **SA master node** (version ≥ 5 only). Create a micro ZAP of type 45,
   bonus type 0, 512-byte dnode; add `SA_ATTRS` → its object number to the
   master node. It is empty at this point.
4. **Delete queue.** Create a micro ZAP of type 22, bonus type 0, 512-byte
   dnode, empty; add `DELETE_QUEUE` → its object number.
5. **Root directory.** Create a directory object exactly as for any new
   directory (5.6.3) with these attributes:

   | Attribute (S34) | Value |
   |---|---|
   | object type / bonus type | 20 / 44 (version ≥ 5 with SA) or 17 (otherwise) |
   | dnode size | the dataset's `dnodesize` (512 for `legacy`, 1024 for `auto`, else the given size; S20) |
   | directory ZAP | micro ZAP, data block size 512, normalisation flags = dirflags (4.2), no entries |
   | mode | 040755 |
   | uid / gid | the creating credential's uid and gid (normally 0 / 0) |
   | size | 2 |
   | links | 2 |
   | parent | **its own object number** |
   | gen | the creation txg |
   | atime, mtime, ctime, crtime | the creation time |
   | flags | as for any new object (S34 5.4.2): with FUIDs in use `archive` + `av_modified`, plus `acl_trivial`, `acl_auto_inherit` and, for mode 0755, `no_execs_denied`; plus `projid` when project accounting is enabled for the object set |
   | projid | 0 (only when project accounting is enabled) |
   | ACL | the trivial ACL for mode 0755 (S36): three entries (owner@, group@, everyone@) |

   Writing the root's attributes is the first SA write of the filesystem:
   it creates the SA registry and the SA layouts objects (S34 5.4.1), which
   therefore get the next object numbers after the root.
6. **Root entry.** Add `ROOT` → root object number to the master node.
7. **Shares directory** (FreeBSD and illumos writers only): create a
   directory as in step 5 but with mode 040555 and owner 0/0, parent = itself;
   add `SHARES` → its object number. Writers may omit this step (the Linux
   writer does); readers accept both.

Nothing else is created. The FUID table, quota objects and accounting
contents are created later on demand. The object-set flags and accounting
dnodes are as in S09 4.2 and S18 6.6.

Typical result (512-byte dnodes, Linux writer, ZPL 5): objects 1 master node,
2 SA master node, 3 delete queue, 4 root directory, 5 SA registry, 6 SA
layouts; root block pointer fill 6 (S09). On writers that create the shares
directory it is object 7. This numbering is what the reference allocator
produces for a fresh object set; it is not a rule (5.6.1).

### 5.3 Raising the ZPL version (upgrade)

A filesystem's version can only increase, and never beyond the maximum for
the pool (4.1). In one txg the writer:

1. Updates `VERSION` to the new value.
2. If the new version is ≥ 5 and the filesystem did not use SA before
   (`SA_ATTRS` absent): creates an empty SA master node (micro ZAP, type 45)
   and adds `SA_ATTRS`.
3. Writes a history record ("upgrade", from old to new version; S08 3.6).

Nothing else changes at the moment of upgrade:

- Existing files keep their legacy znodes (bonus type 17). The reference
  writer converts a legacy file to SA form the next time it rewrites that
  file's attributes (S34 5.7). Symbolic links are never converted.
- Raising to 4 enables quotas (S37); the accounting rescan is a separate
  object-set upgrade (S09 3.3, S37).
- Raising to 3 does not add or change the name-rule entries: they keep their
  creation values (absent means 0), and they cannot be changed later.

### 5.4 Delete queue semantics

**Adding.** When an operation removes the last link to an object (link
count reaches 0) the writer adds the object to the delete queue **in the same
txg** as the link-count change and the directory-entry removal. This holds
for:

- unlink of the last name of a file, symbolic link, device, FIFO or socket;
- rmdir (a directory's count drops from 2 to 0, S35 5.8);
- a rename that replaces an existing target whose last name it was;
- an anonymous temporary file (created with link count 0 and no name): it is
  queued in its creation txg;
- the extended-attribute directory of a file being destroyed (5.6.7).

The reference writer queues every such object, even when it intends to free
it immediately, because another holder may still have it open.

**Removing (draining).** A writer frees a queued object in this order:

1. Extended-attribute directory first (if the object is one): each entry
   is unlinked as a normal file (link count to 0, queued), in its own txg.
   If any cannot be removed, the directory stays queued.
2. Regular files: free all data blocks (they become holes, S10 4.4) in one or
   more txgs. The object stays queued meanwhile; a crash leaves a queued,
   partially truncated file, which is harmless.
3. In one final txg: if the object has an extended-attribute directory
   (S34 `xattr` attribute ≠ 0), set that directory's link count to 0 and
   queue it; remove the object's entry from the delete queue; free the
   object (and, for a legacy file, its external ACL object). For a directory,
   the ZAP contents are freed in this same txg (the directory is empty
   except for an extended-attribute directory, which is never a ZAP entry).

**When.** The reference writer drains the queue when a filesystem is
mounted read-write (in the background), and for each object when its last
in-memory reference is dropped. A crash at any point leaves every not yet
freed object on the queue, so the next read-write mount completes the work.

**Readers and snapshots.**

- Queued objects are not reachable from the root. A reader that only walks
  directories never sees them.
- A snapshot can contain queued objects (files open but unlinked when the
  snapshot was taken). They are never drained in the snapshot. A reader
  presenting the snapshot ignores them; their space is part of the
  snapshot's referenced space.
- A rollback or receive restores the queue as it was in the snapshot.
- Objects of the queue may be partially freed: their ZAP or data blocks may
  already be holes (S11 Q5).

**Invariant.** Every allocated object of type 19 or 20 whose link count is 0
is on the delete queue, except a root or shares directory (never linked,
link count 2) and extended-attribute directories, which have link count 2
and are reached through their file's `xattr` attribute. Conversely every
entry of the queue names an allocated object, or an object freed in a txg
whose queue removal is in the same txg (so, on disk, every entry names an
allocated object).

### 5.5 The `.zfs` control directory (virtual)

`.zfs` is presented by the reference implementation in the root directory of
every mounted filesystem (not of snapshots mounted under it). **Nothing of
it is stored on disk.** Contents:

| Path | Meaning |
|---|---|
| `.zfs` | virtual directory |
| `.zfs/snapshot` | one entry per snapshot of the dataset (from the DSL snapshot map, S18); each entry presents that snapshot's filesystem, read-only |
| `.zfs/shares` | the shares directory of 3.4 (where the platform supports it and `SHARES` exists) |

Rules that matter for the on-disk format:

- The name `.zfs` is **reserved in the root directory**: the reference writer
  refuses to create, rename to, or remove an entry of that name there.
  libuserzfs must do the same. (If a foreign writer has stored an entry
  `.zfs` in the root, the reference implementation hides it behind the
  virtual directory; a reader may expose it under its stored name when the
  virtual directory is not presented.)
- Visibility in listings follows the DSL property `snapdir` (S20): hidden
  (default; reachable by name but not listed), visible (listed), or disabled
  (not reachable). This is runtime policy only.
- Inode numbers of the virtual entries are outside the stored object range
  on Linux (2⁴⁸ − 1 for `.zfs`, 2⁴⁸ − 2 for `shares`, 2⁴⁸ − 3 for
  `snapshot`, and 2⁴⁸ − 4 − (snapshot's dataset object number) for each
  snapshot directory) and are 1 and 2 on FreeBSD. They are never stored.

### 5.6 Writer rules for creating and removing files

These rules keep the object set consistent with what the reference
implementation reads and checks. Per-entry directory rules (normalisation,
duplicate checks, rename edge cases) are in S35; attribute encoding is in
S34. Every numbered operation below is done in **one txg**.

#### 5.6.1 Object allocation

- Object 0 is never allocated; object 1 is the master node.
- A new ZPL object uses `S` slots, `S = dnode size / 512`, where the dnode
  size comes from the `dnodesize` property (S20) at the moment of creation.
  Bookkeeping objects (master node, SA objects, delete queue, quota and
  FUID objects) always use one slot.
- The `S` slots must be free and lie within one dnode block (S09 4.4).
- A slot range freed in txg `t` must not be reused until txg `t` is synced:
  the reference allocator never hands out a number whose free is still
  pending. (Reusing it inside the same txg would merge the free and the new
  allocation into one dnode write.)
- The choice among free numbers is unconstrained by the format. The reference
  allocator hands out numbers upward from a per-CPU position in chunks, so
  numbers are mostly but not strictly increasing. libuserzfs may allocate
  lowest-free-first.
- Object numbers must be < 2⁴⁸ (S09). In addition, a writer should keep
  numbers below 2⁴⁸ − 2⁴⁰ so that no stored object can be confused with the
  Linux virtual inode numbers of 5.5 (Q4).
- An object number may be reused after the object is freed. A new object
  with a reused number gets a new generation number (5.6.2), which lets
  clients (for example NFS file handles) detect the reuse.

#### 5.6.2 Generation numbers

- `gen` (S34) is set once, at creation, to the txg in which the object is
  created. When an intent-log replay re-creates an object, it uses the
  generation recorded in the log (the original txg).
- `gen` is never 0 for an allocated ZPL object; the reference reader rejects
  an object with `gen` = 0.
- `gen` is not unique among objects (all objects created in one txg share
  it). The pair (object number, `gen`) identifies one incarnation of a file.
- `gen` never changes afterwards (not on rename, link, or attribute change).

#### 5.6.3 Creating an object (file, directory, symlink, device, FIFO, socket)

In the txg of the creation:

1. Allocate the object: type 20 for a directory (a micro ZAP with data block
   size 512 and normalisation flags = dirflags), type 19 otherwise (data
   block size 512, no blocks). Indirect block shift 17, one level,
   checksum and compression fields 0 (inherit). Bonus type 44 when the
   filesystem uses SA, else 17; nblkptr is 1 (the bonus takes the rest of
   the dnode, S10 3.7).
2. Write all attributes (S34 5.4.2), including:
   - `links` = 2 for a directory; 1 otherwise (0 for an anonymous
     temporary file);
   - `size` = 2 for a directory; 0 otherwise (a symlink's size is set to the
     target length when the target is written, still in this txg);
   - `parent` = the containing directory's object number (for an
     extended-attribute directory: the file's object number);
   - `gen` = the current txg;
   - `crtime` = `ctime` = now; `atime` and `mtime` = now unless the caller
     supplies them.
3. For a symbolic link, store the target (S34 5.5) and set `size`.
4. Add the directory entry (S35 5.4) in the parent: the entry's value encodes
   the object number and its type (S35 3.2).
5. Update the parent directory: `size` + 1; `links` + 1 if the new object is
   a directory; `mtime` = `ctime` = now (S34 5.9).
6. Anonymous temporary files skip steps 4–5 and are added to the delete
   queue instead (5.4).

Accounting (S37) and the intent-log record (S17) are written in the same
txg.

#### 5.6.4 Adding a link (hard link)

Only to non-directories, and only between two objects of the same namespace
(both ordinary, or both inside extended-attribute directories). Not to files
inside the shares directory. In one txg:

1. Target object: `links` + 1; `ctime` = now; **`parent` = the directory
   receiving the new name**.
2. Add the entry in that directory; update it as in 5.6.3 step 5.

So `parent` of a multiply-linked file names the directory of its most
recently added (or renamed) link, which need not still contain a link to it.

#### 5.6.5 Removing a name (unlink, rmdir)

In one txg:

1. Remove the entry from the directory (S35 5.5).
2. Object: `links` − 1, except for a directory, whose count goes from 2 to
   0 (a directory may be removed only when its ZAP has no entries). If the
   count is still > 0: `ctime` = now. If it reached 0: add the object to the
   delete queue (5.4); `ctime` is not required to change.
3. Directory: `size` − 1; `links` − 1 if the removed object was a
   directory; `mtime` = `ctime` = now.

`parent` of the object is **not** changed, even when other links remain.

#### 5.6.6 Rename

Rename is the combination of 5.6.5 (without the link-count change) on the
source and 5.6.4 (without the link-count change) on the target, plus
removal of an existing target name, all in one txg. The full rule set
(including exchange and whiteout variants, `..` of a moved directory, and
link-count changes of both parents) is in S35 5.8.

#### 5.6.7 Destroying an object

When an object with link count 0 is freed (5.4 step 3), in the same txg:
its extended-attribute directory, if any, gets link count 0 and is queued;
the object is removed from the delete queue and freed; a legacy file's
external ACL object is freed. Accounting is updated (S37).

#### 5.6.8 Link counts, summary

| Object | `links` |
|---|---|
| regular file, symlink, device, FIFO, socket | number of directory entries naming it |
| directory | 2 + number of entries in it that name directories |
| root directory | 2 + number of subdirectory entries (its `..` is itself and is not counted again) |
| extended-attribute directory | 2 (it never has subdirectories) |
| shares directory | 2 |
| object on the delete queue | 0 |

## 6. Invariants

- Object 1 is an allocated ZAP of type 21. Its `ROOT` and `DELETE_QUEUE`
  entries name allocated objects of types 20 and 22.
- `VERSION` ≤ maximum ZPL version of the pool (4.1).
- If `VERSION` ≥ 5 and pool version ≥ 24, `SA_ATTRS` names an allocated
  object of type 45.
- Every directory ZAP of the filesystem has normalisation flags = dirflags
  (4.2). (Directories are never re-normalised.)
- The root directory's `parent` is its own object number; it is not named by
  any directory entry. The same holds for the shares directory.
- `normalization` ≠ 0 implies `utf8only` = 1.
- A filesystem created case-insensitive (`casesensitivity` = 1) has the
  dataset flag bit 16 set on its head dataset (S18), except the pool's root
  dataset as created by the reference writer (S18 6.5).
- Delete-queue invariant of 5.4.
- Every allocated type-19/20 object other than root, shares directory,
  extended-attribute directories and queued objects is reachable from the
  root through directory entries.
- `gen` of every ZPL object is ≥ 1 and ≤ the txg of the object set's last
  write.

## 7. Examples

### 7.1 Master node of a new filesystem (worked, from the definitions)

Linux writer of release 2.4, pool version 5000, no project accounting,
default properties. Master node (object 1) entries, by name (micro ZAP; the
iteration order depends on the salt, S11 5.6):

| Name | Value |
|---|---|
| `normalization` | 0 |
| `utf8only` | 0 |
| `casesensitivity` | 0 |
| `defaultuserquota` | 0 |
| `defaultgroupquota` | 0 |
| `defaultprojectquota` | 0 |
| `defaultuserobjquota` | 0 |
| `defaultgroupobjquota` | 0 |
| `defaultprojectobjquota` | 0 |
| `VERSION` | 5 |
| `SA_ATTRS` | 2 |
| `DELETE_QUEUE` | 3 |
| `ROOT` | 4 |

13 entries; a writer before release 2.4 produces the same without the six
default-quota entries (7 entries). The SA master node (object 2) then holds
`REGISTRY` → 5 and `LAYOUTS` → 6 (S34). The root's attributes are shown in
S34 7.1.

### 7.2 Case-insensitive filesystem

Created with `casesensitivity=insensitive`, `normalization=formD`: master
node `normalization` = 16, `utf8only` = 1 (forced), `casesensitivity` = 1;
every directory ZAP has normalisation flags 0x12 (S11 4.5); the head dataset
has flag bit 16.

### 7.3 Golden pools

To be filled from golden reference pools: annotated dumps of the master node,
SA master node and delete queue of a new filesystem, of a filesystem upgraded
from version 4 to 5, of a filesystem with a non-empty delete queue in a
snapshot, and of a FreeBSD-created filesystem with a shares directory.

## 8. Open questions

| # | Question | Status |
|---|---|---|
| Q1 | Do writers before release 2.4 or on other platforms store any master-node entries not listed in 3.2? Confirm on golden pools from illumos, FreeBSD and old Linux releases. | open |
| Q2 | Should libuserzfs create the shares directory? It is created by FreeBSD/illumos and ignored by Linux; it costs one object and is visible as `.zfs/shares`. Proposal: do not create it; read and preserve it when present. | open (design) |
| Q3 | Which default should libuserzfs use for the ZPL version of a new filesystem in a pool of version < 5000 (legacy pools)? Proposal: the maximum of 4.1, as the reference writer does. | open (design) |
| Q4 | The Linux reference exposes `.zfs` and its children with inode numbers just below 2⁴⁸. The format allows object numbers up to 2⁴⁸ − 1, so a sufficiently full object set could collide. Is there any rule in the reference allocator preventing it? Proposal in 5.6.1: libuserzfs keeps object numbers below 2⁴⁸ − 2⁴⁰. | open |
| Q5 | Is the master-node default of version 5 for an absent `VERSION` the right reader behaviour, or should libuserzfs refuse such a filesystem as damaged? | open (design) |
| Q6 | Timestamps and flags on the target of a delete (link count reaching 0): the reference writer skips the `ctime` update in that case. Confirm no reader depends on it. | open |

## 9. Revision history

| Revision | Date | Change |
|---:|---|---|
| 1 | 2026-12-01 | initial draft |
