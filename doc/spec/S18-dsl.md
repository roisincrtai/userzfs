# S18 — DSL directories and datasets

| | |
|---|---|
| Revision | 5 |
| Status | draft |
| Needed by | M1 (reading); M6 (writing) |

## 1. Scope

The **DSL** (dataset and snapshot layer) is the tree of named datasets stored
in the MOS (S08). It is made of two kinds of MOS objects:

- a **DSL directory** is a node of the name tree. It has a name (from its
  parent's child map), children, properties, and space accounting. Each
  filesystem or volume has one directory.
- a **DSL dataset** is one object set with its history: a **head** dataset
  (the live filesystem or volume) or a **snapshot**. Every dataset belongs to
  one directory.

This document specifies all fields of both records, the maps that link them,
the extensible (ZAP) form of both objects, the special directories created at
pool creation, how a reader enumerates every filesystem, volume, snapshot and
bookmark and builds its full name, how a dataset's object set is found, and
how properties are stored, as needed to report them read-only.

Rules for writing (space accounting updates, snapshot creation, clone
promotion, destroy) are added in a later revision for M6. Field meanings are
complete here.

Revision 2 adds the first write rules: what pool creation writes to the DSL
(§6.5), creating a filesystem or a volume (§6.6, §6.7), when DSL objects are
extended and per-dataset features become active (§6.8), and how the records
change when blocks are born and freed (§6.9, with the equations in S16
§5.9). Snapshot and clone creation, rename, promotion, rollback and destroy
remain for a later revision.

Revision 3 corrects the deadlist contents written by pool creation and by
dataset creation from `$ORIGIN@$ORIGIN` (§6.5, §6.6; rules in S19 §5.3).

Revision 4 adds snapshot creation (§6.10), the effect of a head's writes
after a snapshot (§6.11), snapshot destroy with user holds and deferred
destroy (§6.12), `free_bpobj` processing (§6.13), rollback (§6.14), clone
creation (§6.15) and worked examples (§6.17). Promotion and rename remain
open (§6.16, Q3, Q9).

Revision 5 answers Q9: clone promotion (§6.16), renaming a filesystem or
volume, including moving it to another parent (§6.18), and renaming
snapshots, singly or recursively (§6.19), each with preconditions, every
record change, history records, feature effects, worked examples and checks.
No deadlist operation is added: promotion and rename change no deadlist
(S19 unchanged).

Not covered here:

- object-set contents (S09), filesystems (S33 and later), volumes (S12);
- block pointers (S07); ZAP encoding (S11); dnodes and bonus buffers (S10);
- deadlists and livelists (S19); property names, types and defaults (S20);
- encryption keys and parameters (S28); send/receive and redaction (S24);
- txg numbering, copy-on-write, freeing and the accounting equations (S16).

## 2. Conventions

- All integer fields are unsigned 64-bit integers in the byte order of the
  dnode block that holds the bonus buffer (S10), unless stated otherwise. The
  whole record is byte-swapped as an array of 64-bit words, including the
  embedded block pointer.
- Times are seconds since 1970-01-01 00:00:00 UTC.
- "Object" means a MOS object number; 0 means none.
- **Hex key**: a ZAP entry name formed from a 64-bit integer written in
  lowercase hexadecimal, without prefix or leading zeros. The entry's value is
  a uint64 equal to that integer (integer length 8, count 1).
- ZAP value forms (integer length × count) are as in S08 §2: uint64,
  uint64[n], string (length 1, count = bytes including the terminating NUL).

## 3. Structures

### 3.1 Object types

| Object | Object type | Bonus type | Bonus length | Data |
|---|---|---|---|---|
| DSL directory | 12, or 196 (0xC4) when extended | 12 | 256 | none, or a ZAP when extended (3.4) |
| DSL dataset | 16, or 196 (0xC4) when extended | 16 | 320 | none, or a ZAP when extended (3.4) |
| child map | 13 | none | — | ZAP: name → directory object |
| snapshot map | 14 | none | — | ZAP: name → dataset object |
| properties | 15 | none | — | ZAP (§5) |
| delegated permissions | 32 | none | — | ZAP (3.6) |
| next clones | 37 | none | — | ZAP of hex keys |
| directory clones | 52 | none | — | ZAP of hex keys |
| user holds | 41 | none | — | ZAP: tag → time |
| bookmarks | 196 (0xC4) | none | — | ZAP (3.5) |
| deadlist | 50 | 51 | — | S19 |

A reader identifies the records by the **bonus type** (12 or 16), not by the
object type, because the object type changes when the object is extended.

### 3.2 DSL directory record (bonus, 256 bytes)

| Offset | Size | Type | Field | Meaning |
|---:|---:|---|---|---|
| 0 | 8 | uint64 | creation time | time the directory was created; informational |
| 8 | 8 | uint64 | head dataset | object of this directory's head dataset; 0 for directories with no dataset (`$MOS`, `$FREE`, `$LEAK`) |
| 16 | 8 | uint64 | parent | object of the parent directory; 0 for the root directory only |
| 24 | 8 | uint64 | origin | for a clone: object of the snapshot it was cloned from. For other filesystems and volumes in pools of version ≥ 11: the `$ORIGIN@$ORIGIN` snapshot (§4.4). 0 otherwise. |
| 32 | 8 | uint64 | child map | object of the child map (type 13) |
| 40 | 8 | uint64 | used | bytes of allocated space charged to this directory, including descendants and reservations (the `used` property) |
| 48 | 8 | uint64 | compressed | physical (compressed) bytes of all blocks charged to this directory and its descendants |
| 56 | 8 | uint64 | uncompressed | logical bytes of the same blocks (the `logicalused` property) |
| 64 | 8 | uint64 | quota | `quota` property value in bytes; 0 = none |
| 72 | 8 | uint64 | reservation | `reservation` property value in bytes; 0 = none |
| 80 | 8 | uint64 | properties | object of the properties ZAP (type 15) |
| 88 | 8 | uint64 | delegations | object of the delegated-permission ZAP (type 32); 0 = none |
| 96 | 8 | uint64 | flags | bit 0: the used breakdown (offset 104) is maintained. Other bits 0. |
| 104 | 40 | uint64[5] | used breakdown | the `used` value split by cause, indexed as in the table below |
| 144 | 8 | uint64 | clones | object of the directory clones ZAP (type 52): hex keys of the head datasets of clones made from snapshots of this directory. 0 = none. |
| 152 | 104 | uint64[13] | reserved | 0 |

**Used breakdown indices** (valid only when flags bit 0 is set):

| Index | Offset | Meaning | Property |
|---:|---:|---|---|
| 0 | 104 | space referenced only by the head dataset | `usedbydataset` |
| 1 | 112 | space held only by snapshots | `usedbysnapshots` |
| 2 | 120 | space used by child directories | `usedbychildren` (with index 3) |
| 3 | 128 | unused part of the children's reservations | `usedbychildren` (with index 2) |
| 4 | 136 | unused part of the head's `refreservation` | `usedbyrefreservation` |

When flags bit 0 is set, `used` = Σ breakdown[0…4]. The bit is set on
directories created at pool version ≥ 13.

Compression ratio of the directory (the `compressratio` property), as a
fixed-point value ×100: 100 if `compressed` = 0, otherwise
⌊uncompressed × 100 / compressed⌋.

### 3.3 DSL dataset record (bonus, 320 bytes)

| Offset | Size | Type | Field | Meaning |
|---:|---:|---|---|---|
| 0 | 8 | uint64 | directory | object of the DSL directory this dataset belongs to |
| 8 | 8 | uint64 | previous snapshot | object of the next older snapshot in this dataset's history (§4.2); 0 if none |
| 16 | 8 | uint64 | previous snapshot txg | creation txg of the previous snapshot; 0 if none |
| 24 | 8 | uint64 | next snapshot | snapshots only: object of the next newer snapshot of the same directory, or of the head dataset if this is the newest. 0 for head datasets. |
| 32 | 8 | uint64 | snapshot map | head datasets: object of the snapshot map (type 14). 0 for snapshots. |
| 40 | 8 | uint64 | children | 0 for a head dataset. For a snapshot: 1 (for its next snapshot or head) plus the number of clones made from it. |
| 48 | 8 | uint64 | creation time | time the dataset was created (`creation`) |
| 56 | 8 | uint64 | creation txg | txg in which it was created (`createtxg`); 1 for datasets created in the pool-creation txg |
| 64 | 8 | uint64 | deadlist | object of the dataset's deadlist (S19) |
| 72 | 8 | uint64 | referenced | bytes of allocated space referenced by this dataset, including space shared with other datasets (`referenced`) |
| 80 | 8 | uint64 | compressed | physical bytes of the blocks referenced |
| 88 | 8 | uint64 | uncompressed | logical bytes of the blocks referenced (`logicalreferenced`) |
| 96 | 8 | uint64 | unique | snapshots: bytes referenced only by this snapshot. Head datasets: bytes not shared with the newest snapshot, valid only when flag bit 2 is set. |
| 104 | 8 | uint64 | fsid GUID | 56-bit identifier used as a file-system ID; may be replaced in memory to avoid collisions |
| 112 | 8 | uint64 | GUID | random 64-bit identifier; never changes (`guid`) |
| 120 | 8 | uint64 | flags | see table below |
| 128 | 128 | block pointer | root block pointer | block pointer of the dataset's object-set root (S07, S09) |
| 256 | 8 | uint64 | next clones | snapshots only: object of the next-clones ZAP (type 37), hex keys of the datasets, other than its next snapshot, whose previous snapshot is this snapshot (the oldest dataset of each clone). 0 = none. |
| 264 | 8 | uint64 | snapshot properties | snapshots only: object of a properties ZAP (type 15) for properties set on the snapshot; 0 = none |
| 272 | 8 | uint64 | user holds | snapshots only: object of the user-hold ZAP (type 41); 0 = none |
| 280 | 40 | uint64[5] | reserved | 0 |

**Dataset flags** (offset 120):

| Bit | Value | Meaning |
|---:|---|---|
| 0 | 0x1 | inconsistent: the dataset is being received or a receive did not finish; its contents must not be presented |
| 1 | 0x2 | must not be promoted |
| 2 | 0x4 | the `unique` field of a head dataset is accurate (set at pool version ≥ 9) |
| 3 | 0x8 | deferred destroy: destroy the snapshot when its last hold and clone are gone |
| 16 | 0x10000 | case-insensitive: the filesystem in this dataset uses case-insensitive name lookup; snapshot names are also looked up case-insensitively (§4.3) |

Other bits are 0. A clone inherits bits 0 and 16 from its origin snapshot; a
snapshot copies all flags from its head at creation.

**Head or snapshot.** A dataset is a snapshot if and only if
`children ≠ 0`.

Compression ratio of the dataset (`refcompressratio`): as in 3.2, using
the dataset's `compressed` and `uncompressed` fields.

### 3.4 Extended (ZAP) form of directories and datasets

When the feature `extensible_dataset` (S03) is enabled, a DSL directory or
dataset may be **extended**:

- its object type is changed from 12 or 16 to 196 (0xC4, generic ZAP
  metadata);
- its data becomes a ZAP (S11), created as an empty micro ZAP, which holds
  extra fields;
- its bonus buffer (type and contents) is unchanged.

Each extended object adds 1 to the refcount of `extensible_dataset`; freeing
it subtracts 1. An object is never changed back to the plain form.

A reader treats an object as extended exactly when its object type is 196.
Readers ignore unknown entry names.

**Directory ZAP entries:**

| Name | Value | Meaning | Spec |
|---|---|---|---|
| `com.joyent:filesystem_count` | uint64 | number of descendant filesystems and volumes (feature `filesystem_limits`) | S20 |
| `com.joyent:snapshot_count` | uint64 | number of snapshots of this directory and its descendants (feature `filesystem_limits`) | S20 |
| `com.datto:crypto_key_obj` | uint64 object | DSL crypto key object of this encryption root or encrypted dataset | S28 |
| `com.delphix:livelist` | uint64 object | livelist of a clone (feature `livelist`) | S19 |
| `com.ixsystems:snapshots_changed` | uint64[2] | time of the last snapshot create, destroy or rename in this directory: seconds since 1970, then nanoseconds | S20 |

**Dataset ZAP entries:**

| Name | Value | Meaning | Spec |
|---|---|---|---|
| *feature GUID* of a per-dataset feature | uint64 = 0 (boolean features) or uint64[n] (array features) | the feature is in use by this dataset (S03 §5.4) | S03 |
| `com.delphix:bookmarks` | uint64 object | bookmark ZAP of a head dataset (3.5) | 3.5 |
| `com.delphix:remap_deadlist` | uint64 object | remap deadlist (device removal) | S30 |
| `com.datto:ivset_guid` | uint64 | IV-set GUID of an encrypted snapshot | S28 |
| `org.openzfs:raw_received` | uint64, 1 | the snapshot was received by a raw receive | S24 |
| `com.delphix:resume_fromguid` | uint64 | resumable receive in progress: GUID of the incremental source | S24 |
| `com.delphix:resume_toguid` | uint64 | resumable receive: GUID of the snapshot being received | S24 |
| `com.delphix:resume_toname` | string | resumable receive: name of the snapshot being received | S24 |
| `com.delphix:resume_object` | uint64 | resumable receive: next object to receive | S24 |
| `com.delphix:resume_offset` | uint64 | resumable receive: next offset in that object | S24 |
| `com.delphix:resume_bytes` | uint64 | resumable receive: bytes received so far | S24 |
| `com.delphix:resume_largeblockok` | uint64, 1 | resumable receive: stream uses large blocks | S24 |
| `com.delphix:resume_embedok` | uint64, 1 | resumable receive: stream uses embedded blocks | S24 |
| `com.delphix:resume_compressok` | uint64, 1 | resumable receive: stream uses compressed blocks | S24 |
| `com.datto:resume_rawok` | uint64, 1 | resumable receive: raw stream | S24 |
| `com.delphix:resume_redact_book_snaps` | uint64[n] | resumable receive: GUIDs of the redaction snapshots | S24 |

The per-dataset feature GUIDs are those with the "per dataset" flag in S03 §8,
for example `org.open-zfs:large_blocks`, `org.zfsonlinux:large_dnode`,
`org.illumos:sha512`, `org.illumos:skein`, `org.illumos:edonr`,
`org.openzfs:blake3`, `org.freebsd:zstd_compress`, `com.datto:encryption`,
`org.zfsonlinux:userobj_accounting`, `org.zfsonlinux:project_quota`,
`com.delphix:redacted_datasets`, `org.openzfs:zilsaxattr`,
`org.zfsonlinux:longname`, `com.klarasystems:large_microzap`,
`com.truenas:physical_rewrite`. A reader that finds an entry for a feature it
does not support must not open that dataset's object set. (The pool import
checks of S03 normally prevent this.)

A snapshot or clone, when created, receives the same feature entries as its
source.

### 3.5 Bookmark ZAP

| Property | Value |
|---|---|
| Object type | 196 (0xC4) |
| Referenced by | entry `com.delphix:bookmarks` of a head dataset's ZAP |
| Name normalisation | case folding to upper case (normalisation flags value 0x2, S11); used for lookups when the dataset's flag bit 16 is set |
| Entry name | bookmark name (the part after `#`) |
| Entry value | bookmark record: uint64[3] (version 1) or uint64[12] (version 2) |

**Bookmark record** (64-bit words, in the ZAP's integer byte order):

| Word | Field | Meaning |
|---:|---|---|
| 0 | GUID | GUID of the snapshot the bookmark was made from |
| 1 | creation txg | creation txg of that snapshot |
| 2 | creation time | creation time of that snapshot |
| 3 | redaction list | object of a redaction list (S24); 0 = none |
| 4 | flags | bit 0: words 5–10 are valid; bit 1: the snapshot still existed when they were recorded |
| 5 | referenced | `referenced` of the snapshot |
| 6 | compressed | `compressed` of the snapshot |
| 7 | uncompressed | `uncompressed` of the snapshot |
| 8 | referenced freed | referenced bytes freed between the snapshot and its next snapshot |
| 9 | compressed freed | the same, compressed |
| 10 | uncompressed freed | the same, uncompressed |
| 11 | IV-set GUID | encrypted datasets (S28) |

A version-2 record is written only when feature `bookmark_v2` is enabled and
at least one of words 3, 4 (bit 0) or 11 is non-zero; each such record adds 1
to the refcount of `bookmark_v2`. A missing word reads as 0. Creating the
bookmark ZAP adds 1 to the refcount of `bookmarks`.

### 3.6 Other maps

| Map | Entries |
|---|---|
| child map (type 13) | name of a child directory → uint64 object of that directory. No normalisation. |
| snapshot map (type 14) | snapshot name (the part after `@`) → uint64 object of the snapshot dataset. Created with case-folding normalisation (flags 0x2, S11). |
| next clones (type 37), directory clones (type 52) | hex keys of dataset objects |
| user holds (type 41) | hold tag → uint64 time the hold was placed. A snapshot with at least one entry cannot be destroyed. |
| delegated permissions (type 32) | "who" key (S20) → uint64 object of a second type-32 ZAP whose entry names are permission names, each with uint64 value 0 |

## 4. Constants and special directories

### 4.1 Name limits

| Item | Limit |
|---|---|
| full name (`pool/a/b@snap`, `pool/a#bm`) | at most 255 bytes (256 including the terminating NUL) |
| one map entry name | at most 255 bytes (ZAP limit, S11) |
| separators | `/` between directory components, `@` before a snapshot name, `#` before a bookmark name |

Names of directories that begin with `$` are hidden internal directories.
Names that begin with `%` are hidden temporary datasets (a resumable receive
into an existing filesystem uses a hidden child named `%recv`).

### 4.2 Snapshot chain

For a head dataset H in directory D:

- H.previous snapshot = newest snapshot of D (or, if D has no snapshots, the
  origin snapshot or 0);
- each snapshot S of D has S.directory = D and S.next snapshot = the next newer
  snapshot of D, or H for the newest;
- following "previous snapshot" from H visits the snapshots of D from newest to
  oldest; after the oldest it continues to D.origin (a snapshot in another
  directory) or ends at 0.

The snapshots of D are exactly the values in H's snapshot map. A reader uses
the snapshot map, not the chain, to list them.

### 4.3 Snapshot lookup

A snapshot name is looked up in the head's snapshot map. If the head's flag
bit 16 is set, the lookup uses the map's case-insensitive matching (S11); if
the map does not support it, an exact lookup is used.

### 4.4 Special directories

Created at pool creation, as children of the root directory:

| Name | Pool version | Head dataset | Purpose |
|---|---|---|---|
| `$MOS` | all | none (0) | charges the space of the MOS itself |
| `$FREE` | ≥ 26 | none (0) | charges space being freed by background destroys (`free_bpobj`, S08) |
| `$ORIGIN` | ≥ 11 | yes | holds the snapshot `$ORIGIN@$ORIGIN` |
| `$LEAK` | any | none (0) | created only when leaked space is recorded; may be absent |

**`$ORIGIN`.** At creation, a dataset is made in `$ORIGIN` and immediately
snapshotted with the snapshot name `$ORIGIN`. That snapshot (`$ORIGIN@$ORIGIN`)
has creation txg 1. Its object set is empty; its root block pointer may be a
hole (S07), which a reader treats as an empty object set. Every filesystem or
volume created later without a clone source gets:

- directory origin = the `$ORIGIN@$ORIGIN` dataset object;
- head previous snapshot = that object, previous snapshot txg = 1;
- the `$ORIGIN@$ORIGIN` children count is incremented;
- its head dataset is added to the next-clones ZAP of `$ORIGIN@$ORIGIN`
  (pool version ≥ 11) and to the clones ZAP of the `$ORIGIN` directory (pool
  version ≥ 26).

A directory is a **clone** if and only if its origin ≠ 0 and its origin ≠ the
`$ORIGIN@$ORIGIN` object.

**Root directory.** `root_dataset` in the object directory (S08) names the root
DSL directory. Its name is the pool name (from the configuration `name`, S08),
its parent is 0, and its head dataset is the pool's top-level filesystem.

### 4.5 Object-set types

The dataset kind is taken from the type field of the object-set root that the
dataset's root block pointer references (S09):

| Object-set type | Kind |
|---:|---|
| 2 | filesystem (ZPL, S33) |
| 3 | volume (S12) |

The MOS has type 1. Other values (0, 4, 5) do not occur in DSL datasets of
valid pools. A snapshot has the kind of its head.

## 5. Properties storage

### 5.1 Where values are stored

| Dataset | Property ZAP consulted |
|---|---|
| head dataset (filesystem or volume) | the directory's properties ZAP (directory offset 80) |
| snapshot | first the snapshot's own properties ZAP (dataset offset 264, if non-zero), then its directory's properties ZAP, then the ancestors' |

### 5.2 Entry names and forms

For a property name `p` (S20), a properties ZAP may contain:

| Entry name | Value | Meaning |
|---|---|---|
| `p` | uint64 or string | value set locally (source "local") |
| `p$recvd` | uint64 or string | value set by a receive (source "received") |
| `p$inherit` | uint64, 0 | explicit inheritance: ignore `p$recvd` at this level and look further up |
| `p$iuv` | uint64 | index value newer than the value stored in `p` (see below) |
| `$hasrecvd` | uint64, 0 | marker: this dataset has received properties (pool version ≥ 22); not a property |

- Numeric and index properties are stored as uint64; string properties and user
  properties as strings. A reader distinguishes them by the integer length
  (8 or 1).
- User properties have names containing `:` (S20) and are always strings.
- **`$iuv`** (index value unknown to older software): for some index
  properties, a value that older software does not know is stored in `p$iuv`,
  and `p` holds that property's default value. Known cases:
  `redundant_metadata` values "some" and "none", and `snapdir` value
  "disabled" (numbers in S20). A reader that knows the value in `p$iuv` uses
  it; otherwise it uses `p`.
- Names with any other `$` suffix are ignored.
- A snapshot's properties ZAP is destroyed (field set to 0) when its last
  entry is removed.

The directory fields `quota` and `reservation` (3.2) hold the same values as
the effective `quota` and `reservation` properties. In pools of version ≥ 22
the properties ZAP holds them too.

### 5.3 Effective value and source

To find the value of property `p` for dataset X:

1. If X is a snapshot with a snapshot properties ZAP Z:
   1. if Z has `p`: value from Z, source local;
   2. else if `p` is inheritable and Z has `p$inherit`: go to step 2;
   3. else if Z has `p$recvd`: value from Z, source received.
2. Let d = X's directory. Set *inheriting* = true if X is a snapshot,
   otherwise false.
3. At directory d, with properties ZAP P:
   1. if *inheriting* and `p` is not inheritable: stop; go to step 5;
   2. if P has `p$iuv` with a value the reader knows: use it;
   3. else if P has `p`: use it;
   4. else if P has no `p$inherit` and has `p$recvd`: use it;
   5. if a value was found: the source is local / received when not
      *inheriting*, otherwise "inherited from" the full name of d.
4. Otherwise set d = d.parent, *inheriting* = true, and repeat step 3 while
   d ≠ 0.
5. If nothing was found: the default value (S20), source default.

User properties are inheritable. Which properties are inheritable, and which
are not stored at all but computed from the records above, is in S20.

### 5.4 Values read directly from the records

| Property | Source |
|---|---|
| `used` | directory `used` (head datasets); dataset `unique` (snapshots) |
| `usedbydataset`, `usedbysnapshots`, `usedbychildren`, `usedbyrefreservation` | directory used breakdown (3.2) |
| `logicalused` | directory `uncompressed` |
| `compressratio` | 3.2 (head datasets); 3.3 (snapshots) |
| `referenced` | dataset `referenced` |
| `logicalreferenced` | dataset `uncompressed` |
| `refcompressratio` | 3.3 |
| `creation` | dataset creation time |
| `createtxg` | dataset creation txg |
| `guid` | dataset GUID |
| `objsetid` | the dataset's object number |
| `origin` | full name of the directory's origin snapshot, for clones only |
| `userrefs` | number of entries in the user-hold ZAP |
| `defer_destroy` | dataset flag bit 3 |
| `inconsistent` (receive state) | dataset flag bit 0 |
| `quota`, `reservation` | directory fields (3.2) |
| `filesystem_count`, `snapshot_count` | directory ZAP entries (3.4) |
| `snapshots_changed` | directory ZAP entry (3.4) |
| `type` | §4.5 plus head/snapshot (3.3) |

## 6. Algorithms

### 6.1 Full names

The name of a directory is the names of its ancestors and itself joined by
`/`, starting with the pool name for the root directory:

- name(root) = pool name;
- name(d) = name(parent(d)) + `/` + n, where n is the key of d's entry in
  parent(d)'s child map.

A head dataset has the name of its directory. A snapshot S has the name
name(S.directory) + `@` + s, where s is the key whose value is S's object in
the head's snapshot map. A bookmark has name(directory) + `#` + b, where b is
its key in the head's bookmark ZAP.

Finding a directory's own name from its record requires a search of the
parent's child map by value; a reader that walks the tree from the root
already knows it.

### 6.2 Enumerating all datasets

Starting from the root directory R (object `root_dataset`, S08), with name =
pool name, visit each directory d with name N:

1. If d's head dataset H ≠ 0:
   1. read H's record; X = H;
   2. report N as a filesystem or volume, according to the object-set type of
      H's root block pointer (§4.5);
   3. for each entry (s → S) of H's snapshot map: report snapshot `N@s`,
      dataset S;
   4. if H is extended and has `com.delphix:bookmarks`: for each entry
      (b → record) of that ZAP: report bookmark `N#b`.
2. For each entry (n → c) of d's child map:
   1. skip it if n begins with `$` (hidden internal directory);
   2. a name beginning with `%` is a hidden temporary dataset; report it only
      when hidden datasets are requested;
   3. visit c with name `N/n`.

The walk visits each directory once: child maps form a tree rooted at R.

### 6.3 Opening a dataset's object set

1. Read the dataset record (bonus type 16).
2. If flag bit 0 is set, the dataset is inconsistent; do not present it.
3. Take the root block pointer at offset 128. A hole (S07) means an empty
   object set.
4. Otherwise read the object-set root it references (S09). If the dataset's
   directory has `com.datto:crypto_key_obj`, the object set is encrypted
   (S28).
5. Snapshots share blocks with their head and other snapshots; their root
   block pointers are read in the same way.

### 6.4 Clones and origins

- A clone directory C has C.origin = snapshot O in another directory.
- The clone's head dataset (or, if the clone has snapshots, its oldest
  snapshot) has previous snapshot = O and previous snapshot txg = O's
  creation txg.
- O.children counts 1 + the number of such clones; O's next-clones ZAP lists
  the clones' oldest datasets; O's directory's clones ZAP lists the clones'
  head datasets.

### 6.5 Pool creation (write rules)

Pool creation is one txg, txg 4 (S16 §5.1). Everything below is written in
that txg; every block it writes has logical birth 4. Datasets created in it
record creation txg **1**, not 4 (so that 1 < every block birth, which the
snapshot boundary of S16 §5.4 needs).

MOS object numbers other than object 1 are chosen by the writer's allocator;
readers find every object through references and must not assume numbers.

**New directory (common form).** Each DSL directory created below is a new
MOS object (type 12, bonus type 12, bonus length 256) with:

| Field | Value at creation |
|---|---|
| creation time | current time |
| head dataset | 0, then set when its head dataset is created |
| parent | the parent directory (0 for the root) |
| origin | 0, then set as described below |
| child map | a new, empty child map (type 13) |
| used, compressed, uncompressed | 0 (changed later only by accounting, §6.9) |
| quota, reservation | 0 |
| properties | a new, empty properties ZAP (type 15) |
| delegations | 0 |
| flags | bit 0 set (pool version ≥ 13); 0 otherwise |
| used breakdown | all 0 |
| clones | 0 |
| reserved | 0 |

and an entry in its parent's child map (name → object). The root directory
instead gets the object-directory entry `root_dataset` (S08).

New ZAP objects created here (child maps, properties, snapshot maps, clone
ZAPs) are micro ZAPs (S11) with an initial data block size of 512 bytes.

**New dataset (common form).** Each DSL dataset created below is a new MOS
object (type 16, bonus type 16, bonus length 320) with:

| Field | Value at creation |
|---|---|
| directory | its directory |
| previous snapshot, previous snapshot txg | 0, unless an origin is used (below) |
| next snapshot | 0 |
| snapshot map | a new, empty snapshot map (type 14, normalisation flags 0x2) |
| children | 0 |
| creation time | current time |
| creation txg | 1 if created in txg 4, else the current txg |
| deadlist | a new deadlist, or a clone of the origin's deadlist (below, S19) |
| referenced, compressed, uncompressed | 0, or the origin's values (below) |
| unique | 0 |
| fsid GUID | a new identifier of at most 56 bits, unique in the pool |
| GUID | 64 random bits |
| flags | bit 2 (0x4) set when pool version ≥ 9, plus the bits named below |
| root block pointer | all zero (hole), or the origin's (below) |
| next clones, snapshot properties, user holds, reserved | 0 |

The dataset's object becomes the directory's head dataset.

**Using an origin.** When a dataset H is created with origin snapshot O (for
plain filesystems and volumes, O = `$ORIGIN@$ORIGIN` in pools of version
≥ 11):

- H.previous snapshot = O; H.previous snapshot txg = O.creation txg;
- H.referenced, compressed, uncompressed = O's values; H.root block pointer =
  O's root block pointer (replaced when H's own object set is written, in the
  same txg);
- H.flags |= O.flags & (bit 0 | bit 16);
- every per-dataset feature active on O becomes active on H (§6.8);
- O.children += 1;
- if pool version ≥ 11: H's object number is added (hex key) to O's
  next-clones ZAP, which is created (type 37) if O.next clones = 0;
- H.directory.origin = O;
- if pool version ≥ 26: H's object number is added (hex key) to the clones
  ZAP of O's directory, which is created (type 52) if that field is 0;
- H.deadlist = a new deadlist holding, for every key of the deadlist of O's
  head dataset that is below O.creation txg, an empty entry (S19 §5.2,
  §5.3). For O = `$ORIGIN@$ORIGIN` (creation txg 1) the head of `$ORIGIN`
  has the single key 0, so H's deadlist holds exactly one empty entry, with
  key 0.

**Order and contents.** The reference writer creates, in this order:

1. The MOS object set (type 1, S09) and the object directory, object 1 (S08).
2. The **root directory** (common form, parent 0) and `root_dataset`.
3. `$MOS`: a directory (common form) under the root. It never gets a head
   dataset.
4. Pool version ≥ 26: `$FREE`, a directory (common form) under the root, and
   the `free_bpobj` (S16 3.4: bpobj with data block size 131072), named by the
   object-directory entry `free_bpobj`.
5. Pool version ≥ 11: the origin:
   1. `$ORIGIN`, a directory (common form) under the root. Its origin stays 0.
   2. Its head dataset D0 (common form, no origin, creation txg 1, new empty
      deadlist). No object set is created for it: its root block pointer stays
      a hole.
   3. The snapshot `$ORIGIN` of D0, a new dataset S0 with: directory =
      `$ORIGIN`; previous snapshot 0, previous snapshot txg 0; next snapshot =
      D0; children = 1; creation time = current time; **creation txg = 1**;
      deadlist = D0's original deadlist object; referenced, compressed,
      uncompressed = D0's (0); unique 0; flags = D0's flags; root block
      pointer = D0's (hole); snapshot map 0; new fsid GUID and GUID.
   4. D0 is updated: deadlist = a new deadlist holding one empty entry with
      key 0 (D0's previous snapshot txg before the snapshot, S19 §5.5);
      previous snapshot = S0; previous snapshot txg = 1;
      unique = 0. D0's snapshot map gets the entry `$ORIGIN` → S0.
6. Pool version 5000: the feature objects (S03 §4).
7. The **root dataset** R: a dataset (common form) in the root directory with
   origin S0 (pool version ≥ 11; with no origin below version 11), creation
   txg 1. After this, S0.children = 2, S0's next-clones ZAP = {R}, the
   `$ORIGIN` clones ZAP = {R} (version ≥ 26), root directory origin = S0,
   root directory head = R.
8. R's object set: type 2 (filesystem), meta-dnode as in S09 2.2, and the
   filesystem contents of S33, written in txg 4. R's root block pointer then
   has logical birth 4, and its blocks are charged by §6.9.

Within the same txg, outside the DSL, the writer also creates the history
object, `config`, `creation_version`, `deflate`, `sync_bplist`, the checksum
salt, the pool properties object if any property was given, and the space
allocation objects (S08, S13–S15, S23), and enables the requested features
(S03 §5.1, enabled txg 4).

Notes:

- The reference writer enables the requested features only after the DSL
  objects above exist. So at the end of txg 4 no DSL object is extended
  (`$ORIGIN` has no `com.ixsystems:snapshots_changed` entry), and the key-0
  deadlist entries of D0 and of the root dataset R each have their own empty
  bpobj, not the shared empty bpobj (S16 3.5, S19 §5.3). S0's deadlist has
  no entries. A writer that enables features first may produce the extended
  forms; readers accept both.
- Filesystem properties given at pool creation for the root filesystem are
  stored in the root directory's properties ZAP by the property rules (S20);
  the reference writer does this in a later txg, so the ZAP may be empty
  after txg 4.
- The root dataset is created with flags 0x4 only. Bit 16 (case-insensitive)
  is not set on it by the reference writer, even when the root filesystem is
  case-insensitive (Q7).
- Pools of version < 26 have no `$FREE` and no `free_bpobj`; pools of version
  < 11 have no `$ORIGIN` (S08 §6.3 step 8).

### 6.6 Creating a filesystem or a volume

A filesystem or volume `P/n` is created in one txg `t`, as an administrative
change of pass 1 (S16 §5.6). Preconditions: `P` exists and its head dataset's
object set has type 2 (a volume cannot have children); `n` is not in P's child
map; the full name obeys §4.1; `n` is a valid name component (S20) and does
not begin with `$` (internal directories) or `%` (temporary datasets, used
only by receive).

1. **Directory** E (common form, §6.5) with parent P; P's child map gets
   `n` → E.
2. **Counts.** If P is extended and has `com.joyent:filesystem_count`, that
   entry is incremented in P and in each ancestor upwards, stopping at the
   first ancestor without the entry. If feature `filesystem_limits` is
   active, E is extended (§6.8) and given `com.joyent:filesystem_count` = 0
   and `com.joyent:snapshot_count` = 0.
3. **Dataset** H (common form) in E, creation txg `t`, with origin
   `$ORIGIN@$ORIGIN` (§6.5 "Using an origin"; no origin below version 11).
   Flags: 0x4, plus 0x10000 for a filesystem created case-insensitive (S33).
   Its deadlist holds one empty entry with key 0 (§6.5 "Using an origin");
   when `empty_bpobj` is enabled that entry references the shared empty
   bpobj (S16 3.5, S19 §5.3). Below version 11 the deadlist has no entries.
4. **Delegations.** If create-time permissions are set on P or its ancestors
   (S20), E gets a delegation ZAP with them; otherwise E.delegations = 0.
5. **Object set** of H, written in `t`:
   - filesystem: type 2, meta-dnode as in S09 2.2, the filesystem contents of
     S33; if `userobj_accounting` or `project_quota` is enabled the object-set
     flags of S09 3.3 are set and those features become active for H (§6.8);
   - volume: §6.7.
6. **Encryption**, if requested: S28.
7. **Properties** given at creation (S20) are stored in E's properties ZAP;
   the reference writer does this in a later txg than `t`. `volsize` and
   `volblocksize` are never stored there (S12). A non-sparse volume normally
   gets a local `refreservation` (S20).
8. **Accounting.** Every block of the new object set is born in H in `t`
   (S16 §5.9.2): H, E and all of E's ancestors change by §6.9.
9. A history record (S08 3.6) is written.

Numbers of the new objects are the allocator's choice.

### 6.7 Volume object set at creation

| Item | Value |
|---|---|
| object-set type | 3 (S09) |
| root size class | as S09 4.2 |
| object-set flags | 0 (volumes keep no user/group/project accounting) |
| intent-log header | all zero |
| meta-dnode | as S09 2.2 (levels 6) |
| object 1 (data object) | type 23; bonus type 0, bonus length 0; data block size = B (the `volblocksize`, default 16384); indirect block shift 17; nblkptr 3; levels 1; max block id 0; checksum and compression fields 0 (inherit); no data blocks (all block pointers holes), so the whole volume reads as zeros |
| object 2 (volume ZAP) | type 24; bonus type 0, bonus length 0; nblkptr 3; indirect block shift 17; a micro ZAP (S11), no normalisation, initial data block size 512, holding the single entry `size` = V (uint64) |
| other objects | none |
| root block pointer fill | 2 |

Constraints at creation: V > 0; V mod B = 0; B a power of two with
512 ≤ B ≤ 131072, or up to 16777216 when feature `large_blocks` is enabled
(S12). The `large_blocks` entry is added to H only when a block larger than
131072 bytes is first written (§6.8).

nblkptr 3 for objects 1 and 2 follows from the general rule a writer uses for
objects without a system-attribute bonus: nblkptr = min(3, 1 +
⌊(512·k − 192 − bonus length) / 128⌋) for a dnode of k slots (S10 2.2).

### 6.8 Extending DSL objects and activating per-dataset features

**Extending.** A directory or dataset is extended (§3.4: object type 12 or
16 → 196, a new empty micro ZAP as its data, `extensible_dataset` refcount
+1) in the txg in which a writer first stores one of the ZAP entries of §3.4
in it. This requires `extensible_dataset` to be enabled; the first extension
makes it active. An object is extended at most once; freeing an extended
object decrements the refcount. Entries and the events that add them:

| Entry | Added when |
|---|---|
| per-dataset feature GUID | the feature becomes active for the dataset (below) |
| `com.joyent:filesystem_count`, `com.joyent:snapshot_count` | a directory is created while `filesystem_limits` is active, or counting is initialised when a limit is first set (S20) |
| `com.ixsystems:snapshots_changed` | a snapshot of the directory is created, destroyed or renamed, while `extensible_dataset` is enabled |
| `com.delphix:livelist` | a clone is created while `livelist` is enabled (S19) |
| `com.datto:crypto_key_obj` | an encrypted dataset is created (S28) |
| `com.delphix:bookmarks` | the first bookmark of a head dataset is created (3.5) |
| others | as in the documents named in §3.4 |

**Per-dataset features** (flag D in S03 §8). A feature becomes active for
dataset H in the txg in which H's object set first gets a block or object
that uses it. At the end of H's sync in that txg: the pool refcount of the
feature +1, H is extended if needed, and the entry *GUID* → uint64 0 is added
to H's ZAP. Triggers:

| Feature | H gets the entry when |
|---|---|
| `large_blocks` | a block with logical size > 131072 bytes is born in H |
| `sha512`, `skein`, `edonr`, `blake3` | a block with that checksum algorithm (S02) is born in H |
| `zstd_compress` | a block compressed with zstd (S04) is born in H, or the `compression` property is set locally on H to a zstd value (in that txg) |
| `large_dnode` | a dnode with extra slots > 0 (S10 2.4) is written in H |
| `userobj_accounting`, `project_quota` | H's object set (filesystem) is created while the feature is enabled, or the accounting upgrade of S37 completes |
| `physical_rewrite` | a block with the rewrite flag R = 1 is born in H |
| `longname` | a directory entry longer than 255 bytes is written (S35) |
| `zilsaxattr` | an intent-log record that needs it is written (S17) |
| `encryption`, `redacted_datasets`, `large_microzap` | S28, S24, S11 |

- A snapshot or clone created from H gets H's active per-dataset feature
  entries at creation, each adding 1 to the pool refcount (§3.4).
- An entry is removed, and the refcount decremented, when the dataset is
  destroyed, or as the feature's own document defines. Writing no further
  blocks of a kind does not deactivate the feature.
- Pool-wide features become active as their documents define (S03 §5.2).
  Relevant to DSL writes: `livelist` (+1 per clone with a livelist),
  `bookmarks` (+1 per bookmark ZAP, §3.5), `bookmark_v2` (§3.5),
  `filesystem_limits` (when a limit is first set, S20), `empty_bpobj` (S16
  3.5), `async_destroy` (S19).

### 6.9 Accounting when blocks are born and freed

The DSL records are the accounting of S16 §5.9; the equations are stated
there. In summary, for every block written into or removed from a head
dataset's tree in txg `t` (allocation birth compared with the head's previous
snapshot txg `s`):

| Event | Dataset record (3.3) | Its directory (3.2) | Ancestor directories |
|---|---|---|---|
| block born (birth `t` > `s`) | referenced, compressed, uncompressed, unique increase by U, C, X, U | used += Δ (refreservation-adjusted, S16 5.9.2); compressed += C; uncompressed += X; breakdown[0] += U; breakdown[4] −= (U − Δ) | S16 5.9.6 (reservation-adjusted used; breakdown[2], [3]) |
| block killed, birth > `s` | the same four decrease | the inverse of the above | inverse |
| block killed, birth ≤ `s` | referenced, compressed, uncompressed decrease; unique unchanged; previous snapshot's unique may increase | used, compressed, uncompressed unchanged; breakdown[0] → breakdown[1] transfer of U (unless the block predates a clone's origin) | unchanged |
| MOS block born / freed | — | `$MOS` ± (U, C, C); breakdown[0] | root directory |
| block queued to `free_bpobj` / freed from it | — | `$FREE` ± (U, C, X); breakdown[0] | root directory |

- All changes of txg `t` are in the records committed with `t` (except the
  `$MOS` lag of S16 §5.6 rule 6).
- `unique` of a head dataset is maintained this way only while flag bit 2 is
  set; a writer of a pool of version ≥ 9 always sets it at creation.
- The used breakdown is maintained only in directories with flags bit 0.
- Snapshot creation (§6.10), snapshot destroy (§6.12), rollback (§6.14) and
  clone creation (§6.15) move space between records in other ways; so do
  clone promotion (§6.16) and moving a directory to another parent (§6.18),
  which move space between directories without writing or freeing blocks.

### 6.10 Snapshot creation

Creating snapshot `D@s` of head dataset H, whose directory is D, in txg t.
Rules for the deadlists are in S19 §5.5; this section gives every record
change. It is written for a pool of version 5000 with no features enabled;
§6.10.10 lists what features change. Below, P = H.previous snapshot and
p = H.previous snapshot txg, both taken before the change.

#### 6.10.1 Preconditions

| Rule | Detail |
|---|---|
| H is a head dataset | `children` = 0 (§3.3) |
| name | `s` is non-empty and consists only of the characters `A–Z a–z 0–9 - _ . :` and space; the full name `D@s` is at most 255 bytes (§4.1). Names beginning with `$` cannot be given (`$ORIGIN` is created only by pool creation, §6.5). |
| unique name | `s` is not already a key of H's snapshot map. The comparison is exact, or case-insensitive (the map's normalisation, S11) when H's flags bit 16 is set (§4.3). |
| one snapshot per head per txg | p < t. A second snapshot of H in the same txg is not possible; it is made in a later txg. |
| consistent head | H's flags bit 0 (inconsistent) is clear, except for the snapshot that a receive creates as it completes (S24). |
| H not created in t | H.creation txg < t (a dataset created in t is first written in a later pass of t, S16 §5.6 rule 7, so it cannot be snapshotted in t). |
| refreservation room | if H has an effective `refreservation` R > 0 (S20): min(H.unique, R) must not exceed the space available to D (quota and pool free space rules of S20). The snapshot raises D's used by that amount (§6.10.6). |
| pool version | ≥ 1; snapshot properties (§6.10.6) need version ≥ 12; at version < 27 the head's intent log must be empty (all-zero log header) when the snapshot is taken (S17). |

#### 6.10.2 Order within the txg

1. In pass 1 of t, H's object set is written for t (if H has changes in t),
   and H's block accounting of t (§6.9, S16 §5.9) is applied to H, D and the
   ancestors, before the snapshot is created.
2. The snapshot is then created, still in pass 1 of t (an administrative
   change, S16 §5.6 rule 1). Every block of H with allocation birth ≤ t is
   therefore in the snapshot.
3. After the snapshot, no block is born in H's tree in t. Changes to H that
   arrive later go into a later txg, where they have allocation birth > t =
   H's new previous snapshot txg (S16 §5.4).

#### 6.10.3 The new snapshot dataset S

A new MOS object (type 16, bonus type 16, bonus length 320). Its record:

| Field | Value |
|---|---|
| directory | D |
| previous snapshot | P (H's value before the change; may be a snapshot in another directory, the origin, or 0) |
| previous snapshot txg | p |
| next snapshot | H |
| snapshot map | 0 |
| children | 1 |
| creation time | current time; the same value for all snapshots created by one request (§6.10.7) |
| creation txg | t (1 only for `$ORIGIN@$ORIGIN`, §6.5) |
| deadlist | H's deadlist object as it was before the change (it moves to S unchanged, S19 §5.5 step 1) |
| referenced, compressed, uncompressed | H's values (after step 1 of §6.10.2) |
| unique | 0 |
| fsid GUID | a new identifier of at most 56 bits, unique in the pool |
| GUID | 64 random bits |
| flags | H's flags, all bits copied (bit 2 is therefore normally set) |
| root block pointer | H's root block pointer, copied unchanged (same DVAs, births and checksum) |
| next clones | 0 |
| snapshot properties | 0, unless properties are given (§6.10.6) |
| user holds | 0 |
| reserved | 0 |

Notes:

- `unique` = 0 is the value of the snapshot-unique identity (S19 §6) at
  creation: S.next = H and H's new deadlist holds no blocks.
- The object set is shared: S's root block pointer references the same
  object-set root as H. At pool version ≥ 27 that root may carry a non-zero
  intent-log header copied from H; a snapshot's intent log is never claimed
  or replayed, and readers and checkers ignore it (S17, Q13).
- S has the kind (filesystem or volume) of H (§4.5).

#### 6.10.4 Changes to the head H

| Field | New value |
|---|---|
| previous snapshot | S |
| previous snapshot txg | t |
| unique | 0 |
| deadlist | a new deadlist: the clone, with m = ∞, of the old one (an empty entry for each of its keys), plus key p (S19 §5.2, §5.5 steps 2–3) |
| flags | bit 2 set (pool version ≥ 9); other bits unchanged |
| snapshot map | gains the entry `s` → S (uint64), added with the name exactly as given |

All other fields of H are unchanged: referenced, compressed, uncompressed,
root block pointer, creation time and txg, GUIDs.

#### 6.10.5 Changes to the previous snapshot P (if P ≠ 0)

- If P.next snapshot = H (P is a snapshot of D): P.next snapshot = S.
- Otherwise (P is in another directory: D is a clone, or a filesystem or
  volume whose previous snapshot is still `$ORIGIN@$ORIGIN`): if P.next
  clones ≠ 0 (pool version ≥ 11), the hex key of H is removed from P's
  next-clones ZAP and the hex key of S is added. The ZAP keeps listing the
  oldest dataset of each clone (§3.3), which is now S.
- P.children, P.unique, P.referenced and the clones ZAP of P's directory
  (which lists head datasets, §3.2) are unchanged.

Example: after the first snapshot of a filesystem in a pool of version ≥ 11,
the next-clones ZAP of `$ORIGIN@$ORIGIN` names that snapshot instead of the
filesystem's head.

#### 6.10.6 Directory, properties and accounting

- **No space moves at creation.** D.used, compressed, uncompressed and the
  breakdown indices 0–3 are unchanged; nothing moves into `usedbysnapshots`
  (breakdown[1]) when a snapshot is created. Space moves into breakdown[1]
  only later, when H kills blocks the snapshot still holds (§6.11).
- **Refreservation.** If H's effective refreservation R > 0: let
  δ = min(u₀, R), u₀ = H.unique before the change. D.breakdown[4] += δ and
  D.used += δ; propagate (δ, 0, 0) to the ancestors (S16 5.9.6). This keeps
  breakdown[4] = max(R − H.unique, 0) now that H.unique = 0.
- **Snapshot properties.** If properties are given with the request (only
  user properties, names containing `:`, S20), S.snapshot properties = a new
  properties ZAP (type 15) and each property is stored in it as a local value
  (§5.2), in txg t.
- D's record is otherwise unchanged (no field of §3.2 records snapshots;
  the snapshots of D are found through H's snapshot map).
- No block is written, freed or queued by the creation itself; the MOS blocks
  rewritten to hold the new and changed records are charged to `$MOS` as
  usual (S16 5.9.5).

#### 6.10.7 Several snapshots in one txg

A request may name several snapshots (`zfs snapshot -r`, or several names).

- At most one snapshot per head dataset per request and per txg; all names
  in the pool of the request.
- All are created in the same txg t, in pass 1, each by §6.10.2–§6.10.6
  applied to its own head, all after every head's writes of t (§6.10.2
  step 1). They share one creation time.
- The reference writer checks every snapshot of the request first and
  creates none if any check fails. For the refreservation check, the
  amounts δ of the snapshots already admitted in the same txg count as used.
- The order in which they are applied does not change the result except for
  the object numbers chosen and the `snapshots_changed` times (§6.10.10). The
  operations touch distinct heads; where two of them touch the same record
  (a clone's snapshot and a snapshot of the clone origin's head both change
  the origin snapshot P: one its next-clones ZAP, the other its next
  snapshot field), they change different fields.

#### 6.10.8 Volumes

A snapshot of a volume follows the same rules; the DSL records do not depend
on the dataset kind. Differences seen in practice come only from properties:
a non-sparse volume normally has a `refreservation` (S20, §6.6 step 7), so
the precondition and the breakdown[4] change of §6.10.6 normally apply. The
volume's object set (S12) is shared as is; `volsize` is in the shared volume
ZAP and so is the snapshot's own size.

#### 6.10.9 History

In txg t the reference writer appends one internal history record (S08 3.6)
per snapshot: `internal_name` = `snapshot`, `dsname` = the full snapshot
name, `dsid` = S's object number, `history txg` = t, `history internal str`
= a single space, plus `history time` and `history hostname`. Each property
stored by §6.10.6 adds a record with `internal_name` = `set` and detail
text `name=value`. The command record of the requesting tool is written
separately (S08). Readers must not depend on internal records.

#### 6.10.10 With features enabled

| Feature | Change to snapshot creation |
|---|---|
| `extensible_dataset` | (1) D is extended if needed (§6.8) and its entry `com.ixsystems:snapshots_changed` is set to the current time (seconds, nanoseconds), on every snapshot creation while the feature is enabled; the first such entry makes the feature active. (2) For every per-dataset feature entry of H (§3.4), S is extended and gets the same entry and value; each adds 1 to that feature's refcount (and the extension adds 1 to `extensible_dataset`). (3) If D is encrypted and `bookmark_v2` is enabled, S gets `com.datto:ivset_guid` = a new random 64-bit value (S28). |
| `bookmarks`, `bookmark_v2` | No bookmark record changes at snapshot creation. (With `bookmark_written`, H's new deadlist also gets a key for each distinct creation txg > p of H's bookmarks whose flags bit 0 is set, S19 §5.5 step 4.) |
| `filesystem_limits` | Precondition: for D and every ancestor with a `snapshot_limit` (S20), its `com.joyent:snapshot_count` plus the number of snapshots of the request at or below it must not exceed the limit. Change: if D is extended and has `com.joyent:snapshot_count`, that entry += 1 in D and in each ancestor upwards, stopping at the first one without the entry. |
| `empty_bpobj` | Every empty entry of H's new deadlist references the shared empty bpobj: its refcount increases by the number of keys of the new deadlist (S19 §5.2); the shared object is created if the refcount was 0 (S16 3.5). |
| `livelist` | No change. A clone's livelist is not affected by snapshots of the clone. |
| `async_destroy` | No change. |

### 6.11 Writes to a head after a snapshot

After §6.10, H.previous snapshot txg = t and every block of H has allocation
birth ≤ t. The kill rules of S16 5.9.3 then apply; this section confirms
them for the snapshot case and lists every record they touch. For a block b
(sizes U, C, X) killed in H in txg t' > t, with a = a(b), P = H.previous
snapshot, s = H.previous snapshot txg, o = creation txg of D's origin if D
is a clone, else 0:

| Case | Deadlist | H | P | D breakdown | D used, compressed, uncompressed |
|---|---|---|---|---|---|
| a > s (born after the snapshot) | none; b is freed, or queued to `free_bpobj` and charged to `$FREE` (S16 5.9.4) | referenced, compressed, uncompressed, unique −= U, C, X, U | unchanged | [0] −= U; [4] adjusted (S16 5.9.2 inverse) | −= Δ, C, X, propagated |
| a ≤ s | b appended to dl(H), entry with the largest key < a (S19 §5.1, §5.4 op 1); dl(H) header += U, C, X | referenced, compressed, uncompressed −= U, C, X; unique unchanged | unique += U if P.next = H and a > P.previous snapshot txg; else unchanged | if a > o: [0] −= U, [1] += U; else unchanged | unchanged |

Consequences and additions:

- A block born in txg t itself (the snapshot txg) is in S; when killed it goes
  to the entry of key p (S's previous snapshot txg) and adds to S.unique,
  since t > p.
- Only the case a ≤ s moves space into `usedbysnapshots`. For a clone head
  without snapshots of its own (P = the origin), P.next ≠ H, so P.unique is
  unchanged; blocks with a ≤ o stay charged to the origin's directory and
  move no breakdown.
- After any sequence of such kills, H.unique = H.referenced − (P.referenced −
  dl(H).used) and P.unique = used of space(dl(H); keys ≥ P.previous snapshot
  txg) (S19 §6). In a non-clone directory D.breakdown[0] = H.referenced and
  D.breakdown[1] = Σ over the datasets of D of their deadlist header used.
- If H has a refreservation, the a ≤ s case changes neither H.unique nor
  breakdown[4]; the a > s case changes them as in S16 5.9.3 case A.
- With `bookmark_written`, bookmarks of H with creation txg ≥ s and flags
  bit 0 set, and with a ≤ their creation txg, have words 8–10 (S18 3.5)
  increased by U, C, X, written in the same txg.
- With `livelist`, a clone's livelist gets a free entry for every killed
  non-embedded block with a > o, in both cases (S19 §5.9.2).

### 6.12 Snapshot destroy

Destroying snapshot S of directory D (head H) in txg t. The deadlist,
unique and space changes are S19 §5.6; this section adds the preconditions,
holds and deferred destroy, the removal from the name space, and the freeing
of S's objects. Pool of version 5000, no features; §6.12.6 lists feature
effects.

#### 6.12.1 Preconditions

- S is a snapshot (`children` ≥ 1).
- S.children = 1: no clone has S as its origin (a snapshot with clones,
  `children` > 1, is a branch point and cannot be destroyed).
- S has no user holds: its user-hold ZAP is absent (field 0) or empty.
- The object set of S is not in use (reference writer: not mounted, not being
  sent).

A destroy request for a snapshot that does not exist is treated as already
done.

#### 6.12.2 Deferred destroy (pool version ≥ 18)

A destroy request may ask for deferral (`zfs destroy -d`).

- If deferral is asked and S has a user hold, or S.children > 1, or S is in
  use: S's flags bit 3 (deferred destroy) is set in txg t, and nothing else
  changes. History: `internal_name` `defer_destroy`, detail a single space.
- Otherwise the deferred request destroys S at once as in §6.12.3.

A snapshot with flags bit 3 set is destroyed (§6.12.3) as soon as it has no
user hold and `children` = 1:

- in the txg that releases its last user hold (§6.12.5), after the release;
- in the txg that destroys its last clone's head (S19 §5.7): the clone is
  destroyed first, then S, in the same txg;
- otherwise, by the reference writer, when the pool is imported or when S
  stops being in use.

Flags bit 3 is never cleared other than by destroying S.

#### 6.12.3 Record changes, in order (all in txg t)

1. History record: `internal_name` `destroy`, `dsname` = the full name of S
   (written before the name is removed), `dsid` = S's object, detail a single
   space.
2. Per-dataset feature entries of S are removed, each decrementing the
   feature's refcount (§6.8).
3. S19 §5.6 steps 1–9 (previous snapshot's next snapshot or next-clones ZAP,
   N's previous snapshot fields, unique values, the move of the blocks born
   only in S into `free_bpobj` with the `$FREE` charge, the deadlist merge,
   removal of key c from the head and clone heads, N.unique or H.unique), and
   dl(S) is freed (S19 §5.4 op 7); S's deadlist field is set to 0.
4. **Name.** The entry of S is removed from H's snapshot map (exact match,
   or the map's case-insensitive match when H's flags bit 16 is set).
5. **Boot dataset.** If the pool property `bootfs` (S08) names S's object,
   the `bootfs` entry is removed from the pool properties object.
6. **S's own objects are freed:** its next-clones ZAP if non-zero (it has no
   entries at this point: S had no clone), its snapshot properties ZAP if
   non-zero, its user-hold ZAP if non-zero (empty), and finally the dataset
   object itself (S19 already freed dl(S)). S's object set is not walked:
   the blocks referenced only by S are exactly those moved in step 3; all
   other blocks of S are still referenced by N or by P.

After the destroy no record refers to S's object number: not H's snapshot
map, P's next snapshot or next-clones ZAP, N's previous snapshot, nor any
clones ZAP (S had no clones).

#### 6.12.4 Several destroys

The reference writer applies each snapshot of a multi-snapshot request
(`zfs destroy D@a,b`, ranges `D@a%b`) as a separate operation in its own
txg, stopping at the first failure. A writer may apply several in one txg,
each applied completely, in sequence, to the state the previous one left,
with its preconditions checked against that state (Q14).

#### 6.12.5 User holds

| Event | Changes (one txg) |
|---|---|
| place hold `tag` on snapshot S (pool version ≥ 18) | precondition: S is a snapshot, `tag` is at most 255 bytes and not already in S's user-hold ZAP. If S.user holds = 0, a new user-hold ZAP (type 41, micro ZAP) is created and its object stored there. Entry `tag` → uint64 current time (seconds). Temporary hold (released when the requesting process ends): also the entry `<hex(S)>-<tag>` → same time in the pool's `tmp_userrefs` ZAP (S08 4.3), created with its directory entry if absent. History: `hold`, detail `tag=<tag> temp=<0 or 1> refs=<holds now>`. |
| release hold `tag` | entry `tag` removed from S's user-hold ZAP (the ZAP itself stays, possibly empty, until S is destroyed); the `tmp_userrefs` entry removed if present. History: `release`, detail `tag=<tag> refs=<holds now>`. Then, if S has flags bit 3, no hold left and `children` = 1: S is destroyed in the same txg (§6.12.3). |
| import | the reference writer releases every temporary hold listed in `tmp_userrefs` (with the effects above) |

The property `userrefs` is the number of entries of S's user-hold ZAP.

#### 6.12.6 With features enabled

| Feature | Change to snapshot destroy |
|---|---|
| `extensible_dataset` | D's `com.ixsystems:snapshots_changed` is set to the current time when the name is removed (§6.12.3 step 4; D extended if needed). If S was extended, freeing it decrements the `extensible_dataset` refcount. Per-dataset feature entries of S: §6.12.3 step 2. |
| `bookmarks`, `bookmark_v2` | Bookmarks are not removed with the snapshot they were made from. With `bookmark_written`, the bookmark adjustments of S19 §5.6 step 6 apply (words 8–10 of bookmarks between S's previous snapshot txg and S's creation txg, flags bit 1 of bookmarks at S's creation txg, and the kept key). |
| `filesystem_limits` | If D is extended and has `com.joyent:snapshot_count`: −1 in D and in each ancestor upwards, stopping at the first without the entry. |
| `empty_bpobj` | Entries merged, removed or freed by S19 §5.4 decrement the shared empty bpobj refcount as stated there. |
| `livelist` | No change. |
| `async_destroy` | No change: a snapshot destroy always queues its blocks in `free_bpobj` (S19 §5.6 step 4), never in the bptree. |

### 6.13 Processing `free_bpobj`

`free_bpobj` (S16 3.4) exists in every pool of version ≥ 26, with or without
`async_destroy`; that feature only adds the bptree (S19 §5.10). Blocks reach
`free_bpobj` from snapshot destroys (S19 §5.6 step 4, as sub-bpobjs or
appended entries, S16 5.8.2) and from head kills that need extra work to free
(S16 5.9.4). Processing frees them:

1. **When.** In pass 1 of a txg, after the txg's administrative changes
   (snapshot destroys included). Blocks queued in txg t may therefore be
   freed in t itself, or in any later txg (Q11). Processing comes before the
   bptree's (S19 §5.10.2). A writer may process any number of blocks in a
   txg, including none; the reference writer stops after a time budget.
2. **Which entries.** Only from the end. A bpobj's valid entries are always
   indices [0, n) and its valid sub-bpobjs the first m of its list (S16 3.1,
   3.3), so a processing step removes entries from the end of an entry array
   and removes a sub-bpobj only when it is the last listed one and is empty.
   The reference order: `free_bpobj`'s own entries from the last to the first;
   then its last listed sub-bpobj, processed the same way (its own entries
   last to first, then its sub-bpobjs last to first, depth first); then the
   next-to-last; and so on (S16 5.8.3).
3. **Per freed block b** (sizes U, C, X; never a freed-flag entry here):
   - b is freed in this txg (S16 5.5.1 case 2, space maps of this txg,
     deferral 5.5.2). A block with D = 1 decrements its dedup table entry and
     is freed only when that count reaches 0 (S25); a block that may be in
     the block-reference table decrements it (S26); a gang block frees its
     gang header and members (S07 4.8).
   - The bpobj holding the entry: entries −= 1; bytes, comp, uncomp −= U, C,
     X, in it and in every ancestor bpobj up to `free_bpobj` (S16 5.8.3).
   - `$FREE`: used −= U, compressed −= C, uncompressed −= X, breakdown[0]
     −= U, propagated to the root directory (S16 5.9.4, 5.9.6). The full U is
     subtracted even when a dedup or cloned block frees no space.
4. **Emptied sub-bpobjs** (no entries, sub-object count 0) are freed in the
   same txg together with their sub-object list objects; the parent's
   sub-object count −= 1 (its list entry may be zeroed). `free_bpobj` itself
   is never freed: it is left with entries 0, totals 0 and sub-object count 0
   (its sub-object list field may stay non-zero, S16 3.3).
5. **Data truncation.** The parts of a bpobj's entry array beyond the new
   entry count may be freed (made holes) in the same txg; those are MOS
   blocks (S16 5.9.5).
6. **End.** When `free_bpobj` is empty, the bptree absent and the livelist
   delete queue absent, `$FREE` should be zero; if it is not (blocks that
   could not be read), the reference writer moves the remainder to `$LEAK`
   (S16 5.5.4).

Every intermediate state, committed at the end of any txg, satisfies
`$FREE` = totals of `free_bpobj` + bptree header + queued livelist space
(S16 §6, S19 §6).

### 6.14 Rollback

Rolling head H of directory D back to its newest snapshot S = H.previous
snapshot, in txg t (`zfs rollback D@s`). Pool of version 5000, no features;
§6.14.5 lists feature effects. Notation: r, k, x = H.referenced, compressed,
uncompressed before; d = dl(H) header (used, comp, uncomp) before;
u = H.unique before (= r − (S.referenced − d.used), S19 §6); R = H's
effective refreservation; o = creation txg of D's origin if D is a clone,
else 0; e = used of space(dl(H); keys ≥ o) before (= d.used when D is not a
clone).

#### 6.14.1 Preconditions

- H is a head; S = H.previous snapshot and H.previous snapshot txg ≥ 4
  (`$ORIGIN@$ORIGIN`, txg 1, is not a rollback target).
- If the request names a target, it must be S. Rolling back to an older
  snapshot is done by destroying the newer snapshots first (§6.12, each a
  separate operation; `zfs rollback -r`), and with `-R` also their clones.
- S.creation txg < t (no rollback to a snapshot created in the same txg).
- H's object set is not in use.
- If H has a `refquota` (S20): S.referenced ≤ refquota.
- If R > 0: min(R, u) must not exceed the space available to D (the change
  of breakdown[4] below).
- S may be outside D only when D is a clone without snapshots of its own
  (S = the origin); the CLI cannot name such a target. See Q10.

#### 6.14.2 Result (normative)

All in txg t. Blocks are not copied; H takes over S's object-set root.

| Record | Change |
|---|---|
| H.root block pointer | S's root block pointer (then possibly rewritten, below) |
| H.referenced, compressed, uncompressed | S's values |
| H.unique | 0 |
| H.deadlist | a new deadlist with an empty entry for each key of the old dl(H) (all keys are < S.creation txg; S19 §5.2 clone up to S.creation txg) |
| H's old deadlist | freed (S19 §5.4 op 7); the blocks it listed are not freed (they are still referenced by S or older snapshots) |
| H's per-dataset feature entries | become exactly S's: entries of features active on S and not on H are added (+1 each), entries active on H and not on S are removed (−1 each) |
| H.previous snapshot, previous snapshot txg, flags, GUIDs, creation fields, snapshot map | unchanged |
| S.unique | if S.next = H (S in D): 0. If S is outside D: unchanged (Q10). |
| S.children, S.next snapshot | unchanged |
| H's blocks with a(b) > S.creation txg | released (killed with no further reference): total (u, k − (S.compressed − d.comp), x − (S.uncompressed − d.uncomp)) = the head's unique space. Pool with no `async_destroy`: each is freed in t, or queued to `free_bpobj` and charged to `$FREE` (gang, dedup, block-reference table: S16 5.9.4). |
| H's old intent log | its blocks are freed in t, without accounting (S17) |
| D.used | −= u, then += min(R, u) |
| D.compressed, D.uncompressed | −= the compressed and uncompressed parts of the released space |
| D.breakdown[0] | −= u, += e (blocks of the old dl(H) born after o are referenced by H again) |
| D.breakdown[1] | −= e |
| D.breakdown[4] | += min(R, u) (H.unique is now 0) |
| D's ancestors | change by the net (used, compressed, uncompressed) change of D, propagated by S16 5.9.6 |

Then, if S's object-set root has a non-zero intent-log header, H's object
set root is rewritten in t with an all-zero log header (S17): the new root
(birth t) is born in H and the old root (birth ≤ S.creation txg) is killed in
H, both by §6.9 (the old root takes the a ≤ s case of §6.11: it goes to
dl(H), S.unique += U if S.next = H and its birth > S.previous snapshot txg,
breakdown[0] → [1]).

Checks: afterwards H.unique = H.referenced − (S.referenced − dl(H).used) =
0 (before any root rewrite), and in a non-clone directory D.breakdown[0] =
H.referenced (S16 5.9.7).

#### 6.14.3 How the reference writer does it (informative)

The reference writer reaches the result of 6.14.2 in one txg through a
temporary clone:

1. It creates a hidden child directory `%rollback` of D and a clone head K in
   it with origin S (§6.15), without the intent-log reset of §6.15.
2. It exchanges the contents of H and K: root block pointers, referenced,
   compressed, uncompressed, unique and deadlist objects, and per-dataset
   feature entries; recomputes S.unique as used of space(dl(H) after the
   exchange; keys ≥ S.previous snapshot txg); moves (S.referenced −
   r − d.used) between D's breakdown[0] and the temporary directory (child,
   breakdown[2] of D), then e from breakdown[1] to breakdown[0] of D, and
   adds min(R, u) to breakdown[4].
3. It resets H's intent-log header as in 6.14.2.
4. It destroys K as a head (S19 §5.7, §5.8: K's blocks born after S's
   creation are exactly H's old unique blocks), then the `%rollback`
   directory.

Visible side effects of this method, which a writer need not reproduce and
readers must accept:

- S's next-clones ZAP and the clones ZAP of S's directory are created if they
  were 0, and are left empty;
- MOS object numbers are consumed by the temporary objects;
- history records: `clone swap` with `dsname` = `D/%rollback`, `dsid` = K's
  object, detail `parent=<last component of D's name>`; then `destroy` for K
  with detail `(synchronous, mintxg=<S.creation txg>)` (or `(bptree,
  mintxg=…)`, §6.14.5);
- if S has flags bit 3, no user hold and no other clone, S is destroyed in
  the same txg after K (§6.12.2), as when a last clone is destroyed.

#### 6.14.4 Volumes

Same rules. A volume normally has a refreservation, so breakdown[4] and used
of D grow by min(R, u).

#### 6.14.5 With features enabled

| Feature | Change to rollback |
|---|---|
| `extensible_dataset` | H's per-dataset feature entries as in 6.14.2. No `snapshots_changed` update (no snapshot is created or destroyed, unless the deferred destroy of 6.14.3 applies). |
| `bookmarks` | Precondition: H has no bookmark with creation txg > S.creation txg. With `bookmark_written`: bookmarks of H at S.creation txg with flags bit 0 set get words 5–10 recomputed for S with S.next = H after the rollback (referenced, compressed, uncompressed = S's; freed-before-next words = 0). |
| `bookmark_v2` | No change. |
| `filesystem_limits` | No net change (the reference writer's temporary directory adds and removes 1 in `com.joyent:filesystem_count` of D and its ancestors in the same txg). |
| `empty_bpobj` | The new dl(H)'s empty entries reference the shared empty bpobj (+1 per key); freeing the old dl(H) decrements it for each of its entries that referenced it. |
| `livelist` | If D is a clone with `com.delphix:livelist`, the livelist is removed: freed (S19 §5.4 op 7), entry removed, `livelist` refcount −1. (The reference writer's temporary clone also gets a livelist that is removed in the same txg.) |
| `async_destroy` | The released blocks are not freed in t: a bptree entry is appended (S19 §5.10.1) with root = H's old root block pointer, birth txg = S.creation txg, and amounts (u, compressed and uncompressed parts) added to the bptree header and to `$FREE` (breakdown[0]); D changes exactly as in 6.14.2. If `async_destroy` was not active it becomes active and the bptree is created. Processing: S19 §5.10.2. |

### 6.15 Clone creation

Creating clone `P/n` of snapshot O (directory D_O, head H_O) in txg t
(`zfs clone`). It is a dataset creation with an origin: §6.5 "Using an
origin" and §6.6 apply, with the additions here.

#### 6.15.1 Preconditions

- O is a snapshot (`children` ≥ 1) of the same pool. A head dataset cannot be
  cloned.
- `P` exists and is a filesystem; `n` is not in P's child map; `n` is a valid
  component (S20), not beginning with `$` or `%`; the full name has no `@`
  and is at most 255 bytes.
- O may carry flags bit 3 (deferred destroy): the clone keeps it alive
  (§6.12.2).

#### 6.15.2 Records

| Record | Value |
|---|---|
| new directory E | common form (§6.5) with parent P; P's child map gets `n` → E; E.origin = O |
| new head K in E | common form with origin O: previous snapshot O, previous snapshot txg = O.creation txg; referenced, compressed, uncompressed = O's; unique 0; root block pointer = O's; creation txg t; snapshot map new and empty |
| K.flags | 0x4 \| (O.flags & (0x1 \| 0x10000)); bits 1 and 3 are not copied |
| K.deadlist | an empty entry for every key of dl(H_O) below O.creation txg (S19 §5.3); these keys are K_chain(K) plus bookmark keys |
| K's per-dataset features | those active on O (+1 refcount each, §6.8) |
| O | children += 1; hex(K) added to O's next-clones ZAP (created, type 37, if 0); O.unique unchanged |
| D_O | hex(K) added to D_O's clones ZAP (created, type 52, if 0) |
| E.used, compressed, uncompressed, breakdown | 0 at creation (O's blocks stay charged to D_O), except for the root rewrite below |
| encryption | an encrypted origin: E shares O's key material (S28) |

**Intent-log reset.** If O's object-set root has a non-zero intent-log
header, K's object set root is rewritten in t with an all-zero log header
(S17). The new root (birth t) is born in K: K.referenced, compressed,
uncompressed and unique += its U, C, X, U, and E and its ancestors change by
§6.9. O's root (birth ≤ O.creation txg = K.previous snapshot txg) is killed
in K by the a ≤ s case of §6.11: appended to dl(K); K.referenced,
compressed, uncompressed −= its U, C, X; O.unique unchanged (O.next ≠ K);
no breakdown transfer (its birth ≤ o). So E.used = U of the new root. Otherwise nothing is
written in K's object set at creation and K's root block pointer stays equal
to O's.

**Properties** given with the request are stored in E's properties ZAP by
the reference writer in a later txg (S20, Q8).

**History:** `internal_name` `clone`, `dsname` = the clone's name, `dsid` =
K's object, detail `origin=<full name of O> (<O's object number in
decimal>)`.

A clone of a volume snapshot is a volume (the kind comes from the shared
object-set root, §4.5).

#### 6.15.3 With features enabled

| Feature | Change to clone creation |
|---|---|
| `extensible_dataset` | K extended with O's per-dataset feature entries (6.15.2). E is extended when another feature below adds an entry. |
| `filesystem_limits` | Precondition: `filesystem_limit` of P and its ancestors (S20). Change: `com.joyent:filesystem_count` += 1 in P and ancestors that have it (§6.6 step 2); if the feature is active, E gets both counts = 0. |
| `livelist` | E is extended and gets `com.delphix:livelist` → a new empty livelist; `livelist` refcount +1 (S19 §5.9.1). |
| `empty_bpobj` | K's empty deadlist entries reference the shared empty bpobj (+1 each). |
| `bookmarks`, `bookmark_v2`, `async_destroy` | No change. |

### 6.16 Clone promotion

Promoting the head K of a clone directory E (`zfs promote`) in txg t, as an
administrative change of pass 1 (S16 §5.6). Promotion gives E the history
that E shares with its origin's directory: the origin snapshot and every
older snapshot of the origin's directory move to E, and the origin relation
of the two directories is reversed (the old origin directory becomes a clone
of the origin snapshot). No block is written, freed or queued, and no
deadlist changes: only DSL records, maps and directory accounting change.
Pool of version 5000 with no features unless stated; §6.16.8 lists feature
effects. A reader needs nothing beyond §3 and §4 to read a promoted pool.

#### 6.16.1 Notation

All values are taken before the change.

| Symbol | Meaning |
|---|---|
| O | E.origin: the origin snapshot, a snapshot of directory D (the **origin directory**) whose head is H |
| G | D.origin (the origin's origin): `$ORIGIN@$ORIGIN` when D is a plain filesystem or volume, a snapshot of a third directory when D is itself a clone, 0 in pools of version < 11 |
| g | G.creation txg; 0 when G = 0 |
| o | O.creation txg |
| M | the **moved snapshots**: O and every snapshot of D older than O, i.e. the datasets visited from O by following previous snapshot, up to but excluding G. Written S₁ (the oldest, S₁.previous snapshot = G) … S_m = O. |
| R | the datasets that stay in D: H and the snapshots of D newer than O |
| N | O.next snapshot: the oldest dataset of R (the oldest snapshot of D newer than O, or H if there is none) |
| C₁ | the oldest dataset of E: E's oldest snapshot, or K if E has no snapshot. C₁.previous snapshot = O. |
| A | the datasets of E: K and its snapshots |
| ⟨X⟩ | the header (used, comp, uncomp) of dl(X) (S19 3.1) |
| space(L; keys ≥ m) | as in S19 §2. For an old-form deadlist (S19 3.2): the sums over its blocks with allocation birth > m. |

#### 6.16.2 Preconditions

| Rule | Detail | Reference error |
|---|---|---|
| clone | K is a head dataset and E is a clone: E.origin ≠ 0 and E.origin ≠ `$ORIGIN@$ORIGIN` (§4.4). A filesystem created without a clone source cannot be promoted. | EINVAL |
| promotable | K's flags bit 1 (must not be promoted) is clear | EXDEV |
| snapshot names fit | for every S ∈ M with name s in H's snapshot map: the full name `name(E)@s` is at most 255 bytes | ENAMETOOLONG |
| no snapshot name conflict | no s of M is already a key of K's snapshot map (exact comparison, or case-insensitive when K's flags bit 16 is set, §4.3). All conflicts are found before failing; the reference reports every conflicting name. | EEXIST |
| bookmark names fit, no conflict | for every bookmark b of H with creation txg ≤ o (these move, §6.16.5): `name(E)#b` is at most 255 bytes, and b is not already in K's bookmark ZAP (case-insensitive when K's flags bit 16 is set). Conflicts are reported together with the snapshot conflicts. | ENAMETOOLONG, EEXIST |
| not in use | the object sets of the moved snapshots are not in use (reference: not mounted, not held) | EBUSY |
| encryption | S28: if D is encrypted, is not a clone and is not its own encryption root, the encryption roots of D's parent and of E's parent must be the same | EACCES |
| space | u (§6.16.3) must be available to E, counting the release of u from D up to the closest common ancestor of D and E (available-space rules of S20; quotas of E and its ancestors count) | ENOSPC |
| snapshot limit | feature `filesystem_limits`: for E and each ancestor of E below the closest common ancestor of D and E that has `com.joyent:snapshot_count`: that count + m must not exceed its `snapshot_limit` (unless the requester may change that limit, S20) | EDQUOT |
| consistency (writer rule) | K and H have flags bit 0 (inconsistent) clear. The reference does not test this in the DSL; it refuses names containing `%` (temporary receive datasets) instead. | — |

User holds and deferred destroy (flags bit 3) on any snapshot are not
preconditions; they stay with their snapshots. The order in which errors
are detected is not part of the format. The reference writer lets a
promotion use the pool's reserved slop space (S16, S20).

#### 6.16.3 Amounts

Computed from the state before the change:

- **Moved space** (u, k, x) = (O.referenced, O.compressed, O.uncompressed)
  − (G.referenced, G.compressed, G.uncompressed) + Σ over S ∈ M of ⟨S⟩,
  with G's values 0 when G = 0. This is the space of the blocks with
  allocation birth in (g, o] that at least one snapshot of M references;
  their charge moves from D to E (the D.compressed identity of S16 5.9.7).
  Reason: the blocks born in the interval of a snapshot S and kept by S
  amount to S.referenced − S.previous.referenced + ⟨S⟩; summed over M this
  telescopes to the expression above.
- **E's new usedbysnapshots** U_E = Σ over X ∈ M ∪ A of used of
  space(dl(X); keys ≥ g). (dl(S₁) contributes 0: all its keys are below
  S₁.previous snapshot txg = g.)
- **D's new usedbysnapshots** U_D = Σ over X ∈ R of used of
  space(dl(X); keys ≥ o). (dl(N) contributes 0 for the same reason.)
- **O's new unique** q = used of space(dl(C₁); keys ≥ O.previous snapshot
  txg). This is the snapshot-unique identity of S19 §6 with O.next = C₁.

#### 6.16.4 Record changes

All in txg t. Afterwards the state is exactly as listed; the order is the
reference order and is not normative.

1. **Origin snapshot O.**
   - next snapshot = C₁;
   - if O.next clones ≠ 0 (pool version ≥ 11): hex(C₁) is removed from O's
     next-clones ZAP and hex(N) is added (the ZAP keeps listing the oldest
     dataset of each directory whose origin is O; D is now one of them);
   - unique = q;
   - children unchanged (E is replaced by D among O's clones); every other
     field unchanged.
2. **Directory origins.** E.origin = G; D.origin = O. (E becomes a clone of
   G, or a plain filesystem when G = `$ORIGIN@$ORIGIN`; D becomes a clone of
   O.)
3. **Directory clones ZAPs** (pool version ≥ 26):
   - D.clones: remove hex(K);
   - the clones ZAP of G's directory: remove hex(H), add hex(K);
   - E.clones: create it (type 52, micro ZAP) if E.clones = 0; add hex(H);
   - for each S ∈ M whose next clones ≠ 0, and each entry Y of S's
     next-clones ZAP other than N (for S = O; C₁ was removed in step 1): let
     Y' be the head dataset of Y's directory; remove hex(Y') from D.clones and
     add it to E.clones. These are the other clones of the moved snapshots;
     their directories keep their origin and their records are unchanged.
   A clones ZAP left with no entries is kept (not freed).
4. **Moved snapshots.** For each S ∈ M, with s its key in H's snapshot map:
   - the entry s is removed from H's snapshot map (exact match, or the map's
     case-insensitive match when H's flags bit 16 is set);
   - the entry s → S is added to K's snapshot map, with the spelling stored
     in H's map;
   - S.directory = E.
   No other field of S changes (deadlist, previous and next snapshot except
   for O as above, next clones, user holds, snapshot properties, flags,
   unique except for O, GUIDs, root block pointer).
5. **Bookmarks**: §6.16.5.
6. **Space**: §6.16.6.
7. **Livelists.** If E has `com.delphix:livelist`, that livelist is freed
   (S19 §5.4 op 7), the entry is removed and the `livelist` refcount −1. The
   same for D if D has one (D was itself a clone). No livelist is created for
   D (S19 §5.9.3).
8. **History**: §6.16.7.

Unchanged by promotion:

- every deadlist (object, entries, keys, header). No dataset's previous
  snapshot changes, so every key set stays K_chain (S19 §5.1);
- the records of K and H, other than their snapshot maps and bookmark ZAPs
  (§6.16.5);
- unique of every dataset other than O; in particular K.unique and H.unique
  (their previous snapshots are unchanged), and S.unique of every other
  snapshot (its next snapshot and previous snapshot txg are unchanged);
- G: its next-clones ZAP still names S₁, which is still the oldest dataset of
  the directory whose origin is G (now E); G.children and G.unique;
- children counts, flags and per-dataset feature entries of all datasets;
- breakdown[2], [3] and [4] of E and D (their ancestors change, §6.16.6);
- properties ZAPs. Inherited property values of the moved snapshots now come
  from E and its ancestors (§5.3), without any stored change.

#### 6.16.5 Bookmarks

- Every bookmark of H with creation txg ≤ o moves to K: its entry is removed
  from H's bookmark ZAP and added to K's bookmark ZAP with the same name and
  record (same length). H's bookmark ZAP stays, even when empty; the
  `bookmarks` refcount does not change for it. If K has no bookmark ZAP, one
  is created (§3.5, case-folding normalisation), K is extended if needed and
  gets `com.delphix:bookmarks`, and the `bookmarks` refcount +1.
- Bookmarks of H with creation txg > o stay with H.
- Moved bookmarks with creation txg = o and flags bit 0 set (they describe O,
  whose next snapshot changed) get their record rewritten as a 12-word
  record: word 0 = O.GUID; 1 = o; 2 = O.creation time; 3 = its previous
  redaction list (kept); 4 = 0x3 (bits 0 and 1); 5–7 = O.referenced,
  compressed, uncompressed; 8–10 = ⟨C₁⟩ (the whole header of dl(C₁), the
  space freed between O and its new next snapshot); 11 = O's
  `com.datto:ivset_guid` when E is encrypted and `bookmark_v2` is enabled,
  else 0. Other moved bookmarks are unchanged.
- `bookmark_v2` refcount: a moved record keeps its form, so a writer leaves
  the refcount unchanged. The reference writer adds 1 for every moved
  version-2 record without subtracting 1 for its removal from H (Q16); a
  checker accepts a refcount ≥ the number of version-2 records.
- Deadlist keys are not changed. With `bookmark_written`, a key kept for a
  moved bookmark (S19 §5.1) may remain in dl(H) and in deadlists derived from
  it although the bookmark now belongs to K (Q17); such a key only splits a
  range.

#### 6.16.6 Space

With b₁(E), b₁(D) = breakdown[1] of E and D before:

| Directory | Change |
|---|---|
| E | used += u; compressed += k; uncompressed += x; breakdown[1] = U_E; breakdown[0] += u − (U_E − b₁(E)) |
| D | used −= u; compressed −= k; uncompressed −= x; breakdown[1] = U_D; breakdown[0] −= u − (b₁(D) − U_D) |
| ancestors of E | E's change (u, k, x) is propagated from E by S16 5.9.6 (with E's reservation) |
| ancestors of D | D's change (−u, −k, −x) is propagated from D by S16 5.9.6 (with D's reservation) |

- Directories without flags bit 0 change only used, compressed and
  uncompressed.
- Above the closest common ancestor of D and E the two propagations cancel
  except where a reservation absorbs part of one of them; the result does
  not depend on which is applied first. One of D and E may be an ancestor of
  the other; the rules apply unchanged.
- In a consistent pool U_E ≥ b₁(E), U_D ≤ b₁(D), and both new breakdown[0]
  values are ≥ 0; anything else means the state before was inconsistent.
- Afterwards S16 5.9.7 holds for E with origin txg g and for D with origin
  txg o, and the snapshot-space identity of S19 §6 gives breakdown[1] of
  both. When G = `$ORIGIN@$ORIGIN`, E is no longer a clone and
  E.breakdown[0] = K.referenced.
- breakdown[4] of E and D does not change, because K.unique and H.unique do
  not.

#### 6.16.7 History, error logs, encryption

- **History** (S08 3.6): one internal record, `internal_name` = `promote`,
  `dsname` = K's full name (unchanged by the promotion), `dsid` = K's object,
  `history txg` = t, `history internal str` = a single space.
- **Error logs** (feature `head_errlog`, S08 3.7.2): in each of `errlog_last`
  and `errlog_scrub` that exists and has an entry for H: the entries of H's
  error ZAP whose `birth` is < o are moved to K's error ZAP, which is created
  (type 28) and entered under hex(K) if absent. Other entries stay with H.
- **Encryption** (S28): when D is encrypted, is not a clone and is its own
  encryption root, the encryption root moves from D to E: the DSL crypto key
  is re-attached to E, `keylocation` is stored as a local property of E with
  D's value and removed from D. Otherwise nothing changes.

#### 6.16.8 With features enabled

| Feature | Change to promotion |
|---|---|
| `extensible_dataset` | D's `com.ixsystems:snapshots_changed` is set to the current time (D extended if needed), once per moved snapshot as its name is removed. The reference writer does not update E's entry (Q19). K is extended when its bookmark ZAP is created (§6.16.5). |
| `filesystem_limits` | For each moved snapshot: `com.joyent:snapshot_count` −1 in D and each ancestor upwards, stopping at the first without the entry; +1 in E and upwards likewise. `filesystem_count` does not change. Precondition: §6.16.2. |
| `bookmarks`, `bookmark_v2`, `bookmark_written` | §6.16.5. |
| `livelist` | §6.16.4 step 7. |
| `head_errlog` | §6.16.7. |
| `encryption` | §6.16.7, §6.16.2. |
| `empty_bpobj`, `async_destroy` | No change (no deadlist entry is created, merged or freed; nothing is queued). |

#### 6.16.9 Worked example

Single disk, U = C = X for every block, no reservations, no features.
`pool/fs`: directory D (object 69), head H (70), origin G = `$ORIGIN@$ORIGIN`
(g = 1). Blocks: a (birth 50, 100 bytes), b (birth 60, 200), c (birth 150,
400), d (birth 250, 800), e (birth 350, 1 600).

History before the promotion:

- txg 100: H = {a, b}; snapshot `@a` = S₁ (object 80): dl(S₁) = {0},
  dl(H) = {0, 1}.
- txg 150: H kills b (entry 1 of dl(H); S₁.unique = 200) and writes c.
- txg 200: snapshot `@b` = O (object 81): O.previous snapshot = 80,
  previous snapshot txg 100, referenced 500 (a, c); dl(O) = {0: ∅, 1: b};
  dl(H) = {0, 1, 64}.
- txg 250: H kills c (entry 64; O.unique = 400) and writes d. H.referenced =
  900 (a, d), H.unique = 800.
- D: used 1 500, breakdown[0] 900, breakdown[1] 600 (b in dl(O), c in dl(H)).
- txg 300: `zfs clone pool/fs@b pool/c`: directory E (90), head K (91),
  dl(K) = {0, 1, 64}, O.children = 2, O.next-clones = {5b}, D.clones = {5b}.
- txg 350: K kills a (entry 1 of dl(K); no unique or breakdown change, a ≤
  o) and writes e. K.referenced = 2 000 (c, e), K.unique = 1 600. E: used =
  breakdown[0] = 1 600.

`zfs promote pool/c` in txg 400. M = {S₁, O}, R = {H}, N = H, C₁ = K, A =
{K}.

- u = 500 − 0 + (200 + 0) = 700 (a, b, c: the blocks born in (1, 200] that a
  moved snapshot references).
- U_E = space(dl(S₁); ≥ 1) + space(dl(O); ≥ 1) + space(dl(K); ≥ 1) = 0 + 200
  + 100 = 300 (b only in S₁; a only in S₁ and O).
- U_D = space(dl(H); keys ≥ 200) = 0.
- q = space(dl(K); keys ≥ 100) = 0 (c is referenced by O and K, so no
  longer unique to O).

Records after txg 400:

- O: next snapshot 91; next-clones {46} (was {5b}); unique 0; children 2.
- E.origin = `$ORIGIN@$ORIGIN`; D.origin = 81.
- D.clones = {} (kept, empty); `$ORIGIN` clones: 46 removed, 5b added;
  E.clones = new ZAP {46}. G's next-clones still holds 50 (S₁, now E's
  oldest snapshot).
- H's snapshot map: empty; K's: `a` → 80, `b` → 81; S₁.directory =
  O.directory = 90.
- E: used 2 300; breakdown[0] = 1 600 + 700 − 300 = 2 000 = K.referenced;
  breakdown[1] = 300.
- D: used 800; breakdown[0] = 900 − (700 − 600) = 800 (d, born after o = 200);
  breakdown[1] = 0.
- The root directory: breakdown[2] −700 +700, unchanged.
- History: `promote`, `pool/c`, dsid 91.
- All deadlists, K.unique (1 600), H.unique (800 = 900 − (500 − 400)) and
  S₁.unique (200) are unchanged.

If H later kills a (birth 50 ≤ H.previous snapshot txg 200): it goes to
entry 1 of dl(H); O.unique does not change (O.next ≠ H) and no breakdown
moves (50 ≤ D's new origin txg 200): a stays charged to E, whose snapshots
reference it.

#### 6.16.10 Checks after a promotion

- E.origin = G, D.origin = O; O.next snapshot = C₁; following previous
  snapshot from K visits E's own snapshots, O, the rest of M, then G.
- Every value of K's snapshot map is a snapshot with directory E; H's map
  holds exactly the snapshots of D newer than O; the total number of entries
  of the two maps is unchanged.
- The revision-4 invariants on children, next-clones and clones ZAPs hold
  (§7), in particular: O's next-clones lists N and not C₁; the clones ZAP of
  G's directory lists K and not H; E.clones lists H and the heads of the
  other clones of M; D.clones lists only heads of clones of snapshots in R.
- O.unique = used of space(dl(C₁); keys ≥ O.previous snapshot txg); no other
  unique changed.
- D.used + E.used and the sums of compressed and uncompressed over D and E
  are unchanged; S16 5.9.7 and S19 §6 hold for D, E and their ancestors.
- No deadlist object or header differs from before; no livelist on D or E.
- No bookmark of H has creation txg ≤ o.
- A second promotion, of H, restores every record and value of the state
  before the first, except: empty clones, next-clones and bookmark ZAPs
  created by the first remain; `snapshots_changed` times; the
  `bookmark_v2` refcount of the reference writer (Q16). Checkers can use this
  as a round-trip test.

### 6.17 Worked examples

Single-disk pool, r = 512 so U = asize (S16 5.9.1), version 5000, no
features. Object numbers are examples (allocator choice). `pool/fs` has head
H (object 70) in directory D (object 69), created in txg 10:
H.previous snapshot = S0 = `$ORIGIN@$ORIGIN`, previous snapshot txg 1,
dl(H) = {0}. No refreservation, no reservations.

**Example 1 (snapshot).** Before txg 100: H.referenced = 10 485 760,
compressed 10 485 760, uncompressed 20 971 520, unique 10 485 760; D.used =
breakdown[0] = 10 485 760. `zfs snapshot pool/fs@a` in txg 100 creates S
(object 80):

- S: directory 69; previous snapshot S0, previous snapshot txg 1; next
  snapshot 70; children 1; creation txg 100; deadlist = H's old deadlist
  (keys {0}); referenced 10 485 760, compressed 10 485 760, uncompressed
  20 971 520; unique 0; flags 0x4; root block pointer = H's.
- H: previous snapshot 80, previous snapshot txg 100, unique 0, new deadlist
  with keys {0, 1}; snapshot map gains `a` → 80.
- S0: S0.next ≠ H, so `46` (hex of 70) is replaced by `50` (hex of 80) in
  S0's next-clones ZAP; S0.children unchanged.
- D: unchanged (used = breakdown[0] = 10 485 760, breakdown[1] = 0).

**Example 2 (writes after the snapshot).** In txg 120 H overwrites a block
born in txg 50 (U = C = X = 131 072) with a new one of the same sizes.

- Kill, a = 50 ≤ 100: appended to entry 1 of dl(H) (largest key < 50);
  S.unique += 131 072 (S.next = H, 50 > 1); D.breakdown[0] −= 131 072,
  breakdown[1] += 131 072.
- Birth: H.referenced, unique += 131 072; D.used, breakdown[0] += 131 072.
- Result: H.referenced 10 485 760, unique 131 072; S.unique 131 072;
  dl(H).used 131 072; D.used 10 616 832, breakdown[0] 10 485 760,
  breakdown[1] 131 072. Check: H.unique = 10 485 760 − (10 485 760 −
  131 072) = 131 072.

**Example 3 (rollback).** From the state of Example 2, `zfs rollback
pool/fs@a` in txg 130. u = 131 072, e = d.used = 131 072.

- H: root block pointer = S's; referenced 10 485 760; unique 0; dl(H) = a new
  deadlist {0, 1}, both empty; the old dl(H) is freed (the a = 50 block stays
  allocated: S references it).
- The block born in txg 120 is freed in txg 130.
- S.unique = 0.
- D.used = 10 616 832 − 131 072 = 10 485 760; breakdown[0] = 10 485 760 −
  131 072 + 131 072 = 10 485 760; breakdown[1] = 0.

**Example 4 (snapshot destroy).** From the state of Example 2 instead,
`zfs destroy pool/fs@a` in txg 140. S19 §5.6: P = S0 (after branch point),
N = H, p = 1, c = 100.

- F = space(dl(H); keys ≥ 1) = 131 072: entry 1's bpobj is merged into
  `free_bpobj`; D.used, breakdown[1] −= 131 072; `$FREE` used, breakdown[0]
  += 131 072.
- dl(S) (key 0, empty) merges into entry 0 of dl(H); dl(H) = {0}.
- H.previous snapshot = S0, previous snapshot txg 1; in S0's next-clones ZAP
  `50` is replaced by `46`. H.unique = 10 485 760 − (0 − 0) = 10 485 760.
- `a` is removed from H's snapshot map; object 80 is freed.
- §6.13, in pass 1 of txg 140 (or later): the a = 50 block is freed and
  `$FREE` returns to 0. Result: D.used = breakdown[0] = 10 485 760,
  breakdown[1] = 0.

**Example 5 (clone).** From the state of Example 1, `zfs clone pool/fs@a
pool/c` in txg 150, S's root has an all-zero log header. New directory E
(object 90) under the root directory, child map entry `c` → 90, E.origin =
80; head K (object 91): previous snapshot 80, previous snapshot txg 100,
referenced 10 485 760, compressed 10 485 760, uncompressed 20 971 520,
unique 0, flags 0x4, root block pointer = S's, deadlist {0, 1} (keys of
dl(H) below 100), both empty. S.children = 2; S's next-clones ZAP (new) =
{`5b`}; D's clones ZAP (new) = {`5b`}. E.used = 0. A later `zfs destroy
pool/fs@a` fails (children 2) unless deferred, which sets S's flags bit 3.

**Example 6 (volume with refreservation).** Volume `pool/vol`, R =
1 073 741 824, H.unique = 104 857 600, D.breakdown[0] = 104 857 600,
breakdown[4] = 968 884 224, used = 1 073 741 824. A snapshot in txg 200
needs 104 857 600 bytes available to D; afterwards D.breakdown[4] =
1 073 741 824 and D.used = 1 178 599 424; the parent's breakdown[2] and used
grow by 104 857 600.

### 6.18 Renaming a filesystem or volume

Renaming directory E (head K) from `P/n` to `P'/n'` in txg t (`zfs rename`),
as an administrative change of pass 1 (S16 §5.6). P' may be P (rename in
place) or another directory (a **move**). The whole subtree below E goes
with it: the names of its descendants, snapshots and bookmarks are derived
from the tree (§6.1) and nothing is stored for them. Pool of version 5000,
no features unless stated.

#### 6.18.1 Preconditions

Name rules used here (the same as for creation, §6.6, §6.15): a full
filesystem or volume name is the pool name followed by components separated
by `/`; each component is non-empty, consists only of `A–Z a–z 0–9 - _ . :`
and space, and is neither `.` nor `..`; there is no leading or trailing `/`;
the whole name is at most 255 bytes (§4.1).

| Rule | Detail | Reference error |
|---|---|---|
| source | the old name names an existing filesystem or volume (no `@`, no `#`) | ENOENT |
| not the root | E is not the root directory. The root directory is named by the pool name, which is changed only by importing the pool under another name (S05, S08); a request to rename it fails as a move under its own descendant. | EINVAL |
| new name valid | the new name obeys the name rules above and contains no `@` or `#`. Neither name may contain `%` (temporary receive datasets, §4.1). | EINVAL |
| same pool | the first component of the new name is the pool's name | EXDEV |
| new parent exists | every component of the new name except the last names an existing directory; P' is the last of them. (`zfs rename -p` first creates missing parents, each by §6.6 in its own operation.) | ENOENT |
| target free | n' is not a key of P''s child map (comparison is exact: child maps have no normalisation) | EEXIST |
| parent kind | P''s head dataset is a filesystem (object-set type 2, §4.5); a volume cannot have children | a distinct "wrong parent" error |
| lengths | if the new name is longer than the old one, or has more `/` characters: after the rename the full name of E, of every descendant directory and of every snapshot of all of them must be at most 255 bytes; and if it has more `/` characters, every one of those names must have fewer than 50 `/` characters before any `@` (reference default nesting limit, the same as at creation). Bookmark names are not checked by the reference writer (Q18). | ENAMETOOLONG |
| no cycle (move only) | P' is neither E nor a descendant of E | EINVAL |
| encryption (move only) | if E is encrypted and is not its own encryption root, P' must have the same encryption root as E (S28) | EACCES |
| space (move only) | max(E.used, E.reservation) must be available to P', counting the release of that amount from P up to the closest common ancestor of P and P' (available-space rules of S20; quotas of P' and its ancestors below that ancestor count) | ENOSPC |
| limits (move only) | feature `filesystem_limits`: for P' and each ancestor of P' below the closest common ancestor of P and P' that has the count entries: `filesystem_count` + f must not exceed its `filesystem_limit`, and `snapshot_count` + s its `snapshot_limit`, with f and s as in 6.18.2 step 5 (unless the requester may change those limits, S20) | EDQUOT |
| not in use | reference: filesystems are unmounted first; no on-disk condition | — |

There is no restriction from clones or origins: E may be a clone, the
directory of other clones' origins, or both, and may be moved anywhere in
the pool; every link between datasets is an object number. E's snapshot
names cannot conflict with anything (they stay in K's snapshot map). The
reference writer lets a rename use the pool's reserved slop space.

#### 6.18.2 Record changes

All in txg t:

1. **History** (written first, with the old name): §6.18.3.
2. **Counts initialisation** (feature `filesystem_limits` active, reference
   writer, on every rename including in place): if E has no
   `com.joyent:filesystem_count`, E and every descendant directory without
   it are extended (§6.8) and given `com.joyent:filesystem_count` = the
   number of its descendant directories whose names do not begin with `$`,
   and `com.joyent:snapshot_count` = the number of snapshots of itself and of
   those descendants whose names do not begin with `%` (S20). A directory
   that already has the entry is assumed correct, with its whole subtree.
3. **Name.** The entry n is removed from P's child map and the entry n' → E
   (uint64) is added to P''s child map, with n' exactly as given. For a
   rename in place both happen in the same child map.
4. **Parent.** E.parent = P' (unchanged in place).
5. **Accounting** (move only). Let (v, c, x) = E's used, compressed,
   uncompressed; w = E.reservation; r = max(w − v, 0) (the unused part of
   E's reservation, held in P's breakdown[3]).

   | Directory | Change |
   |---|---|
   | P | used −= v + r; compressed −= c; uncompressed −= x; breakdown[2] −= v; breakdown[3] −= r |
   | P' | used += v + r; compressed += c; uncompressed += x; breakdown[2] += v; breakdown[3] += r |
   | ancestors | P's change (−(v + r), −c, −x) is propagated from P by S16 5.9.6 (with P's own reservation), and P''s change (v + r, c, x) from P' likewise |

   E's own record (used, compressed, uncompressed, breakdown, quota,
   reservation) does not change. The result does not depend on the order of
   the two propagations; it is the state in which S16 5.9.7 holds for P, P'
   and every ancestor with E counted under P' instead of P. Above the
   closest common ancestor the changes cancel, except that the root's (and
   any common ancestor's) used can change when a reservation on one of the
   two paths absorbs part of the move.
6. **Limit counts** (move only, feature `filesystem_limits` active). Let
   f = E's `filesystem_count` + 1 (E itself) and s = E's `snapshot_count`
   (after step 2). Subtract f from `com.joyent:filesystem_count` and s from
   `com.joyent:snapshot_count` of P and of each ancestor upwards, stopping at
   the first directory without the entry; add f and s to P' and its
   ancestors in the same way. When the feature is not active nothing is
   changed.

Nothing else changes: E's other fields, properties ZAP and delegations;
every dataset record, snapshot map, bookmark, deadlist and livelist; origin
fields and next-clones and clones ZAPs; the pool property `bootfs` (it holds
an object number); `com.ixsystems:snapshots_changed` (a dataset rename is
not a snapshot rename). Inherited property values of E's subtree now come
from P' and its ancestors (§5.3), without any stored change.

#### 6.18.3 History

One internal record (S08 3.6): `internal_name` = `rename`, `dsname` = the
old full name, `dsid` = K's object, `history txg` = t, `history internal
str` = `-> ` followed by the new full name.

#### 6.18.4 Volumes

The same rules apply; a volume can be renamed or moved, but can never be P'.
Nothing on disk records a volume's device name: device paths are derived
from the dataset name at run time and are changed in memory only, for the
volume and its snapshots. The volume's object set (including the `size`
entry, §6.7) is not touched.

#### 6.18.5 Worked example

Directories under the root directory T: A (used 1 200: breakdown[0] 200,
breakdown[2] 300, breakdown[3] 700) with child E (used 300, reservation
1 000, compressed 300, uncompressed 600), and B (used 500, all breakdown[0]).
No other reservations. `zfs rename pool/A/E pool/B/E` in txg t:

- r = 1 000 − 300 = 700.
- A: used 1 200 − 1 000 = 200; breakdown[2] 0; breakdown[3] 0; compressed
  −300, uncompressed −600.
- B: used 500 + 1 000 = 1 500; breakdown[2] 300; breakdown[3] 700.
- T: breakdown[2] −1 000 + 1 000, unchanged.
- A's child map loses `E`, B's gains `E` → E; E.parent = B.
- With `filesystem_limits` active and E's counts filesystem 2, snapshot 5:
  A and its ancestors with entries lose 3 and 5; B and its ancestors gain 3
  and 5 (T: net 0).

If instead A had a reservation of 2 000, T would have charged max(1 200,
2 000) = 2 000 for A before and still 2 000 after; B's increase of 1 000
would then raise T.used by 1 000. The space check (6.18.1) covers this.

#### 6.18.6 Checks after a rename

- Child maps still form a tree; E appears only in P''s child map, under n',
  and E.parent = P'.
- No dataset record and no snapshot map changed; E's record changed only in
  `parent`.
- S16 5.9.7 holds for P, P' and all their ancestors (breakdown[2] = Σ child
  used, breakdown[3] = Σ unused child reservations).
- Every full name of a directory and snapshot in the pool is at most 255
  bytes.
- With `filesystem_limits`: in every directory that has the entries,
  `filesystem_count` = number of its descendant directories not beginning
  with `$`, and `snapshot_count` = number of snapshots, not beginning with
  `%`, of itself and its descendants. The set of directories with the
  entries is closed downwards (a directory's descendants have them when it
  does).

### 6.19 Renaming snapshots

Renaming snapshot `F@s` to `F@s'` (`zfs rename F@s F@s'`), or, recursively
(`zfs rename -r`), the snapshot named s of F and of every descendant, in one
txg t, as an administrative change of pass 1.

#### 6.19.1 Preconditions

| Rule | Detail | Reference error |
|---|---|---|
| same dataset | both names have the same part before `@`; a snapshot cannot be moved to another dataset by renaming | EXDEV |
| new name valid | s' is non-empty, consists only of `A–Z a–z 0–9 - _ . :` and space (no `/`, `@`, `#`), and is neither `.` nor `..`. Neither name may contain `%`. Names beginning with `$` therefore cannot be given. | EINVAL |
| source exists | `F@s` exists (for `-r`, at F itself) | ENOENT |
| scope | single: F only. Recursive: F and every directory below F reached through child maps, skipping entries beginning with `$` together with their subtrees; directories beginning with `%` are included. A dataset of the scope without a snapshot s is skipped silently. | — |
| target free | in every dataset of the scope that has snapshot s: s' is not a key of its head's snapshot map, compared exactly, or case-insensitively when that head's flags bit 16 is set (§4.3). Renaming a snapshot to its own name, or, in a case-insensitive dataset, to a spelling that differs only in case, is therefore refused. | EEXIST |
| length | in every dataset of the scope that has snapshot s: `name(directory)@s'` is at most 255 bytes | ENAMETOOLONG |

**All or nothing.** Every check is made, for every dataset of the scope,
before anything is changed; if any fails, nothing is renamed. All renames of
one request are made in the same txg t; their order does not matter (each
touches a different snapshot map).

User holds, deferred destroy, clones of the snapshot and bookmarks made from
it do not prevent a rename.

#### 6.19.2 Record changes

For each renamed snapshot S of head H in directory D, in txg t:

1. **History** (written first, with the old name): §6.19.3.
2. **Name.** The entry s is removed from H's snapshot map (exact match, or
   the map's case-insensitive match when H's flags bit 16 is set) and the
   entry s' → S (uint64) is added, with s' exactly as given.
3. **`snapshots_changed`.** When `extensible_dataset` is enabled, D is
   extended if needed (§6.8) and `com.ixsystems:snapshots_changed` is set to
   the current time (seconds, nanoseconds).

Unchanged: S's record (GUIDs, creation, deadlist, unique, holds, snapshot
properties, next clones, flags), every other record and map, the
`filesystem_limits` counts (no snapshot is created or destroyed), bookmarks
(they record the snapshot's GUID and creation txg, not its name), clones'
origin fields (object numbers; the `origin` property shows the new name),
`tmp_userrefs` entries (keyed by object number) and `bootfs`.

#### 6.19.3 History

One internal record per renamed snapshot (S08 3.6): `internal_name` =
`rename`, `dsname` = the old full snapshot name, `dsid` = S's object,
`history txg` = t, `history internal str` = `-> @` followed by s'.

#### 6.19.4 Volumes

The same rules. A snapshot of a volume may have a device node; its name is
not stored on disk and changes in memory only.

#### 6.19.5 Worked example

`pool/fs` (case-sensitive) has snapshots `a` and `b`; `pool/fs/x` has `a`;
`pool/fs/y` has `b` only. `zfs rename -r pool/fs@a pool/fs@c` in txg t:
`pool/fs` and `pool/fs/x` are renamed (`a` removed, `c` added in each head's
snapshot map, both directories get a new `snapshots_changed`, two history
records `rename` with detail `-> @c`); `pool/fs/y` is skipped. The same
request with `@b` as the new name fails with EEXIST because of `pool/fs`
(`pool/fs/y` alone would not be checked: it has no `a`), and nothing is
renamed.

#### 6.19.6 Checks after a snapshot rename

- Each renamed snapshot object appears exactly once in its head's snapshot
  map, under the new name; the old name is absent; the number of entries is
  unchanged.
- No two keys of a snapshot map are equal under that head's comparison
  (exact, or case-insensitive when flags bit 16 is set).
- No dataset or directory record changed, apart from the
  `snapshots_changed` entries (and extension) of the affected directories.

## 7. Invariants

- The bonus type of a DSL directory is 12 with length ≥ 256; of a DSL dataset
  16 with length ≥ 320.
- Child maps form a tree: every directory except the root appears in exactly
  one child map, and its `parent` is the directory owning that map.
- For every directory d with head H ≠ 0: H.directory = d and H.children = 0.
- Every value in H's snapshot map is a snapshot S with S.directory =
  H.directory and S.children ≥ 1.
- Snapshot creation txgs strictly increase along the chain from oldest to
  newest; H.previous snapshot txg = creation txg of H.previous snapshot.
- Fields documented as "snapshots only" are 0 in head datasets, and the
  snapshot map is 0 in snapshots.
- A filesystem directory may have child directories; a volume directory has
  none (a child's parent must be a filesystem).
- When directory flag bit 0 is set: used = Σ used breakdown.
- An object of type 196 with bonus type 12 or 16 is an extended DSL object;
  `extensible_dataset` refcount = number of such objects.
- Hidden directories (`$…`) are never reported as datasets.

Write invariants (revision 2):

- Datasets created in the pool-creation txg have creation txg 1;
  `$ORIGIN@$ORIGIN` has creation txg 1; every other dataset's creation txg is
  the txg in which it was created and is ≥ 5.
- In pools of version ≥ 11, for every directory other than `$ORIGIN`,
  `$MOS`, `$FREE` and `$LEAK` that is not a clone, following "previous
  snapshot" from its head ends at `$ORIGIN@$ORIGIN` (§4.2), and the
  directory's origin is `$ORIGIN@$ORIGIN`. `$ORIGIN@$ORIGIN`.children =
  1 + the number of directories whose origin is `$ORIGIN@$ORIGIN` (the root
  directory included).
- `$ORIGIN@$ORIGIN` and the `$ORIGIN` head dataset have referenced,
  compressed, uncompressed and unique all 0.
- Every block born in a head dataset has allocation birth > its previous
  snapshot txg (S16 §5.4).
- `$MOS`, `$FREE` and `$LEAK` have head dataset 0, no children and no
  snapshots; only accounting (§6.9) changes their records after creation.
- The accounting identities of S16 5.9.7 hold for every directory with flags
  bit 0.
- A dataset's ZAP holds a per-dataset feature entry if and only if that
  dataset counts in the feature's pool refcount.

Write invariants (revision 4):

- No two snapshots of one directory have the same creation txg (§6.10.1).
- For every snapshot O (pool version ≥ 11), O.children = 1 + the number of
  entries of O's next-clones ZAP, and those entries are exactly the oldest
  datasets (oldest snapshot, or the head if it has none) of the directories
  whose origin is O. A next-clones or clones ZAP may exist with no entries.
- The clones ZAP of a directory D lists exactly the head datasets of the
  directories whose origin is a snapshot of D (pool version ≥ 26).
- A snapshot is never destroyed while `children` > 1 or while it has a user
  hold. A snapshot with flags bit 3, `children` = 1 and no user hold is
  destroyed by the writer at the latest when the pool is next imported
  (§6.12.2).
- Every entry of `tmp_userrefs` mirrors an entry of the named snapshot's
  user-hold ZAP.
- `$FREE` used, compressed, uncompressed = totals of `free_bpobj` + bptree
  header + queued livelist space, at every commit (§6.13).
- Snapshot creation changes no directory's used, compressed, uncompressed or
  breakdown[0…3]; only breakdown[4] (refreservation) and used may grow.

Write invariants (revision 5):

- Promotion and rename change no deadlist, livelist content, block pointer,
  dataset `referenced`/`compressed`/`uncompressed`, head `unique`, previous
  snapshot field or per-dataset feature entry. Promotion changes exactly one
  `unique` (the origin snapshot's) and removes the livelists of the two
  directories involved.
- Every snapshot S satisfies S.directory = the directory whose head's
  snapshot map contains S (checked after a promotion for every moved
  snapshot).
- For every directory D with origin O ≠ 0: O is a snapshot of another
  directory D'; O.next snapshot is a dataset of D' (the oldest snapshot of
  D' newer than O, or D''s head), never a dataset of D; the oldest dataset
  of D is listed in O's next-clones ZAP (pool version ≥ 11) and D's head in
  the clones ZAP of D' (pool version ≥ 26).
- Snapshot names in one snapshot map are distinct under the head's
  comparison; every full name of a directory and snapshot is at most 255
  bytes.
- A move changes no directory's own used, compressed or uncompressed other
  than those of the old and new parents and their ancestors; a rename in
  place changes no accounting at all.
- The checks of §6.16.10, §6.18.6 and §6.19.6 hold after the respective
  operation.

## 8. Examples

To be filled from golden reference pools.

## 9. Open questions

| # | Question | Status |
|---|---|---|
| Q1 | Is the root block pointer of `$ORIGIN@$ORIGIN` a hole in pools created by current software, or does it reference an empty object set? Readers must accept both; confirm on a golden pool. (Revision 2: the reference writer's creation sequence, §6.5, creates no object set for `$ORIGIN`, so a hole is expected.) | open |
| Q2 | `fsid GUID`: confirm that the stored value always fits in 56 bits on golden pools (writers generate it so; readers do not depend on it). | open |
| Q3 | Write rules (space accounting deltas, snapshot and clone creation order, promote, destroy) are deferred to revision 2 for M6. | partly answered in revision 2 (pool creation, filesystem and volume creation, feature activation, block accounting: §6.5–§6.9, S16 §5.9); snapshot and clone creation, rename, promote, rollback, destroy still open (M6). Revision 4: snapshot creation, snapshot destroy, holds, rollback and clone creation answered (§6.10–§6.15); rename and promote still open (Q9). Revision 5: promotion and rename answered (§6.16, §6.18, §6.19) |
| Q4 | Delegated-permission "who" key format and permission names: to be specified in S20. | open (S20) |
| Q5 | §6.5: confirm on a golden pool the full DSL contents after pool creation: the children count of `$ORIGIN@$ORIGIN` (2), its next-clones and the `$ORIGIN` clones ZAP holding the root dataset, the `$ORIGIN` head's single deadlist key 0, and the root dataset's single key-0 deadlist entry (revision 3 corrected key 1 and the empty root-dataset deadlist stated in revision 2; S19 Q1). | open |
| Q6 | §6.5 notes: whether pools created by current tools have any extended DSL object, or `userobj_accounting`/`project_quota` entries on the root dataset, right after creation depends on when the creating software enables features and when it runs the accounting upgrade. Record what golden pools show; readers accept every combination. | open |
| Q7 | The root dataset never has flag bit 16 set by the reference writer, even for a case-insensitive root filesystem; snapshot lookups in it are then case-sensitive. Confirm on a golden pool created with `casesensitivity=insensitive`. | open |
| Q8 | §6.6 step 7: properties given at creation are set in a later txg by the reference writer. A writer may set them in the creation txg; confirm that no reader depends on either. | open |
| Q9 | Clone promotion (§6.16) and snapshot/dataset rename are not specified. Promotion is large (moves snapshots and their deadlist space between directories, exchanges origins, recomputes `usedbysnapshots`, next-clones and clones ZAPs, removes livelists, adjusts bookmarks); to be specified in a later revision before any writer promotes. | answered in revision 5: promotion §6.16, filesystem and volume rename (including moves) §6.18, snapshot rename (single and recursive) §6.19. No deadlist operation was needed (S19 unchanged). Follow-up points: Q16–Q21 |
| Q10 | §6.14: rollback of a clone that has no snapshots of its own goes to the origin O, a snapshot of another directory (possible only through the programmatic interface). The reference writer then recomputes O.unique from the rolled-back head's empty deadlist, setting it to 0, which contradicts the snapshot-unique identity (S19 §6) when O.next is in O's own directory. This spec leaves O.unique unchanged. Confirm on a golden pool; a writer may simply refuse such a rollback. | open |
| Q11 | §6.13: the reference writer processes `free_bpobj` (and the bptree) in pass 1 of every txg after the administrative changes, so blocks queued by a destroy in txg t can be freed in t. S16 5.5.1 case 3 and 5.5.4 say "a later txg"; they should read "the same or a later txg" (S16 not edited by this revision). Either is valid on disk. | open (S16) |
| Q12 | §6.14.3: confirm on a golden pool the reference rollback's side effects (empty next-clones ZAP on S and empty clones ZAP on S's directory when they did not exist, history records of the temporary clone), and that readers and checkers accept empty next-clones and clones ZAPs. | open |
| Q13 | §6.10.3: at pool version ≥ 27 a snapshot keeps the head's intent-log header; the log blocks it names are freed later by the head without any change to the snapshot. Confirm with S17 that readers and checkers ignore a snapshot's log header and do not count those blocks as allocated. | open (S17) |
| Q14 | §6.12.4: the reference writer destroys the snapshots of one request in separate txgs. Confirm that applying several destroys in sequence within one txg gives the same records (believed so: each step leaves a state satisfying every invariant). | open |
| Q15 | §6.17 examples are derived from the rules, not read from golden pools (no stock ZFS was available when revision 4 was written). Confirm them on golden pools, including the next-clones replacement of §6.10.5 and the refreservation change of §6.10.6. | open |
| Q16 | §6.16.5: when promotion moves a version-2 bookmark record from H to K, the reference writer adds 1 to the `bookmark_v2` refcount and does not subtract 1 for the removal, so the refcount ends above the number of version-2 records (and the feature cannot become inactive again). This spec has a writer leave the refcount unchanged and checkers accept refcount ≥ count. Confirm on a golden pool. | open |
| Q17 | §6.16.5: with `bookmark_written`, a deadlist key kept for a bookmark that promotion moves to K may remain in dl(H) and in deadlists derived from it. S19 §6 says every key other than K_chain is the creation txg of a bookmark "with flags bit 0"; it should read "of a bookmark of that head or of a head sharing that history". S19 is not edited by this revision. | open (S19) |
| Q18 | §6.18.1: the reference writer checks the 255-byte limit for directories and snapshots of the renamed subtree but not for bookmarks, so a rename can leave a bookmark whose full name `fs#b` exceeds 255 bytes. A writer should refuse such a rename (ENAMETOOLONG); readers must not fail on such a name. Confirm the reader behaviour of current tools. | open |
| Q19 | §6.16.8: promotion sets `snapshots_changed` on the origin directory D (snapshots removed) but the reference writer does not set it on E (snapshots added). A writer may set it on E too; confirm no reader depends on either. | open |
| Q20 | §6.16.9, §6.18.5, §6.19.5 are derived from the rules, not read from golden pools. Confirm them, in particular O.unique, both directories' breakdown[0] and [1] after a promotion, the clones/next-clones ZAP changes, and the round trip of §6.16.10. | open |
| Q21 | §6.16.7: the `head_errlog` move uses `birth` < o (strictly), so error entries for blocks born in txg o stay with H although O (which holds them) now belongs to E. Confirm with S08 3.7.2 whether checkers should treat that as acceptable. | open (S08) |

## 10. Revision history

| Revision | Date | Change |
|---:|---|---|
| 1 | — | initial draft (record layouts and reading rules) |
| 2 | 2026-12-01 | scope note on write rules; new 6.5: pool creation; new 6.6: creating a filesystem or volume; new 6.7: volume object set at creation; new 6.8: extending DSL objects and activating per-dataset features; new 6.9: accounting when blocks are born and freed (equations in S16); write invariants added to 7; Q1 note, Q3 partly answered, Q5–Q8 added |
| 3 | 2026-12-01 | §6.5: `$ORIGIN` head deadlist entry key is 0, not 1; a dataset created from `$ORIGIN@$ORIGIN` gets one empty entry with key 0, not an empty deadlist (S19 §5.3); notes on own vs shared empty bpobj; §6.6 step 3 states the new dataset's deadlist; Q5 updated |
| 4 | 2026-12-01 | new 6.10: snapshot creation (record by record, preconditions, order in the txg, several snapshots per txg, volumes, history, feature effects); new 6.11: head writes after a snapshot; new 6.12: snapshot destroy (preconditions, deferred destroy, record changes, freeing S's objects, user holds, features); new 6.13: `free_bpobj` processing; new 6.14: rollback (normative result, reference method, features); new 6.15: clone creation (flags, intent-log reset, accounting, features); 6.16: promotion left open; 6.17: worked examples; 6.9 last note updated; revision-4 write invariants; Q3 updated; Q9–Q15 added |
| 5 | 2026-12-01 | 6.16: clone promotion specified (notation, preconditions, moved space and new usedbysnapshots/unique formulas, record changes, bookmarks, space, history, error logs, encryption, features, worked example, checks); new 6.18: renaming or moving a filesystem or volume (preconditions, child maps, parent, accounting with reservations, limit counts, history, volumes, example, checks); new 6.19: single and recursive snapshot rename (all-or-nothing rule, `snapshots_changed`, history, example, checks); 6.9 note updated; revision-5 write invariants; Q3 and Q9 answered; Q16–Q21 added |
