# S20 — Properties

| | |
|---|---|
| Revision | 1 |
| Status | draft |
| Needed by | M6 (reading in M1) |

## 1. Scope

A **property** is a named value attached to a dataset (filesystem, volume,
snapshot) or to the pool. This document covers:

- every native dataset property of OpenZFS 2.2 that applies to filesystems,
  volumes or snapshots, with the properties added by later releases marked by
  version: name, kind, on-disk encoding, default, dataset types, class
  (inheritable, local only, set once, read-only), validity rules;
- where each value is stored: the DSL properties ZAP (S18 §5), a DSL record
  field, the volume object set (S12), the filesystem master node (S33), the
  encryption key object (S28), or nowhere (computed);
- how read-only properties are derived from the DSL records;
- the storage forms of local, received and explicitly inherited values, the
  `$hasrecvd` marker, user properties, snapshot properties and delegated
  permissions;
- the write rules for setting and inheriting a property in a txg, including
  the record fields and space accounting that change with `quota`,
  `reservation`, `refquota`, `refreservation` and `volsize`, the features a
  value activates, and the history records;
- every pool property: where it is stored (pool properties object, MOS
  configuration and labels, uberblock, or nowhere), its encoding, default and
  set rules, and the history record of a pool property change;
- which property values a writer applies when it writes blocks, by reference
  to the block pointer fields of S02, S04 and S07.

It extends S08 §3.5 (pool properties object) and S18 §5 (properties ZAP,
effective value lookup) and does not repeat them.

Not covered here:

- ZAP encoding (S11); nvlist encoding (S01);
- the record layouts of DSL directories and datasets (S18 §3);
- feature flags, their states and the `feature@` pool properties (S03);
- filesystem master node entries (`version`, `normalization`, `utf8only`,
  `casesensitivity`, default quotas): S33;
- user, group and project accounting and quotas (`userused@…`,
  `userquota@…` and the related names): S37;
- encryption parameters stored in the key object: S28;
- send streams and the property nvlists they carry: S24;
- intent-log behaviour selected by `sync` and `logbias`: S17.

## 2. Conventions

- Integers are unsigned 64-bit unless stated otherwise. ZAP value forms are as
  in S08 §2: **uint64** (integer length 8, count 1) and **string** (integer
  length 1, count = bytes including the terminating NUL).
- **Kind** of a property:
  - **index**: a uint64 chosen from a fixed table of names and numbers (§4);
  - **number**: a uint64 with a numeric meaning (bytes, counts, times);
  - **string**: a byte string.
  Index and number properties are stored as uint64, string properties as
  string (S18 §5.2).
- **Types** column: **F** filesystem, **V** volume, **S** snapshot. A letter
  means the property is defined for that type; a snapshot letter means the
  value is reported for snapshots (by lookup through the snapshot's directory,
  S18 §5.3), not that it can be set on a snapshot.
- **Class** column:
  - **I**: settable and inheritable. A value set on a directory applies to
    its descendants unless they have their own (S18 §5.3).
  - **L**: settable, not inheritable. The lookup stops at the dataset's own
    directory (and, for a snapshot, at its own snapshot properties ZAP).
  - **O**: set once, at creation only. Reported through the same lookup as
    **I** (the lookup treats these names as inheritable), but the value is
    normally kept outside the properties ZAP (§5.2).
  - **R**: read-only. Never stored as a property; computed (§5.3).
- "2^64−1" denotes 18446744073709551615 (all bits set).
- "Reference software" means OpenZFS. Versions are named where behaviour
  differs: "2.2" is OpenZFS 2.2.0; "2.2.4", "2.3", "2.4" are later releases;
  "dev" means present in development sources after 2.4 and not in a release
  examined for this revision.

## 3. Structures

### 3.1 Where values live

| Store | Holds | Spec |
|---|---|---|
| directory properties ZAP (directory offset 80) | local, received and explicit-inherit entries of every settable dataset property not listed below; user properties; `$hasrecvd` | S18 §5.2, §6.2 |
| snapshot properties ZAP (dataset offset 264) | user properties set on a snapshot, local or received; `$hasrecvd` | §3.3 |
| directory record fields `quota`, `reservation` (offsets 64, 72) | the effective values of `quota` and `reservation`, kept equal to the lookup result | §6.8 |
| volume ZAP entry `size` | `volsize` | S12 §3.2 |
| data block size of volume object 1 | `volblocksize` | S12 §3.3 |
| filesystem master node | `version`, `normalization`, `utf8only`, `casesensitivity`; from 2.4 the six `default…quota` properties | S33 |
| DSL crypto key object | `encryption`, `keyformat`, `pbkdf2iters`, `pbkdf2salt` | S28 |
| directory delegation ZAP (directory offset 88) | delegated permissions | §3.4 |
| pool properties object (`pool_props`) | settable pool properties except those below; pool user properties | S08 §3.5, §3.5 |
| MOS configuration and labels | pool `comment`, `compatibility` | S05, S08 §3.4.1 |
| uberblock and configuration `version` | pool `version` | S05, S06 |
| feature ZAPs | pool `feature@…` | S03 |
| nowhere | read-only dataset and pool properties; pool `altroot`, `cachefile`, `readonly` | §5.3, §7.3 |

The dataset record has **no** field for `refquota` or `refreservation`: both
live only in the properties ZAP. Software keeps their effective values in
memory and applies them to accounting (§6.9).

### 3.2 Properties ZAP entries

The entry forms (`p`, `p$recvd`, `p$inherit`, `p$iuv`, `$hasrecvd`) and the
lookup are specified in S18 §5.2–§5.3. Additional rules:

| Rule | Value |
|---|---|
| property name length (the base name `p`) | at most 255 bytes (the name plus NUL fits in 256) |
| string value length, pool version ≥ 16 | at most 8191 bytes before the NUL (8192 with it) |
| string value length, pool version < 16 | at most 1023 bytes before the NUL |
| entry name used for a native property | the canonical property name of §5 (never a short alias such as `compress` or `recsize`) |
| number of `$` characters in a native or user property name | 0 (user names cannot contain `$`, §6.4) |
| ZAP object type | 15 (DSL properties); no normalisation |
| value form of `p$inherit` and `$hasrecvd` | uint64 0 |
| value form of `p$recvd` | the same form as `p` would have |
| value form of `p$iuv` | uint64 (index properties only) |

**Defaults are not stored.** A missing entry means "inherit or default". An
entry whose value equals the default is still a local (or received) value.

**`$iuv` cases** (S18 §5.2). When a local value is stored, the writer checks
this table. For a listed value it stores the value in `p$iuv` and the
property's **default** in `p`; for any other value of that property it
removes `p$iuv`.

| Property | Values stored through `p$iuv` | Stored in `p` | First release |
|---|---|---|---|
| `redundant_metadata` | `some` (2), `none` (3) | 0 (`all`) | 2.2 |
| `snapdir` | `disabled` (2) | 0 (`hidden`) | 2.3 |

### 3.3 Snapshot properties object

| Property | Value |
|---|---|
| Object | ZAP, object type 15, referenced from the snapshot's dataset record offset 264 |
| Pool version | ≥ 12 |
| Created | in the txg of the first set (local or received) of a property on that snapshot |
| Destroyed | in the txg in which a change leaves it with no entries: the field is set to 0 and the object freed |
| Entries | the forms of S18 §5.2, for user properties only (§6.5), plus `$hasrecvd` |

### 3.4 Delegated permissions

The delegation ZAP of a directory (type 32, S18 §3.6) maps a **who key** to
the object of a second type-32 ZAP (the permission set). The permission set's
entry names are permission names, each with value uint64 0. Pool version
≥ 8 (delegated permissions); honoured only while pool property `delegation`
is on.

**Who key** (at most 127 bytes; `$` is the field separator):

| Form | Meaning |
|---|---|
| `u` *c* `$` *uid* | permissions granted to user *uid* (decimal) |
| `g` *c* `$` *gid* | permissions granted to group *gid* (decimal) |
| `e` *c* `$` | permissions granted to everyone |
| `c-$` | permissions given to the creator of a new descendant (create-time permissions) |
| `s-$` *name* | members of the named permission set *name* (*name* begins with `@`) |
| `U`, `G`, `E`, `C`, `S` in place of the lower-case letter | the same subject, but the entries are names of permission sets (each beginning with `@`) rather than permissions |

*c* is `l` (applies to this dataset only) or `d` (applies to descendants
only). A grant for both is stored as two keys.

**Permission names**: `allow`, `bookmark`, `change-key`, `clone`, `create`,
`destroy`, `diff`, `groupobjquota`, `groupobjused`, `groupquota`,
`groupused`, `hold`, `load-key`, `mount`, `projectobjquota`,
`projectobjused`, `projectquota`, `projectused`, `promote`, `receive`,
`receive:append`, `release`, `rename`, `rollback`, `send`, `send:raw`,
`send:encrypted`, `share`, `snapshot`, `userobjquota`, `userobjused`,
`userprop`, `userquota`, `userused`, `vscan`; or the name of a settable
native property of §5 (permission to set it); or `@`*set*.

**Create-time permissions** (S18 §6.6 step 4). When a dataset is created
by user *uid* (pool version ≥ 8), for each ancestor directory that has a
delegation ZAP, nearest first: if it has key `c-$`, every permission name in
that set is added (value 0) to the new directory's set under key `ul$`*uid*;
if it has `C-$`, every entry is added likewise under `Ul$`*uid*. The new
directory's delegation ZAP and the sets are created when first needed.

### 3.5 Pool properties object

Layout and value forms: S08 §3.5. Additional rules:

| Rule | Value |
|---|---|
| object directory entry | `pool_props` → the object (type 31) |
| created | in the txg of the first `zpool set` (or pool creation with properties) of a property that is stored here |
| user property names | the rules of §6.4 (at least one `:`, characters `a–z 0–9 - _ . :`) |
| user property value length | at most 8191 bytes before the NUL |
| setting a string value to "" | removes the entry |
| unknown names | ignored by readers; kept by writers |

## 4. Constants and enumerations

### 4.1 Boolean index values

Used by every property whose values are `on | off` (dataset) or
`on | off` (pool), and by `mounted`/`defer_destroy` (`yes`/`no`):

| Name | Value |
|---|---:|
| `off` (`no`) | 0 |
| `on` (`yes`) | 1 |

### 4.2 `checksum`

Values are the algorithm numbers of S02 §3.

| Name | Value |
|---|---:|
| `on` | 1 |
| `off` | 2 |
| `fletcher2` | 6 |
| `fletcher4` | 7 |
| `sha256` | 8 |
| `noparity` | 10 |
| `sha512` | 11 |
| `skein` | 12 |
| `edonr` | 13 |
| `blake3` | 14 |

Default 1 (`on`), which means fletcher4 (7) when a block is written (S02 §3).

### 4.3 `dedup`

Low 8 bits: a checksum algorithm number (S02 §3), with 1 meaning "the pool's
dedup checksum", which is sha256 (8). Bit 8 (value 256): verify flag (compare
contents on a dedup match).

| Name | Value |
|---|---:|
| `on` | 1 |
| `off` | 2 |
| `verify` | 257 |
| `sha256` | 8 |
| `sha256,verify` | 264 |
| `sha512` | 11 |
| `sha512,verify` | 267 |
| `skein` | 12 |
| `skein,verify` | 268 |
| `edonr,verify` | 269 |
| `blake3` | 14 |
| `blake3,verify` | 270 |

Default 2 (`off`). `edonr` without verify is not a valid value (Edon-R is not
dedup-capable, S02 §3).

### 4.4 `compression`

The stored value combines an algorithm number (S04 §2) in bits 0–6 and a level
code in bits 7 and up:

  value = algorithm + 128 × level

Level 0 means "the algorithm's default level". Only zstd uses a non-zero
level in stored property values; gzip levels are distinct algorithm numbers.

| Name | Algorithm | Level code | Stored value |
|---|---:|---:|---:|
| `on` | 1 | 0 | 1 |
| `off` | 2 | 0 | 2 |
| `lzjb` | 3 | 0 | 3 |
| `gzip` (= `gzip-6`) | 10 | 0 | 10 |
| `gzip-1` … `gzip-9` | 5 … 13 | 0 | 5 … 13 |
| `zle` | 14 | 0 | 14 |
| `lz4` | 15 | 0 | 15 |
| `zstd` | 16 | 0 | 16 |
| `zstd-1` … `zstd-19` | 16 | 1 … 19 | 144 … 2448 (16 + 128 N) |
| `zstd-fast` (= `zstd-fast-1`) | 16 | 103 | 13200 |
| `zstd-fast-1` … `zstd-fast-10` | 16 | 103 … 112 | 13200 … 14352 |
| `zstd-fast-20`, `-30`, … `-100` | 16 | 113 … 121 | 14480 … 15504 |
| `zstd-fast-500` | 16 | 122 | 15632 |
| `zstd-fast-1000` | 16 | 123 | 15760 |

The level codes are those of S04 §9.1. Default 1 (`on`) since 2.2; it was 2
(`off`) before 2.2, so a dataset with no `compression` entry anywhere on its
path compresses with 2.2 and later software and not with older software.

Resolution when a block is written: algorithm 1 becomes lz4 (15) when
`lz4_compress` is enabled, else lzjb (3) (S04 §6). zstd with level code 0
compresses at level 3. The level code of a zstd block is recorded in its
header (S04 §9.2).

### 4.5 Other index enumerations

| Property | Names and values | Default |
|---|---|---|
| `aclinherit` | `discard` 0, `noallow` 1, `restricted` 4, `passthrough` 3, `passthrough-x` 5; alias `secure` = 4 | 4 |
| `aclmode` | `discard` 0, `groupmask` 2, `passthrough` 3, `restricted` 4 | 0 |
| `acltype` | `off` 0, `posix` 1, `nfsv4` 2; aliases `disabled` = 0, `noacl` = 0, `posixacl` = 1 | platform: 0 on Linux, 2 elsewhere |
| `canmount` | `off` 0, `on` 1, `noauto` 2 | 1 |
| `casesensitivity` | `sensitive` 0, `insensitive` 1, `mixed` 2 | 0 |
| `copies` | `1` 1, `2` 2, `3` 3 | 1 |
| `direct` (2.3) | `disabled` 0, `standard` 1, `always` 2 | 1 |
| `dnodesize` | `legacy` 0, `auto` 1, `1k` 1024, `2k` 2048, `4k` 4096, `8k` 8192, `16k` 16384 | 0 |
| `encryption` | `on` 1, `off` 2, `aes-128-ccm` 3, `aes-192-ccm` 4, `aes-256-ccm` 5, `aes-128-gcm` 6, `aes-192-gcm` 7, `aes-256-gcm` 8; `on` means 8 | 2 |
| `keyformat` | `none` 0, `raw` 1, `hex` 2, `passphrase` 3 | 0 |
| `keystatus` | `none` 0, `unavailable` 1, `available` 2 | 0 |
| `logbias` | `latency` 0, `throughput` 1 | 0 |
| `normalization` | `none` 0, `formD` 16, `formKD` 32, `formC` 80, `formKC` 96 | 0 |
| `prefetch` (2.2.4) | `none` 0, `metadata` 1, `all` 2 | 2 |
| `primarycache`, `secondarycache` | `none` 0, `metadata` 1, `all` 2 | 2 |
| `redundant_metadata` | `all` 0, `most` 1, `some` 2, `none` 3 | 0 |
| `snapdev` | `hidden` 0, `visible` 1 | 0 |
| `snapdir` | `hidden` 0, `visible` 1, `disabled` 2 (2.3) | 0 |
| `sync` | `standard` 0, `always` 1, `disabled` 2 | 0 |
| `version` (filesystem) | `1` … `5`; `current` = 5 | current |
| `volmode` | `default` 0, `full` 1, `geom` 1, `dev` 2, `none` 3 | 0 |
| `xattr` | `off` 0, `dir` 1, `sa` 2; `on` = 1 in 2.2, `on` = 2 from 2.3 | 1 in 2.2; 2 from 2.3 |
| boolean properties (§4.1) | `off` 0, `on` 1 | per property (§5.1) |

Writers store only values from these tables. A reader that finds an unknown
value in an index property treats it as unknown (it still reports the number);
for the `$iuv` cases it falls back to `p` (S18 §5.3).

### 4.6 Numeric limits

| Item | Value |
|---|---|
| minimum block size (`recordsize`, `volblocksize`) | 512 |
| maximum block size without `large_blocks` | 131072 |
| maximum block size with `large_blocks` | 16777216 (reference software on 32-bit hosts: 1048576) |
| default `recordsize` | 131072 |
| default `volblocksize` | 16384 |
| `special_small_blocks` range | 0, or a power of two from 512 to the pool's maximum block size (2.2, 2.3); any value 0 … 16777216 (2.4) |
| `copies` with encryption | at most 2 |
| default and minimum `pbkdf2iters` (passphrase keys) | 350000 and 100000 |
| unlimited `filesystem_limit`, `snapshot_limit` | 2^64−1 ("none") |
| unlimited `quota`, `refquota`, `reservation`, `refreservation` | 0 ("none") |
| pool `comment` length | at most 32 bytes, printable characters only |
| pool `ashift` | 0 (automatic) or 9 … 16 |
| pool `failmode` | 0 … 2 |

## 5. Dataset property catalogue

### 5.1 Settable properties stored in the properties ZAP

| Property | Kind | Types | Class | Default | Value rules |
|---|---|---|---|---|---|
| `aclinherit` | index | F | I | 4 | §4.5; `passthrough-x` needs pool version ≥ 14 |
| `aclmode` | index | F | I | 0 | §4.5 |
| `acltype` | index | F S | I | platform (§4.5) | §4.5 |
| `atime` | index | F | I | 1 | boolean |
| `canmount` | index | F | L | 1 | §4.5 |
| `checksum` | index | F V | I | 1 | §4.2; values 11–14 need the matching feature enabled (§6.7) |
| `compression` | index | F V | I | 1 (2.2) | §4.4; gzip needs pool version ≥ 5, zle ≥ 20, lz4 feature `lz4_compress` enabled, zstd feature `zstd_compress` enabled |
| `context`, `fscontext`, `defcontext`, `rootcontext` | string | F V S | L | `none` | SELinux labels; not interpreted on disk |
| `copies` | index | F V | I | 1 | 1–3; needs pool version ≥ 2; at most 2 on encrypted datasets |
| `dedup` | index | F V | I | 2 | §4.3; needs pool version ≥ 21; values with algorithms 11–14 need the feature enabled |
| `devices` | index | F S | I | 1 | boolean |
| `direct` (2.3) | index | F | I | 1 | §4.5 |
| `dnodesize` | index | F | I | 0 | §4.5; any value other than `legacy` needs `large_dnode` enabled |
| `exec` | index | F S | I | 1 | boolean |
| `filesystem_limit` | number | F | L | 2^64−1 | count; a value other than 2^64−1 needs `filesystem_limits` enabled (§6.12) |
| `keylocation` | string | F V | L | `none` | only on an encryption root: `prompt`, a `file://` URI, or an `http(s)://` URL (S28) |
| `logbias` | index | F V | I | 0 | §4.5 |
| `longname` (2.3) | index | F | I | 0 | boolean; `on` needs feature `longname` enabled |
| `mlslabel` | string | F V S | I | `none` | sensitivity label; not interpreted on disk |
| `mountpoint` | string | F | I | `/` (§6.1) | an absolute path, `legacy` or `none` |
| `nbmand` | index | F S | I | 0 | boolean |
| `overlay` | index | F | I | 1 | boolean |
| `prefetch` (2.2.4) | index | F V S | I | 2 | §4.5 |
| `primarycache`, `secondarycache` | index | F V S | I | 2 | §4.5 |
| `quota` | number | F | L | 0 | bytes; 0 = none; **also** directory field `quota` (§6.8) |
| `readonly` | index | F V | I | 0 | boolean |
| `recordsize` | number | F | I | 131072 | power of two, 512 … maximum block size (§4.6); above 131072 needs `large_blocks` enabled |
| `redundant_metadata` | index | F V | I | 0 | §4.5; values 2 and 3 stored through `$iuv` (§3.2) |
| `refquota` | number | F | L | 0 | bytes; 0 = none; needs pool version ≥ 9 (§6.9) |
| `refreservation` | number | F V | L | 0 | bytes; 0 = none; needs pool version ≥ 9 (§6.9, §6.11) |
| `relatime` | index | F | I | 1 (from 2.3 on FreeBSD: 0) | boolean |
| `reservation` | number | F V | L | 0 | bytes; 0 = none; **also** directory field `reservation` (§6.8) |
| `setuid` | index | F S | I | 1 | boolean |
| `sharenfs`, `sharesmb` | string | F | I | `off` | `on`, `off` or share options; `sharesmb` needs filesystem version ≥ 3 |
| `snapdev` | index | F V | I | 0 | §4.5 |
| `snapdir` | index | F | I | 0 | §4.5; value 2 stored through `$iuv` |
| `snapshot_limit` | number | F V | L | 2^64−1 | count; as `filesystem_limit` |
| `special_small_blocks` | number | F (2.2, 2.3); F V (2.4) | I | 0 | §4.6 |
| `sync` | index | F V | I | 0 | §4.5 |
| `volmode` | index | F V | I | 0 | §4.5 |
| `volthreading` (2.3) | index | V | L | 1 | boolean |
| `vscan` | index | F | I | 0 | boolean |
| `xattr` | index | F S | I | 1 (2.2), 2 (2.3) | §4.5 |
| `zoned` (Linux and others) / `jailed` (FreeBSD) | index | F | I | 0 | boolean. The **same** property has a different name, and therefore a different ZAP key, on FreeBSD. |
| `zoned_uid` (dev) | number | F | I | 0 | user ID; 0 = none |
| `iscsioptions`, `stmf_sbd_lu` | string | V | I | (none) | hidden, legacy volume-sharing data; preserved, not interpreted |
| *user property* | string | F V S | I | (none) | §6.4 |

### 5.2 Settable properties stored elsewhere

These names are never written to a properties ZAP by a correct writer.

| Property | Kind | Types | Class | Default | Stored in | Rules |
|---|---|---|---|---|---|---|
| `volsize` | number | V S | L | (required at creation) | volume ZAP `size` (S12 §3.2) | > 0; a multiple of `volblocksize`; not settable on a snapshot; cannot be inherited (§6.11) |
| `volblocksize` | number | V | O | 16384 | data block size of volume object 1 (S12 §3.3) | power of two 512 … maximum block size; above 131072 needs `large_blocks` enabled; fixed at creation |
| `version` | index | F S | L | current (5) | master node (S33) | can only be raised; cannot be inherited |
| `normalization` | index | F S | O | 0 | master node (S33) | a non-zero value forces `utf8only` = 1 |
| `utf8only` | index | F S | O | 0 | master node (S33) | boolean |
| `casesensitivity` | index | F S | O | 0 | master node (S33) | value 1 also sets dataset flag bit 16 at creation (S18 §3.3) |
| `defaultuserquota`, `defaultgroupquota`, `defaultprojectquota`, `defaultuserobjquota`, `defaultgroupobjquota`, `defaultprojectobjquota` (2.4) | number | F S | L | 0 | master node (S33) | 0 = none |
| `encryption` | index | F V S | O | 2 | crypto key object (S28) | §4.5 |
| `keyformat` | index | F V | O | 0 | crypto key object (S28) | §4.5 |
| `pbkdf2iters` | number | F V | O | 0 | crypto key object (S28) | ≥ 100000 for passphrase keys |
| `pbkdf2salt` (hidden) | number | F V | O | 0 | crypto key object (S28) | generated |

At creation the reference software removes the master-node and key-object
names from the property list before it stores the rest in the properties ZAP
(S18 §6.6 step 7). `volsize` and `volblocksize` are removed likewise (S12).

### 5.3 Read-only properties

Computed from the records named; never stored as properties. Field names are
those of S18 §3.2 (directory, "dir") and §3.3 (dataset, "ds").

| Property | Types | Value |
|---|---|---|
| `type` | F V S | `filesystem`, `volume` or `snapshot` (S18 §4.5, §3.3) |
| `name` (hidden) | F V S | full name (S18 §6.1) |
| `creation` | F V S | ds creation time |
| `createtxg` | F V S | ds creation txg |
| `guid` | F V S | ds GUID |
| `objsetid` | F V S | the dataset's MOS object number |
| `used` | F V S | head: dir `used`; snapshot: ds `unique` |
| `usedbydataset` | F V | dir breakdown[0] (only when dir flags bit 0 is set; otherwise not reported) |
| `usedbysnapshots` | F V | dir breakdown[1] |
| `usedbychildren` | F V | dir breakdown[2] + breakdown[3] |
| `usedbyrefreservation` | F V | dir breakdown[4] |
| `referenced` | F V S | ds `referenced` |
| `logicalreferenced` | F V S | ds `uncompressed` |
| `logicalused` | F V | dir `uncompressed` |
| `compressratio` | F V S | head: dir ratio; snapshot: ds ratio (S18 §3.2: ⌊uncompressed × 100 / compressed⌋, 100 when compressed = 0) |
| `refcompressratio` | F V S | ds ratio |
| `available` | F V | §6.10 |
| `written` | F V S | when ds `previous snapshot` P ≠ 0: X.referenced − P.referenced + used of X's whole deadlist (S19). Not reported when P = 0. |
| `written@`*snap*, `written#`*bookmark* | F V S | the same quantity relative to an older snapshot or bookmark (S19) |
| `origin` | F V | for a clone only: full name of the dir `origin` snapshot |
| `clones` | S | names of the directories of the datasets in the snapshot's next-clones ZAP; reported only when that ZAP has exactly `children` − 1 entries |
| `numclones` (hidden) | S | ds `children` − 1 |
| `userrefs` | S | number of entries in the user-hold ZAP (0 when the field is 0) |
| `defer_destroy` | S | ds flags bit 3 |
| `inconsistent` (hidden) | F V S | ds flags bit 0 |
| `unique` (hidden) | F V S | ds `unique` |
| `prevsnap` (hidden) | F V | full name of ds `previous snapshot`, unless it is `$ORIGIN@$ORIGIN` or 0 |
| `filesystem_count` | F | dir ZAP entry `com.joyent:filesystem_count`; not reported if absent |
| `snapshot_count` | F V | dir ZAP entry `com.joyent:snapshot_count`; not reported if absent |
| `snapshots_changed` | F V | seconds word of dir ZAP entry `com.ixsystems:snapshots_changed`; 0 if absent |
| `snapshots_changed_nsecs` (dev) | F V | seconds × 10^9 + nanoseconds of the same entry |
| `receive_resume_token` | F V | built from the resumable-receive entries of the head or of its hidden `%recv` child (S24) |
| `redacted` (hidden) | F V S | 1 if the dataset has the `com.delphix:redacted_datasets` entry |
| `redact_snaps` | F V S | the uint64 array value of that entry (snapshot GUIDs) |
| `encryptionroot` | F V S | name of the directory named by the key object's root entry (S28) |
| `keystatus` | F V S | run-time state of the wrapping key; reported only for encrypted datasets |
| `keyguid` (hidden), `ivsetguid` (hidden) | F V S | key object GUID; ds ZAP entry `com.datto:ivset_guid` (S28) |
| `useraccounting` (hidden) | F V S | object-set accounting flags (S09 §3.3) |
| `mounted` | F | run-time state |
| `volsize` of a snapshot | S | the snapshot's own volume ZAP `size` (S12) |
| `refquota`, `refreservation` of a snapshot | S | reported as 0 |
| `remaptxg` | — | obsolete; never stored or reported |
| `userused@`…, `userquota@`…, `groupused@`…, `projectquota@`… and the `obj` forms | F | S37 |

### 5.4 Behaviour that differs by release or platform

| Item | Difference |
|---|---|
| `compression` default | 2 (`off`) before 2.2; 1 (`on`) from 2.2 |
| `xattr` default and meaning of `on` | 2.2: default 1 (`dir`), `on` = 1. From 2.3: default 2 (`sa`), `on` = 2. Stored numbers keep their meaning; only an **absent** value changes meaning. |
| `acltype` default | 0 on Linux, 2 on FreeBSD and illumos |
| `relatime` default | 1, except 0 on FreeBSD from 2.3 |
| `zoned` / `jailed` | one property; ZAP key `zoned` except on FreeBSD (`jailed`) |
| `special_small_blocks` | filesystems only before 2.4; filesystems and volumes from 2.4 |
| `snapdir` `disabled` | from 2.3 (through `$iuv`) |
| `prefetch` | from 2.2.4 |
| `direct`, `longname`, `volthreading` | from 2.3 |
| `default…quota` | from 2.4 (master node) |

Writers preserve every properties-ZAP entry they do not know, including
entries with unknown `$` suffixes.

## 6. Algorithms

### 6.1 Effective value

The lookup is S18 §5.3. Additional rules:

1. Read-only properties (§5.3) are never looked up in a ZAP. Properties of
   §5.2 are read from their store, not from the ZAP.
2. Which names are inheritable is given by the class of §5: **I** and **O**
   are inheritable, **L** and **R** are not; user properties are inheritable.
3. **`$hasrecvd` lookup.** The reference software looks up `$hasrecvd` with
   the user-property rules: it is found if the dataset's own ZAP (snapshot
   ZAP for a snapshot) **or the ZAP of any ancestor directory** has it. A
   writer that reproduces reference behaviour applies the same search
   wherever §6.2 tests "has received properties".
4. **`mountpoint`.** If the lookup finds a value beginning with `/` at
   directory A while looking up dataset X, the reported path is that value
   followed by `/` and the part of X's name below A (nothing when A is X's
   own directory or the value came from a received entry at X). A value `/`
   followed by a non-empty remainder contributes no extra `/`. The pool's
   `altroot`, if any, is prefixed. `legacy` and `none` are reported as is.
   Example: `tank/a` has local `mountpoint=/srv`; then `tank/a/b/c` reports
   `/srv/b/c`; with no value anywhere, `tank/a` reports `/tank/a` (default
   `/` at the pool's root directory).
5. **`snapshot`** lookups use the snapshot ZAP first and only for user
   properties a local or received value can be found there (§6.5).

### 6.2 ZAP operations of a property change

A property change has a **source**. The writer applies these operations to
the properties ZAP Z of the dataset's directory (or to the snapshot ZAP of a
snapshot, §6.5), all in one txg, in pass 1 (S16 §5.6 rule 1):

| Source | Used by | Operations on Z |
|---|---|---|
| **local** | `zfs set`, properties given at creation | remove `p$inherit`; write `p` = value; then the `$iuv` rule of §3.2 (write `p$iuv` and replace `p` by the default, or remove `p$iuv`) |
| **received** | `zfs receive` | write `p$recvd` = value. `p`, `p$inherit` and `p$iuv` are not touched. |
| **inherited** (explicit) | `zfs inherit` | remove `p`; remove `p$iuv`; if the dataset has received properties (§6.1 rule 3) and pool version ≥ 22: write `p$inherit` = 0 |
| **revert to received** | `zfs inherit -S` | remove `p`; remove `p$inherit` (so `p$recvd`, if any, becomes effective). The reference software does **not** remove `p$iuv` here (Q2). |
| **clear received** | a receive that replaces received values | remove `p$recvd` |
| **clear all** | (internal) | remove `p`, `p$inherit` and `p$recvd` |

- At pool version < 22 there are no received entries: a received change is
  applied as local, and every removal form acts as "revert to received"
  (remove `p` and `p$inherit`).
- `zfs inherit` is refused for properties of class **L** and **O** and for
  `volsize` and `version`; `zfs inherit -S` is allowed for class **L** (for
  example `quota`), reverting to the received value or the default.
- A change that leaves the effective value unchanged still writes the entries
  and a history record (§6.13).
- One request may change several properties of one dataset. The reference
  software applies `quota`, `reservation`, `refquota`, `refreservation`,
  `volsize`, `volmode` and `snapdev` each in a txg of its own, runs the
  activations of §6.7 and §6.12 as separate steps, and then writes all other
  properties of the request together in one txg. The order of those txgs is
  not significant on disk.
- `zfs inherit` of a class **O** property is refused by the tool; the
  kernel-level check refuses only class **L**.
- After the ZAP operations, the properties that have record fields or
  accounting effects are updated in the same txg from the new **effective**
  value (§6.8, §6.9).

### 6.3 Received properties and `$hasrecvd`

Rules visible on disk (pool version ≥ 22):

1. A receive that carries properties first ensures the target has received
   properties: if the lookup of §6.1 rule 3 finds no `$hasrecvd`, it writes
   `$hasrecvd` = 0 (a local write into the target's own ZAP).
2. When the target had **no** `$hasrecvd` before (the first such receive into
   an existing dataset), all **local** values of the dataset (entries `p` and
   `p$inherit` in its own ZAP) are removed before the received values are
   written: on such a pool the earlier local values were indistinguishable
   from received ones.
3. Otherwise the previously received values are replaced: entries `p$recvd`
   that the new stream does not carry are removed, carried values that differ
   are overwritten, identical ones are left as they are, and new ones are
   written as `p$recvd`.
4. Values given with `-o` are written as local; names given with `-x` (only
   inheritable ones) as explicit inherit (§6.2).
5. `refquota`, `keylocation` and `sharesmb` are applied after the stream has
   been received; all others before. If the receive fails, the reference
   software restores the previous entries and, after a failed first receive,
   removes `$hasrecvd` again.
6. Received values of properties with record fields (`quota`, `reservation`)
   or accounting effects (`refreservation`) change those fields only when the
   new effective value changes (§6.8, §6.9): a local value keeps priority.

### 6.4 User properties

| Rule | Value |
|---|---|
| name characters | `a–z`, `0–9`, `-`, `_`, `.`, `:` (no upper case, no `$`, no `@`, no `/`) |
| name must contain | at least one `:` (the convention is `module:property`; not enforced) |
| name length | at most 255 bytes; must not begin with `-` (a tool rule) |
| value | any string; at most 8191 bytes before the NUL (pool version ≥ 16), 1023 before |
| class | always inheritable (I), on filesystems, volumes and snapshots |
| storage | string entries `p` / `p$recvd` / `p$inherit` of §6.2 in the directory ZAP, or in the snapshot ZAP for a snapshot |

A name that contains `@` and begins with one of the prefixes `userused@`,
`userquota@`, `groupused@`, `groupquota@`, `userobjused@`, `userobjquota@`,
`groupobjused@`, `groupobjquota@`, `projectused@`, `projectquota@`,
`projectobjused@`, `projectobjquota@` is not a user property (S37). Names
beginning `written@` or `written#` are read-only queries (§5.3).

### 6.5 Snapshot properties

- Only user properties can be set on a snapshot, as local or received values.
  Native properties are never stored in a snapshot ZAP.
- User properties given with `zfs snapshot -o` are written as local values in
  the snapshot creation txg (S18 §6.10.6).
- User properties of snapshots carried in a replication stream are written as
  received values after the snapshot is received; the receive also writes
  `$hasrecvd` into the snapshot ZAP unless §6.1 rule 3 already finds it (it
  does when the head's directory chain has it).
- The snapshot ZAP is created and destroyed as in §3.3. A removal applied to
  a snapshot without a ZAP changes nothing.
- Native properties of a snapshot are reported through its directory with
  *inheriting* = true (S18 §5.3), so a class **L** value set on the head is
  not reported for its snapshots (the default is reported instead), and a
  class **I** value is reported as "inherited from" the head.

### 6.6 Validation before a change

A writer checks, before writing anything:

1. The property applies to the dataset type (§5.1, §5.2). Native properties
   cannot be set on snapshots (only user properties, §6.5).
2. Index values are in the property's table (§4); number values satisfy the
   rules of §5; strings respect §3.2 lengths.
3. Version and feature preconditions:

| Property and value | Precondition |
|---|---|
| `copies` | pool version ≥ 2 |
| `compression` gzip-N | pool version ≥ 5 |
| `compression` zle | pool version ≥ 20 |
| `compression` lz4 | `lz4_compress` enabled |
| `compression` zstd (any level) | `zstd_compress` enabled |
| `checksum` or `dedup` with algorithm 11, 12, 13, 14 | `sha512`, `skein`, `edonr`, `blake3` enabled respectively |
| `dedup` other than `off` | pool version ≥ 21 |
| `recordsize`, `volblocksize` > 131072 | `large_blocks` enabled |
| `dnodesize` ≠ `legacy` | `large_dnode` enabled |
| `aclinherit` = `passthrough-x` | pool version ≥ 14 |
| `refquota`, `refreservation` | pool version ≥ 9 |
| `filesystem_limit`, `snapshot_limit` ≠ 2^64−1 | `filesystem_limits` enabled |
| `longname` = `on` | `longname` enabled |
| `sharesmb` | filesystem version ≥ 3 (S33) |
| `volsize` | the volume's effective `readonly` is off |
| any property of a snapshot | pool version ≥ 12 |
| received values | pool version ≥ 22, otherwise applied as local |

4. The space rules of §6.8 and §6.9.

### 6.7 Feature activation triggered by property values

| Value | Feature effect |
|---|---|
| `compression` = any zstd value, set as **local or received** on dataset H | `zstd_compress` becomes active for H (S18 §6.8: H extended if needed, entry `org.freebsd:zstd_compress` = 0 added, pool refcount +1) in the same txg as the property write or an earlier one, if it is not already active for H. Datasets that inherit the value activate it only when they write a zstd block. Inherit and revert operations activate nothing. |
| `checksum`/`dedup` = sha512, skein, edonr, blake3 | none at set time; the per-dataset feature becomes active when the first block with that algorithm is born (S18 §6.8) |
| `recordsize` or `volblocksize` > 131072 | none at set time; `large_blocks` becomes active for the dataset when its first block larger than 131072 bytes is born (S12 §6, S18 §6.8) |
| `dnodesize` ≠ `legacy` | none at set time; `large_dnode` becomes active on the first dnode with extra slots (S18 §6.8) |
| `filesystem_limit` or `snapshot_limit` ≠ 2^64−1 | `filesystem_limits` activated and counts initialised (§6.12) |
| `longname` = `on` | none at set time (S35) |
| `encryption` | at creation only (S28) |

### 6.8 `quota` and `reservation`

Both apply to the dataset's directory D. Let `u` = D.used, `Q₀` and `R₀` the
current directory fields `quota` and `reservation`, and `v` the new effective
value after the ZAP operations of §6.2 (for "revert to received" or "clear
received": the remaining local value, else the received value, else 0).

**Checks** (in the txg; violating one fails the change):

| Property | Condition (only when v ≠ 0) |
|---|---|
| `quota` | if Q₀ = 0 or v < Q₀: v ≥ R₀ and v ≥ u |
| `reservation` | let δ = max(u, v) − max(u, R₀). If δ > 0: δ ≤ the space available to D's parent (§6.10; for the root directory: adjusted pool size − u), and v ≤ Q₀ when Q₀ ≠ 0 |

**Writes** (same txg):

1. Pool version ≥ 22: the ZAP operations of §6.2, then v = effective value.
   Pool version < 22: no ZAP entry; v = the given value.
2. `quota`: D.quota = v. No accounting change.
3. `reservation`: D.reservation = v and, if D has a parent F, with
   δ = max(u, v) − max(u, R₀):
   - F.breakdown[3] += δ (if F's flags bit 0), F.used += δ;
   - then propagate to F's ancestors as S16 §5.9.6 with child delta (δ, 0, 0)
     (each further level applies its own reservation adjustment).
   D.used does not change: a directory's own reservation is charged to its
   parent (S16 §5.9.7).

### 6.9 `refquota` and `refreservation`

Both apply to the head dataset H of directory D. They have no record field
(§3.1). Let U = H.unique, R₀ the effective `refreservation` before the change,
Q the effective `refquota`, and v the new effective value.

**Checks** (only when v ≠ 0):

| Property | Condition |
|---|---|
| `refquota` | v ≥ H.referenced and v ≥ R₀ (the effective `refreservation`) |
| `refreservation` | let δ = max(U, v) − max(U, R₀). If δ > 0: δ ≤ the space available to D (§6.10, without H's own refreservation term), and v ≤ Q when Q ≠ 0 |

**Writes** (same txg):

1. The ZAP operations of §6.2; v = new effective value.
2. `refquota`: nothing else.
3. `refreservation`: with δ = max(v − U, 0) − max(R₀ − U, 0):
   - D.breakdown[4] += δ (if D's flags bit 0); D.used += δ;
   - propagate to D's ancestors as S16 §5.9.6 with (δ, 0, 0).
   This keeps D.breakdown[4] = max(v − H.unique, 0) (S16 §5.9.7).
   From then on, block births and kills in H use R = v (S16 §5.9.2), and a
   snapshot of H moves min(H.unique, v) into breakdown[4] (S18 §6.10.6).

`refreservation` is meaningful only on head datasets; on a snapshot it reads
as 0 and cannot be set.

### 6.10 Available space

Let **P** be the adjusted pool size: the pool's deflated space minus
checkpointed space minus deferred frees minus the normal slop (S13 §4.9).

Space available to directory d, A(d), is defined recursively (∞ = no
limit):

1. p = A(parent of d), or ∞ for the root directory.
2. q = d.quota, or ∞ if d.quota = 0. For the root directory q = min(q, P).
3. u = d.used.
4. If d.reservation > u and p ≠ ∞: p = p + (d.reservation − u).
5. A(d) = 0 if u > q; otherwise min(p, q − u).

The `available` property of head dataset H in directory D:

1. a = A(D).
2. If R (effective `refreservation`) > H.unique: a = a + (R − H.unique).
3. If Q (effective `refquota`) ≠ 0: a = min(a, Q − H.referenced) when
   H.referenced < Q, else a = 0.

Writers use A(d) (without step 2 for the dataset being checked) in the checks
of §6.8 and §6.9. Readers use these values only for reporting.

### 6.11 Volume size and volume reservation

**`volsize` change.** The new size V' must satisfy V' > 0, V' mod B = 0
(B = `volblocksize`), and the volume must not be effectively read-only. The
volume ZAP and data object change as S12 §5.4 (size entry first, frees from
V' to the end afterwards). No DSL property entry is written for `volsize`
(S12 §6).

**Non-sparse volumes.** A volume created without the sparse option gets, at
creation, a local `refreservation` (at pool version < 9: `reservation`) equal
to **auto(V, B)** below, unless one was given explicitly. A clone of a volume
gets no reservation unless `refreservation=auto` is requested. When `volsize`
is changed and the request does not set the reservation itself, the reference
tool checks whether the current effective `refreservation` equals
auto(V, B) for the **old** size; if so, it sets `refreservation` = auto(V', B)
as a local value in the same request. Otherwise (the volume is sparse or its
reservation was set by hand) the reservation is left alone. The value `auto`
is resolved by the tool to auto(V, B) and is never stored.

**auto(V, B)** (bytes):

1. n = ⌊V / B⌋ (number of data blocks).
2. Data part D:
   - for each top-level vdev of type raidz with c children, parity p and
     ashift a, using asize(s) = r × 2^a where
     k = ⌊(s − 1) / 2^a⌋ + 1, k' = k + p × ⌈k / (c − p)⌉,
     r = ⌈k' / (p + 1)⌉ × (p + 1):
     D_v = ⌊n × asize(B) / (asize(131072) / 512)⌋ × 256
     (saturating at 2^64−1);
   - for each top-level dRAID vdev with d data disks, parity p, ashift a,
     using asize(s) = (⌊(s − 1) / (d × 2^a)⌋ + 1) × (d + p) × 2^a: D_v as
     above;
   - D = the largest D_v; if there is no raidz or dRAID top-level vdev,
     D = n × B.
3. Metadata blocks m: m = 7; while n > 1: n = ⌈n / 1024⌉; m = m + n.
4. With c copies: auto = c × D + min(3, c + 1) × m × 131072.

The reference tool computes c from the `copies` value given with the creation
request in a form it does not receive, so in practice it uses c = 1 (Q4).
Because the formula depends on the vdev layout, a later layout change can make
a non-sparse volume look sparse to the equality test.

### 6.12 `filesystem_limit` and `snapshot_limit`

Setting either to a value other than 2^64−1 on dataset X (directory D):

1. Precondition: `filesystem_limits` enabled.
2. In a txg no later than the property write, unless `filesystem_limits` is
   already active **and** D is extended with `com.joyent:filesystem_count`:
   - if `filesystem_limits` is not active: pool refcount += 1 (it never
     decreases, S03);
   - initialise the counts at D: if D already has
     `com.joyent:filesystem_count`, stop; otherwise extend D if needed
     (S18 §6.8), initialise every child directory whose name does not begin
     with `$` first (same rule, recursively), then add to D
     `com.joyent:filesystem_count` = Σ over those children of
     (1 + child's filesystem count) and `com.joyent:snapshot_count` = Σ of
     the children's snapshot counts + the number of entries in D's head
     snapshot map whose names do not begin with `%`.
3. Write the value as in §6.2 (local or received).

Setting the value 2^64−1 writes the entry with that value; it activates
nothing and leaves the counts in place. The limits are checked when
filesystems or snapshots are created (S18 §6.6, §6.10.10); the counts are
maintained as S03 and S18 describe.

### 6.13 History records for dataset property changes

For each property change applied by §6.2 the reference writer appends one
internal history record (S08 §3.6) in the same txg:

| Key | Value |
|---|---|
| `internal_name` | `inherit` for the explicit-inherit and revert-to-received sources; `set` for all others |
| `dsname` | full name of the dataset (the snapshot name for a snapshot) |
| `dsid` | the dataset's object number |
| `history internal str` | *name*`=`*value* |
| `history txg`, `history time`, `history hostname` | as S08 §3.6 |

*value* is:

- for index and number properties: the **effective value after the change**,
  in signed decimal (so 2^64−1 appears as `-1`);
- for string and user properties set locally: the given string;
- for string and user properties with any other source: the effective string
  after the change, or empty if there is none.

At pool version < 22, `quota` and `reservation` changes are logged as `set`
with *name*`=`*value* (signed decimal of the given value). Writing
`$hasrecvd` also produces a `set` record whose text begins `$hasrecvd=`.
`volsize` changes produce no internal record. Readers must not depend on
internal records; the command record of the requesting tool is separate.

### 6.14 Pool properties

**Catalogue.**

| Property | Kind | Stored | Value encoding | Default | Settable | Rules |
|---|---|---|---|---|---|---|
| `altroot` | string | nowhere | — | none | at create/import | run-time only |
| `ashift` | number | `pool_props` | uint64 | 0 | yes | 0 or 9 … 16; default ashift for vdevs added later (S05) |
| `autoexpand` | index | `pool_props` | 0/1 | 0 | yes | boolean |
| `autoreplace` | index | `pool_props` | 0/1 | 0 | yes | boolean |
| `autotrim` | index | `pool_props` | 0/1 | 0 | yes | boolean |
| `bootfs` | string | `pool_props` | uint64 **dataset object number** | none (0) | yes, not at create/import | the named dataset must be a filesystem of this pool; pool version ≥ 6; the vdev tree must contain no missing vdev. Setting "" stores 0. The entry is removed when that dataset is destroyed. |
| `cachefile` | string | nowhere | — | (system default) | yes | an absolute path, "" (default) or `none`; affects only the cache file outside the pool |
| `comment` | string | MOS configuration and labels, key `comment` | string | none | yes | ≤ 32 bytes, printable; setting rewrites the configuration in every label (S05, S06 label update); "" is stored as an empty string |
| `compatibility` | string | MOS configuration and labels, key `compatibility` | string | `off` (key absent) | yes | `off`, `legacy` or comma-separated file names (S03 §9); rewrites the labels |
| `dedup_table_quota` (2.3) | number | `pool_props` | uint64: 0 = `none`, 2^64−1 = `auto`, else bytes | 2^64−1 | yes | S25 |
| `dedupditto` | number | `pool_props` (old pools) | uint64 | 0 | no (removed from requests) | obsolete; ignored |
| `delegation` | index | `pool_props` | 0/1 | 1 | yes | boolean (§3.4) |
| `failmode` | index | `pool_props` | 0 `wait`, 1 `continue`, 2 `panic` | 0 | yes | while the pool is suspended a change is applied in memory only |
| `feature@`*name* | index | feature ZAPs | — | — | `enabled` only | S03 |
| `listsnapshots` | index | `pool_props` | 0/1 | 0 | yes | boolean |
| `multihost` | index | `pool_props` | 0/1 | 0 | yes | boolean; `on` needs a non-zero host ID (S32) |
| `readonly` | index | nowhere | — | 0 | at import | run-time only |
| `version` | number | uberblock and configuration | uint64 | 5000 | raise only | values 1 … 28 for legacy pools; enabling any feature sets 5000 (S03) |
| *user property* | string | `pool_props` | string | — | yes | §6.4 name rules, ≤ 8191 bytes |

**Read-only pool properties** (computed, never stored): `size`, `allocated`,
`free` (= size − allocated), `capacity` (⌊allocated × 100 / size⌋, 0 for
size 0), `expandsize`, `fragmentation`, `freeing` (`$FREE` directory `used`,
0 without `$FREE`), `leaked` (`$LEAK` `used`, 0 without it), `checkpoint`,
`guid`, `load_guid`, `health`, `dedupratio`, `bcloneused`, `bclonesaved`,
`bcloneratio`, `name`, `maxblocksize` (16777216 when `large_blocks` is
enabled, else 131072), `maxdnodesize` (16384 when `large_dnode` is enabled,
else 512); from 2.3 `dedup_table_size`, `last_scrubbed_txg`; in development
sources `available`, `usable`, `used`, `dedupused`, `dedupsaved`,
`dedupcached` and per-class variants. `tname` is a hidden import-time name,
never stored.

**Write rules** (`zpool set`, or properties given to pool creation):

1. `altroot`, `cachefile`, `readonly` change nothing on disk.
2. `version` and `feature@…` follow S03 (upgrade and enable).
3. All other properties of one request are applied in one txg, pass 1:
   - if `pool_props` does not exist, it is created (type 31, micro ZAP) and
     the object directory entry `pool_props` added;
   - `comment`, `compatibility`: the MOS configuration (and so every label)
     is rewritten with the new value (S08 §3.4.1, S05); not stored in
     `pool_props`;
   - string values: `""` removes the entry, otherwise the string is written;
   - uint64 values (including `bootfs` as an object number) are written as
     uint64, even when equal to the default.
4. Pool creation applies its properties in the creation txg (txg 4) and
   writes no internal history records for them.

**History.** Except during pool creation, each property written by rule 3,
and each feature enabled, adds one internal record (S08 §3.6) with
`internal_name` = `set`, no `dsname`/`dsid`, and `history internal str` =
*name*`=`*value*: the string for string values; signed decimal for uint64
values (so `dedup_table_quota=auto` appears as `-1`, and `bootfs` as the
object number); *name*`=enabled` for a feature.

### 6.15 Properties a writer honours when writing blocks

The effective values of the head dataset that owns an object set govern new
blocks written into it. Existing blocks are never rewritten because a
property changed. "Metadata block" means level > 0 or a metadata object type
(S10 §3.3).

| Property | Effect on new blocks |
|---|---|
| `checksum` | Level-0 data blocks: the algorithm of §4.2, with `on` = fletcher4 (7); a per-object checksum in the dnode (S10 §2.1, non-zero) takes priority. Metadata blocks: the data algorithm if it is metadata-capable and not an embedded kind (S02 §3), else fletcher4. `off` and `noparity` give checksum field 2 / 10 on data blocks only. Block pointer checksum field: S07 §2.4. |
| `compression` | Level-0 data blocks: the algorithm of §4.4 (per-object dnode value takes priority), resolved as §4.4; zstd level from the level code (S04 §9). Metadata blocks always use the resolution of `on` (lz4 when `lz4_compress` is enabled, else lzjb), whatever the property says. A block that does not shrink is stored with compression 2 (S04 §3). An all-zero data block becomes a hole when compression is not `off` (S07 §4.6). In an encrypted dataset, level-0 dnode and object-set blocks are stored uncompressed (only all-zero detection applies, S28). Block pointer compression field, lsize, psize: S07 §2.4. |
| `copies` | Number of DVAs of a level-0 data block = `copies`. Metadata blocks get one more per `redundant_metadata`. Always capped at 3 (pool version ≥ 2; 1 below) and, for blocks of encrypted object types in an encrypted dataset, at 2 (the third DVA slot holds salt and IV, S07 §2.7). |
| `redundant_metadata` | Extra DVA for metadata blocks: `all`: every metadata block; `most`: metadata blocks of level ≥ 2 and every block of a metadata object type, but not level-1 blocks of non-metadata objects; `some`: blocks of metadata object types other than dnode, directory-contents and SA types (from 2.4 also dnode blocks of level > 0); `none`: no extra copy. The MOS behaves as `copies` = 3 with `all` (so its blocks have 3 DVAs). From 2.4 the gang headers of a ganged block get `copies` + 1 DVAs (never fewer than the block itself, same caps) for: `all`, every block; `most`, blocks of level ≥ 1 or of a metadata type; `some`, blocks of a metadata type (S07 §4.8). |
| `dedup` | When not `off`: level-0 data blocks use the dedup checksum (§4.3; `on` = sha256) instead of `checksum`, set D = 1 when entered in the dedup table (S07 §2.4, S25), and all-zero blocks become holes even with `compression=off`. Verify mode adds no on-disk field. Not used for blocks of non-encrypted types in an encrypted dataset. |
| `encryption` | Level-0 blocks of encrypted object types are encrypted, others authenticated; X = 1 (S07 §2.7, S28). |
| `recordsize` (filesystems) | Largest data block size of new files (S33/S34). Does not change the block size of a file that already has more than one block. |
| `volblocksize` (volumes) | The data object's block size; fixed (S12 §3.3). |
| `special_small_blocks` | Level-0 user data blocks no larger than the value are allocated in the special class when the pool has one (S13 §2.5); volumes from 2.4. |
| `dnodesize` (filesystems) | Size of new dnodes: `legacy` 512 bytes, `auto` 1024, else the given size (S10 §2.4). |
| `sync`, `logbias` | Which writes are recorded in the intent log and whether log records carry data or point to blocks written in the main pool (S17). No block pointer field. |
| `primarycache`, `secondarycache`, `prefetch`, `direct`, `volmode`, `snapdev`, `volthreading`, `atime`, `relatime`, `readonly`, mount and share properties | Run-time policy only; no on-disk effect on blocks (`atime`/`relatime` decide when filesystem access times are updated, S34). |

## 7. Invariants

1. For every directory D in a pool of version ≥ 22: D.quota equals the
   effective `quota` of D's head dataset by the lookup of S18 §5.3, and
   D.reservation equals the effective `reservation`.
2. For every directory D with flags bit 0 and head H: D.breakdown[4] =
   max(R − H.unique, 0), with R the effective `refreservation` of H
   (S16 §5.9.7).
3. No properties ZAP contains entries for the names of §5.2 or §5.3.
4. A snapshot properties ZAP, if present, has at least one entry and contains
   only user-property entries (with their `$recvd`/`$inherit` forms) and
   `$hasrecvd`.
5. A `p$recvd`, `p$inherit` or `$hasrecvd` entry exists only in pools of
   version ≥ 22.
6. A `p$iuv` entry exists only for the cases of §3.2; when it exists, `p`
   holds the property's default.
7. A writer that stores a local or received zstd `compression` value on a
   dataset makes `zstd_compress` active for that dataset no later than the
   same txg (§6.7). Readers must not assume this holds in pools written by
   other software (Q5).
8. `pool_props` entry `bootfs`, when non-zero, names an existing filesystem
   head dataset of the pool.
9. A volume's effective `refreservation` is either 0, a hand-set value, or
   auto(V, B) of §6.11; nothing on disk records which.

## 8. Examples

Worked by the spec author from the rules above; to be confirmed on golden
pools.

**Example 1: encodings.** `compression=zstd-3` is stored as uint64
16 + 128 × 3 = 400; `compression=zstd-fast-20` as 16 + 128 × 113 = 14480;
`dedup=sha512,verify` as 11 + 256 = 267; `checksum=blake3` as 14;
`normalization=formKC` (master node) as 96; `filesystem_limit=none` as
18446744073709551615 (history text `filesystem_limit=-1`).

**Example 2: a sequence on `tank/a`** (pool version 5000, no received
properties). Properties ZAP of `tank/a` after each step:

| Step | Entries afterwards |
|---|---|
| `zfs set redundant_metadata=some tank/a` | `redundant_metadata` = 0, `redundant_metadata$iuv` = 2 |
| `zfs set redundant_metadata=most tank/a` | `redundant_metadata` = 1 |
| `zfs set org.example:owner=ops tank/a` | `redundant_metadata` = 1, `org.example:owner` = "ops" |
| `zfs inherit redundant_metadata tank/a` | `org.example:owner` = "ops" (no `$inherit`: no `$hasrecvd` on the path) |

History detail texts: `redundant_metadata=2`, `redundant_metadata=1`,
`org.example:owner=ops`, and for the inherit (`internal_name` `inherit`)
`redundant_metadata=0` (the default, unless an ancestor sets it).

**Example 3: received values.** A first receive with properties into an
existing `tank/b` (no `$hasrecvd` on its path) whose ZAP holds `atime` = 0
(local), carrying `atime=on` and `quota=1G`:

1. `$hasrecvd` = 0 is written; the local `atime` entry is removed (§6.3
   rule 2);
2. `atime$recvd` = 1 and `quota$recvd` = 1073741824 are written;
   D.quota = 1073741824.

A later `zfs set atime=off tank/b` writes `atime` = 0 (local overrides
received); `zfs inherit atime tank/b` then removes `atime` and writes
`atime$inherit` = 0, so `tank/b` inherits from its parent and ignores
`atime$recvd`; `zfs inherit -S atime tank/b` removes `atime$inherit`, and the
received value 1 is effective again.

**Example 4: a non-sparse volume.** `zfs create -V 1G tank/v` on a pool of
plain disks: V = 1073741824, B = 16384, n = 65536, D = 1073741824;
m = 7 + 64 + 1 = 72; auto = 1073741824 + 2 × 72 × 131072 = 1092616192. The
directory of `tank/v` gets local `refreservation` = 1092616192 in a txg after
the creation txg; D.breakdown[4] and D.used increase by 1092616192 − H.unique
(H.unique is the size of the new volume's few metadata blocks), and the
ancestors by the reservation-adjusted amount. `zfs set volsize=2G tank/v`
then also sets `refreservation` = 2147483648 + 2 × (7 + 128 + 1) × 131072 =
2183135232.

**Example 5: pool properties.** `zpool set autotrim=on tank` on a pool with
no `pool_props`: the object is created, `autotrim` = 1 written, history text
`autotrim=1`. `zpool set bootfs=tank/ROOT/os tank` writes `bootfs` = the
object number of that head dataset (history `bootfs=<number>`).
`zpool set comment=lab tank` writes no `pool_props` entry; the configuration
key `comment` = "lab" appears in the MOS configuration and all labels at the
next label update.

## 9. Open questions

| # | Question | Status |
|---|---|---|
| Q1 | User property names may be 255 bytes, so suffixed entries (`$recvd`, `$inherit`, `$iuv`) can exceed the 255-byte key limit stated in S11. Does the reference fat ZAP accept such keys, and should libuserzfs refuse user names longer than 246 bytes (255 − 9 for `$inherit`)? | open |
| Q2 | Revert to received (`zfs inherit -S`) in the reference software leaves `p$iuv`, so for `redundant_metadata` some/none and `snapdir` disabled the local value stays effective. libuserzfs should also remove `p$iuv` in that case; confirm the reference behaviour on a golden pool and decide whether to reproduce it. | open |
| Q3 | §6.1 rule 3: the reference looks up `$hasrecvd` through ancestor directories (it is treated like a user property), so an explicit inherit on a child of a received dataset writes `p$inherit`. Confirm on a golden pool. | open |
| Q4 | §6.11: the reference tool computes the volume reservation with copies = 1 even when `copies` is given at creation (the value is looked up as a string but supplied as a number). Confirm on a golden pool created with `-o copies=2`; libuserzfs reproduces the reference value. | open |
| Q5 | §7 invariant 7: can pools written by older or other software hold a zstd `compression` value on a dataset without its `zstd_compress` entry? Check golden pools; readers must not depend on it. | open |
| Q6 | `acltype`, `relatime` and `xattr` defaults differ by platform and release, and an absent entry takes the reader's default. Which defaults should libuserzfs use (on macOS) when a pool comes from another platform, and should its writer store explicit values at creation to avoid ambiguity? | open (design) |
| Q7 | `zoned` and `jailed` are one property under two ZAP keys. Should libuserzfs read both and write the key of the platform it emulates? | open (design) |
| Q8 | S08 Q4 (encoding of `dedup_table_quota` `auto` and `none`) is answered in §6.14: 0 = none, 2^64−1 = auto (default), available from 2.3. | answered |
| Q9 | S18 Q4 (delegated permission who key format and permission names) is answered in §3.4. | answered |
| Q10 | §6.9 checks for `refreservation`: the reference compares δ with the directory's on-disk available space only in syncing context; confirm that no on-disk state depends on the order of the open-context and syncing checks. | open |

## 10. Revision history

| Revision | Date | Change |
|---:|---|---|
| 1 | 2026-12-01 | initial draft: storage locations, enumerations and encodings, dataset property catalogue (settable, stored elsewhere, read-only, release differences), lookup notes, ZAP operations by source, received properties, user and snapshot properties, delegation keys, validation and feature activation, quota/reservation/refquota/refreservation accounting, available space, volume size and automatic reservation, limits, history records, pool properties, write-time effects on blocks; answers S08 Q4 and S18 Q4 |
