# S18 — DSL directories and datasets

| | |
|---|---|
| Revision | 1 |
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

Not covered here:

- object-set contents (S09), filesystems (S33 and later), volumes (S12);
- block pointers (S07); ZAP encoding (S11); dnodes and bonus buffers (S10);
- deadlists and livelists (S19); property names, types and defaults (S20);
- encryption keys and parameters (S28); send/receive and redaction (S24).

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

## 8. Examples

To be filled from golden reference pools.

## 9. Open questions

| # | Question | Status |
|---|---|---|
| Q1 | Is the root block pointer of `$ORIGIN@$ORIGIN` a hole in pools created by current software, or does it reference an empty object set? Readers must accept both; confirm on a golden pool. | open |
| Q2 | `fsid GUID`: confirm that the stored value always fits in 56 bits on golden pools (writers generate it so; readers do not depend on it). | open |
| Q3 | Write rules (space accounting deltas, snapshot and clone creation order, promote, destroy) are deferred to revision 2 for M6. | open (M6) |
| Q4 | Delegated-permission "who" key format and permission names: to be specified in S20. | open (S20) |
