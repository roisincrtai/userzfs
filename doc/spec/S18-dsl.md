# S18 — DSL directories and datasets

| | |
|---|---|
| Revision | 3 |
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
- Snapshot creation, snapshot destroy and clone promotion move space between
  records in other ways; they are specified in a later revision (Q3, S19).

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

## 8. Examples

To be filled from golden reference pools.

## 9. Open questions

| # | Question | Status |
|---|---|---|
| Q1 | Is the root block pointer of `$ORIGIN@$ORIGIN` a hole in pools created by current software, or does it reference an empty object set? Readers must accept both; confirm on a golden pool. (Revision 2: the reference writer's creation sequence, §6.5, creates no object set for `$ORIGIN`, so a hole is expected.) | open |
| Q2 | `fsid GUID`: confirm that the stored value always fits in 56 bits on golden pools (writers generate it so; readers do not depend on it). | open |
| Q3 | Write rules (space accounting deltas, snapshot and clone creation order, promote, destroy) are deferred to revision 2 for M6. | partly answered in revision 2 (pool creation, filesystem and volume creation, feature activation, block accounting: §6.5–§6.9, S16 §5.9); snapshot and clone creation, rename, promote, rollback, destroy still open (M6) |
| Q4 | Delegated-permission "who" key format and permission names: to be specified in S20. | open (S20) |
| Q5 | §6.5: confirm on a golden pool the full DSL contents after pool creation: the children count of `$ORIGIN@$ORIGIN` (2), its next-clones and the `$ORIGIN` clones ZAP holding the root dataset, the `$ORIGIN` head's single deadlist key 0, and the root dataset's single key-0 deadlist entry (revision 3 corrected key 1 and the empty root-dataset deadlist stated in revision 2; S19 Q1). | open |
| Q6 | §6.5 notes: whether pools created by current tools have any extended DSL object, or `userobj_accounting`/`project_quota` entries on the root dataset, right after creation depends on when the creating software enables features and when it runs the accounting upgrade. Record what golden pools show; readers accept every combination. | open |
| Q7 | The root dataset never has flag bit 16 set by the reference writer, even for a case-insensitive root filesystem; snapshot lookups in it are then case-sensitive. Confirm on a golden pool created with `casesensitivity=insensitive`. | open |
| Q8 | §6.6 step 7: properties given at creation are set in a later txg by the reference writer. A writer may set them in the creation txg; confirm that no reader depends on either. | open |

## 10. Revision history

| Revision | Date | Change |
|---:|---|---|
| 1 | — | initial draft (record layouts and reading rules) |
| 2 | 2026-12-01 | scope note on write rules; new 6.5: pool creation; new 6.6: creating a filesystem or volume; new 6.7: volume object set at creation; new 6.8: extending DSL objects and activating per-dataset features; new 6.9: accounting when blocks are born and freed (equations in S16); write invariants added to 7; Q1 note, Q3 partly answered, Q5–Q8 added |
| 3 | 2026-12-01 | §6.5: `$ORIGIN` head deadlist entry key is 0, not 1; a dataset created from `$ORIGIN@$ORIGIN` gets one empty entry with key 0, not an empty deadlist (S19 §5.3); notes on own vs shared empty bpobj; §6.6 step 3 states the new dataset's deadlist; Q5 updated |
