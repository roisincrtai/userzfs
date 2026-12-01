# S03 — Versions and features

| | |
|---|---|
| Revision | 3 |
| Status | draft |
| Needed by | M0 |

## 1. Scope

This document covers pool version numbers, the feature-flag mechanism (the
objects that record features, their states, activation, and the import
checks), the list of known features, compatibility files, and what a writer
must do on a pool where features are enabled or active without using them
itself (section 10). What each feature changes on disk is in the documents
that use it.

## 2. Pool versions

The pool version is an unsigned 64-bit number. It is stored in:

- the label configuration nvlist, key `version` (S05);
- the MOS configuration nvlist, key `version` (S08);
- the uberblock, field `version` (S06).

| Version | Meaning |
|---|---|
| 1–28 | legacy numbered versions; each number adds format capabilities (table below) |
| 5000 | feature flags: the format is the version-28 format plus the active features |

There are no versions between 29 and 4999. Version 5000 is the only one that
uses feature flags, and it is the version libuserzfs creates.

Capabilities by legacy version (cumulative). Version 28 contains them all:

| Version | Adds |
|---:|---|
| 1 | initial format |
| 2 | ditto blocks (multiple DVAs for metadata) |
| 3 | hot spares, raidz2, used-space accounting in block-pointer objects, raidz deflate accounting, dnode byte accounting |
| 4 | pool history |
| 5 | gzip compression |
| 6 | boot filesystem property |
| 7 | separate log devices |
| 8 | delegated permissions |
| 9 | file identifier tables (filesystems), refreservation, refquota, accurate unique space |
| 10 | cache devices |
| 11 | next-clones lists, `$ORIGIN` snapshot, DSL-based scrub |
| 12 | snapshot properties |
| 13 | used-space breakdown |
| 14 | ACL passthrough-x (filesystems) |
| 15 | user/group space accounting (filesystems) |
| 16 | (property used by another system; no format change) |
| 17 | raidz3 |
| 18 | user holds |
| 19 | log device removal (hole vdevs) |
| 20 | zle compression |
| 21 | dedup |
| 22 | received properties |
| 23 | slim intent log |
| 24 | system attributes (filesystems) |
| 25 | improved scrub/resilver state (scan object) |
| 26 | directory clones, deadlists |
| 27 | fast snapshots |
| 28 | multiple replacing vdevs |

## 3. Feature identifiers

Each feature has:

- a **GUID**: the on-disk identifier, a string of the form
  `<reverse-dns>:<short-name>`. The rules:
  - exactly one colon;
  - before the colon: `a`–`z`, `0`–`9`, `.`, `-`;
  - after the colon: `a`–`z`, `0`–`9`, `_`;
- a **short name**: the user-facing name (`lz4_compress`). It is not stored on
  disk except inside compatibility files and pool property names
  (`feature@<short name>`);
- **flags** (section 6) and **dependencies** (other features);
- a **type**: boolean, or array of uint64 (per-dataset value).

## 4. Feature objects in the MOS

When the pool is created at version 5000, three ZAP objects are linked from
the MOS object directory (S08):

| Directory entry | ZAP contents |
|---|---|
| `features_for_read` | GUID → refcount (one uint64), for features that are **not** read-only compatible |
| `features_for_write` | GUID → refcount (one uint64), for **read-only-compatible** features |
| `feature_descriptions` | GUID → description string (one-byte integers, NUL-terminated). Free text for humans; libuserzfs writes its own wording. |

When the feature `enabled_txg` is enabled, a fourth object is linked:

| Directory entry | ZAP contents |
|---|---|
| `feature_enabled_txg` | GUID → txg (one uint64) in which the feature was enabled. Covers `enabled_txg` itself and every feature enabled after it. |

All four have the generic metadata-ZAP object type (S08).

Each feature has an entry in exactly one of the first two objects: chosen by
whether it is read-only compatible.

`feature_enabled_txg` details:

- Enabling `enabled_txg` itself records its own enabling txg and sets its
  refcount to 1; it is active from then on. Its refcount always equals the
  number of entries in `feature_enabled_txg`. Entries are never removed.
- Features enabled before `enabled_txg` have no entry. When the reference
  tool creates a pool with all features, it enables them in a fixed order
  that begins `async_destroy`, `empty_bpobj`, `lz4_compress`,
  `multi_vdev_crash_dump`, `spacemap_histogram`, `enabled_txg`, so the first
  five normally have no entry (Q3). A feature that depends on `enabled_txg` (`hole_birth`) always has one.
- A reader must accept a missing entry for any feature that does not depend
  on `enabled_txg`.

## 5. Feature states

| State | Representation |
|---|---|
| disabled | no entry for the GUID in its ZAP |
| enabled | entry present, refcount = 0 |
| active | entry present, refcount > 0 |

### 5.1 Enabling a feature (in a sync task)

1. If the GUID already has an entry, nothing happens.
2. Enable every dependency first (recursively).
3. Add the description entry.
4. Add the refcount entry: 1 if the feature activates on enable, else 0.
5. If `enabled_txg` is enabled: create `feature_enabled_txg` if needed,
   increment the refcount of `enabled_txg` by one, and record the current txg
   for this GUID.
6. If the feature is MOS-flagged and its refcount is now > 0: record it in
   the label (5.3).

Enabling `head_errlog` also converts the existing error log to the per-dataset
form (S22).

### 5.2 Activation and deactivation

- Each use of a feature increments its refcount, and each end of use
  decrements it. Both happen in syncing context.
- What counts as a "use" is defined per feature in the document that specifies
  it. For per-dataset features, each dataset using the feature counts once.
- Features that activate on enable start at 1 and are never decremented.
  They stay active for the life of the pool.

### 5.3 MOS features in the label

The label configuration nvlist (S05) contains an nvlist `features_for_read`.
Its pairs are BOOLEAN entries named by the GUIDs of every **MOS-flagged**
feature whose refcount is > 0.

- A writer adds the GUID when the refcount becomes > 0 and removes it when
  the refcount returns to 0. Either change rewrites the labels.
- The nvlist must be present in pool labels at version 5000, even when empty.

### 5.4 Per-dataset features

When a per-dataset feature becomes in use by a dataset:

- the pool refcount is incremented;
- the dataset object is given a ZAP (it becomes "zapified", S18), with an
  entry named by the GUID:
  - boolean features: one uint64 with value 0;
  - uint64-array features: the array value (`redacted_datasets`: the list of
    redaction snapshot GUIDs, S24).

The entry is removed, and the pool refcount decremented, when the dataset
stops using the feature. That happens when the dataset is destroyed, or as
the feature's document defines.

## 6. Feature flags

| Flag | Meaning |
|---|---|
| read-only compatible | An implementation that does not support the feature may still import the pool read-only while it is active. Stored in `features_for_write`. |
| MOS | The feature changes how the MOS (and the feature list itself) must be read. Active MOS features are listed in the label (5.3). |
| activate on enable | Refcount starts at 1 when enabled and never drops. |
| per dataset | Usage is also tracked on each dataset (5.4). |
| no upgrade | Not enabled by "enable all features" (upgrade). It is enabled only when named explicitly or by a compatibility file. |

## 7. Import checks

A reader opening a version-5000 pool:

1. **From the label:** every GUID in the label's `features_for_read` must be
   supported, or the pool cannot be opened at all (the MOS cannot be read
   safely).
2. **From the MOS:** in `features_for_read`, every GUID with refcount > 0
   must be supported, otherwise the pool cannot be imported.
3. **For read-write import:** in `features_for_write`, every GUID with
   refcount > 0 must also be supported. Otherwise only a read-only import is
   possible.
4. Enabled but inactive features (refcount 0) never block import, whether
   supported or not.

**Order of the checks.** Check 1 is made on the label configuration chosen
with the uberblock (S06 5.5 step 6), **before any block of the MOS is read**:
an unsupported GUID there means the MOS cannot be read safely, so the pool is
refused at that point. Checks 2 and 3 can only be made after the MOS is open.
Check 2 is an additional check, not a replacement for check 1: the two lists
can differ (the label lists only MOS-flagged features).

**What "supported" means for a reader.** A reader supports a feature when it
reads correctly every on-disk structure the feature changes, within the data
that reader reads. A reader that reads only part of a pool (for example only
volumes) needs to implement only the features that change that part; S12 5.7
lists them for volumes. A feature whose structures the reader never reads
counts as supported by it.

A writer must not activate a feature it does not support, and must never
change the refcount of an unknown GUID.

**Read-write import.** Steps 2 and 3 above decide whether a pool can be
opened read-write by software that knows the features. Whether a given writer
may open it read-write is decided by the rule of 10.1: every **active**
feature, in either ZAP, must be supported *as a writer*. Enabled features
with refcount 0 never block a read-write import.

## 8. Known features

The flag letters are: **R** = read-only compatible, **M** = MOS,
**A** = activate on enable, **D** = per dataset, **N** = no upgrade.

| Short name | GUID | Flags | Type | Depends on |
|---|---|---|---|---|
| async_destroy | com.delphix:async_destroy | R | boolean | — |
| empty_bpobj | com.delphix:empty_bpobj | R | boolean | — |
| lz4_compress | org.illumos:lz4_compress | A | boolean | — |
| multi_vdev_crash_dump | com.joyent:multi_vdev_crash_dump | — | boolean | — |
| spacemap_histogram | com.delphix:spacemap_histogram | R | boolean | — |
| enabled_txg | com.delphix:enabled_txg | R | boolean | — |
| hole_birth | com.delphix:hole_birth | M A | boolean | enabled_txg |
| zpool_checkpoint | com.delphix:zpool_checkpoint | R | boolean | — |
| spacemap_v2 | com.delphix:spacemap_v2 | R A | boolean | — |
| extensible_dataset | com.delphix:extensible_dataset | — | boolean | — |
| bookmarks | com.delphix:bookmarks | R | boolean | extensible_dataset |
| filesystem_limits | com.joyent:filesystem_limits | R | boolean | extensible_dataset |
| embedded_data | com.delphix:embedded_data | M A | boolean | — |
| livelist | com.delphix:livelist | R | boolean | extensible_dataset |
| log_spacemap | com.delphix:log_spacemap | R | boolean | spacemap_v2 |
| large_blocks | org.open-zfs:large_blocks | D | boolean | extensible_dataset |
| large_dnode | org.zfsonlinux:large_dnode | D | boolean | extensible_dataset |
| sha512 | org.illumos:sha512 | D | boolean | extensible_dataset |
| skein | org.illumos:skein | D | boolean | extensible_dataset |
| edonr | org.illumos:edonr | D | boolean | extensible_dataset |
| redaction_bookmarks | com.delphix:redaction_bookmarks | — | boolean | bookmark_v2, extensible_dataset, bookmarks |
| redacted_datasets | com.delphix:redacted_datasets | D | uint64 array | extensible_dataset |
| bookmark_written | com.delphix:bookmark_written | — | boolean | bookmark_v2, extensible_dataset, bookmarks |
| device_removal | com.delphix:device_removal | M | boolean | — |
| obsolete_counts | com.delphix:obsolete_counts | R | boolean | extensible_dataset, device_removal |
| userobj_accounting | org.zfsonlinux:userobj_accounting | R D | boolean | extensible_dataset |
| bookmark_v2 | com.datto:bookmark_v2 | — | boolean | extensible_dataset, bookmarks |
| encryption | com.datto:encryption | D | boolean | extensible_dataset, bookmark_v2 |
| project_quota | org.zfsonlinux:project_quota | R D | boolean | extensible_dataset |
| allocation_classes | org.zfsonlinux:allocation_classes | R | boolean | — |
| resilver_defer | com.datto:resilver_defer | R | boolean | — |
| device_rebuild | org.openzfs:device_rebuild | R | boolean | — |
| zstd_compress | org.freebsd:zstd_compress | D | boolean | extensible_dataset |
| draid | org.openzfs:draid | M | boolean | — |
| draid_failure_domains | com.seagate:draid_failure_domains | M | boolean | draid |
| zilsaxattr | org.openzfs:zilsaxattr | R D | boolean | extensible_dataset |
| head_errlog | com.delphix:head_errlog | A | boolean | — |
| blake3 | org.openzfs:blake3 | D | boolean | extensible_dataset |
| block_cloning | com.fudosecurity:block_cloning | R | boolean | — |
| block_cloning_endian | com.truenas:block_cloning_endian | R | boolean | — |
| vdev_zaps_v2 | com.klarasystems:vdev_zaps_v2 | M | boolean | — |
| redaction_list_spill | com.delphix:redaction_list_spill | — | boolean | redaction_bookmarks |
| raidz_expansion | org.openzfs:raidz_expansion | M | boolean | — |
| fast_dedup | com.klarasystems:fast_dedup | R | boolean | — |
| longname | org.zfsonlinux:longname | D | boolean | extensible_dataset |
| large_microzap | com.klarasystems:large_microzap | R D | boolean | extensible_dataset, large_blocks |
| dynamic_gang_header | com.klarasystems:dynamic_gang_header | M N | boolean | — |
| physical_rewrite | com.truenas:physical_rewrite | R D | boolean | extensible_dataset |
| anyraid | com.klarasystems:anyraid | M | boolean | — |

Some flags have consequences elsewhere:

- `hole_birth` is meaningful only for blocks born after it was enabled. Its
  enabled txg (from `feature_enabled_txg`) is used by send (S24) to decide
  whether hole births can be trusted.
- `dynamic_gang_header` is enabled only at pool creation, when requested or
  listed in a compatibility file.

## 9. Compatibility files

A compatibility file limits which features may be enabled on a pool. The pool
property `compatibility` names one or more files (S20).

- **Property value:** a comma-separated list of file names. The special
  values are:
  - unset, empty, or `off`: no restriction;
  - `legacy`: no features may be enabled.
- **Lookup:** a name is looked up first in the system configuration
  directory (`<sysconfdir>/zfs/compatibility.d/`), then in the package data
  directory (`<datadir>/zfs/compatibility.d/`). libuserzfs uses its own two
  directories, in the same order.
- **File format:**
  - plain text, at most 16384 bytes, ending with a newline;
  - `#` starts a comment that runs to the end of the line;
  - tokens are feature short names separated by commas, spaces, tabs or newlines;
  - unknown tokens are reported. In a system-directory file they make the
    file invalid; in a data-directory file they are warnings.
- **Several files:** the allowed set is the **intersection** of the files' sets.
- **Effect:**
  - at pool creation, only allowed features are enabled;
  - an "enable all" upgrade enables only allowed features;
  - enabling a feature outside the set needs an explicit override.

## 10. Writer obligations

This section states what a writer must do on a pool whose features it does
not itself use further. It assumes the writer otherwise follows the
documents of a pool without features (version 5000 with no feature entry):
space maps without histograms and with one-word entries, no log space maps,
holes without birth, no embedded blocks, deadlist entries with their own
empty bpobjs, synchronous destroy.

### 10.1 Terms and the read-write rule

- **Enabled, not active**: entry present, refcount 0. **Active**: entry
  present, refcount greater than 0 (section 5).
- A writer **supports a feature as a writer** when it keeps every rule of
  the "Active" column of 10.3 (and the note it points to) for every structure
  it modifies, and reads every structure of the feature that it must read in
  order to modify the pool safely (for example, the log space maps before it
  allocates anything).
- **Read-write rule.** A writer may open a pool read-write only when every
  feature with refcount > 0, in `features_for_read` and in
  `features_for_write`, is supported by it as a writer. A feature with
  refcount 0 never prevents a read-write open; the writer then only has to
  keep the "Enabled, not active" column, which for most features is
  "nothing".
- **Using a feature.** A writer that starts to use a feature that is enabled
  but not active activates it as that feature's document defines, in the txg
  of the first use (5.2, 5.4). It never uses a feature that is not
  enabled, and never enables one implicitly.

Obligations that hold for every pool with features:

1. The feature ZAPs and their entries are kept unchanged, except for refcount
   changes the writer makes by the rules below. Description entries of
   features the writer does not know are kept as they are.
2. The refcount of a feature is changed only by a rule below, never for a
   GUID the writer does not know.
3. Every label the writer writes carries the nvlist `features_for_read`
   (5.3) listing, at the txg of that label, every MOS-flagged feature whose
   refcount is > 0. The list is derived from the MOS refcounts, not copied
   from an older label. On a pool made by the default creation of 10.2 the
   list is `com.delphix:hole_birth`, `com.delphix:embedded_data`,
   `com.klarasystems:vdev_zaps_v2`.
4. A writer that enables a feature follows 5.1, including the
   `feature_enabled_txg` entry and the `enabled_txg` refcount.

### 10.2 Features enabled by a default pool creation

`zpool create` of OpenZFS 2.2 without `-d`, `-o compatibility` or feature
properties enables the 39 features below (the set listed in the reference
compatibility file `openzfs-2.2`). None of them has the "no upgrade" flag.

Columns: **ZAP** = which feature ZAP holds the entry (`read` =
`features_for_read`, not read-only compatible; `write` =
`features_for_write`, read-only compatible); **M** = MOS-flagged; **D** =
per dataset; **State** = state on a pool just created with default options
(one filesystem, the root, mounted once) and exported. "Normally active"
entries depend on events after creation (Q2).

| # | Feature | ZAP | M | D | State after create and export |
|---:|---|---|:-:|:-:|---|
| 1 | async_destroy | write | | | enabled |
| 2 | empty_bpobj | write | | | enabled (becomes active when a filesystem or volume is created later by the reference software, S19 5.3) |
| 3 | lz4_compress | read | | | active (activate on enable) |
| 4 | multi_vdev_crash_dump | read | | | enabled (never activated by OpenZFS on Linux or FreeBSD) |
| 5 | spacemap_histogram | write | | | active: refcount = number of space map objects with a full header (every space map object created after the features were enabled in the creation txg: metaslab and log space maps) |
| 6 | enabled_txg | write | | | active: refcount = number of features enabled at or after it (normally 34, Q3) |
| 7 | hole_birth | read | ✓ | | active (activate on enable) |
| 8 | zpool_checkpoint | write | | | enabled |
| 9 | spacemap_v2 | write | | | active (activate on enable) |
| 10 | extensible_dataset | read | | | normally active: the root dataset is extended when it receives the per-dataset entries of rows 23 and 26 |
| 11 | bookmarks | write | | | enabled |
| 12 | filesystem_limits | write | | | enabled |
| 13 | embedded_data | read | ✓ | | active (activate on enable) |
| 14 | livelist | write | | | enabled |
| 15 | log_spacemap | write | | | active: activated in the creation txg by the first metaslab change |
| 16 | large_blocks | read | | ✓ | enabled |
| 17 | large_dnode | read | | ✓ | enabled |
| 18 | sha512 | read | | ✓ | enabled |
| 19 | skein | read | | ✓ | enabled |
| 20 | edonr | read | | ✓ | enabled |
| 21 | redaction_bookmarks | read | | | enabled |
| 22 | redacted_datasets | read | | ✓ | enabled |
| 23 | bookmark_written | read | | | enabled |
| 24 | device_removal | read | ✓ | | enabled |
| 25 | obsolete_counts | write | | | enabled |
| 26 | userobj_accounting | write | | ✓ | normally active on the root dataset (object accounting upgrade when it is first mounted) |
| 27 | bookmark_v2 | read | | | enabled |
| 28 | encryption | read | | ✓ | enabled |
| 29 | project_quota | write | | ✓ | normally active on the root dataset (as row 26) |
| 30 | allocation_classes | write | | | enabled (active if the pool was created with special or dedup vdevs) |
| 31 | resilver_defer | write | | | enabled |
| 32 | device_rebuild | write | | | enabled |
| 33 | zstd_compress | read | | ✓ | enabled |
| 34 | draid | read | ✓ | | enabled (active if the pool was created with dRAID vdevs) |
| 35 | zilsaxattr | write | | ✓ | enabled (active on a filesystem once an intent-log chain has been created for it) |
| 36 | head_errlog | read | | | active (activate on enable) |
| 37 | blake3 | read | | ✓ | enabled |
| 38 | block_cloning | write | | | enabled |
| 39 | vdev_zaps_v2 | read | ✓ | | active: activated in the creation txg, when the root vdev ZAP is created |

Rows are numbered in the order of the table in section 8.

So a freshly created and exported default pool has 12 active features in
the normal case: `lz4_compress`, `spacemap_histogram`, `enabled_txg`,
`hole_birth`, `spacemap_v2`, `extensible_dataset`, `embedded_data`,
`log_spacemap`, `userobj_accounting`, `project_quota`, `head_errlog`,
`vdev_zaps_v2`.

### 10.3 Obligations per feature

"—" means nothing to do. Notes (10.4.x) are part of the rule.

| Feature | Enabled, not active | Active (as found on import) | Deactivation |
|---|---|---|---|
| async_destroy | —. Destroys may stay synchronous (10.4.8). | A bptree exists: either process it (S19 5.10.2) or leave it, its entries and the `$FREE` amounts untouched (10.4.8). | 1 → 0 in the txg in which the bptree becomes empty and is freed (S19 5.10.2). |
| empty_bpobj | —. New deadlist entries may get their own empty bpobjs (10.4.7). | Keep references to the shared empty bpobj consistent whenever a deadlist entry is changed (10.4.7). Volume writes on a head whose previous snapshot is `$ORIGIN` change no deadlist. | When the last reference goes: shared object freed and `empty_bpobj` directory entry removed in the same txg (S16 3.5). |
| lz4_compress | (cannot occur: activate on enable) | — (readers decompress lz4 blocks, S04; a writer may compress new blocks with any algorithm it implements, and the `compression=on` property value does not oblige it to use lz4). | Never. |
| multi_vdev_crash_dump | — | — (not activated by OpenZFS on Linux or FreeBSD; it marks dump volumes on multi-vdev pools in other systems). Leave such a volume unmodified (Q8). | — |
| spacemap_histogram | —. New space maps may have the short header (10.4.3). | Full-header metaslab maps the writer writes get a histogram by the rule of 10.4.3 (exact after allocations); creating a full-header map +1, freeing one −1. | When the last full-header space map is freed (a writer may do it by replacing every full-header map with a short-header one, 10.4.3). |
| enabled_txg | — | — unless the writer enables a feature (5.1). | Never. |
| hole_birth | (cannot occur: activate on enable) | Every hole that replaces a block with non-zero logical birth carries the birth txg; holes created by reading through a hole indirect block inherit its birth (10.4.1). | Never. |
| zpool_checkpoint | — | Frees of blocks born at or before the checkpoint txg go to the checkpoint space map and their space is never reused; the checkpointed uberblock is kept (S14 5, S32). A writer without S32 must not open the pool read-write. | 1 → 0 when the checkpoint is discarded (S32). |
| spacemap_v2 | (cannot occur: activate on enable) | Read two-word entries in existing space maps. One-word entries may still be written in metaslab space maps (10.4.4). | Never. |
| extensible_dataset | — | Read DSL objects of type 196 (S18 3.4); keep their ZAP contents when the bonus (the DSL record) is rewritten; never convert one back. | When the last extended object is freed (S18 3.4). |
| bookmarks | — | On a head with a bookmark ZAP, the bookmark records are kept, and those described in 10.4.10 are updated when blocks are killed. | When the last bookmark ZAP is freed. |
| filesystem_limits | — | Keep `com.joyent:filesystem_count` and `com.joyent:snapshot_count` correct in every directory that has them, when filesystems, volumes or snapshots are created or destroyed (S18 6.6 step 2, S20); a directory created while active gets both entries (S18 6.6). | Never decremented by the reference. |
| embedded_data | (cannot occur: activate on enable) | Read embedded block pointers; free and account them by their rules (10.4.2). New blocks need not be embedded. | Never. |
| livelist | —. Clones made while enabled need not get a livelist (10.4.9). | A clone head with a livelist that the writer modifies: either append its births and kills to the livelist (S19 5.9.2), or remove the livelist first (10.4.9). Bpobjs that hold freed entries have the v3 header. Queued livelists (`com.delphix:deleted_clones`) may be processed or left untouched. | Each livelist removed or fully processed −1; at 0 no livelist exists. |
| log_spacemap | —. The writer may keep writing changes directly to metaslab space maps (10.4.5). | On import: replay all log space maps (S15 4.3) before allocating anything. Then either keep the scheme (S15 4.1–4.4) or leave it in the first txg that records an allocation change (10.4.5). | Never by the reference. A writer may bring the refcount to 0 after leaving the scheme (10.4.5). |
| large_blocks (D) | — | Blocks of a dataset with data block size > 131072 are written at that size; the first such block born in a dataset without the entry activates the feature for it (S18 6.8). | Per dataset: entry removed and −1 when the dataset is destroyed. |
| large_dnode (D) | — | Keep multi-slot dnodes intact when rewriting dnode blocks of such a dataset (S10). Volumes do not use them. | As large_blocks. |
| sha512, skein, edonr, blake3 (D) | — | Verify existing blocks with their algorithm (S02; Skein, Edon-R and BLAKE3 use the pool's checksum salt). New blocks may use any algorithm the writer implements; using one of these four activates it per dataset (S18 6.8). | As large_blocks. |
| redaction_bookmarks | — | Keep redaction lists of bookmarks. | −1 per bookmark with a redaction list destroyed (10.4.10). |
| redacted_datasets (D) | — | A redacted dataset is not modified by a writer without S24 (it contains redacted block pointers, S07). | Per dataset, at destroy. |
| bookmark_written | — | Keep the extra deadlist keys of bookmarks (S19 5.1) and update the freed-space words of bookmarks on block kills (10.4.10). | −1 per bookmark with flags bit 0 destroyed (10.4.10). |
| device_removal | — | An indirect vdev exists: reads through it are remapped and frees of remapped blocks follow S30. A writer without S30 must not open the pool read-write. | Only when a removal is cancelled; a completed removal keeps it active for the life of the pool. |
| obsolete_counts | — | As device_removal (obsolete space maps, S30). | As S30 defines. |
| userobj_accounting (D) | —. Filesystems created while enabled need not get object accounting (10.4.13). | Filesystems that have it complete keep it up to date (S37). A writer that modifies only volumes has nothing to do. | Per dataset, at destroy. |
| bookmark_v2 | —. Bookmarks may be written in the version-1 form. | Keep version-2 records. | −1 when a version-2 bookmark is destroyed individually; not on destroy of its head (10.4.10). |
| encryption (D) | — | Encrypted datasets are not modified by a writer without S28. | Per dataset, at destroy. |
| project_quota (D) | — (10.4.13: object-set root size) | As userobj_accounting; never shrink an object-set root whose extra part is non-zero (10.4.13). | Per dataset, at destroy. |
| allocation_classes | — | — (placement by class is policy; keep the `org.zfsonlinux:allocation_bias` entries). | Never. |
| resilver_defer | — | Keep the `com.datto:resilver_defer` keys in the MOS configuration and leave the refcount (10.4.16). | 1 → 0 when the deferred resilver is started and the keys are cleared (S22). |
| device_rebuild | — | Keep `org.openzfs:vdev_rebuild` entries of top-level vdev ZAPs (10.4.16). | −1 when a rebuild completes or is cancelled (S23). |
| zstd_compress (D) | — | Decompress zstd blocks (S04). New blocks may use any algorithm the writer implements. | Per dataset, at destroy. |
| draid | — | A writer without S29 must not open the pool read-write. | Never. |
| zilsaxattr (D) | — | Only an intent-log writer or replayer of filesystems is concerned (S17). Volumes never get it. | Per dataset, at destroy. |
| head_errlog | (cannot occur: activate on enable) | Never write the classic error-log layout; destroying a head removes its per-dataset error logs (10.4.12). | Never. |
| block_cloning | — | Every free of a block consults the block-reference table: a block with an entry has its count decremented instead of being freed (S26). A writer without S26 must not open the pool read-write. | −1 per top-level vdev table freed when it becomes empty: refcount = number of `com.fudosecurity:brt:vdev:<n>` directory entries. |
| vdev_zaps_v2 | — | Keep `com.klarasystems:vdev_zap_root` in the root vdev of the MOS configuration and that ZAP in `com.delphix:vdev_zap_map` (10.4.11). | Never. |

### 10.4 Notes

#### 10.4.1 hole_birth

- The feature activates when enabled (it is never "enabled, not active").
  Its enabling txg is in `feature_enabled_txg` (it depends on `enabled_txg`).
- **Rule 1 (frees).** While the feature is active, whenever a block pointer
  whose logical birth is non-zero is replaced by a hole — the block is freed,
  or rewritten with contents that are stored as nothing (all zeros with
  compression, S07 4.6) — the hole carries: lsize, type and level of the
  replaced block, logical birth = the txg of the change, every other field 0
  (S07 4.6). This holds at every level, for the block pointers in dnodes
  as well as in indirect blocks, in every object set.
- **Rule 2 (indirect blocks whose children are all holes).** Such an
  indirect block may be stored as a block holding those holes, or replaced
  by a hole. In the second case Rule 1 applies to it (birth = txg of the
  change if its previous logical birth was non-zero); the children's births
  are then no longer recorded, which is allowed because the parent's birth is
  at least as recent.
- **Rule 3 (reading through a hole indirect block).** When a writer creates
  the contents of an indirect block at level n ≥ 1 from a hole whose logical
  birth b is non-zero (because a block below it is being written), every
  child pointer it does not otherwise write is a hole with: lsize = the
  object's data block size if n = 1, else the indirect block size; type = the
  hole's type; level = n − 1; logical birth = b. (A hole with birth 0 gives
  all-zero children.)
- A hole with logical birth 0 may only stand for a range that has never held
  data since the object was allocated, or that was freed before the feature
  became active.
- Why it is mandatory: incremental send streams from a snapshot taken after
  the feature was enabled skip holes with birth 0, treating them as ranges
  that were always holes. A birth-0 hole written over former data would make
  such a stream omit the free, and the receiving copy would keep the old
  data.
- A writer that never frees and never writes compressible all-zero blocks
  over existing data (for example, writes zeros as ordinary data with
  compression off) only needs Rule 3.

#### 10.4.2 embedded_data

- Activates when enabled. Embedded block pointers can occur in any object
  set, the MOS included, at level 0 (S07 4.7).
- When a writer kills an embedded block (overwrite, free, destroy): no DVA,
  so no space is freed and nothing is recorded in space maps; the accounting
  amounts are those of S16 5.9.1 for embedded pointers; embedded blocks are
  not recorded in livelists, but are recorded in deadlists (S16, S19).
- Copying or rewriting an indirect block that contains embedded pointers
  keeps them bit for bit.
- Writing new embedded blocks is optional.

#### 10.4.3 spacemap_histogram

- **Header choice.** A space map object may be created with the short
  header (24-byte bonus) whether or not the feature is enabled. The full
  header (320-byte bonus) may be created only while the feature is enabled.
  The reference writer creates only full headers while it is enabled.
- **Refcount.** Equals the number of space map objects with a full header,
  of every use (S14 2.4). Creating one +1; freeing one (bonus length 320) −1;
  creating or freeing a short-header object changes nothing.
- **Histogram of a full-header metaslab map.** A writer that writes such a
  map in txg t leaves its histogram in one of two states (S14 4.6):
  - exact: recomputed from the metaslab's free segments at the end of t;
  - or, only if the writer has made no allocation in the metaslab since the
    txg in which it last made the histogram exact (or since import, if the
    histogram was written by the reference software): the earlier histogram
    plus one count for each range freed since, each range counted in its own
    bucket without merging adjacent ranges.

  An all-zero histogram is correct only for a metaslab without free space.
  Reason: importing software ranks metaslabs that it has not read by their
  histograms and does not try to allocate in a metaslab whose histogram shows
  no free segment large enough; a histogram that hides free space (all zeros,
  or left unchanged after frees) can make that space unusable to it until the
  metaslab is read for another reason. Over-counting is harmless.
- With a short header the importing software falls back to the `alloc`
  field; short-header metaslab maps in a pool with the feature enabled are
  valid.
- **Deactivation.** A writer may replace a full-header map by a new object
  with a short header (same contents, S14 4.8: metaslab array updated in the
  same txg), −1 each. When none is left the refcount is 0; the feature stays
  enabled.

#### 10.4.4 spacemap_v2

- Activates when enabled; never decremented.
- Readers decode two-word entries wherever they occur (metaslab maps written
  by the reference contain them for long runs or large offsets).
- A writer may use one-word entries only in metaslab space maps, including
  maps that already contain two-word entries, and may condense such a map
  into one-word entries only. Log space maps always use two-word entries
  (S15).

#### 10.4.5 log_spacemap

**Enabled, not active.** The writer may record every change in the
metaslab space maps (S14), exactly as in a pool without the feature. Nothing
needs to be created. (Importing software that writes the pool later
activates the feature in its first txg with a metaslab change.)

**Active, on import.** The index (`com.delphix:log_spacemap_zap`) exists
and metaslabs have non-zero unflushed txgs. A clean export by the reference
software flushes as many metaslabs as it can first, so few log entries then
still apply, but the unflushed txgs and at least the newest log normally
remain (S15 Q2); after a crash any number of entries apply. The writer:

1. reads every log space map and replays it (S15 4.3) before it allocates
   anything; without this it would hand out space that is allocated;
2. then either
   - keeps the scheme: S15 4.1, 4.2 and 4.4 in every txg (two-word entries,
     unflushed txgs, index, cleanup), or
   - **leaves it**, in one txg F that is no later than the first txg in
     which it records any allocation or free, by the procedure below.

**Leaving the scheme (txg F, sync pass 1, before any other space map change
of F).**

1. Every metaslab m with U_m ≠ 0 is flushed (S15 4.2): its unflushed
   allocations and frees are appended to its own space map (debug entries
   txg F, pass 1), or the map is condensed (S14 4.7).
2. Every U_m becomes 0: each top-level vdev's unflushed-txg object either
   has every record rewritten as 0, or is freed and its vdev ZAP entry
   `com.delphix:ms_unflushed_phys_txgs` removed.
3. Every log space map object is freed (S14 4.9 for the
   `spacemap_histogram` refcount) and its index entry removed. The index is
   left empty.
4. Optional full deactivation: the index ZAP is freed, the directory entry
   `com.delphix:log_spacemap_zap` removed and the `log_spacemap` refcount
   set from 1 to 0.
5. From F on, changes are recorded directly in metaslab space maps (S14),
   the changes of F included.

All of 1–4 are in the same txg. Without step 4 the pool is in a valid
active state with an empty index and every U_m = 0: replay (S15 4.3) adds
nothing, and every metaslab's own map is complete. With step 4 the pool is
identical to one where the feature was enabled and never used (Q4).

A metaslab's own map must never receive changes of a txg ≥ U_m while
U_m ≠ 0 (S15 5); so the writer must not record any space map change before
F.

**Frees in late sync passes.** A writer may append frees of sync passes ≥ 2
to `sync_bplist` (S16 5.5.3) whether or not `log_spacemap` is active:
importing software processes `sync_bplist` in pass 1 of its next non-empty
txg in either case.

**Space map block size.** The 128 KiB data block size of metaslab maps in
pools with the feature enabled (S14 2.5) is writer policy, not an obligation.

#### 10.4.6 enabled_txg

Active from the moment it is enabled; refcount = number of entries in
`feature_enabled_txg`. A writer that enables no feature has nothing to do.
A writer that enables a feature while `enabled_txg` is enabled adds the
entry and +1 (5.1 step 5).

#### 10.4.7 empty_bpobj

- **Enabled, not active.** A writer may give every new empty deadlist entry
  (S19 5.2) its own new empty bpobj. Importing software recognises the shared
  empty bpobj only by the object number in the directory entry `empty_bpobj`,
  so own empty bpobjs are ordinary bpobjs to it.
- **Active.** Deadlist entries may reference the shared object (directory
  entry `empty_bpobj`). A writer that changes deadlists:
  - before appending a block to an entry that references the shared object,
    replaces the reference by a new bpobj and decrements the refcount
    (S19 5.4 op 1);
  - decrements the refcount for every reference it removes (entry deleted,
    merged, or deadlist freed; S19 5.4);
  - never appends to, enqueues into or frees the shared object, except that
    it is freed (with its directory entry) in the txg in which the refcount
    reaches 0;
  - may create new references (+1 each) or own empty bpobjs, as it chooses.
- A writer that writes only head datasets whose previous snapshot is
  `$ORIGIN@$ORIGIN` (no snapshots), and destroys nothing, changes no
  deadlist and has nothing to do.

#### 10.4.8 async_destroy

- **Enabled, not active.** The background form (S19 5.10) is a choice, not
  an obligation: nothing on disk records which form was used, and a writer
  may destroy synchronously (S19 5.8) while the feature is enabled. The rule
  of S19 5.7 ("feature enabled → background form") describes the reference
  writer.
- **Active.** A bptree exists (`bptree_obj`). Its blocks are still allocated
  in the space maps and still counted in `$FREE`. A writer may:
  - process it (S19 5.10.2) and deactivate the feature when it is empty; or
  - leave the bptree, its header and the `$FREE` amounts exactly as they
    are. Its blocks are referenced by nothing else (they were unique to the
    destroyed datasets; dedup and cloned blocks are shared only through the
    dedup and block-reference tables, whose counts already include the
    bptree's references), so the writer's own allocations and frees do not
    interact with them. Importing software resumes the processing.
  It must not do anything in between (for example free some blocks without
  updating the entry's resume bookmark and the header).
- The same two choices apply to a non-empty `free_bpobj` (S16) and to queued
  livelists (10.4.9).

#### 10.4.9 livelist

- **Enabled, not active.** A clone created while the feature is enabled may
  be created without a livelist (the reference writer gives one to every
  clone of a snapshot other than `$ORIGIN@$ORIGIN`). A clone without a
  livelist is destroyed by S19 5.8 or 5.10.
- **Active.** Some clone directories have `com.delphix:livelist`. When a
  writer births or kills a non-embedded block with logical birth greater
  than the clone's origin txg in such a clone's head, it must, in that txg,
  either
  - append the alloc and free entries of S19 5.9.2; or
  - **remove the livelist** before or in that txg: free it (S19 5.4 op 7),
    remove the directory entry, refcount −1. Removal is allowed at any time;
    the reference writer itself removes livelists by policy.
  Leaving a livelist that misses births or kills is forbidden: destroying the
  clone through it would free blocks still in use or leak blocks.
- **Bpobj header.** The v3 header (56 bytes, S16 3.1) is needed only by
  bpobjs that hold freed entries (livelist entry bpobjs). Other bpobjs may
  have the v2 header in a pool where `livelist` is active; importing software
  decides by the bonus length. A new livelist entry bpobj created by a writer
  must have the v3 header. (Answers S16 Q6.)
- **Queued livelists** (`com.delphix:deleted_clones`): process (S19 5.9.5)
  or leave untouched, as for the bptree.
- Destroying a clone that has a livelist: either by S19 5.9.4, or by
  removing the livelist first and then using S19 5.8 or 5.10 (the livelist
  only duplicates what traversal of the clone's tree finds).

#### 10.4.10 bookmarks, bookmark_v2, bookmark_written, redaction_bookmarks

Refcounts (S18 3.5):

| Feature | Refcount counts | Decremented when |
|---|---|---|
| bookmarks | bookmark ZAPs (one per head dataset that has bookmarks) | the ZAP is freed: its last bookmark is destroyed, or the head is destroyed |
| bookmark_v2 | bookmark records written in the version-2 (12-word) form | a version-2 bookmark is destroyed by itself. **Not** when its head dataset is destroyed with it, so the refcount may exceed the number of version-2 records (Q6). |
| bookmark_written | bookmarks with flags bit 0 set (words 5–10 valid) | such a bookmark is destroyed, by itself or with its head |
| redaction_bookmarks | bookmarks with a redaction list (word 3 ≠ 0) | such a bookmark is destroyed, by itself or with its head; its redaction list object is freed |

Obligations of a writer on a head dataset H with bookmarks:

- **Block kills.** When a block b is killed in H, then for every bookmark of
  H with flags bit 0 set and creation txg ≥ H's previous-snapshot txg, if
  b's logical birth ≤ the bookmark's creation txg, words 8, 9, 10 of that
  record increase by b's allocated size, physical size and uncompressed size
  (the U, C, X of S16 5.9.1). The records are rewritten in the bookmark ZAP
  in the same txg. This applies to ordinary writes, not only to destroys.
- **Deadlist keys.** With `bookmark_written`, deadlists keep keys at the
  creation txgs of bookmarks with bit 0 set whose snapshot no longer exists
  (S19 5.1); snapshot destroy keeps or removes them as S19 5.4–5.6 state.
- **Creating bookmarks** while the features are enabled: version-1 records
  without bit 0 are always allowed.

#### 10.4.11 vdev_zaps_v2 and per-vdev ZAPs

- `vdev_zaps_v2` activates in the first txg in which the configuration is
  written after it is enabled (for a new pool, the creation txg): the root
  vdev gets a ZAP, its object number is stored as
  `com.klarasystems:vdev_zap_root` in the root vdev of the **MOS**
  configuration (S08) and listed in `com.delphix:vdev_zap_map`. The key is
  not written in labels. The refcount is 1 and never decremented.
- Obligations when active: every MOS configuration the writer writes keeps
  `com.klarasystems:vdev_zap_root` with the same value, and the ZAP stays in
  `com.delphix:vdev_zap_map`. (If the key is lost, importing software creates
  a new root vdev ZAP and the old one is orphaned.)
- Not feature-gated but required on any pool that has per-vdev ZAPs
  (S08 4.4): every MOS configuration the writer writes keeps
  `com.delphix:has_per_vdev_zaps` and the `com.delphix:vdev_zap_top` and
  `com.delphix:vdev_zap_leaf` keys. A MOS configuration without
  `com.delphix:has_per_vdev_zaps` in a pool where `com.delphix:vdev_zap_map`
  exists makes importing software destroy every per-vdev ZAP, which with
  `log_spacemap` active loses the unflushed txgs (S15 2.3) and corrupts the
  pool's free-space records.
- A vdev added by the writer should get its ZAPs (leaf, and top-level for a
  top-level vdev), listed in `com.delphix:vdev_zap_map` (S23). Importing
  software creates missing ones at its next configuration update, so their
  absence is not an error; a top-level vdev without a ZAP cannot hold the
  entries of S13 2.4 and S15 2.3.

#### 10.4.12 head_errlog

- Activates when enabled; the error logs (`errlog_last`, `errlog_scrub`) are
  in the per-dataset layout of S08 3.7.2.
- A writer that records errors uses only that layout.
- When a head dataset is destroyed, its entry in both top-level error ZAPs
  is removed and its per-dataset error ZAP freed (when present).
- Clone promotion moves entries between heads (S08 3.7.2, promotion is not
  specified, S18 Q9).
- A writer that records no errors, destroys nothing and promotes nothing has
  nothing to do.

#### 10.4.13 extensible_dataset, userobj_accounting, project_quota, zilsaxattr

- On a default pool these are normally active only through the root
  dataset: the reference software completes object and project accounting
  of the root filesystem when it is first mounted, which adds the
  per-dataset entries to the root dataset and extends it (S18 6.8).
- A writer that modifies only volumes never writes a filesystem object set
  and has nothing to do for `userobj_accounting`, `project_quota` and
  `zilsaxattr`. It still reads the extended root dataset (object type 196)
  and keeps its ZAP when it rewrites the root dataset's bonus (for example
  for accounting changes that reach it).
- **Object-set root size** (S09 4.2): with `project_quota` enabled the
  reference writes object-set roots in the largest size class (V3).
  Importing software accepts a smaller root and extends it with zeros, so a
  writer may write V2 roots for volumes it creates. A writer must not shrink
  an existing root whose additional part is non-zero (a filesystem with
  project accounting); a volume root's additional part is zero.
- New filesystems created while `userobj_accounting` or `project_quota` is
  enabled may be created without the accounting objects and without the
  object-set flags of S09 3.3; importing software then completes the
  accounting itself. A filesystem whose flags say "complete" must be kept
  complete by any writer that modifies it (S37).
- `zilsaxattr` becomes active on a filesystem when its first intent-log
  chain is created while the feature is enabled; never on volumes. Writers
  and replayers of filesystem intent logs must accept the record type it
  allows (S17).

#### 10.4.14 Per-dataset features of data blocks

`large_blocks`, `large_dnode`, `sha512`, `skein`, `edonr`, `blake3`,
`zstd_compress`, `encryption`, `redacted_datasets`:

- The pool refcount is the number of datasets (heads and snapshots) with the
  entry (5.4); a snapshot or clone created from a dataset copies its
  entries, +1 each (S18 3.4).
- Reader duty: decode what the dataset contains (S02, S04, S10, S12 5.7).
- Writer duty on a dataset with the entry: none beyond reading, except as in
  10.3 for `large_blocks`, `encryption` and `redacted_datasets`.
- A writer writing a block that uses one of these features in a dataset
  without the entry activates it for that dataset (S18 6.8). A writer that
  uses fletcher4, lzjb (or no compression), blocks ≤ 128 KiB and one-slot
  dnodes never activates any of them.

#### 10.4.15 block_cloning

- Refcount = number of top-level vdevs with a block-reference table
  (`com.fudosecurity:brt:vdev:<n>`).
- While active, every free of a block (overwrite, free, destroy, deadlist
  processing) looks up DVA 0's vdev and offset in that vdev's table; if an
  entry exists its count is decremented and the space is not freed (S26).
- OpenZFS 2.2 clones only blocks of files; later versions also clone blocks
  of volumes. A writer cannot know that a block has no entry without reading
  the table, so it needs S26 whenever the feature is active.

#### 10.4.16 Pool-structure features

`zpool_checkpoint`, `device_removal`, `obsolete_counts`, `draid`,
`allocation_classes`, `resilver_defer`, `device_rebuild`,
`multi_vdev_crash_dump`, `filesystem_limits`:

- None is active on a default pool with plain or mirror vdevs, no
  checkpoint, no removal and no limits.
- `resilver_defer`: active while a resilver of some leaf vdev is deferred;
  the leaf vdevs concerned have `com.datto:resilver_defer` in the MOS
  configuration (S05, S08). A writer keeps the keys so that importing
  software starts the resilver. It may not clear them unless it performs the
  resilver (S22).
- `device_rebuild`: active while a sequential rebuild is recorded in a
  top-level vdev ZAP entry `org.openzfs:vdev_rebuild`; keep it.
- `allocation_classes`: keep the bias entries; placing blocks by class is
  policy.
- `filesystem_limits`: see 10.3.

### 10.5 Minimum set for a default pool

#### 10.5.1 Volumes only, no snapshots, no destroys

A writer that opens a pool made by the default creation of 10.2 (and
exported by the reference software), creates and writes volumes, takes no
snapshots and destroys nothing must implement, beyond the no-feature format:

| Feature | What must be implemented |
|---|---|
| (all) | 10.1 obligations 1–3: keep the feature ZAPs; write the label `features_for_read` with the active MOS features (`hole_birth`, `embedded_data`, `vdev_zaps_v2`). |
| lz4_compress | reading lz4 blocks (the MOS and other metadata of such pools are lz4-compressed). |
| embedded_data | reading embedded block pointers; killing them without freeing space (10.4.2). |
| hole_birth | reading holes with birth; writing holes with birth (10.4.1, Rules 1–3). |
| spacemap_v2 | reading two-word entries. |
| spacemap_histogram | reading full headers; histogram maintenance of full-header maps it writes; refcount on creating or freeing full-header maps, or creating short-header maps only (10.4.3). |
| log_spacemap | replay on import; then leave the scheme (10.4.5), or implement S15 fully. |
| vdev_zaps_v2 | keeping `com.klarasystems:vdev_zap_root`, `com.delphix:has_per_vdev_zaps` and the per-vdev ZAP keys in the MOS configuration (10.4.11). |
| extensible_dataset | reading extended DSL objects; keeping their ZAP when rewriting the record. |
| enabled_txg, head_errlog | nothing (the writer enables no feature, records no errors, destroys nothing). |
| userobj_accounting, project_quota | nothing (the root filesystem is not modified); object-set roots of new volumes may be V2. |

Every other feature of 10.2 is enabled and not active and needs nothing. In
particular the writer may create volumes whose key-0 deadlist entry has its
own empty bpobj, need not give them livelists or object accounting, and
writes no bookmarks.

If volumes were created by the reference software instead, `empty_bpobj` is
also active (their key-0 entries reference the shared empty bpobj); writes
to such a volume with no snapshot change no deadlist, so nothing more is
needed. A volume created with a block size > 128 KiB, or with a checksum or
compression algorithm of 10.4.14, makes that per-dataset feature active;
the writer then needs to read it (and, for `large_blocks`, to write blocks
of that size).

#### 10.5.2 Adding snapshots

Additionally:

- the deadlist and accounting rules of S18 6.10 and S19 (independent of
  features);
- per-dataset feature entries copied to the snapshot, +1 each (S18 3.4);
- `empty_bpobj` when active: the rules of 10.4.7 (deadlist entries of
  existing snapshots may reference the shared object; new entries may use
  own empty bpobjs);
- `bookmark_written` and `bookmarks` when bookmarks exist: freed-space words
  on block kills (10.4.10; needed even for plain writes once a bookmark with
  flags bit 0 exists on a head);
- `filesystem_limits` when active: `com.joyent:snapshot_count`;
- `extensible_dataset`: the `com.ixsystems:snapshots_changed` entry of the
  directory (S18 6.10.10) is informational (it holds the value of a
  read-only property) and may be omitted.

#### 10.5.3 Adding destroys

Additionally:

- synchronous destroy (S19 5.8) is allowed although `async_destroy` is
  enabled; a bptree left by other software may be left (10.4.8);
- per-dataset feature entries removed, −1 each; extended objects freed,
  `extensible_dataset` −1 each (S18 3.4, 6.8);
- `empty_bpobj`: decrements for removed references; free the shared object
  at 0 (10.4.7);
- `bookmarks` family: on head destroy, free the bookmark ZAP (−1
  `bookmarks`), −1 `bookmark_written` per record with bit 0, −1
  `redaction_bookmarks` per record with a redaction list and free the list
  (10.4.10);
- `head_errlog`: remove the head's per-dataset error logs (10.4.12);
- `livelist`: clone destroy by S19 5.9.4, or remove the livelist and destroy
  normally (10.4.9);
- `filesystem_limits` when active: counts decremented;
- `block_cloning` when active: S26 for every free.

## 11. Open questions

| # | Question | Status |
|---|---|---|
| Q1 | Should libuserzfs import legacy pools (versions 1–28)? The format is a subset of 5000 with no features. Proposal: read-write import for version 28, read-only for older versions, never upgrade automatically. | open |
| Q2 | States in 10.2 marked "normally active" (`extensible_dataset`, `userobj_accounting`, `project_quota` through the root dataset) and the `spacemap_histogram` refcount depend on what happens after creation (mount, object accounting upgrade). Confirm with `zpool get all` and `zdb` on a golden pool created with default options, mounted, and exported; also confirm that `zilsaxattr` and `empty_bpobj` are not active there. | open |
| Q3 | Order in which the reference tool enables features at creation, and hence which features lack a `feature_enabled_txg` entry and the `enabled_txg` refcount (34 expected for the 39 features of 10.2). Confirm on the same golden pool. Readers do not depend on it. | open |
| Q4 | 10.4.5 step 4 (full deactivation of `log_spacemap`: index freed, directory entry removed, refcount 0) is never done by the reference writer. The resulting state is the same as "enabled, never used", which the reference handles; confirm by importing such a pool with the reference software (including a later export and re-import). Likewise confirm the drained state without step 4 (active, empty index, every U_m = 0). | open (test) |
| Q5 | 10.4.3: confirm on the reference software that a metaslab with an all-zero histogram and free space is skipped for allocation until it is read (so histograms must not hide free space), and that over-counting histograms are corrected without error. | open (test) |
| Q6 | 10.4.10: the `bookmark_v2` refcount is not decremented when a head dataset is destroyed with version-2 bookmarks. Confirm on a golden pool; readers and checkers must not assume that the refcount equals the number of version-2 records. | open |
| Q7 | 10.4.13: confirm that the reference software accepts a V2-sized object-set root for a volume in a pool where `project_quota` is enabled (it extends smaller roots with zeros when reading). | open (test) |
| Q8 | `multi_vdev_crash_dump` is used by other operating systems to mark dump volumes. What, if anything, a writer must avoid on such a volume (it is preallocated and written outside the transaction model) is not specified. | open |

## 12. Revision history

| Revision | Date | Change |
|---:|---|---|
| 1 | — | initial draft |
| 2 | 2026-12-01 | 7: order of the label-level and MOS-level feature checks; what "supported" means for a reader that reads part of a pool |
| 3 | 2026-12-01 | 1: scope; 4: `feature_enabled_txg` covers `enabled_txg` itself, missing entries; 7: read-write import refers to 10.1; new 10: writer obligations (read-write rule, features of a default OpenZFS 2.2 pool and their states, obligations per feature when enabled and when active, deactivation, notes, minimum feature set for volumes and what snapshots and destroys add); open questions Q2–Q8 |
