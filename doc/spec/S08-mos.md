# S08 — MOS and object directory

| | |
|---|---|
| Revision | 1 |
| Status | draft |
| Needed by | M1 |

## 1. Scope

The **MOS** (meta object set) is the object set referenced by the root block
pointer of the active uberblock (S06). It holds all pool-wide metadata: the
pool configuration, feature objects, the DSL tree (S18), space maps (S14),
block-pointer lists (S16), and other pool-wide records.

This document covers:

- the object types that occur in the MOS;
- the **object directory**: its fixed object number and every entry name, with
  the value form and meaning of each;
- the packed-nvlist objects (pool configuration, spares, cache devices) and
  how the MOS configuration relates to the label configuration;
- the pool properties object;
- the pool history object;
- the persistent error-log objects;
- the order in which a read-only importer reads MOS objects.

It does not cover:

- the object-set root and meta-dnode layout (S09);
- dnodes, bonus buffers and block trees (S10);
- ZAP encoding (S11);
- feature ZAP contents and feature states (S03);
- nvlist encoding (S01);
- the label configuration keys and vdev tree keys in detail (S05);
- the contents of objects owned by other subsystems: they are listed here
  with a pointer to the document that specifies them.

## 2. Conventions

- **Byte order.** Every integer in a MOS object is stored in the byte order of
  the host that wrote the block holding it. The byte order of a block is given
  by the byte-order bit of the block pointer that references it (S07). Bonus
  buffers are stored inside dnode blocks, so their byte order is that of the
  dnode block (S10). The data of byte-stream objects (object types with the
  8-bit byteswap class, such as packed nvlists and the history object) is
  never byte-swapped; any integers inside them define their own byte order.
- **ZAP values.** ZAP entries carry an integer length (1, 2, 4 or 8 bytes) and
  an integer count (S11). In this document "uint64" means integer length 8,
  count 1; "uint64[n]" means integer length 8, count n; "string" means integer
  length 1, count = string length + 1 (the stored bytes include the
  terminating NUL); "bytes[n]" means integer length 1, count n.
- **Object references.** A value described as "object" is a MOS object number.
  Object number 0 is the meta-dnode and is never a valid reference, so 0 means
  "none" where the text says so.
- **Integer keys.** Several MOS ZAPs use names formed from a 64-bit integer:
  the integer written in lowercase hexadecimal, without prefix and without
  leading zeros (the value 0 is written `0`). This form is called a **hex
  key** below. Unless stated otherwise the value of a hex-key entry is a uint64
  equal to the integer in the key.
- **Times** are unsigned seconds since 1970-01-01 00:00:00 UTC unless stated
  otherwise.

## 3. Structures

### 3.1 The MOS object set

| Property | Value |
|---|---|
| Location | root block pointer of the selected uberblock (S06) |
| Object-set type | 1 (meta) (S09) |
| Object 0 | meta-dnode (S09, S10) |
| Object 1 | object directory (3.3) |
| Other objects | allocated freely; found only through references from the object directory, from the configuration nvlist, or from other MOS objects |

### 3.2 Object types used in the MOS

The type numbers are defined in S10 (authoritative); this table lists the ones
that occur in the MOS and where their contents are specified.

| Type | Name in this spec | Data byteswap class | Bonus | Contents |
|---:|---|---|---|---|
| 1 | object directory | ZAP | none | 3.3 |
| 2 | object array | uint64 | none | metaslab array (S13) |
| 3 | packed nvlist | uint8 | type 4, 8 bytes | 3.4 |
| 4 | packed nvlist size | uint64 | — | used only as the bonus type of type 3 |
| 5 | bpobj | uint64 | type 6 | S16 |
| 6 | bpobj header | uint64 | — | bonus type of type 5 (S16) |
| 7 | space map header | uint64 | — | bonus type of space maps (S14) |
| 8 | space map | uint64 | type 7 | S14 |
| 12 | DSL directory | uint64 | type 12, 256 bytes | S18 |
| 13 | DSL directory child map | ZAP | none | S18 |
| 14 | DSL snapshot map | ZAP | none | S18 |
| 15 | DSL properties | ZAP | none | S18 |
| 16 | DSL dataset | uint64 | type 16, 320 bytes | S18 |
| 28 | error log | ZAP | none | 3.7 |
| 29 | pool history | uint8 | type 30, 40 bytes | 3.6 |
| 30 | pool history offsets | uint64 | — | bonus type of type 29 |
| 31 | pool properties | ZAP | none | 3.5 |
| 32 | DSL permissions | ZAP | none | S18, S20 |
| 37 | next-clones map | ZAP | none | S18 |
| 38 | scan queue | ZAP | none | S22 |
| 41 | user holds | ZAP | none | S18; also `tmp_userrefs` (4.3) |
| 42 | dedup table ZAP | ZAP | none | S25 |
| 43 | dedup statistics | ZAP | none | S25 |
| 48 | scan translations | ZAP | none | S22 |
| 50 | deadlist | ZAP | type 51 | S19 |
| 51 | deadlist header | uint64 | — | bonus type of type 50 (S19) |
| 52 | DSL directory clones | ZAP | none | S18 |
| 53 | bpobj sub-object list | uint64 | none | S16 |
| 0xC3 (195) | generic uint64 metadata | uint64 | varies | BRT per-vdev objects (S26), dedup log objects (S25), background-destroy tree (S19) |
| 0xC4 (196) | generic ZAP metadata | ZAP | varies | feature ZAPs (S03), per-vdev ZAPs and their index (S23), log space map index (S15), dedup directories (S25), BRT entry ZAPs (S26), livelist delete queue (S19), extensible DSL directories and datasets (S18) |

Values with bit 7 set (0x80 and above) are the generic "new" types; their
low bits encode the byteswap class and the metadata/encrypted flags (S10).

### 3.3 Object directory

| Property | Value |
|---|---|
| Object number | **1** (fixed) |
| Object type | 1 (object directory) |
| Bonus | none |
| Encoding | ZAP (S11); micro or fat |
| Name normalisation | none |

The object directory maps fixed names to values. Most values are MOS object
numbers. Section 4 lists every entry name.

### 3.4 Packed-nvlist objects

Used for the pool configuration (`config`), the spare list (`spares`) and the
cache-device list (`l2cache`).

| Property | Value |
|---|---|
| Object type | 3 (packed nvlist) |
| Data block size | 16384 bytes (written by all known writers) |
| Bonus type | 4 (packed nvlist size) |
| Bonus length | 8 bytes |
| Compression, checksum | per the normal rules for MOS objects |

**Bonus buffer:**

| Offset | Size | Type | Byte order | Field | Meaning |
|---:|---:|---|---|---|---|
| 0 | 8 | uint64 | dnode block order | packed size | exact length in bytes of the packed nvlist stored at data offset 0 |

**Data:** bytes `[0, packed size)` of the object hold one packed nvlist in the
XDR encoding (S01, encoding byte = 1). Writers write whole 16384-byte blocks
and fill the bytes after the nvlist with zeros up to the next multiple of
16384. Readers read exactly `packed size` bytes and ignore the rest.

#### 3.4.1 Pool configuration (`config`)

The configuration nvlist has the same top-level keys as the label
configuration (S05), with these differences:

| Key | Type (S01) | In label | In MOS config | Meaning |
|---|---|---|---|---|
| `version` | UINT64 | yes | yes | pool version (S03) |
| `name` | STRING | yes | yes | pool name |
| `state` | UINT64 | yes | yes | pool state (S05) |
| `txg` | UINT64 | yes | yes | txg for which this configuration was generated |
| `pool_guid` | UINT64 | yes | yes | pool GUID |
| `errata` | UINT64 | yes | yes | errata number of the writer's in-memory state; 0 normally. Readers ignore it. |
| `min_alloc` | UINT64 | yes | yes | smallest allocation size of the pool (S13) |
| `max_alloc` | UINT64 | yes | yes | largest allocation size of the pool (S13) |
| `comment` | STRING | if set | if set | pool `comment` property |
| `compatibility` | STRING | if set | if set | pool `compatibility` property (S03) |
| `hostid` | UINT64 | if non-zero | if non-zero | host ID of the last writer |
| `hostname` | STRING | yes | yes | host name of the last writer |
| `top_guid` | UINT64 | yes | **no** | GUID of the label's top-level vdev |
| `guid` | UINT64 | yes | **no** | GUID of the label's leaf vdev |
| `is_spare` | UINT64 | if spare | **no** | 1 when the label's vdev is a spare |
| `is_log` | UINT64 | if log | **no** | 1 when the label's vdev is a log device |
| `com.delphix:has_per_vdev_zaps` | BOOLEAN | **no** | yes | the per-vdev ZAPs listed in the vdev tree and in `com.delphix:vdev_zap_map` are valid (S23) |
| `splitcfg` | NVLIST | **no** | during a split | split state (S05) |
| `split_guid` | UINT64 | during a split | during a split | GUID of the original pool of a split |
| `hole_array` | UINT64_ARRAY | if holes | if holes | indices of hole top-level vdevs (S05) |
| `vdev_children` | UINT64 | yes | yes | number of top-level vdevs (including holes) |
| `vdev_tree` | NVLIST | yes | yes | label: the label's top-level vdev only. MOS: the root vdev (type `root`) with **all** top-level vdevs as children. |
| `features_for_read` | NVLIST | yes | yes | active MOS-flagged features (S03 §5.3) |

Vdev nvlists inside the MOS `vdev_tree` may carry these keys, which never
appear in labels:

| Key | Type | Where | Meaning |
|---|---|---|---|
| `com.delphix:vdev_zap_leaf` | UINT64 | leaf vdevs | MOS object of the leaf vdev's ZAP (S23) |
| `com.delphix:vdev_zap_top` | UINT64 | top-level vdevs | MOS object of the top-level vdev's ZAP (S23) |
| `com.klarasystems:vdev_zap_root` | UINT64 | root vdev | MOS object of the root vdev's ZAP; present only while feature `vdev_zaps_v2` is active (S23) |
| `com.datto:resilver_defer` | BOOLEAN | leaf vdevs | a resilver of this vdev is deferred (S22) |

All other vdev keys are as in S05.

**Relation to the labels.**

- The MOS configuration is the authoritative ("trusted") description of the
  pool. The label configuration is used only to find the devices and the
  uberblock.
- After opening the MOS, a reader decodes `config` and builds the vdev tree
  from its `vdev_tree`. It keeps device paths from the labels when the MOS
  values are stale.
- The uberblock's GUID sum (S06) must equal the sum of the `guid` values of all
  vdevs in the MOS vdev tree, modulo 2^64. Otherwise the pool is not opened
  with that uberblock.
- The writer rewrites `config` in every txg in which the vdev configuration
  changes. Its `txg` key is the txg of that rewrite.

#### 3.4.2 Spare and cache lists (`spares`, `l2cache`)

| Entry | nvlist content |
|---|---|
| `spares` | one key `spares`, type NVLIST_ARRAY: one vdev nvlist per hot spare (S05). The array may be empty. |
| `l2cache` | one key `l2cache`, type NVLIST_ARRAY: one vdev nvlist per cache device (S05). The array may be empty. |

### 3.5 Pool properties object (`pool_props`)

| Property | Value |
|---|---|
| Object type | 31 (pool properties) |
| Encoding | ZAP (S11), no normalisation |
| Created | on the first persistent pool property set; absent before |

Each entry is one property:

| Value form | Used for |
|---|---|
| uint64 | numeric and index properties |
| string | string properties and user properties |

- The entry name is the property name. User properties have names that
  contain a colon (S20).
- An entry with a string value of length 0 is never stored. Setting a string
  property to "" removes the entry.
- A missing entry means the property has its default value.
- When a uint64 entry equals the property's default value, tools report the
  source as "default"; otherwise as "local". User properties are always
  "local".

Entries found in pools (the property list and value meanings are in S20):

| Name | Value | Meaning of the stored value |
|---|---|---|
| `bootfs` | uint64 | **object number of the DSL dataset** (S18) of the boot filesystem, not a name. Readers convert it to a dataset name. |
| `delegation` | uint64 | 0 = off, 1 = on |
| `autoreplace` | uint64 | 0 = off, 1 = on |
| `listsnapshots` | uint64 | 0 = off, 1 = on |
| `autoexpand` | uint64 | 0 = off, 1 = on |
| `multihost` | uint64 | 0 = off, 1 = on |
| `autotrim` | uint64 | 0 = off, 1 = on |
| `failmode` | uint64 | 0 = wait, 1 = continue, 2 = panic |
| `dedup_table_quota` | uint64 | S20 |
| `ashift` | uint64 | default ashift for new vdevs (0 = automatic) |
| `dedupditto` | uint64 | obsolete; may exist in old pools; ignored |
| *name containing `:`* | string | user property |

The properties `comment` and `compatibility` are stored in the configuration
nvlist (3.4.1), not here. `version` is stored in the uberblock and the
configuration. `altroot`, `cachefile` and `readonly` are never stored on disk.
`feature@<name>` values are derived from the feature ZAPs (S03).

### 3.6 Pool history object (`history`)

| Property | Value |
|---|---|
| Object type | 29 (pool history), byte stream |
| Data block size | 131072 bytes |
| Bonus type | 30 (pool history offsets) |
| Bonus length | 40 bytes |

**Bonus buffer (history offsets record):**

| Offset | Size | Type | Byte order | Field | Meaning |
|---:|---:|---|---|---|---|
| 0 | 8 | uint64 | dnode block order | create length | byte length of the preserved region at the start of the object (see below); 0 until the first command record is written |
| 8 | 8 | uint64 | dnode block order | physical size | size in bytes of the history area; the ring occupies data offsets `[create length, physical size)` |
| 16 | 8 | uint64 | dnode block order | logical start | logical offset of the oldest record still present |
| 24 | 8 | uint64 | dnode block order | logical end | logical offset one past the newest record |
| 32 | 8 | uint64 | dnode block order | records lost | number of records overwritten so far |

**Address mapping.** Logical offsets grow without bound. Let `C` = create
length and `P` = physical size. A logical offset `L ≥ C` is stored at data
offset

  phys(L) = ((L − C) mod (P − C)) + C.

Logical offsets below `C` are stored at the same data offset. So
`[0, C)` is a fixed region that is never overwritten, and `[C, P)` is a ring.
A record (or its length field) may wrap from the end of the ring
(`P`) to its start (`C`).

**Record format.** Each record is:

| Part | Size | Encoding |
|---|---|---|
| length | 8 | uint64, **always little-endian**, regardless of the host or block byte order: the byte length `n` of the following nvlist |
| body | n | packed nvlist, **native** encoding (S01), in the writer's byte order as stated by its header |

Records are contiguous in logical offset space.

**Valid records.**

- Region `[0, C)`: the records up to and including the first record that has
  the key `history command` (the pool-creation command).
- Ring: the records whose logical offsets lie in `[logical start, logical end)`.
- When a new record does not fit in the ring, the writer discards records from
  the logical start (advancing it by `8 + n` per record) until it fits, and
  adds 1 to "records lost" for each.
- Initial physical size, set at creation:
  P = min(max(⌊D / 1000⌋, 131072), 1073741824), where D is the usable space of
  the pool's normal allocation class in bytes.

**Record nvlist keys** (names are on-disk strings; every key is optional
unless stated):

| Key | Type | Meaning |
|---|---|---|
| `history time` | UINT64 | time of the event (seconds since 1970) — present in all records |
| `history who` | UINT64 | numeric user ID of the requester (command and ioctl records) |
| `history hostname` | STRING | host name of the writer — present in all records written by current software |
| `history zone` | STRING | zone or jail name, when not the global one |
| `history command` | STRING | a command line (command records) |
| `internal_name` | STRING | name of an internal operation (internal records), e.g. `create`, `set`, `snapshot` |
| `history internal str` | STRING | free-text detail of an internal operation |
| `history internal event` | UINT64 | event number of an internal operation in old pools (instead of `internal_name`) |
| `history txg` | UINT64 | txg of an internal operation |
| `dsname` | STRING | full dataset name for dataset-level internal records |
| `dsid` | UINT64 | dataset object number for dataset-level internal records |
| `ioctl` | STRING | name of an ioctl (ioctl records) |
| `in_nvl` | NVLIST | input arguments of an ioctl record |
| `out_nvl` | NVLIST | output of an ioctl record |
| `out_size` | UINT64 | size of an ioctl output that was too large to record |
| `errno` | INT64 | result code of an ioctl record |
| `elapsed_ns` | INT64 | duration of an ioctl in nanoseconds |

A record is a **command record** if it has `history command`, an **internal
record** if it has `internal_name` (or `history internal event`), and an
**ioctl record** if it has `ioctl`. The text of these records is free-form;
readers display it and do not interpret it.

### 3.7 Persistent error logs (`errlog_last`, `errlog_scrub`)

Two error-log objects record blocks that could not be read:

- **last log** (`errlog_last`): errors confirmed by the last completed scrub
  plus errors found since;
- **scrub log** (`errlog_scrub`): errors found by the scrub in progress.

When a scrub completes, the last log is destroyed, the scrub log becomes the
last log, and the scrub entry is set to 0.

Both are objects of type 28 (error log). The directory entries are uint64 and
may be present with value 0, meaning "no log".

The layout depends on whether feature `head_errlog` is enabled (S03).

#### 3.7.1 Classic layout (`head_errlog` not enabled)

One ZAP per log. Each entry is one damaged block:

| Part | Form |
|---|---|
| name | `<objset>:<object>:<level>:<blkid>`, four fields in lowercase hexadecimal without prefix or leading zeros, separated by `:` |
| value | string: a human-readable location such as a path, or the empty string (one NUL byte) if not yet resolved |

Field meanings:

- **objset**: object number of the DSL dataset (S18) whose object set contains
  the block; 0 for the MOS;
- **object**: object number within that object set;
- **level**: indirection level, a signed 64-bit integer printed as its 64-bit
  two's-complement hexadecimal value (negative values are used for special
  blocks such as the object-set root);
- **blkid**: block ID at that level (S10).

#### 3.7.2 Per-dataset layout (`head_errlog` enabled)

Two levels of ZAPs:

| Level | Object type | Entry name | Entry value |
|---|---|---|---|
| top (the object named by the directory entry) | 28 | hex key of the object number of a **head** DSL dataset (S18) | uint64: object number of that dataset's error ZAP |
| per dataset | 28 | `<object>:<level>:<blkid>:<birth>` in lowercase hexadecimal, as in 3.7.1 | string, as in 3.7.1 |

`birth` is the physical birth txg of the damaged block (S07); 0 when it could
not be determined. Errors in snapshots and clones are filed under the head
dataset of the DSL directory of the dataset in which they were found.

Enabling `head_errlog` converts existing classic logs to this layout. Entries
whose dataset or block can no longer be found are dropped during the
conversion.

## 4. Object directory entries

### 4.1 Entry table

"Req." says when the entry must exist: **always** (every pool of the versions
where it exists), **cond.** (exactly when the condition holds), or
**opt.** (may be absent). The "Spec" column names the document that specifies
the referenced object.

| Name | Value | Req. | Meaning | Spec |
|---|---|---|---|---|
| `root_dataset` | uint64 object | always | object number of the **root DSL directory** (not a dataset), type 12 | S18 |
| `config` | uint64 object | always | packed-nvlist object holding the pool configuration | 3.4.1 |
| `sync_bplist` | uint64 object | always | bpobj of deferred frees; created with block size 16384 and compression off | S16 |
| `deflate` | uint64 | version ≥ 3 | 1 = space accounting uses deflated sizes (S21); 0 or absent = raw sizes | S13 |
| `creation_version` | uint64 | opt. (all pools created by current software) | pool version at creation time | S03 |
| `history` | uint64 object | version ≥ 4 (created at pool creation, or on the first history record) | pool history object | 3.6 |
| `errlog_last` | uint64 object or 0 | opt. | last error log | 3.7 |
| `errlog_scrub` | uint64 object or 0 | opt. | scrub error log | 3.7 |
| `pool_props` | uint64 object | opt. | pool properties object | 3.5 |
| `spares` | uint64 object | opt. | packed-nvlist object listing hot spares | 3.4.2 |
| `l2cache` | uint64 object | opt. | packed-nvlist object listing cache devices | 3.4.2 |
| `features_for_read` | uint64 object | version 5000 | feature ZAP (not read-only compatible) | S03 |
| `features_for_write` | uint64 object | version 5000 | feature ZAP (read-only compatible) | S03 |
| `feature_descriptions` | uint64 object | version 5000 | feature description ZAP | S03 |
| `feature_enabled_txg` | uint64 object | cond.: `enabled_txg` enabled (created in the txg that enables it; `enabled_txg` is then active) | feature enable-txg ZAP | S03 |
| `free_bpobj` | uint64 object | version ≥ 26 | bpobj of blocks freed by destroyed datasets, charged to `$FREE` | S16, S19 |
| `bptree_obj` | uint64 object | cond.: `async_destroy` active | background destroy tree (type 0xC3) | S19 |
| `empty_bpobj` | uint64 object | cond.: `empty_bpobj` active | shared empty bpobj | S16 |
| `tmp_userrefs` | uint64 object | opt. (version ≥ 18) | temporary user holds (4.3) | S18 |
| `scan` | uint64[24] | opt. (version ≥ 25) | scan state record | S22 |
| `error_scrub` | uint64[9] | opt. | error-scrub state record | S22 |
| `last_scrubbed_txg` | uint64 | opt. | highest txg covered by the last completed scrub | S22 |
| `org.illumos:checksum_salt` | bytes[32] | opt. (written on the first txg synced by current software) | salt for salted checksums (Skein, Edon-R, BLAKE3) | S02 |
| `com.delphix:vdev_zap_map` | uint64 object | opt. | index of all per-vdev ZAPs (4.4) | S23 |
| `com.delphix:log_spacemap_zap` | uint64 object | cond.: `log_spacemap` active | index of log space maps (4.5) | S15 |
| `com.delphix:removing` | uint64[7] | opt. | device-removal state (4.6) | S30 |
| `com.delphix:obsolete_bpobj` | uint64 object | opt. (only with `obsolete_counts` active) | bpobj of obsolete blocks on indirect vdevs | S30 |
| `com.delphix:condensing_indirect` | uint64[3] | opt. | indirect-mapping condense in progress (4.7) | S30 |
| `com.delphix:zpool_checkpoint` | uint64[27] | cond.: a checkpoint exists | the checkpointed uberblock (4.8) | S32 |
| `com.delphix:deleted_clones` | uint64 object | opt. | livelists waiting to be freed (4.9) | S19 |
| `com.klarasystems:txg_log_time:minutes` | uint64[515] | opt. | txg time database, fine resolution (4.10) | — |
| `com.klarasystems:txg_log_time:days` | uint64[515] | opt. | txg time database, daily resolution (4.10) | — |
| `com.klarasystems:txg_log_time:months` | uint64[515] | opt. | txg time database, monthly resolution (4.10) | — |
| `DDT-statistics` | uint64 object | opt. | dedup statistics object (type 43) | S25 |
| `DDT-<cksum>-<type>-<class>` | uint64 object | opt. | legacy dedup table object (4.2) | S25 |
| `DDT-<cksum>` | uint64 object | opt. | fast-dedup directory (4.2) | S25 |
| `com.fudosecurity:brt:vdev:<vdev>` | uint64 object | opt. | block-reference table of one top-level vdev (4.2) | S26 |
| `scrub_func` | uint64 | legacy | old-style scrub in progress (version < 25 scrub format) | S22 |
| `scrub_queue` | uint64 object | legacy | queue object of an old-style scrub | S22 |
| `scrub_min_txg`, `scrub_max_txg`, `scrub_bookmark`, `scrub_ddt_bookmark`, `scrub_ddt_class_max`, `scrub_errors` | — | legacy | remnants of an old-style scrub; removed when a new scrub finishes | S22 |

Readers must ignore unknown entry names.

### 4.2 Pattern entries

**Dedup tables.** `<cksum>` is the checksum name of the dedup table, exactly as
listed in S02 (`sha256`, `sha512`, `skein`, `blake3`). `<type>` is `zap` (the
only table type). `<class>` is one of `ditto`, `duplicate`, `unique`.

| Name | Where | Value |
|---|---|---|
| `DDT-<cksum>-zap-<class>` | object directory (legacy layout) or inside `DDT-<cksum>` (fast-dedup layout) | dedup table ZAP, type 42 |
| `DDT-<cksum>` | object directory | directory ZAP (type 0xC4) of one fast-dedup table; present only when feature `fast_dedup` is active for that table |
| `version` | inside `DDT-<cksum>` | uint64; 1 |
| `flags` | inside `DDT-<cksum>` | uint64; bit 0 = flat entry format, bit 1 = dedup log present |
| `DDT-log-<cksum>-<n>` | inside `DDT-<cksum>` | dedup log object (type 0xC3), `<n>` = `0` or `1` in decimal |
| `DDT-<cksum>-zap-<class>` | inside `DDT-statistics` | histogram of that table (uint64 array) |

A table uses the legacy layout if the object directory contains any
`DDT-<cksum>-zap-<class>` entry, and the fast-dedup layout if it contains
`DDT-<cksum>`. Entry and histogram formats are in S25.

**Block-reference tables.** `<vdev>` is the top-level vdev index written in
**decimal**. The value is the object number of the per-vdev table object
(type 0xC3, bonus = per-vdev table header). Format in S26.

### 4.3 Temporary user holds (`tmp_userrefs`)

| Property | Value |
|---|---|
| Object type | 41 (user holds) |
| Entry name | `<dataset>-<tag>`: the hex key of the snapshot's DSL dataset object number, a hyphen, then the hold tag |
| Entry value | uint64: time the hold was placed (seconds) |

Each entry mirrors a hold that also exists in the snapshot's own user-hold
ZAP (S18) and is to be released when the holding process ends or the pool is
next imported.

### 4.4 Per-vdev ZAP index (`com.delphix:vdev_zap_map`)

| Property | Value |
|---|---|
| Object type | 0xC4 |
| Entries | one hex-key entry per per-vdev ZAP object: name = hex key of the object number, value = the object number |

It lists every leaf and top-level vdev ZAP, and the root vdev ZAP when
`vdev_zaps_v2` is active. The ZAPs themselves are specified in S23.

### 4.5 Log space map index (`com.delphix:log_spacemap_zap`)

| Property | Value |
|---|---|
| Object type | 0xC4 |
| Entry name | hex key of a txg |
| Entry value | uint64: object number of the log space map written in that txg |

Format and replay rules in S15.

### 4.6 Device-removal state (`com.delphix:removing`)

uint64[7], in this order (meanings in S30):

| Index | Field |
|---:|---|
| 0 | state (scan-state enumeration, S22) |
| 1 | vdev index of the last removal attempted, or 2^64 − 1 if none |
| 2 | vdev index of the last removal completed, or 2^64 − 1 if none |
| 3 | start time |
| 4 | end time |
| 5 | bytes to copy |
| 6 | bytes copied |

### 4.7 Condense state (`com.delphix:condensing_indirect`)

uint64[3]: vdev index of the indirect vdev being condensed; object number of
its previous obsolete space map; object number of the new mapping object
(S30).

### 4.8 Checkpoint (`com.delphix:zpool_checkpoint`)

The value is the checkpointed uberblock stored as an array of uint64: the
uberblock structure of S06 read as consecutive 64-bit words, in field order.
Its txg equals its checkpoint-txg field. Usage in S32.

### 4.9 Livelist delete queue (`com.delphix:deleted_clones`)

| Property | Value |
|---|---|
| Object type | 0xC4 |
| Entries | hex-key entries; each key and value is the object number of a livelist (S19) still to be freed |

The directory entry is removed when the queue becomes empty.

### 4.10 Txg time databases (`com.klarasystems:txg_log_time:*`)

Each value is uint64[515] with this layout:

| Index | Field | Meaning |
|---:|---|---|
| 0 | head | slot index of the oldest valid entry |
| 1 | tail | slot index where the next entry will be written |
| 2 | length | number of valid entries, 0–256 |
| 3 + 2·i | time of slot i | seconds since 1970, i = 0…255 |
| 4 + 2·i | txg of slot i | i = 0…255 |

The valid entries, oldest first, are slots
`(head + k) mod 256` for `k = 0 … length − 1`. Times increase from oldest to
newest. A new entry is added to the months database when at least
30 × 86400 seconds have passed since that database's newest entry, otherwise
to the days database when at least 86400 seconds have passed since its newest
entry, otherwise to the minutes database. An entry whose time equals the newest
entry's time replaces that entry's txg if the txg is larger.

The databases are informational (they map wall-clock times to txgs). Readers
may ignore them.

## 5. Constants

| Name | Value |
|---|---|
| object-directory object number | 1 |
| packed-nvlist block size | 16384 |
| history block size | 131072 |
| history physical size range at creation | 131072 – 1073741824 |
| checksum salt length | 32 bytes |
| scan state record length | 24 × uint64 |
| error-scrub state record length | 9 × uint64 |
| removal state record length | 7 × uint64 |
| condense state record length | 3 × uint64 |
| checkpoint record length | 27 × uint64 (current uberblock size, S06) |
| txg time database record length | 515 × uint64 (3 + 2 × 256) |
| txg time database slots | 256 |

## 6. Algorithms

### 6.1 Reading a packed-nvlist object

1. Read the 8-byte bonus value `n` (byte-swapped if the dnode block is of the
   other byte order).
2. Read bytes `[0, n)` of the object's data.
3. Decode them as an XDR nvlist (S01).

### 6.2 Reading the history

1. Read the 40-byte bonus record.
2. Read the records in `[0, create length)`, then the records in
   `[logical start, logical end)` mapped through phys() (3.6), handling wraps
   at the physical size.
3. For each record read the 8-byte little-endian length, then decode that
   many bytes as a native-encoded nvlist (S01).

### 6.3 Read-only import order

A reader that imports a pool read-only reads MOS objects in this order. A
missing **required** item makes the pool unreadable.

1. **Labels and uberblock** (S05, S06). Every GUID in the label's
   `features_for_read` nvlist must be supported (S03 §7).
2. **MOS** from the uberblock's root block pointer (S07, S09).
3. **Object directory**, object 1.
4. **`config`** (required): decode (6.1); build the vdev tree from the MOS
   `vdev_tree`; check the GUID sum (3.4.1).
5. **Removal state**, if present: `com.delphix:removing`,
   `com.delphix:condensing_indirect`, and the indirect-vdev objects named in
   the vdev tree (S30). These are needed to translate addresses on removed
   vdevs.
6. **Checkpoint**: `com.delphix:zpool_checkpoint`, only when the import asks
   to rewind to the checkpoint (S32).
7. **Features**, if version = 5000: `features_for_read`, `features_for_write`
   and `feature_descriptions` (all required); apply the import checks of S03
   §7. If `enabled_txg` is active, `feature_enabled_txg` is required.
8. **DSL root**: `root_dataset` (required), then the special directories
   (S18 §4.4): `$MOS` (required); `$ORIGIN` and its snapshot (required when
   version ≥ 11); `$FREE` and `free_bpobj` (required when version ≥ 26);
   `com.delphix:obsolete_bpobj` when `obsolete_counts` is active (optional);
   `$LEAK` (optional); `bptree_obj` when `async_destroy` is active (required);
   `empty_bpobj` when `empty_bpobj` is active (required); `tmp_userrefs`
   (optional); `scan` (optional).
9. **Pool values**: `org.illumos:checksum_salt` (needed before verifying any
   block with a salted checksum, S02); `sync_bplist` (required);
   `deflate`; `creation_version`; the txg time databases; `errlog_last`;
   `errlog_scrub`; `last_scrubbed_txg`; `com.delphix:deleted_clones`;
   `history`; `com.delphix:vdev_zap_map`; `pool_props`.
10. **Auxiliary devices**: `spares`, `l2cache` (optional).
11. **Datasets**: walk the DSL tree from `root_dataset` (S18 §6).

Dedup tables (S25) and block-reference tables (S26) are not needed to read
data: deduplicated and cloned blocks are read through their block pointers.
They are needed for writing and for reporting statistics.

## 7. Invariants and ordering rules

- Object 1 of the MOS is always the object directory.
- `root_dataset`, `config` and `sync_bplist` exist in every pool.
- The three feature ZAP entries exist exactly when the pool version is 5000.
- `config` and every label configuration agree on `pool_guid`, `name` and
  `version` for a given txg.
- `com.delphix:has_per_vdev_zaps` is present in `config` exactly when the
  per-vdev ZAPs named in the vdev tree are valid. If
  `com.delphix:vdev_zap_map` exists but the key is absent, the per-vdev ZAPs
  are orphaned and must not be trusted.
- The packed-size bonus of a packed-nvlist object never exceeds the object's
  data length.
- In the history object: `create length ≤ logical start ≤ logical end`, and
  `logical end − logical start < physical size − create length`.
- Error-log directory entries are updated in the same txg as the logs they
  name.
- The txg time database entries are rewritten as whole values.

## 8. Examples

To be filled from golden reference pools.

## 9. Open questions

| # | Question | Status |
|---|---|---|
| Q1 | `com.delphix:zpool_checkpoint`: checkpoints written by software whose uberblock had fewer fields (26 words, before the raidz-reflow word) store a shorter array. Confirm on a golden pool that readers must accept 26 words and treat the missing word as 0. | open |
| Q2 | Value forms of the legacy `scrub_min_txg`, `scrub_max_txg`, `scrub_bookmark`, `scrub_ddt_bookmark`, `scrub_ddt_class_max` and `scrub_errors` entries are not documented; they are only ever deleted. Confirm that readers can ignore them. | open |
| Q3 | `min_alloc` and `max_alloc` in the configuration: confirm from golden pools which writers emit them and whether older readers tolerate them (they are unknown keys to older software). | open |
| Q4 | Pool property `dedup_table_quota`: encoding of `auto` and `none` (to be specified in S20). | open (S20) |
| Q5 | The history record key `history internal event` appears only in very old pools; its event-number table is not specified. Readers display the number. | open |
