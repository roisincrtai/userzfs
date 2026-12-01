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
  tool creates a pool with all features, it enables them in the order of the
  table in section 8, so `async_destroy`, `empty_bpobj`, `lz4_compress`,
  `multi_vdev_crash_dump` and `spacemap_histogram` normally have no entry
  (Q3). A feature that depends on `enabled_txg` (`hole_birth`) always has one.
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

## 10. Open questions

| # | Question | Status |
|---|---|---|
| Q1 | Should libuserzfs import legacy pools (versions 1–28)? The format is a subset of 5000 with no features. Proposal: read-write import for version 28, read-only for older versions, never upgrade automatically. | open |

## 11. Revision history

| Revision | Date | Change |
|---:|---|---|
| 1 | — | initial draft |
| 2 | 2026-12-01 | 7: order of the label-level and MOS-level feature checks; what "supported" means for a reader that reads part of a pool |
