# S05 — Labels and device layout

| | |
|---|---|
| Revision | 2 |
| Status | draft |
| Needed by | M1 |

## 1. Scope

This document covers how a leaf device (a disk, partition or file that holds
pool data) is laid out:

- where the four **vdev labels** are and how big they are;
- the regions inside a label: blank area, boot-environment block,
  configuration nvlist area, uberblock ring;
- the boot region and the **data area** (the bytes that block pointers
  address);
- every key of the **label nvlist** and of the **vdev tree** nvlist it holds;
- how the embedded label checksum is applied;
- which label, and which configuration, a reader must trust.

Other documents hold the related details:

- nvlist encoding: S01. The label nvlist is always XDR-encoded.
- The embedded checksum algorithm (SHA-256, record layout, verifier rule):
  S02 section 6.
- Feature GUIDs listed in `features_for_read`: S03.
- Uberblock layout, ring slot size and count, uberblock selection, label
  write ordering: S06.
- Block pointers and DVAs: S07.
- The MOS configuration object (the authoritative copy of the configuration):
  S08.
- Metaslab array and metaslab shift: S13.
- raidz column layout: S21. dRAID: S29. Indirect vdevs: S30. raidz expansion
  and anyRAID: S31. Multihost: S32. Per-vdev ZAPs: S23.

All sizes are in bytes. KiB = 1024 bytes, MiB = 1024² bytes.

## 2. Device layout

### 2.1 Terms

- **Leaf device:** the storage behind a leaf vdev (vdev type `disk` or
  `file`). Offsets in this section are byte offsets from the first byte of
  the leaf device (for a partition, from the start of the partition).
- **D:** the size of the leaf device in bytes, as reported by the OS.
- **A:** the **aligned size**: D rounded **down** to a multiple of the label
  size (256 KiB = 262 144):

  ```
  A = floor(D / 262144) × 262144
  ```

  Every end-relative position on the device is computed from A, never from D.
  The 0 to 256 KiB − 1 bytes between A and D are unused.

### 2.2 Regions of a leaf device

| Region | Start offset | Size | Contents |
|---|---|---|---|
| Label 0 | 0 | 256 KiB | label (section 3) |
| Label 1 | 256 KiB (262 144) | 256 KiB | label |
| Boot region | 512 KiB (524 288) | 3.5 MiB (3 670 016) | reserved (2.4) |
| Data area | 4 MiB (4 194 304) | A − 4.5 MiB | allocatable space (2.3) |
| Label 2 | A − 512 KiB | 256 KiB | label |
| Label 3 | A − 256 KiB | 256 KiB | label |
| Unused tail | A | D − A | not used |

So labels 0 and 1 plus the boot region fill the first 4 MiB. Labels 2 and 3
fill the last 512 KiB of the aligned size. The four labels are copies of each
other (with differences only while a write is in progress, see S06 section 6).

Label start offset, for label number `l` (0–3):

```
offset(l) = l × 262144                               for l = 0, 1
offset(l) = A − 4 × 262144 + l × 262144              for l = 2, 3
          (= A − 524288 for l = 2,  A − 262144 for l = 3)
```

A byte at offset `x` inside a label (0 ≤ x < 262 144) is at device offset
`offset(l) + x`.

### 2.3 Data area

- The data area is the byte range `[4 MiB, A − 512 KiB)` of the leaf device.
  Its size, the leaf's **allocatable size**, is `A − 4.5 MiB`
  (A − 4 718 592).
- Every vdev-relative offset that reaches a leaf (the DVA offset of a
  single-device top-level vdev, the same offset on each mirror child, or a
  raidz child offset from S21) is relative to the start of the data area:

  ```
  physical offset on leaf = vdev-relative offset + 4194304
  ```

- A leaf is never accessed outside its labels, its boot region and its data
  area.
- The top-level vdev's `asize` key (6.2) gives the size of its DVA address
  space. For a top-level leaf it is at most `A − 4.5 MiB`; for a mirror it is
  at most the smallest child's allocatable size; for raidz see S21. It can be
  smaller than what the current device sizes allow (the device grew but the
  pool was not expanded).
- anyRAID leaves keep extra map copies at the start of the data area; the
  offset translation for them is in S31.

**Which bound applies when reading a leaf.** Two bounds exist, and both hold
for every valid read:

1. **DVA bound (top-level asize).** A DVA is valid only if
   `offset + size ≤ asize` of its top-level vdev, with `asize` taken from the
   trusted (MOS) configuration (S07 4.10 check 9). This is the check a reader
   applies to block pointers. It is never replaced by a bound computed from
   the devices actually present.
2. **Device bound (leaf data area).** Each leaf offset derived from a valid
   DVA (directly, through a mirror, or through the raidz layout of S21) lies
   inside that leaf's data area `[4 MiB, A − 512 KiB)`. A leaf must be large
   enough for this to hold for every DVA its top-level vdev can contain.
   Blocks are only ever allocated inside metaslabs, so the part of the
   top-level address space that can hold blocks is
   `M = ⌊asize / 2^metaslab_shift⌋ × 2^metaslab_shift`. A leaf is usable
   only if its allocatable size `A − 4.5 MiB` is at least:

   | Leaf position | Required allocatable size |
   |---|---|
   | the top-level vdev itself | `M` |
   | child of a mirror, `replacing` or `spare` vertex | the requirement of that vertex |
   | child of a raidz vdev with `n` children | `⌈requirement of the raidz vdev / n⌉` |

   A leaf below its requirement (for example a device that shrank, or a
   smaller replacement disk) is treated as unavailable ("too small"); it is
   not read with offsets clipped to its size.

A reader therefore validates DVAs against the top-level `asize` and devices
against the requirement above. It never needs a per-read check against the
leaf size; such a check can only fail when one of the two rules above was
already violated.

### 2.4 Boot region

- 3.5 MiB at offset 512 KiB, directly after label 1.
- Reserved for boot loaders. Pool creation does not write it and readers
  ignore its contents.
- During raidz expansion, the boot regions of the raidz children are used as
  scratch space for the reflow (S31).

### 2.5 Minimum size

A leaf whose aligned size A is below 64 MiB (67 108 864) cannot be used.

### 2.6 Whole-disk partitioning (informative)

When the vdev tree key `whole_disk` is 1, the tools that created the pool
partitioned the whole disk themselves, and the leaf device is a partition of
it, not the raw disk. On Linux and illumos the layout is a GPT with partition
1 starting at sector 2048 (1 MiB with 512-byte sectors) holding the pool, and
partition 9 of 16 384 sectors (8 MiB) reserved at the end. Partition 1 is named
`zfs-` followed by 16 hex digits on Linux. All label and data-area offsets are
relative to the start of partition 1. Open question Q3 covers other systems.

## 3. Label structure

Each label is 256 KiB (262 144 bytes):

| Offset in label | Size | Region | Checksummed |
|---:|---:|---|:---:|
| 0 | 8 KiB (8 192) | blank area (3.1) | no |
| 8 192 | 8 KiB (8 192) | boot-environment block (3.2) | yes |
| 16 384 | 112 KiB (114 688) | configuration nvlist area (3.3) | yes |
| 131 072 | 128 KiB (131 072) | uberblock ring (3.4, S06) | yes, per slot |

### 3.1 Blank area

- The first 8 KiB of every label are reserved so that legacy partition tables
  (VTOC) and boot blocks of other systems can live there.
- Writers never write this area. Readers ignore it.

### 3.2 Boot-environment block

8 192 bytes:

| Offset in block | Size | Type | Byte order | Name | Meaning |
|---:|---:|---|---|---|---|
| 0 | 8 | uint64 | **big-endian** | version | 0 = raw text, 1 = nvlist |
| 8 | 8 144 | bytes | — | payload | depends on version |
| 8 152 | 40 | record | writer's | checksum record | embedded checksum (section 4) |

- **version 0:** the payload is NUL-terminated ASCII text (a GRUB environment
  file). In the nvlist form returned to tools it appears as the string key
  `grub:envmap`.
- **version 1:** the payload is an XDR-encoded nvlist (S01) holding
  boot-loader keys such as `version`, `freebsd:bootonce`,
  `freebsd:bootonce-used`, `freebsd:nvstore`, `illumos:bootonce`,
  `illumos:bootonce-used`, `illumos:nvstore`, `grub:envmap`.
- Other versions: readers treat a payload that starts with a non-zero byte as
  a legacy FreeBSD "bootonce" text string and an all-zero payload as empty.
- When a label is initialised for a new device, this block is written as all
  zeros (version 0, empty text, **no valid checksum record**).
- When the boot environment is set, the same block is written to all four
  labels.

The boot-environment block is not needed to import a pool (M1 readers may
ignore it).

### 3.3 Configuration nvlist area

114 688 bytes:

| Offset in area | Size | Contents |
|---:|---:|---|
| 0 | 114 648 | the label nvlist, XDR-encoded (S01, including its 4-byte encoding header), followed by zero bytes up to offset 114 648 |
| 114 648 | 40 | checksum record (section 4) |

- The packed nvlist must fit in 114 648 bytes. A writer that cannot fit the
  nvlist does not write the label.
- The bytes after the end of the packed nvlist are zero.
- Readers unpack the nvlist from the start of the area. The nvlist's own
  length fields define its end.

### 3.4 Uberblock ring

128 KiB at offset 131 072 in the label, divided into equal slots. The slot size
depends on the top-level vdev's `ashift` (S06 section 3). Each slot holds one
uberblock and its own checksum record.

## 4. Embedded label checksums

All checksummed label regions use the **label** checksum (algorithm 3,
embedded SHA-256, S02 section 6.3):

- the 40-byte record (8-byte magic `0x0210da7ab10c7a11` in the writer's byte
  order, then the 32-byte checksum) occupies the **last 40 bytes** of the
  region;
- the whole region, record included, is covered;
- the **verifier** is `(offset, 0, 0, 0)` where `offset` is the absolute byte
  offset of the region's first byte on the leaf device.

| Region | Length | Absolute start (verifier word 0) | Record at |
|---|---:|---|---|
| boot-environment block of label l | 8 192 | offset(l) + 8 192 | offset(l) + 16 344 |
| nvlist area of label l | 114 688 | offset(l) + 16 384 | offset(l) + 131 032 |
| uberblock slot n of label l | 2^u (S06) | offset(l) + 131 072 + n × 2^u | last 40 bytes of the slot |

A region whose record has neither magic byte order, or whose recomputed
checksum differs, is invalid and is treated as unreadable. The nvlist of an
invalid nvlist area is not used.

Because the verifier is the absolute offset, a region copied to another
position (another label, or a device of another size for labels 2 and 3) does
not verify there. This detects stale or misplaced labels.

## 5. Label nvlist

The nvlist in the configuration area. Types are the S01 type names. Every
integer is UINT64 unless stated otherwise.

There are two kinds of labels:

- **pool member label:** on every leaf of the pool's vdev tree, including
  log devices and spares that are in use (5.1);
- **auxiliary label:** on an inactive hot spare or a cache device (5.2).

Readers must ignore keys they do not know.

### 5.1 Pool member label

| Key | Type | Presence | Meaning |
|---|---|---|---|
| `version` | UINT64 | always (absent only in labels from the very first format, treat as 1) | pool version: 1–28 or 5000 (S03) |
| `name` | STRING | always | pool name |
| `state` | UINT64 | always | pool state (7.1): 0 active, 1 exported, 2 destroyed |
| `txg` | UINT64 | always | txg in which this label was written; 0 for a label written when the device was added and not yet synced (5.3) |
| `pool_guid` | UINT64 | always | pool GUID; equals the root vdev's GUID |
| `errata` | UINT64 | written by current writers | pool errata number (7.3) |
| `min_alloc` | UINT64 | written by recent writers (Q1) | smallest allocation unit (6.2 `min_alloc`) over the pool's top-level vdevs that are not log vdevs, in bytes |
| `max_alloc` | UINT64 | written by recent writers (Q1) | largest such allocation unit, in bytes |
| `comment` | STRING | if set | pool `comment` property |
| `compatibility` | STRING | if set | pool `compatibility` property (S03) |
| `hostid` | UINT64 | if the writing host has a non-zero host ID | host ID (32-bit value) of the host that last had the pool imported |
| `hostname` | STRING | written by current writers | node name of that host |
| `top_guid` | UINT64 | always | GUID of the top-level vdev that contains this leaf |
| `guid` | UINT64 | always | GUID of this leaf vdev |
| `is_spare` | UINT64 | if this leaf is a hot spare in use | 1 |
| `is_log` | UINT64 | if this leaf belongs to a log top-level vdev | 1 |
| `hole_array` | UINT64_ARRAY | if any top-level vdev is a hole | ids of the top-level vdevs that are holes |
| `vdev_children` | UINT64 | always (pools since version 19) | number of top-level vdevs, holes and indirect vdevs included |
| `split_guid` | UINT64 | if the pool was created by splitting another pool and the split is not finished | GUID of the pool it was split from |
| `vdev_tree` | NVLIST | always | the configuration of the **top-level vdev** that contains this leaf, with its whole subtree (section 6). Not the root vdev. |
| `features_for_read` | NVLIST | always at version 5000 (may be empty) | BOOLEAN pairs named by the GUIDs of active MOS features (S03 5.3) |
| `create_txg` | UINT64 | only in a label written when the device was added (5.3) | txg of the operation that added the device |

The label never holds the full pool tree. A reader assembles the pool from the
labels of all its devices (8.4), then replaces that with the MOS configuration
(8.5).

### 5.2 Auxiliary label (inactive spare, cache device)

| Key | Type | Presence | Meaning |
|---|---|---|---|
| `version` | UINT64 | always | pool version of the pool that labelled it |
| `state` | UINT64 | always | 3 = spare, 4 = cache device (7.1) |
| `guid` | UINT64 | always | GUID of the device; a spare shared by several pools has the same GUID in all of them |
| `ashift` | UINT64 | cache devices only | ashift of the cache device |
| `path` | STRING | if known | device path |
| `devid` | STRING | if known | device ID |
| `phys_path` | STRING | if known | physical path |

Auxiliary labels have no `txg`, `name`, `pool_guid` or `vdev_tree`. Cache
devices also keep a persistent header in their data area (S27).

### 5.3 Labels of newly added devices

When a device is added to a pool (pool creation, add, attach, replace), all
four labels are first written with:

- a pool member nvlist whose `txg` is 0 and which carries `create_txg`;
- an all-zero boot-environment block;
- an uberblock ring that holds a copy of the pool's current uberblock with
  txg 0 at the start of slot 0 and zeros everywhere else, written as one
  128 KiB region (so the slots have no valid per-slot checksum records).

The next txg sync rewrites the nvlist areas with the real `txg` and writes
real uberblocks (S06). A label with `txg` = 0 therefore describes a device
that was being added and is not yet part of any synced configuration. The
exception is a device split off into a new pool, whose initial label carries
the txg of the pool's current uberblock.

### 5.4 Keys that are never in labels

Some nvlist keys appear only in configurations reported by running software,
never on disk. A reader must not rely on them in labels. Among them:
`vdev_stats`, `vdev_stats_ex` and its members, `scan_stats`,
`removal_stats`, `checkpoint_stats`, `raidz_expand_stats`,
`org.openzfs:rebuild_stats`, `com.klarasystems:condense_stats`,
`indirect_size`, `alloc_bias`, `ddt_histogram`, `ddt_object_stats`,
`ddt_stats`, `load_info`, `rewind_info`, `missing_vdevs`, `unsup_feat`,
`enabled_feat`, `can_rdonly`, `feature_stats`, `suspended`, `timestamp`,
`bootfs`, `cachefile`, `error_count`, `initial_load_time`, the `mmp_*` keys,
`load-policy` and its members, and the rewind keys `rewind_txg`,
`rewind_txg_ts`, `seconds_of_rewind`, `verify_meta_errors`,
`verify_data_errors`.

## 6. The vdev tree nvlist

`vdev_tree` holds one nvlist per vdev. Interior vdevs have their children in
`children`, an NVLIST_ARRAY. In a label the outermost nvlist is the top-level
vdev. In the MOS configuration (S08) it is the root vdev.

### 6.1 Keys present on every vdev

| Key | Type | Meaning |
|---|---|---|
| `type` | STRING | vdev type (6.5) |
| `id` | UINT64 | position of this vdev in its parent's `children` array (0-based). For a top-level vdev this is the **vdev number used in DVAs** (S07). Must equal the array index. |
| `guid` | UINT64 | vdev GUID: random, non-zero (except holes, whose GUID is 0), unique within the pool. The root vdev's GUID is the pool GUID. |

`id` and `top_guid` are left out only in the nvlists of auxiliary devices kept
in the MOS spare and cache lists (S08).

### 6.2 Keys of top-level vdevs

Present on every top-level vdev (a direct child of the root), holes and
indirect vdevs included:

| Key | Type | Meaning |
|---|---|---|
| `metaslab_array` | UINT64 | MOS object number of the metaslab array (S13); 0 if metaslabs were never created (new vdev not yet synced, holes, indirect vdevs) |
| `metaslab_shift` | UINT64 | log2 of the metaslab size in bytes (S13) |
| `ashift` | UINT64 | log2 of the smallest allocation unit (sector size) of this top-level vdev; 9–16 for vdevs in use. Every DVA offset and asize on this vdev is a multiple of 2^ashift. Also sets the uberblock slot size of its leaves (S06). |
| `asize` | UINT64 | size in bytes of this vdev's DVA address space (2.3) |
| `min_alloc` | UINT64 | written by recent writers (Q1): smallest allocation unit of this vdev in bytes (2^ashift for every vdev type covered here) |
| `is_log` | UINT64 | 1 if this is a separate intent-log vdev, else 0 |
| `create_txg` | UINT64 | txg in which the vdev was added (left out when 0) |
| `non_allocating` | UINT64 | present (value 1) when allocation on this vdev is disabled |
| `removing` | UINT64 | present (value 1) while device removal of this (non-log) vdev is in progress (S30) |
| `com.delphix:indirect_object` | UINT64 | indirect vdevs: MOS object of the indirect mapping (S30); present when non-zero |
| `com.delphix:indirect_births` | UINT64 | indirect vdevs: MOS object of the indirect births (S30); present when non-zero |
| `com.delphix:prev_indirect_vdev` | UINT64 | previous indirect vdev in the removal chain (S30); present when set |
| `expansion_time` | UINT64 | seconds since 1970-01-01 UTC of the last size expansion; present when non-zero (Q6) |

### 6.3 Keys of leaf vdevs

Types `disk`, `file`, and the placeholder types `hole`, `missing`:

| Key | Type | Meaning |
|---|---|---|
| `top_guid` | UINT64 | written by recent writers on every non-root vdev (Q1): GUID of its top-level vdev |
| `path` | STRING | last known path of the device (OS-specific); a hint only |
| `devid` | STRING | OS device ID; a hint only |
| `phys_path` | STRING | OS physical path; a hint only |
| `vdev_enc_sysfs_path` | STRING | Linux enclosure path; a hint only |
| `fru` | STRING | field-replaceable-unit string; a hint only |
| `whole_disk` | UINT64 | 1 if the software partitioned the whole disk (2.6), 0 if given a partition or file; absent if unknown |
| `rotational` | UINT64 | written by recent writers: 1 for rotating media, 0 otherwise |
| `DTL` | UINT64 | MOS object number of the space map holding this leaf's dirty-time log (S22); present when one exists |
| `offline` | UINT64 | present (value 1) when the device was taken offline persistently |
| `faulted` | UINT64 | present (value 1) when the device is faulted |
| `degraded` | UINT64 | present (value 1) when the device is degraded |
| `removed` | UINT64 | present (value 1) when the device was found removed |
| `aux_state` | STRING | reason for `faulted`/`degraded`: `err_exceeded` or `external` |
| `not_present` | UINT64 | present (value 1) when the device was missing at the last configuration update |
| `is_spare` | UINT64 | present (value 1) on a hot spare |
| `unspare` | UINT64 | present (value 1) on a spare that will be detached when resilvering ends |
| `resilver_txg` | UINT64 | txg at which a resilver of this device was started; present when non-zero |
| `rebuild_txg` | UINT64 | same, for a sequential rebuild; present when non-zero |
| `is_hole` | UINT64 | present (value 1) on a hole vdev |
| `orig_guid` | UINT64 | during a pool split: this leaf's GUID in the original pool |

A missing `faulted`, `offline`, ... key means 0. Paths and device IDs are hints
for finding devices; the identity of a device is its label's `guid`.

**Which flagged leaves are read.** The flags are taken from the configuration
in use (the MOS configuration once it is trusted, 8.5). On import:

| Flag (value 1) | Is the leaf opened and read? |
|---|---|
| `offline` | **no.** The leaf is not opened: no uberblocks (S06 5.3) and no block data are read from it. The state persists across imports. |
| `faulted` with `aux_state` = `external` | **no.** The leaf is not opened (a persistent fault set by an administrator). |
| `faulted` with `aux_state` absent or `err_exceeded` | **yes.** On import this fault is not honoured: the leaf is treated as not faulted and opened normally (it was diagnosed on another system or in an earlier session). |
| `degraded` (any `aux_state`) | **yes.** Degraded is informational; the leaf is read normally. |
| `removed` | **yes, if found.** The reader tries to open the leaf; if the device is present and its label validates (8.5), it is used normally and the flag no longer applies. If it is absent, the leaf is unavailable. |
| `not_present` | **yes, if found.** Same as `removed`: the flag records that the device was missing when the configuration was last written. If the device is found and validates, it is used normally. |

A leaf that is not opened, or not found, is **unavailable**: its parent reads
the block from other copies (mirror) or reconstructs it from parity (S21). A
leaf that was absent for some txgs and is read again may lack blocks written
while it was absent; the txg ranges it lacks are recorded in its dirty-time
log (`DTL`, S22). A reader that does not interpret dirty-time logs detects
such stale data by the block checksum (S07) and then uses another copy or
parity.

### 6.4 Keys of interior vdevs

| Key | Type | Vdev types | Meaning |
|---|---|---|---|
| `children` | NVLIST_ARRAY | root, mirror, raidz, draid, replacing, spare, anymirror | child vdevs; the array index of each child equals its `id` |
| `nparity` | UINT64 | raidz, draid, anymirror | number of parity columns (raidz: 1–3, see S21). Required for raidz at pool version ≥ 3; absent in raidz vdevs of older pools, meaning 1. Validity rules for raidz below the table. |
| `raidz_expanding` | BOOLEAN | raidz | present while a raidz expansion is in progress (S31) |
| `raidz_expand_txgs` | UINT64_ARRAY | raidz | txgs at which earlier expansions completed (S31) |
| `draid_ndata` | UINT64 | draid | data columns per redundancy group (S29) |
| `draid_nspares` | UINT64 | draid | distributed spares (S29) |
| `draid_ngroups` | UINT64 | draid | redundancy groups per row (S29) |
| `draid_nchildren` | UINT64 | draid | present with the dRAID failure-domain feature (S29) |
| `anyraid_parity_type` | UINT8 | anymirror | anyRAID parity type (S31) |

**`nparity` validity for raidz** (pool version = the `version` of the
configuration in use):

| `nparity` | Pool version | Result |
|---|---|---|
| absent | < 3 | valid; parity is 1 |
| absent | ≥ 3 (including 5000) | **invalid configuration**: there is no default. The vdev tree cannot be built and the pool cannot be opened. |
| 0, or > 3 | any | invalid configuration |
| 2 | < 3 | invalid configuration |
| 3 | < 17 | invalid configuration |
| 1–3 otherwise | any | valid |

A raidz vdev with fewer than `nparity + 1` children is invalid too; it cannot
be opened (the top-level vdev is unavailable).

### 6.5 Vdev types

The `type` string stored on disk:

| Type | Kind | Where | Notes |
|---|---|---|---|
| `root` | interior | MOS configuration only | the tree's root; GUID = pool GUID; `id` 0 |
| `mirror` | interior | top-level, or under a top-level | every child holds a full copy of every block, at the same vdev-relative offset |
| `raidz` | interior | top-level | S21 |
| `draid` | interior | top-level | name only here; S29 |
| `dspare` | leaf | child of draid | distributed spare; it has no labels or uberblocks on disk; S29 |
| `anymirror` | interior | top-level | anyRAID; S31 |
| `replacing` | interior | wherever a leaf is being replaced | behaves as a mirror: child 0 is the old device, child 1 the new one |
| `spare` | interior | wherever a hot spare is in use | behaves as a mirror: child 0 is the original device, child 1 the spare |
| `disk` | leaf | anywhere | block device |
| `file` | leaf | anywhere | regular file |
| `hole` | leaf | top-level only | placeholder for a removed top-level vdev whose blocks need no remapping (log vdevs), so that later top-level ids stay valid; GUID 0; no device; pool version ≥ 19 |
| `missing` | leaf | not written by the kernel | placeholder made by import tools for a top-level vdev whose labels could not be found |
| `indirect` | leaf | top-level only | a removed vdev whose blocks were remapped (S30); no device |

`log`, `l2cache`, `special` and `dedup` are classes, not types. A log
top-level vdev has `is_log` = 1 and an ordinary type. Cache devices and
inactive spares are not in the vdev tree (they are in MOS lists, S08). The
special and dedup classes are recorded in per-vdev ZAPs (S23).

### 6.6 Keys only in the MOS configuration

These appear in the MOS copy of the tree (S08) and never in labels:

| Key | Type | Where | Meaning |
|---|---|---|---|
| `com.delphix:vdev_zap_leaf` | UINT64 | leaf vdevs | MOS object of the leaf's ZAP (S23) |
| `com.delphix:vdev_zap_top` | UINT64 | top-level vdevs | MOS object of the top-level vdev's ZAP (S23) |
| `com.klarasystems:vdev_zap_root` | UINT64 | root vdev, when feature `com.klarasystems:vdev_zaps_v2` is active | MOS object of the root vdev's ZAP (S23) |
| `com.datto:resilver_defer` | BOOLEAN | leaf vdevs | resilver of this device is deferred (S22) |
| `com.delphix:has_per_vdev_zaps` | BOOLEAN | top level of the configuration nvlist | per-vdev ZAPs are maintained |
| `splitcfg` | NVLIST | top level of the configuration nvlist | pool-split bookkeeping (S08) |

### 6.7 Top-level vertices without devices

Three top-level types have no device behind them: `hole`, `missing` and
`indirect`.

- **hole:** no block can have a DVA on a hole vdev (S07 4.10 check 9). A
  reader ignores it apart from counting its id and GUID (0).
- **missing:** a placeholder made by import tools. Its real configuration is
  unknown, so DVAs on it cannot be checked or read; they are unreadable
  copies. The MOS configuration replaces the placeholder (8.5).
- **indirect:** a removed device whose blocks were copied elsewhere. Its
  GUID counts in the GUID sum (S06 5.1), its id stays reserved, and its
  `asize` still bounds DVAs on it. Its data is reachable only through its
  mapping object (`com.delphix:indirect_object`, S30). Rules for readers:
  - the format has no flag saying that no block uses an indirect vdev. The
    only ways to know are a full traversal or the mapping itself;
  - a reader that never meets a DVA whose vdev is an indirect vdev never
    needs that vdev's mapping or births objects. It may leave them unread;
  - a DVA on an indirect vdev must be translated through the mapping (S30)
    before it can be read. A reader without S30 support treats such a DVA as
    an unreadable copy (other DVAs of the same block pointer may still be
    read). Any block, including MOS blocks, may have such DVAs, so a pool
    with an indirect vdev can need the mapping even while the MOS is read;
  - the feature `com.delphix:device_removal` (MOS-flagged, in the label's
    `features_for_read`, S03) is active while any indirect vdev or removal
    exists. A reader that does not claim support for it cannot open the pool
    at all (S06 5.5 step 6).
- A top-level vdev with `removing` = 1 is still an ordinary, concrete vdev:
  it is read normally until the removal finishes and it becomes `indirect`.

### 6.8 Shape of a label (illustration)

Label of the second disk of a raidz1 top-level vdev (vdev 0) with three disks:

```
version = 5000            name = "tank"           state = 0
txg = 1234                pool_guid = G_pool      errata = 0
hostid = …                hostname = "…"
top_guid = G_rz           guid = G_d1             vdev_children = 1
vdev_tree = {
    type = "raidz"  id = 0  guid = G_rz  nparity = 1
    metaslab_array = …  metaslab_shift = …  ashift = 12  asize = …
    is_log = 0  create_txg = 4
    children = [
        { type = "disk" id = 0 guid = G_d0 path = "…" whole_disk = 1 … },
        { type = "disk" id = 1 guid = G_d1 path = "…" whole_disk = 1 … },
        { type = "disk" id = 2 guid = G_d2 path = "…" whole_disk = 1 … } ]
}
features_for_read = { "com.delphix:hole_birth", "com.delphix:embedded_data" }
```

## 7. Constants and enumerations

### 7.1 Pool states (`state`)

| Value | Meaning | On disk |
|---:|---|:---:|
| 0 | active: imported, or not cleanly exported | ✓ |
| 1 | exported | ✓ |
| 2 | destroyed | ✓ |
| 3 | hot spare (auxiliary label) | ✓ |
| 4 | cache device (auxiliary label) | ✓ |
| 5 | uninitialised | software only |
| 6 | unavailable | software only |
| 7 | potentially active | software only |

Readers reject a label whose `state` is greater than 4.

### 7.2 Sizes

| Quantity | Value |
|---|---|
| label size | 262 144 (256 KiB) |
| labels per leaf | 4 |
| alignment unit for A | 262 144 |
| blank area | 8 192 at label offset 0 |
| boot-environment block | 8 192 at label offset 8 192 |
| configuration nvlist area | 114 688 at label offset 16 384 |
| usable nvlist bytes | 114 648 |
| uberblock ring | 131 072 at label offset 131 072 |
| boot region | 3 670 016 at device offset 524 288 |
| data area start | 4 194 304 |
| front reserved size | 4 194 304 (two labels + boot region) |
| back reserved size | 524 288 (two labels) |
| minimum aligned device size | 67 108 864 |
| ashift range | 9–16 |
| embedded checksum magic | 0x0210da7ab10c7a11 |

### 7.3 Errata values (`errata`)

| Value | Meaning |
|---:|---|
| 0 | none |
| 1 | a scrub compatibility issue was detected; running a scrub corrects it |
| 2 | an asynchronous destroy started by older, defective software is in progress; that software must finish it before newer software imports the pool |
| 3 | existing encrypted datasets have an on-disk incompatibility; they must be copied to new encrypted datasets |
| 4 | existing encrypted snapshots and bookmarks have an on-disk incompatibility that affects raw receive; enabling `bookmark_v2` corrects it |

The value is computed and reported by the software that loads the pool. It
only informs the administrator and does not change how blocks are read.

### 7.4 `aux_state` strings

`err_exceeded` (faulted or degraded after too many errors), `external`
(faulted or degraded by an external request; the fault persists across
imports).

## 8. Algorithms

### 8.1 Label offsets: test vectors

| D (device size) | A | label 2 | label 3 | data area | leaf allocatable size |
|---:|---:|---:|---:|---|---:|
| 67 108 864 | 67 108 864 | 66 584 576 | 66 846 720 | [4 194 304, 66 584 576) | 62 390 272 |
| 1 000 000 000 | 999 817 216 | 999 292 928 | 999 555 072 | [4 194 304, 999 292 928) | 995 098 624 |
| 10 737 518 240 | 10 737 418 240 | 10 736 893 952 | 10 737 156 096 | [4 194 304, 10 736 893 952) | 10 732 699 648 |

Labels 0 and 1 are always at 0 and 262 144.

### 8.2 Reading one label

For label `l` of a leaf:

1. Read the 114 688-byte nvlist area at `offset(l) + 16384`.
2. Verify the embedded checksum (section 4; verifier word 0 =
   `offset(l) + 16384`). On failure the label is invalid.
3. Unpack the XDR nvlist (S01). On failure the label is invalid.
4. Reject the label if `guid` is missing or 0, if `state` is missing or
   greater than 4, or, unless `state` is 3 or 4, if `txg` is missing.

A label with `txg` = 0 (5.3) is valid but describes an unsynced device. It is
used only if no label of the device has a non-zero `txg`.

### 8.3 Choosing a device's label

The four labels of a device may differ while a configuration change is being
written (S06 section 6). Given a txg limit `T` (the txg of the selected
uberblock, S06 section 5.5, or "no limit" before one is selected):

- among the valid labels whose `txg` is non-zero and ≤ `T`, use the one with
  the **highest** `txg`;
- if a valid label has no `txg` or `txg` = 0 (auxiliary or unsynced device)
  and no label qualifies by the rule above, use that label.

**Trailing labels of a grown device.** Labels 2 and 3 move when a device
grows (they are relative to A). At the new position the device may still
hold labels of a pool that used it before. Those labels are well formed and
can have a higher `txg`. Rules:

- Read the device's identity (`pool_guid`, `guid`, `top_guid`, `state`) from
  labels 0 and 1. Use labels 2 and 3 for identity only if neither label 0 nor
  label 1 is valid.
- If labels 2 and 3 carry a different `pool_guid` from labels 0 and 1, ignore
  labels 2 and 3 (their configuration **and** their uberblock rings) until the
  pool rewrites them.

Open question Q2 tracks this rule.

### 8.4 Assembling a configuration from devices

To find a pool without a cached configuration, a reader scans devices and
reads one valid label from each (8.2, 8.3 with no txg limit). Then:

1. Group the labels by `pool_guid`. Labels with `state` 3 or 4 are auxiliary
   devices, not pool members.
2. Within a pool, group the labels by `top_guid`. For each top-level vdev,
   take its `vdev_tree` from the label with the highest `txg`.
3. Take `vdev_children` and `hole_array` from the label with the highest
   `txg` of the whole pool. Top-level ids that are listed as holes become
   `hole` vdevs. Ids that are neither found nor holes are missing top-level
   vdevs.
4. Build a root vdev (type `root`, GUID = `pool_guid`, `id` 0) whose child
   at index `id` is each top-level `vdev_tree`.
5. Take `name`, `version`, `state`, `hostid`, `hostname`, `comment` and
   `compatibility` from a label of the pool (they are the same in all labels
   of one txg).

The result is an **untrusted** configuration. It is used to open the devices
and find the uberblock (S06 section 5.5).

### 8.5 Which configuration to trust

1. The assembled (or cached) configuration is used only to locate the
   devices and to select the uberblock (S06 5.5).
2. After the uberblock is selected, the label configuration used is the one
   read from **the same leaf device** where that uberblock was found, by rule
   8.3 with `T` = the uberblock's txg. Its `features_for_read` decides whether
   the MOS can be read (S03 section 7).
3. The reader opens the MOS from the uberblock's root block pointer, reads
   the MOS configuration (S08) and **replaces** the untrusted configuration
   with it. The MOS configuration is authoritative for the vdev tree, GUIDs,
   ashift, asize, metaslab array and shift, and every other key. Only device
   paths and device IDs may be taken from the labels, because devices can move.
4. The devices are then validated against the trusted tree. For each leaf,
   with the label chosen by rule 8.3 (`T` = last synced txg):
   - the label's `pool_guid` must equal the pool GUID;
   - the label's `guid` must equal the leaf's GUID in the tree. Accepted
     exceptions: the label's `guid` equals the leaf's `orig_guid` (split in
     progress), or the leaf is a top-level vdev whose GUID equals the label's
     `top_guid` (it became top-level when its mirror sibling was detached);
   - if the label's `split_guid` equals this pool's GUID, the device was split
     off into another pool and does not belong to this one;
   - the label must have a `state`.

   A leaf that fails these checks is treated as unavailable.
5. The sum of the GUIDs of the trusted tree must equal the uberblock's GUID
   sum (S06 5.1). Otherwise devices are missing and the configuration is
   incomplete.

Pool state on import (policy, for tools): `state` 1 or 2 means cleanly
exported or destroyed. `state` 0 with a `hostid` different from the importing
host means the pool may be in use elsewhere. With the multihost property on,
an activity check decides (S32).

### 8.6 Label checksum test vectors

These vectors were computed from the definitions in S02 and section 4, not
taken from pools.

Input: a 114 688-byte nvlist area that is all zero before the checksum record
is filled in (no nvlist). The record holds the magic and the checksum. Words
are listed as integers.

| Label | Writer byte order | Verifier word 0 | w[0] | w[1] | w[2] | w[3] |
|---:|---|---:|---|---|---|---|
| 0 | little | 16 384 | 5a058067f7f08a9c | 4e1c1430a100ae08 | 5a417d2b732e12ae | ec9067a10083250a |
| 0 | big | 16 384 | 7b64c36c686b4f09 | ec41125313803417 | 996e1f57dc2bed14 | 6bc91c7ad419bd0a |
| 1 | little | 278 528 | 18bb512632d2f50b | d97ca7467ff9e7ad | 5e567d3d73413aa0 | 6256b41e1fd34f72 |

The little-endian label-0 record therefore reads, as bytes:
`11 7a 0c b1 7a da 10 02` (magic) followed by `9c 8a f0 f7 67 80 05 5a …`.

## 9. Invariants and ordering rules

- All four labels of a leaf describe the same device: same `pool_guid`,
  `guid` and `top_guid`.
- Labels 0 and 2 ("even") are written before the new uberblocks of a txg and
  labels 1 and 3 ("odd") after them, each group followed by a cache flush.
  The full ordering is in S06 section 6. A label's `txg` may therefore exceed
  the newest durable uberblock's txg. Rule 8.3 handles that.
- Not every label is rewritten every txg. A label is rewritten only when its
  top-level vdev's configuration changes (or on the first sync after an
  import, which rewrites all labels). A label's `txg` may be older than the
  pool's newest uberblock.
- The `vdev_tree` in a leaf's label always describes that leaf's whole
  top-level vdev, including sibling leaves.
- Top-level `id`s never change while a vdev exists. A removed log vdev leaves
  a `hole`, a removed data vdev leaves an `indirect` vertex, so DVA vdev
  numbers stay valid.
- The vdev GUID sum of the tree (S06 5.1) changes whenever a vdev is added,
  removed or replaced.
- Writers never write the blank area or the boot region (except raidz
  expansion scratch use, S31) and never write between A and D.
- When a device grows, labels 2 and 3 are written at the new end. Their
  uberblock rings are copied from label 0 (invalid slots are zeroed) before
  they are relied on.

## 10. Examples

To be filled from golden reference pools (annotated hexdumps of labels 0–3,
the nvlist area, and boot-environment block of a single-disk pool, a mirror
and a raidz1 pool).

## 11. Open questions

| # | Question | Status |
|---|---|---|
| Q1 | The keys `min_alloc`, `max_alloc` (label top level and top-level vdev) and `top_guid` inside every non-root vdev nvlist were found in a recent source version only. Which released versions write them? Readers ignore them; writers may leave them out. Confirm on golden pools. | open |
| Q2 | Rule 8.3 for foreign trailing labels on a grown device was found in a recent source version. Older readers rank all four labels by `txg` only. Confirm that writing pools that older readers can import needs no extra care. | open |
| Q3 | Whole-disk partition layout (2.6) on FreeBSD and macOS, and on illumos disks with 4 KiB sectors. Needed only for locating partition 1 of disks labelled by other tools. | open |
| Q4 | Boot-environment nvlist (version 1) key set and value types beyond the names listed. Not needed for M1. | open |
| Q5 | `errata` is described in the source headers as not stored on disk, but current writers put it in every label. Confirm on golden pools. | open |
| Q6 | `expansion_time` is described in the source headers as not stored, but it is generated into the vdev configuration when non-zero. Confirm whether it reaches labels and the MOS configuration. | open |
| Q7 | Should a reader read leaves marked `offline`, `faulted`, `removed` or `not_present`? | answered (rev. 2): see 6.3, "Which flagged leaves are read" |
| Q8 | `nparity` absent on raidz at pool version ≥ 3: refuse or default to 1? | answered (rev. 2): refuse; see 6.4, "`nparity` validity for raidz" |
| Q9 | When reading a leaf of a top-level vdev, which bound applies: the leaf's data area or the top-level `asize`? Can an `indirect` top-level vdev that no block uses be ignored? | answered (rev. 2): see 2.3, "Which bound applies when reading a leaf", and 6.7 |

## 12. Revision history

| Revision | Date | Change |
|---:|---|---|
| 1 | — | initial draft |
| 2 | 2026-12-01 | 2.3: which bound applies when reading a leaf; 6.3: which flagged leaves are read; 6.4: `nparity` validity for raidz; new 6.7: top-level vertices without devices (holes, missing, indirect); 6.7 renumbered 6.8; open questions Q7–Q9 added as answered |
