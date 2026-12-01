# S37 — User, group and project accounting and quotas

| | |
|---|---|
| Revision | 1 |
| Status | draft |
| Needed by | M7 |

## 1. Scope

A filesystem object set keeps, per user, per group and per project, the space
and the number of objects charged to that identity, in three special ZAP
objects stored in the object-set root. Limits ("quotas") per identity are
kept in ZAP objects named by the master node.

This document covers:

- the user-used, group-used and project-used objects: location, type, key
  formats, values;
- which objects are charged, how much, and how the totals change in each txg;
- the per-dnode and per-object-set flags that record what has been charged;
- the quota ZAP objects and their entries;
- enabling conditions (pool version, `userobj_accounting`, `project_quota`),
  the upgrade (rescan) that completes accounting, and what a writer of a
  filesystem must do to keep accounting exact.

Left to other documents:

- object-set root layout, the accounting dnodes and the object-set flags
  field: S09;
- dnode flags and the `used` field: S10;
- the master node and the default-quota entries (`defaultuserquota`, ...):
  S33;
- the SA attributes `ZPL_UID`, `ZPL_GID`, `ZPL_FLAGS`, `ZPL_PROJID` and the
  SA layout: S34;
- FUIDs (the identities used as keys): S36;
- property names `userused@…`, `userquota@…` (reporting only): S20;
- ZAP encoding: S11; feature states: S03.

Conventions: "hex(n)" is the lowercase hexadecimal text of the 64-bit integer
n without prefix and without leading zeros ("0" for zero), as in S11 5.9.
"Filesystem" is an object set of type 2 (S09 3.2).

## 2. Structures

### 2.1 Accounting objects

| Object number | Root offset (S09) | Name | Present when |
|---|---:|---|---|
| 2⁶⁴ − 1 | 1024 | user-used | root lsize ≥ 2048 |
| 2⁶⁴ − 2 | 1536 | group-used | root lsize ≥ 2048 |
| 2⁶⁴ − 3 | 2048 | project-used | root lsize = 4096 |

Each is a 512-byte dnode in the object-set root. When in use:

| Field | Value |
|---|---|
| object type | 39 (ZFS user/group/project used), a ZAP (S11) |
| bonus type / length | 0 / 0 |
| ZAP form | any valid form; the reference creates a micro ZAP and converts it as entries grow (S11) |

A dnode of type 0 means the object does not exist yet (2.3).

These three objects are never counted in the object set's fill count and are
not themselves charged to anyone.

### 2.2 Entries of the used objects

All values are uint64 (integer length 8, count 1).

| Key | In | Value |
|---|---|---|
| hex(F) | user-used | bytes charged to user FUID F (S36 5.1) |
| `obj-` hex(F) | user-used | number of objects owned by user FUID F |
| hex(F) | group-used | bytes charged to group FUID F |
| `obj-` hex(F) | group-used | number of objects of group FUID F |
| hex(p) | project-used | bytes charged to project id p |
| `obj-` hex(p) | project-used | number of objects of project p |

Examples: uid 1000 → key `3e8`, object key `obj-3e8`; a SID FUID with index 1
and rid 1105 → `100000451`; root (0) → `0`, `obj-0`.

- An entry whose value would become 0 is removed; no entry has value 0.
- Space and object-count entries share one ZAP; readers tell them apart by
  the `obj-` prefix.
- Object-count entries exist only for objects charged while object
  accounting was enabled (3.2, bit 3 of the dnode flags).

### 2.3 Creation of the used objects

The used objects are created by the first txg that has a delta to apply
(4.3):

- if the user-used dnode has type 0: user-used and group-used are both
  created (object numbers 2⁶⁴ − 1 and 2⁶⁴ − 2), empty;
- if project accounting is enabled (3.3) and the project-used dnode has type
  0: project-used is created.

The reference never frees them, except when a raw (encrypted) receive
discards accounting (5.5).

### 2.4 Quota objects

The master node (S33) has up to six entries, each a uint64 object number of a
quota ZAP:

| Master node key | Limits | Units of values |
|---|---|---|
| `userquota@` | space per user | bytes |
| `groupquota@` | space per group | bytes |
| `projectquota@` | space per project | bytes |
| `userobjquota@` | objects per user | objects |
| `groupobjquota@` | objects per group | objects |
| `projectobjquota@` | objects per project | objects |

Each quota object:

| Field | Value |
|---|---|
| object type | 40 (ZFS user/group/project quota), a ZAP |
| bonus | none |
| key | hex(F) (FUID) or hex(p) (project id) — **no** `obj-` prefix, also in the object-quota ZAPs |
| value | uint64 limit; never 0 |

Rules:

- A quota object and its master node entry are created when the first limit
  of that kind is set; they are never removed by the reference, even when
  empty.
- Setting a limit of 0 ("none") removes the entry.
- Limits can be set only on filesystems with ZPL version ≥ 4; project limits
  only when project accounting is enabled; rids above 2³² − 1 and project id
  0xFFFFFFFF are refused.
- Setting a limit for an identity whose domain is not yet in the FUID table
  adds the domain (S36 5.2) in the same txg.
- Default limits (applied to identities without an entry) are master node
  entries described in S33 (from software 2.4).

## 3. Constants and flags

### 3.1 Object-set flags (S09 3.3)

| Bit | Value | Meaning |
|---:|---:|---|
| 0 | 0x1 | space accounting (user and group) is complete |
| 1 | 0x2 | object accounting (user, group, and project if bit 2) is complete |
| 2 | 0x4 | project accounting is complete |

### 3.2 Dnode flags (S10 2.3)

| Bit | Value | Meaning |
|---:|---:|---|
| 1 | 0x02 | this object's space is included in the totals ("space-charged") |
| 3 | 0x08 | this object is included in the object counts ("count-charged") |

Every dnode (other than the meta-dnode and the three accounting dnodes)
written in a txg in which accounting is enabled receives bit 1, and bit 3 if
object accounting is enabled, **whether or not the object is of a kind that
is charged** (4.2). The bits are never cleared by normal writes; a raw
receive clears them (5.5).

### 3.3 Enabling conditions

For a filesystem head being written in txg t:

| Accounting | Enabled when |
|---|---|
| space (user/group) | pool version ≥ 15 (version 5000 included) |
| object counts | space enabled and feature `userobj_accounting` enabled |
| project | feature `project_quota` enabled and the root has the project-used dnode (lsize 4096; the reference extends the root to 4096 bytes in memory when it opens an object set of a pool with `project_quota` enabled, S09 4.2) |

Accounting never applies to volumes (type 3), the MOS, or snapshots (which
are never written). It does not depend on the object-set flags: the flags
only record completeness.

In pools of version ≥ 15 the reference extends a 1024-byte root to 2048
bytes when it opens the object set, so every filesystem written in such a
pool has a user-used dnode (possibly of type 0).

### 3.4 Constants

| Name | Value |
|---|---|
| per-object space charge | 512 bytes + the object's used space |
| object-count key prefix | `obj-` |
| default project id | 0 |
| invalid project id (never stored) | 0xFFFFFFFF in 32-bit interfaces |
| ZFS "project id present" object flag | `ZPL_FLAGS` bit 47 (0x0000800000000000, S34) |
| "inherit project id" object flag | `ZPL_FLAGS` bit 46 (0x0000400000000000, S34) |

## 4. Algorithms

### 4.1 Identities of an object

For an object whose dnode has bonus type 44 (SA) or 17 (legacy znode),
identities are read from the bonus (or, for an SA object with bonus length 0,
from its spill block):

| Bonus | User | Group | Project |
|---|---|---|---|
| 17 (legacy znode, S34) | uint64 at znode offset 128 | uint64 at offset 136 | 0 |
| 44 (SA) | uint64 at offset 24 of the SA data | uint64 at offset 32 | if the uint64 at offset 48 (`ZPL_FLAGS`) has bit 47: the uint64 at offset 128; else 0 |

"SA data" starts after the SA header (S34). The SA header's magic decides the
byte order of these words. An SA header whose magic is 0 (an object being
created) gives user 0, group 0, project 0.

**Layout requirement.** The reference reads these words at the fixed
offsets above regardless of the SA layout. Every SA layout used for ZPL
objects in a filesystem with accounting must therefore start with `ZPL_MODE`,
`ZPL_SIZE`, `ZPL_GEN`, `ZPL_UID`, `ZPL_GID`, `ZPL_PARENT`, `ZPL_FLAGS` (8 bytes
each, data offsets 0 … 55), and objects with flag bit 47 must have `ZPL_PROJID`
at data offset 128 (in the reference layout: `ZPL_ATIME`, `ZPL_MTIME`,
`ZPL_CTIME`, `ZPL_CRTIME` at 56 … 119, `ZPL_LINKS` at 120, `ZPL_PROJID` at
128). S34 states the layouts.

Objects with any other bonus type (ZAP objects of the filesystem such as the
master node, delete queue, SA registry; the FUID table; ...) have no
identities and are never charged.

### 4.2 Contribution of a dnode state

For a dnode state s (type, flags, used, identities u, g, p), with
`bytes(s)` = the dnode's used field in bytes (S10 4.8):

```
charged(s)  = s is allocated and bonus type ∈ {17, 44}
space(s)    = 512 + bytes(s)                      if charged(s) and flag bit 1
            = 0                                   otherwise
count(s)    = 1                                   if charged(s) and flag bit 3
            = 0                                   otherwise
```

The contribution of s is: `space(s)` to user u, group g, and (if project
accounting is enabled in the txg being written) project p; and `count(s)` to
the `obj-` entries of u, g and (if project accounting is enabled) p.

The 512 is constant, whatever the dnode size (S10).

### 4.3 Per-txg update

For each txg t in which the filesystem is written and space accounting is
enabled:

1. For every object whose dnode is written in t (allocated, modified or
   freed), excluding the meta-dnode and the three accounting objects:
   - `old` = the dnode state at the end of txg t − 1 (nothing for an object
     allocated in t whose slot was free);
   - `new` = the dnode state written in t, with flag bit 1 set, and bit 3 set
     if object accounting is enabled (nothing for a freed object).
2. For every identity key k, the delta Δ(k) = Σ contributions of all `new`
   states − Σ contributions of all `old` states, using the enabling state of
   txg t for the project terms.
3. Apply each non-zero Δ(k) to the entry k of the right used object (value +=
   Δ, removing the entry if it becomes 0, creating it if absent), creating the
   used objects first if needed (2.3).

Notes:

- The reference applies deltas per sync pass; the net effect per txg is the
  formula above. A dnode written in several passes telescopes.
- An object freed and its number reallocated in the same txg contributes its
  old state with − and its new state with +.
- A change of owner, group or project id (chown, chgrp, project id change)
  moves the object's whole contribution from the old identity to the new one.
- The modifications of the used ZAPs themselves are not charged (their
  dnodes are excluded).
- In txgs up to the highest intent-log block claimed at import (S17), the
  reference applies no deltas; no dataset is modified in those txgs, so
  there is nothing to apply.

### 4.4 Quota checks (informative)

The reference refuses a write that would charge an identity whose used value
(as last synced) is ≥ its limit (entry in the quota object, else the default
limit, else unlimited): owner and group for space and object limits, and the
project for project limits when the project id is not 0. Checks are skipped
during intent-log replay. Totals lag behind open-context changes by up to the
txgs in flight, so limits are approximate; this is not visible on disk.

## 5. Completeness, upgrade and reset

### 5.1 New filesystems

When the reference creates a filesystem in a pool where space accounting is
enabled (and not by raw receive), it sets object-set flag bit 0 at creation;
bit 1 as well if `userobj_accounting` is enabled (and activates that feature
on the dataset, S03, S18 6.8); bit 2 as well if `project_quota` is enabled
(activating it). All objects are charged from the first txg.

**Root filesystem of a new pool.** The root filesystem is created before the
pool's features are enabled: it gets flags = 0x1 (space complete) and a
2048-byte root, and its first objects are charged without object counts or
project accounting. The first read-write mount by the reference runs the
upgrade of 5.2, after which the flags are 0x7 and the features are active on
the root dataset (S03 10.4.13, S18 Q6).

### 5.2 Upgrade (rescan)

A filesystem head whose flags lack a bit for accounting that is enabled is
**upgradable**. The reference runs the upgrade in the background when the
filesystem is opened read-write (not during the import's claim phase, not
for encrypted datasets without their key), when its ZPL version is raised to
≥ 4, and when a quota check finds accounting incomplete. Snapshots are never
upgraded.

Procedure (incremental, restartable):

1. If object counts or project accounting are being completed: activate
   `userobj_accounting` and/or `project_quota` on the dataset.
2. For every allocated object, cause its dnode to be written in some txg
   (any modification that rewrites the dnode, e.g. dirtying its bonus). By
   4.3, each such write charges whatever the object's old flags show as not yet
   charged: an object without bit 1 is charged its space; an object with bit 1
   but without bit 3 is charged its count. Already charged parts cancel.
3. When every object has been written (and those txgs are synced), set the
   object-set flags: bit 0, plus bit 1 if object accounting is enabled, plus
   bit 2 if project accounting is enabled. The flags are written with the
   object-set root in a later txg.

An interrupted upgrade leaves the flags clear and is redone from the start;
the per-dnode bits prevent double counting.

**Project accounting caveat.** There is no per-dnode bit for project
charging. An object charged (bit 1) before project accounting was enabled is
never charged to its project by the upgrade (its old and new contributions
cancel in step 2), but is subtracted from its project when it is later freed
or moved to another project. Since such objects necessarily have project 0,
the entries `0` and `obj-0` of project-used can be lower than the true usage,
and can wrap below zero (modulo 2⁶⁴). Totals of non-zero projects are exact.
Writers reproduce this behaviour exactly; checkers exempt project 0 (Q2).

Any other procedure is acceptable if its result is the state the incremental
procedure would produce: every allocated object has bit 1 (and 3), and every
used entry equals the sum of contributions as defined in 4.2–4.3 (with the
project-0 caveat).

### 5.3 Pools below version 15

Object-set roots are 1024 bytes, there are no used objects, flags are 0, and
no dnode has bits 1 or 3. After the pool is upgraded to version ≥ 15, the
first write of each filesystem extends the root to 2048 bytes (S09 4.2), new
writes are charged, and the upgrade of 5.2 completes accounting.

### 5.4 Readers

- Reported usage (`userused@…` etc.) is read from the used objects; space in
  bytes, counts in objects; an absent entry is 0.
- The reference reports space values only if flag bit 0 is set, object counts
  only if bit 1 is set, and project values only if bit 2 is set; otherwise
  "not supported".
- Limits are read from the quota objects; absent entry → default limit (S33),
  else none.

### 5.5 Raw (encrypted) receive

A raw receive cannot read identities. The reference clears dnode bits 1 and 3
on every dnode it writes, and at the end of the receive marks every dnode
still carrying either bit dirty (clearing them), frees the three used objects,
and leaves the flags clear (filesystems created by a raw receive start with
flags 0). The upgrade of 5.2 rebuilds accounting when the dataset is next
opened read-write with its key loaded.

## 6. Writer duties

A writer that modifies a filesystem head in a pool of version ≥ 15 must, in
every txg:

1. apply the deltas of 4.3 exactly (space, and counts if object accounting is
   enabled, and project terms if project accounting is enabled), regardless
   of the object-set flags;
2. set dnode bit 1 (and 3) on every dnode it writes;
3. create missing used objects (2.3);
4. keep the object-set flags unchanged, except when it completes an upgrade
   (5.2) itself;
5. keep the SA layout requirement of 4.1.

A writer that does not keep accounting must not write filesystems of such
pools: skipping deltas while setting the bits makes the totals permanently
wrong, and skipping both leaves dnodes that a later upgrade would count but
whose earlier contributions may already be in the totals.

Writers of volumes only (M1–M6) have nothing to do here.

## 7. Invariants

For a filesystem head with flag bit 0 set, after every txg:

- every allocated dnode has bit 1;
- for every user u: user-used[hex(u)] = Σ over charged objects with user u of
  (512 + used bytes), and likewise for groups;
- with bit 1 set: every allocated dnode has bit 3, and user-used[`obj-`hex(u)]
  = number of charged objects with user u; likewise for groups;
- with bit 2 set: the project equations hold for every project p ≠ 0 (and for
  counts if bit 1); project 0 may be lower (5.2);
- no entry has value 0; every key is hex text or `obj-` + hex text of a
  64-bit value;
- every quota entry value is non-zero; quota keys never have the `obj-`
  prefix.

Volumes: flags 0, no used objects, no dnode with bits 1 or 3 written by the
reference.

## 8. Examples

To be filled from golden pools: the user-used and group-used ZAPs of the root
filesystem of a default pool after first mount (entries `0` and `obj-0`,
equal to the sum over the root directory and other ZPL objects of S33); a
filesystem with files of two users; a quota object with `userquota@` and
`userobjquota@` entries.

## 9. Open questions

| # | Question | Status |
|---|---|---|
| Q1 | 4.1 layout requirement: confirm that every SA layout the reference ever writes for ZPL objects (including layouts registered by older software and by other platforms) starts with the seven attributes at offsets 0–55 and has `ZPL_PROJID` at 128 when bit 47 is set. Coordinate with S34. | open (S34) |
| Q2 | 5.2 project caveat: confirm on a golden pool that `projectused@0` is lower than the true usage after `project_quota` is enabled on a filesystem with existing files (and can wrap after deletes). Decide whether libuserzfs replicates this exactly (required for byte-identical totals) or corrects it (which the reference would not undo, but whose result differs from what the reference would compute). | open |
| Q3 | 2.3: confirm the form (micro ZAP, block size) of used objects created by the reference, for byte-identical comparison only; any valid ZAP is readable. | open |
| Q4 | 5.1: confirm on a golden pool that the root filesystem of a fresh pool has flags 0x1 before first mount and 0x7 after (S03 Q2, S18 Q6). | open |
| Q5 | Is a writer that completes the upgrade by a full rescan in one txg (5.2 last paragraph) acceptable to the reference's checker tools (`zdb` userspace verification)? | open (test) |
| Q6 | 4.3: the reference's sync-pass handling (deltas per pass) and the "no deltas up to the highest claimed log block txg" rule are believed to be invisible on disk. Confirm with crash/claim tests in M4/M7. | open |

## 10. Revision history

| Revision | Date | Change |
|---:|---|---|
| 1 | 2026-12-01 | initial draft |
