# Datasets

## On-disk model (fixed by the format, spec S18–S20)

- **DSL directories** form the name tree. Each directory has:
  - a head dataset;
  - a ZAP of child directories;
  - a properties ZAP;
  - space accounting (used, compressed, uncompressed, quota, reservation,
    children's usage by category);
  - optional limits (filesystem/snapshot counts) and a crypto key reference.
- **DSL datasets** are the head of a directory, a snapshot, or (by flag) a
  bookmark target. Each dataset has:
  - the object-set block pointer, previous snapshot and txg;
  - a deadlist, and a unique byte count;
  - a snapshot-names ZAP (on heads);
  - user holds, and next-clones.
  - Extensible datasets add a ZAP for extra fields (feature refcounts per
    dataset, redaction, ...).
- **Deadlists:** each dataset's list of blocks it freed that were born in
  earlier snapshots, bucketed by the snapshot they were born after.
- **Livelists:** per clone, the blocks allocated and freed since branching.
  They make destroying a clone cheap.
- **Bookmarks:** a name → (GUID, txg, creation time, optional written and
  redaction data) ZAP on the head dataset.

## Classes

| Class | Responsibility |
|---|---|
| `DatasetTree` | name resolution, child iteration, rename, locks per directory |
| `DslDir` | directory state: props, space, limits, children |
| `Dataset` | head or snapshot: object set, deadlist, holds, clones, feature refs |
| `PropertyStore` | typed property table, inheritance, received vs local values, validation |
| `SpaceAccounting` | used/referenced/written/logical computations and quota/reservation checks |
| `KeyStore` | loaded wrapping keys, unwrapped dataset keys, key inheritance |

All structural changes run as sync tasks (see [txg.md](txg.md#sync-tasks)).

## Snapshots

- **Create:** a sync task, atomic across all requested names. It:
  1. freezes the head's current object set as the snapshot (the snapshot
     takes the head's block pointer);
  2. gives the head a new empty deadlist;
  3. links the snapshot into the chain and the names ZAP.
- **Reading a snapshot** opens its object set read-only.
- **Space:**
  - a snapshot's *unique* bytes are blocks born after the previous snapshot
    and freed before the next one;
  - *written* is the bytes born since a given snapshot.

  Both come from deadlists and birth txgs, never from walking blocks.

## Clones and promote

- A **clone** is a new head whose first object set is a copy of a snapshot's
  block pointer, and whose origin is that snapshot. The origin gets a
  next-clones entry.
- A **livelist** tracks the clone's own allocations and frees, so destroying
  the clone only frees its live blocks.
- **Promote** moves the origin's earlier snapshots to the clone, swapping
  origin relationships and moving deadlist entries and space accounting.
  It is checked against name conflicts first.

## Rollback

Rollback makes the head's object set a fresh copy of the latest snapshot.
Blocks born after the snapshot are freed directly. Rolling back past later
snapshots requires destroying them first (an explicit flag).

## Destroy

- **Snapshot:**
  1. merge its deadlist into the next dataset's;
  2. free blocks born after the previous snapshot that are dead in the next
     dataset (spec S19 rules);
  3. update unique bytes of neighbours.

  Deferred destroy marks a snapshot for destruction once its holds and
  clones are gone.
- **Head:** if the pool has background destroy, the object-set root goes into
  the persistent destroy tree. Its blocks are freed over many txgs, and space
  shows up gradually. Otherwise everything is freed in one txg.
- **Clone:** uses the livelist when present.
- **Recursive destroy** walks children depth-first in one or several sync tasks.

## Properties

- **Native properties** are typed (number, string, index), with their on-disk
  names and encodings (spec S20).
- **User properties** (`module:name`) are strings.
- **Inheritance:** the value comes from local, then received, then the
  nearest ancestor, then the default. `get` reports the source.
- **Validation** at set time: type, range, read-only, applies-to-type, feature
  needed (setting a new checksum may activate a per-dataset feature), and
  conflicts (e.g. `volsize` against `refreservation`).
- Filesystem properties (`recordsize`, `atime`, `casesensitivity`, `aclmode`, …) are
  used by the filesystem layer ([filesystem.md](filesystem.md)).

### Volume-relevant properties

`volsize`, `volblocksize`, `compression`, `checksum`, `copies`, `dedup`,
`sync`, `logbias`, `primarycache`, `secondarycache`, `refreservation`,
`reservation`, `refquota`, `quota`, `encryption`, `keyformat`, `keylocation`
(stored only), `redundant_metadata`, `special_small_blocks`, `readonly`,
`volmode` (stored only).

## Space accounting and quotas

- Every block birth or free updates the dataset's and directory's counters
  for the txg. Directory totals roll up to ancestors at sync.
- **Quotas and reservations** are checked when a transaction is assigned,
  against worst-case estimates from the holds. Exact values are applied at sync.
- **Thick volumes:** `refreservation` = volume size plus metadata overhead,
  computed by the format's rule.
- **Thin volumes:** no reservation.

## Encryption (spec S28)

- **Encryption roots** own a wrapping key: a passphrase through PBKDF2, or a
  raw/hex key. Each encrypted dataset has a master key wrapped by its
  encryption root's wrapping key, stored in a DSL crypto key object.
- **Per-block keys** are derived from the master key and a per-block salt
  rotated by write count (HKDF). Data uses AES-CCM or AES-GCM with an IV and
  MAC stored in the block pointer.
- **Metadata:**
  - dnode blocks are encrypted except for the parts needed for traversal;
  - object-set roots carry a MAC (portable and local) for authentication.
- **Key load/unload** is per encryption root. Datasets with unloaded keys can
  still be scrubbed, sent raw, and destroyed, but not read.
- **Raw send/receive** moves encrypted blocks as they are on disk (see
  [replication.md](replication.md)).

## Filesystem datasets

Filesystem datasets are fully supported from M7. Their contents (files,
directories, attributes, ACLs) are implemented by the filesystem layer
([filesystem.md](filesystem.md)). The dataset layer treats both kinds of
dataset alike: snapshots, clones, send/receive, quotas and destroy work the
same way.
