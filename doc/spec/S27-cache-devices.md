# S27 — Cache devices (L2ARC)

| | |
|---|---|
| Revision | 1 |
| Status | draft |
| Needed by | M12 |

## 1. Scope

A **cache device** (also called an L2ARC device, `cache` in `zpool` syntax)
holds clean copies of pool blocks so that reads can be served from a fast
device. Nothing on a cache device is ever needed to read or repair the pool.

This document covers:

- how cache devices are recorded in the pool: the MOS `l2cache` list, the
  per-device nvlist keys, their labels and states (sections 3.1, 3.2);
- the rules for adding, removing, onlining and offlining cache devices
  (5.1–5.3, 5.8);
- the **persistent L2ARC** on-disk format: device layout, device header, log
  block pointers, log blocks, log entries, checksums and compression (3.3–3.8);
- how stock software rebuilds its cache index from a device at import (5.4)
  and what a writer must and must not persist so that stock software can
  rebuild (5.5);
- what is purely in-memory policy (section 6);
- the ARC and L2ARC tunables stock software exposes and the `primarycache` /
  `secondarycache` dataset properties, as behavioural facts (section 7).

Related documents:

- label layout, auxiliary label keys and state values: S05 3, 5.2, 7.1;
- uberblock rings (cache devices are never searched for uberblocks): S06 3.1;
- packed-nvlist objects and the object-directory entry `l2cache`: S08 3.4,
  3.4.2;
- embedded label checksum (used by the device header): S02 6.3, S05 4;
  fletcher-4 (used by log blocks): S02 4.2;
- compression numbers and the lz4 framing (used by log blocks): S04;
- DVA layout and birth txgs (stored in log entries): S07 2, 4.4;
- trim records of ordinary leaves (cache devices differ, 5.7): S23 3.7;
- dataset property storage of `primarycache` / `secondarycache`: S20;
- vdev changes in general (add, remove, spares): S39.

Sizes are in bytes. KiB = 2¹⁰, MiB = 2²⁰, GiB = 2³⁰.

## 2. Conventions

- **Leaf offset**: a byte offset from the start of the cache device (S05
  2.1). All addresses stored in the persistent L2ARC structures are leaf
  offsets, including the 4 MiB front region. They are **not** data-area
  offsets and not DVA offsets.
- **A**: the aligned device size (S05 2.1). **a**: the cache device's
  `ashift`. **H** = max(512, 2^a): the size of the device-header region.
- "Reference implementation" means stock OpenZFS; "stock tools" means
  `zpool` / `zdb` built from it.
- All multi-byte integers of the persistent structures are 64-bit words in
  the **writer's native byte order**; the magic of each structure tells the
  reader the order (3.4, 3.6).

## 3. Structures

### 3.1 Cache devices in the pool configuration

Cache devices are **not** part of the vdev tree:

- they do not appear in `vdev_tree` (labels or MOS configuration, S05 6),
  have no top-level id, are not counted in `vdev_children`, and their GUIDs
  are **not** part of the uberblock GUID sum (S06 5.1);
- they have no per-vdev ZAPs (S23 3.1), no metaslabs, no DTL;
- they need pool version ≥ 10 (S03). At version 5000 no feature is needed.

The list of cache devices is kept in the MOS:

| Item | Value |
|---|---|
| Object directory entry | `l2cache` (S08 4.1): uint64, object number of a packed-nvlist object (S08 3.4) |
| Packed nvlist | one key `l2cache`, NVLIST_ARRAY, one nvlist per cache device, in the order the devices were added; the array may be empty |
| Created | in the txg of the first `zpool add … cache …` (or pool creation with cache devices) |
| Rewritten | whenever the list or the persistent state of a listed device changes (5.1, 5.2, 5.8) and when an import supplies the device list explicitly |

Keys of each element (a leaf vdev nvlist, S05 6.3, with the differences
noted):

| Key | Type | Presence | Meaning |
|---|---|---|---|
| `type` | STRING | always | `disk` or `file` (a cache device is always a single leaf; mirrors and raidz are refused) |
| `guid` | UINT64 | always | GUID of the cache device; identical to the `guid` in its labels |
| `ashift` | UINT64 | always (current writers) | ashift used for the device; it fixes H and every alignment in 3.3–3.8. A reader opening the device uses this value. |
| `path`, `devid`, `phys_path`, `vdev_enc_sysfs_path`, `fru` | STRING | if known | hints, as in S05 6.3 |
| `whole_disk` | UINT64 | if known | as S05 6.3 |
| `rotational` | UINT64 | current writers | as S05 6.3 |
| `offline` | UINT64 | value 1 when the device was taken offline persistently | 5.8 |
| `faulted`, `degraded`, `removed`, `aux_state`, `not_present` | | as in S05 6.3 | state flags; same meaning |

Keys that are **never** present on a cache-list element: `id`, `top_guid`,
`metaslab_array`, `metaslab_shift`, `asize`, `is_log`, `DTL`,
`com.delphix:vdev_zap_*`, `resilver_txg`, `rebuild_txg`. A `create_txg` key
is normally absent.

The same element layout is used for the MOS `spares` list (S39 15), whose
elements additionally carry `is_spare` = 1.

### 3.2 Labels of a cache device

A cache device carries four labels at the positions of S05 2.2. Their
contents:

| Region | Contents |
|---|---|
| blank area | not written (S05 3.1) |
| boot-environment block | all zero, no valid checksum record (written when the device is added) |
| nvlist area | the **auxiliary label** of S05 5.2 with `state` = 4 (cache device): keys `version` (pool version of the pool that labelled it), `state` = 4, `guid`, `ashift`, and when known `path`, `devid`, `phys_path`. Embedded label checksum as S05 4. |
| uberblock ring | written once when the device is added: a copy of the pool's current uberblock with `txg` = 0 in slot 0, zeros elsewhere, written as one 128 KiB region (S05 5.3). If the device was added at pool creation, the next txg sync may additionally write real uberblocks to it. |

Rules:

- Readers never search a cache device's rings for uberblocks (S06 3.1) and
  never treat a label with `state` = 4 as a pool member (S05 8.4 step 1).
- The label has no `pool_guid`. A cache device is associated with a pool
  only through the pool's MOS `l2cache` list (by `guid`). The same device
  label is valid for any pool that lists that GUID.
- Labels are written when the device is added (5.1) and rewritten (nvlist
  area only, even labels then odd labels, as S06 6.1 steps 2 and 5) only when
  an import replaced the cache list with an explicitly supplied one. Write
  failures on cache devices never fail a txg.
- Removing a cache device from the pool (5.2) does **not** rewrite or erase
  its labels; `zpool labelclear` does (S39 12).

### 3.3 Device layout

| Region | Leaf offsets | Contents |
|---|---|---|
| labels 0, 1, boot region | `[0, 4 MiB)` | S05 2.2 |
| device header | `[4 MiB, 4 MiB + H)` | 3.4 |
| cache data region | `[S, E)` with `S = 4 MiB + H`, `E = A − 512 KiB` | cached buffers (3.8) and log blocks (3.6), written in a rotary fashion (5.5) |
| labels 2, 3 | `[A − 512 KiB, A)` | S05 2.2 |

`E` equals the end of the device's data area (S05 2.3); equivalently
`E = 4 MiB + (A − 4.5 MiB)`. The cache region is the data area minus the
first H bytes.

### 3.4 Device header

The header occupies the H-byte region at leaf offset 4 194 304. The
structure below fills the first 512 bytes; when H > 512 the bytes from 512 to
H − 41 are zero.

| Offset | Size | Field | Meaning |
|---:|---:|---|---|
| 0 | 8 | magic | 0x5A46534341434845 (the ASCII text `ZFSCACHE` read as a big-endian number). Read in the other byte order (0x454843414353465A) the whole 512-byte structure is byte-swapped as 64-bit words. |
| 8 | 8 | version | persistent L2ARC version: 1 |
| 16 | 8 | pool GUID | GUID of the pool that wrote the header (S05 `pool_guid`) |
| 24 | 8 | device GUID | `guid` of this cache device |
| 32 | 8 | log entries | N_e: number of entries in every log block of this device (5.3) |
| 40 | 8 | evict offset | leaf offset up to which space ahead of the write hand has been evicted (5.5) |
| 48 | 8 | flags | bit 0 = **first sweep**: the write hand has not yet wrapped around since the device was (re)initialised. Other bits 0. |
| 56 | 8 | start | S (3.3), informative |
| 64 | 8 | end | E (3.3) |
| 72 | 64 | newest log pointer | log block pointer (3.5) to the most recently committed log block; all zero if none |
| 136 | 64 | second-newest log pointer | log block pointer to the log block committed just before it; all zero if none |
| 200 | 8 | log bytes | sum of the allocated sizes of all log blocks the writer believes present (informative) |
| 208 | 8 | log count | number of those log blocks (informative) |
| 216 | 8 | trim time | time of the last whole-device trim state change (5.7), seconds since 1970 |
| 224 | 8 | trim state | trim state of the device, values of S23 4.1 (0 none … 4 complete) |
| 232 | 240 | — | zero |
| 472 | 40 | tail | when H = 512: the embedded checksum record; when H > 512: zero |

**Checksum.** The whole H-byte region is protected by the embedded label
checksum (algorithm 3, S02 6.3): the 40-byte record (magic 0x0210da7ab10c7a11
in the writer's byte order, then the 32-byte SHA-256 value) occupies the
**last 40 bytes of the H-byte region** (offset H − 40), and the verifier is
`(4194304, 0, 0, 0)`, the absolute offset of the region. For H = 512 the
record coincides with the `tail` field.

### 3.5 Log block pointer

64 bytes, used in the header (two copies) and in each log block:

| Offset | Size | Field | Meaning |
|---:|---:|---|---|
| 0 | 8 | address | leaf offset of the log block |
| 8 | 8 | payload size | sum of the allocated sizes (3.8) of the buffers the log block describes |
| 16 | 8 | payload start | leaf offset of the first buffer the log block describes (the address of its entry 0) |
| 24 | 8 | properties | bit fields below |
| 32 | 32 | checksum | four 64-bit words: fletcher-4 (S02 4.2) of the stored log block (5.4 step 3) |

Properties word (bit 0 = least significant). Size fields store
`size / 512 − 1`:

| Bits | Field | Meaning in a log block pointer |
|---|---|---|
| 0–15 | logical size | always 65 536 (stored 127) |
| 16–31 | stored size | allocated size `s` of the log block on the device, a multiple of 2^a, at most 65 536 |
| 32–38 | compression | 2 (off) or 15 (lz4), S04 numbering |
| 39 | — | 0 |
| 40–47 | checksum | 7 (fletcher-4) |
| 48–63 | — | 0 |

### 3.6 Log block

65 536 bytes before compression:

| Offset | Size | Field | Meaning |
|---:|---:|---|---|
| 0 | 8 | magic | 0x4C4F47424C4B4844 (ASCII `LOGBLKHD` read as big-endian). Read in the other byte order, the whole 65 536-byte block is byte-swapped as 64-bit words. |
| 8 | 64 | previous pointer | log block pointer (3.5) to the log block committed **two** commits earlier (5.5); all zero if none |
| 72 | 56 | — | zero |
| 128 | 65 408 | entries | 1 022 log entries of 64 bytes (3.7). Only entries 0 … N_e − 1 are meaningful; the others are zero in reference output and ignored. |

### 3.7 Log entry

64 bytes; describes one cached buffer:

| Offset | Size | Field | Meaning |
|---:|---:|---|---|
| 0 | 16 | DVA | DVA[0] of the cached block, exactly as in the block pointer (S07 2.1) |
| 16 | 8 | birth | physical birth txg of the block (S07 4.4) |
| 24 | 8 | properties | bit fields below |
| 32 | 8 | address | leaf offset of the cached copy on this device |
| 40 | 8 | compression level | the block's compression level as kept by the cache (S04; 0 when not applicable) |
| 48 | 16 | — | zero |

Properties word of a log entry:

| Bits | Field | Meaning |
|---|---|---|
| 0–15 | logical size | lsize of the block, stored as `lsize / 512 − 1` |
| 16–31 | physical size | psize of the block (bytes of the cached copy before padding), stored as `psize / 512 − 1` |
| 32–38 | compression | compression algorithm of the cached bytes (S04) |
| 39 | prefetch | 1 if the buffer had been read by prefetch and not yet used |
| 40–47 | — | 0 |
| 48–55 | type + 1 | buffer kind plus one: 1 = data, 2 = metadata (0 must not occur) |
| 56 | protected | 1 if the cached bytes are encrypted or authenticated (encryption, S28) |
| 57–60 | ARC list | in-memory cache list the buffer was on when it was cached: 1 MRU, 3 MFU, others possible (informative; used only for statistics) |
| 61–63 | — | 0 |

### 3.8 Cached buffers

A cached buffer at leaf offset `d` occupies `asize = ⌈psize / 2^a⌉ × 2^a`
bytes. Its first `psize` bytes are the block's **physical bytes exactly as
stored in the pool** (after compression and, for encrypted blocks, after
encryption), so that the block pointer's checksum verifies them; the rest is
zero. A cached copy is valid only for the pair (DVA[0], physical birth) it
was recorded with; because a block at a given DVA and birth never changes, a
stale index entry cannot return wrong data unless txgs were reused by a
rewind (S06 5.6), which the block checksum detects (5.4, rule R2).

## 4. Constants

| Name | Value |
|---|---|
| device header magic | 0x5A46534341434845 |
| log block magic | 0x4C4F47424C4B4844 |
| persistent L2ARC version | 1 |
| device header structure size | 512 |
| device header region H | max(512, 2^a) |
| log block size before compression | 65 536 |
| log block header | 128 bytes |
| log entry size | 64 |
| maximum entries per log block | 1 022 |
| log block pointer size | 64 |
| checksum of log blocks | fletcher-4, native byte order (5.4 step 3) |
| checksum of the device header | embedded label checksum, verifier 4 194 304 |
| minimum device end for log blocks (reference default of `l2arc_rebuild_blocks_min_l2size`) | 1 073 741 824 |
| pool version needed for cache devices | 10 |

## 5. Algorithms

### 5.1 Adding a cache device (writer)

1. The request names leaf devices (`disk` or `file`). An interior vdev is
   refused. The pool version must be ≥ 10.
2. For each device, an in-use check reads its labels. A label of an active
   pool member means "in use"; so does a device that is already a cache
   device of this pool. (At pool creation, a device known on the system as a
   spare or cache device of another pool is also "in use".) A device whose
   label GUID is a cache device known on the system keeps that GUID and its
   labels are not rewritten; otherwise a new random GUID is chosen.
3. All four labels are written as 3.2 (auxiliary nvlist, zero boot block,
   txg-0 uberblock template). Per-device failures are ignored for cache
   devices (the device is still added).
4. The device's nvlist (3.1) is appended to the `l2cache` array and the
   packed-nvlist object is rewritten in the add txg (created with its
   object-directory entry if absent).
5. The device is opened and validated (5.3). A reference importer then
   initialises the device header: if no valid header exists it writes a
   fresh one (5.5.1). With `l2arc_trim_ahead` > 0 it first trims the whole
   device and writes the header when the trim completes (5.7).
6. Adding a cache device does not dirty the vdev tree configuration and does
   not change the GUID sum. It is allowed while a checkpoint exists.

### 5.2 Removing a cache device (writer)

- `zpool remove <pool> <cache device>` is always allowed **unless** feature
  `zpool_checkpoint` is active (a checkpoint exists or is being discarded),
  in which case stock software refuses every `zpool remove`.
- Effect: the element is removed from the `l2cache` array, which is
  rewritten in that txg. The array may become empty; the object and its
  directory entry remain.
- The device's labels and header are **not** touched. A later
  `zpool labelclear` erases both (S39 12).
- No GUID-sum, label or uberblock change for pool members.

### 5.3 Opening a cache device (reader or writer)

1. Open the device with the `ashift` from its list element (3.1).
2. Validate a label: it must unpack, carry a supported `version`, a `guid`
   equal to the list element's `guid`, and a `state`. The value of `state`
   itself is not checked. A device that fails is "cannot open, corrupt
   data"; this never affects the pool's import.
3. A device that is missing or fails validation is simply unavailable. The
   pool imports normally.
4. Compute S, E (3.3) and N_e:

   ```
   N_e = 0                                   if E < 1 073 741 824
   N_e = min(⌊(E − S) / 2^24⌋, 1022)         otherwise
   ```

   (2^24 is the largest block size; the rule guarantees that a log block's
   payload fits in the device.) With N_e = 0 no log blocks are written and no
   rebuild is attempted.
5. Read the H-byte header region at leaf offset 4 194 304 and verify its
   embedded checksum (3.4). The header is **acceptable** only if all hold:
   the magic is valid in one byte order (swap the 512-byte structure if
   needed); pool GUID = this pool's GUID; device GUID = this device's GUID;
   version = 1; log entries = N_e; end = E; `S ≤ evict ≤ E` (precisely:
   `O(S, E, evict)` of 5.6); and, if the importer's `l2arc_trim_ahead` is
   non-zero, trim state = 4 (complete). The `start` field is not checked.
6. If the header is acceptable and N_e > 0, a rebuild (5.4) is scheduled.
   Otherwise, if the pool is writable, the header is re-initialised (5.5.1);
   the device's previous contents are then lost to the cache.

Consequences: a header from another pool, a reguid (S39 11), a device that
grew or shrank, or a writer that used a different N_e all make the header
unacceptable, and the cache simply starts empty.

### 5.4 Rebuilding the cache index (reader of the persistent format)

Inputs: an acceptable header; S, E, N_e. State variables:

```
evict ← max(header.evict, S)
hand  ← max(newest.address + s(newest), S)      s() = stored size, 3.5
first ← header.flags bit 0
p0 ← newest log pointer;  p1 ← second-newest log pointer
```

Loop:

1. If `p0` is not **valid** (5.6), stop: the rebuild ended normally.
2. Read `s(p0)` bytes at leaf offset `p0.address`.
3. Compute fletcher-4 over exactly those `s(p0)` bytes, reading 32-bit words
   in the **reader's native byte order**, and compare with `p0.checksum`. On
   mismatch stop with an error (entries restored so far stay restored).
   (Because the reference computes the value in native order, a log block
   written on a host of the other byte order fails this check; only the
   header is portable. See Q3.)
4. Decompress: compression 2 → the bytes are the 65 536-byte block (then
   `s(p0)` = 65 536); compression 15 → lz4-decode (S04 framing) into 65 536
   bytes; any other value → stop with an error.
5. Check the block magic (3.6); byte-swap the block if reversed; any other
   value → stop with an error.
6. Restore entries N_e − 1 down to 0 (the reverse order only matters for the
   in-memory recency order). For each entry: if the block (pool, DVA,
   birth) is already in the cache index, record the device address on the
   existing entry only if it has none; otherwise create an index entry. The
   entry's allocated size on the device is the psize rounded up to 2^a.
7. Loop guard: if `first` = 0 and `O(p1.payload_start, p0.payload_start,
   evict)` (5.6), stop: the walk has come around to blocks whose payload the
   write hand has already overwritten.
8. Advance: `p0 ← p1`; `p1 ← previous pointer` of the block just read
   (3.6). Repeat from 1.

After the loop:

- If no error occurred and **no** log block was restored, a writable
  importer re-initialises the header (5.5.1).
- New cache writes continue at `hand` with the `evict` and `first` values
  above (5.5).
- Stock software records a history entry `L2ARC rebuild` with text
  `successful, restored <n> blocks`, `no valid log blocks`, `aborted,
  restored <n> blocks` or `disabled` (S08 3.6). A writer need not.
- With `l2arc_rebuild_enabled` = 0 the loop is skipped (only `evict`,
  `hand`, `first` and the trim fields are taken from the header).

Reading rules for a cache that uses the index:

- **R1.** Read `psize` bytes at the entry's address (the read is `asize`
  long), decompress or decrypt per the entry, and use the block only through
  the normal block-pointer path.
- **R2.** The bytes read must verify against the requesting block pointer's
  checksum (S02, S07). On mismatch or I/O error the read is re-issued to the
  pool devices; the cache is never authoritative.

### 5.5 Writing the persistent format (writer)

A writer that caches pool blocks on a cache device and wants stock software
to rebuild its index follows these rules. A writer that does not want
persistence may skip 5.5.2–5.5.4 and only keep a valid, empty header (or
leave the header alone: stock software then re-initialises it, 5.3 step 6).

#### 5.5.1 Fresh header

All 512 structure bytes zero except: magic, version 1, pool GUID, device
GUID, log entries N_e, evict = S, flags bit 0 = 1 (first sweep), start S,
end E, log bytes 0, log count 0, trim time and trim state (5.7). Both log
pointers are zero. Write the H-byte region with its checksum record (3.4).

#### 5.5.2 Rotary writing

- Cache writes go to the cache data region `[S, E)` only, at a **write hand**
  that starts at S and only increases until it wraps. Each buffer takes
  `asize` bytes (3.8); log blocks take their stored size.
- Before writing a batch of `w` bytes (`w` a multiple of 2^a and
  `w ≤ (E − S) / 4`, the reference bound):
  - if `hand + w > E`: everything from `hand` to E is evicted, then
    `hand ← S`, `evict ← S`, first-sweep flag ← 0, and the batch is
    re-planned from S;
  - otherwise, if the first-sweep flag is 0: `evict ← max(evict, hand + w)`
    and every cached buffer and log block whose bytes lie in
    `[hand, hand + w)` is dropped from the index.
  - During the first sweep nothing needs evicting.
- The writer never writes into `[evict, …)` regions that are still
  described by a log block it considers present, except as part of this
  hand-advancing eviction.

#### 5.5.3 Log blocks

- With N_e > 0, after each buffer written, append an entry (3.7) to the open
  log block. When the open block has exactly N_e entries, commit it:
  1. previous pointer ← the header's current **second-newest** pointer;
     magic set; unused entries zero;
  2. try lz4 on the 65 536 bytes; keep the compressed form only if it saves
     at least one 2^a sector, else store uncompressed. Stored size
     `s = ⌈psize / 2^a⌉ × 2^a`; zero-fill the padding;
  3. compute fletcher-4 (native order) over the `s` stored bytes;
  4. second-newest pointer ← newest pointer; newest pointer ← (address =
     hand, payload size = sum of the entries' asizes, payload start =
     entry 0's address, properties per 3.5, checksum);
  5. write the block at `hand`; `hand ← hand + s`.
- Every committed log block has **exactly N_e** meaningful entries: a reader
  restores N_e entries from every block. A partially filled block is never
  committed; buffers written after the newest committed log block are simply
  not persistent.
- The two pointer chains interleave: block k's previous pointer names block
  k − 2, the header names blocks n and n − 1, and the walk of 5.4 visits
  n, n − 1, n − 2, …

#### 5.5.4 Header updates and ordering

- After the writes of a batch (buffers and log blocks) have **completed**,
  rewrite the header with all fields current (evict, flags, both log
  pointers, log bytes/count, trim fields). If no buffer was written but
  `evict` advanced, rewrite the header too.
- The header must never name a log block whose write has not completed. If
  a log block write failed, restore the header's two pointers to the newest
  two log blocks that were written successfully (zero if none) before
  writing it.
- The reference does not issue a cache flush between the batch and the
  header write; a torn or stale state is caught by the checksums of 5.4. A
  writer should flush before the header write (recommended, not required for
  compatibility).

#### 5.5.5 What must not be persisted

- Dirty (not yet committed) data, metadata of other pools, or anything that
  is not a byte-exact physical copy of a committed pool block.
- Anything outside the header region and `[S, E)`. Labels and the boot
  region are written only as 3.2.
- A header whose pool GUID, device GUID, N_e or end differ from 5.3 (stock
  software would discard it; harmless but useless).

### 5.6 Rotary interval test

`O(b, t, x)` says whether address `x` lies in the time-ordered range that
starts at `b` (written earlier) and ends at `t` (written later) on the
rotary region:

```
O(b, t, x) = (b ≤ x ≤ t)            if b < t
           = (x ≤ t) or (x ≥ b)     if b > t   (the range wraps past E to S)
           = (x = t)                if b = t
```

**Validity of a log block pointer** `p` with `s = s(p)`,
`last = p.address + s − 1`, `ps = p.payload_start`, given `hand`, `evict`,
`first` (5.4) and S, E:

1. invalid if `s = 0`, `s > 65 536`, `ps < S` or `last > E`;
2. if `first` = 1: valid if and only if `last < hand`;
3. otherwise invalid if any of `O(ps, last, hand)`, `O(ps, last, evict)`,
   `O(hand, evict, ps)`, `O(hand, evict, last)` holds; else valid.

A zero pointer fails rule 1 and ends the walk.

### 5.7 Trimming cache devices

- Cache devices have no leaf ZAP, so their trim state is **not** kept in the
  MOS. The two header fields trim time and trim state carry it instead, and
  stock `zpool status -t` reports them for cache devices.
- `zpool trim` and `zpool initialize` cannot target a cache device (stock
  software looks only for pool members and fails with "no such device").
- With `l2arc_trim_ahead` > 0 stock software trims the whole cache region
  when a device is added, when its header is not acceptable, and at import
  when the stored trim state is not complete; it then writes a fresh header
  (5.5.1) whose trim fields are the completed trim's. During operation it
  trims ahead of the write hand. With the default 0 it never trims cache
  devices.
- A writer may trim any part of `[S, E)` that its own index no longer
  describes. Trimming changes no on-disk metadata except the header fields
  if it chooses to record a whole-device trim.

### 5.8 Cache device states

- `zpool offline <pool> <cache>` persists `offline` = 1 in the device's
  list element (3.1) and rewrites the `l2cache` object; `-t` (temporary)
  does not persist. `zpool online` clears it. A writer reopening an onlined
  device that was present before treats its in-memory index as discarded and
  rebuilds from the header (5.4) if rebuilding is enabled.
- Fault and degrade states may be recorded in the element as in S05 6.3;
  they have no effect on pool import.
- Expansion (`zpool online -e`) is refused for cache devices: E is fixed for
  the life of the header (a changed E makes the header unacceptable).
- `zpool clear` on a cache device resets in-memory counters only, unless the
  device was faulted or degraded, in which case the element is rewritten
  without those keys (as S23 5.8 for pool members, but in the `l2cache`
  object instead of the vdev tree).

## 6. Persistent versus in-memory state

| Item | Persistent? | Where / note |
|---|---|---|
| list of cache devices and their persistent flags | yes | MOS `l2cache` object (3.1) |
| cache device identity | yes | auxiliary labels (3.2) |
| persistent index (header, log blocks) | yes, optional | device (3.4–3.7) |
| cached buffers | yes, optional | device (3.8) |
| trim state of cache devices | yes | device header (5.7) |
| which blocks are cached (eligibility, MRU/MFU choice, prefetch policy, metadata/data balance, special-class exclusion) | no | policy (section 7) |
| feed rate, write size per interval, headroom, boost, write-endurance limits, scan markers | no | policy |
| eviction order inside the ARC; ARC size targets | no | policy |
| in-memory index of buffers written after the newest log block | no | lost at export |
| ARC (primary cache) contents | no | memory only |

An implementation is free in every "no" row. It may also never write the
persistent index. The only compatibility obligations are 3.1–3.2 (so that
stock software sees the same device list and labels) and, if it writes a
header or log blocks, the exact formats and rules of 3.4–3.7 and 5.5.

## 7. Tunables and properties (behavioural facts)

### 7.1 Dataset properties

`primarycache` and `secondarycache` are inheritable index properties (S20)
with values `none` (0), `metadata` (1), `all` (2); default `all`.

| Property | `all` | `metadata` | `none` |
|---|---|---|---|
| `primarycache` | user data and metadata of the dataset are kept in memory (ARC) after use | only metadata blocks are kept; user-data blocks are read and released | neither is kept |
| `secondarycache` | blocks of the dataset may be written to cache devices | only metadata blocks may be written to cache devices | none are |

"Metadata" here means: indirect blocks (level > 0), spill blocks, and
level-0 blocks of objects whose type is marked metadata (S10). The MOS is
always treated as `all`. The properties have no effect on blocks on disk
(S20).

Further eligibility rules of the reference L2ARC (policy): a block is
written to a cache device only if it belongs to that pool, is not already on
a cache device, has no read in progress, and its dataset's `secondarycache`
allows it; with `l2arc_exclude_special` = 1, blocks whose DVA[0] is on a
special or dedup class vdev are excluded; with `l2arc_noprefetch` = 1,
prefetched-but-unused blocks are skipped.

### 7.2 L2ARC tunables

Values are those of the consulted reference tree (a development version);
released versions differ in some defaults (Q1).

| Tunable | Default | Meaning |
|---|---|---|
| `l2arc_write_max` | 64 MiB in the code (the manual page of the same tree says 32 MiB) | maximum bytes written per second per cache device |
| `l2arc_headroom` | 8 | how far down the ARC lists to look for candidates per cycle, as a multiple of the write size; 0 = no limit |
| `l2arc_headroom_boost` | 200 (%) | headroom multiplier for the next cycle after compressible buffers were found; 100 disables |
| `l2arc_feed_secs` | 1 | seconds between feed cycles |
| `l2arc_feed_min_ms` | 200 | minimum feed interval in ms when `l2arc_feed_again` = 1 |
| `l2arc_feed_again` | 1 | feed as fast as possible while the cache is cold |
| `l2arc_noprefetch` | 1 | do not cache prefetched buffers that were never used, and do not read such buffers from the cache |
| `l2arc_norw` | 0 | 1 = no cache reads while writing to the cache device |
| `l2arc_mfuonly` | 0 | 0 cache MRU and MFU; 1 MFU only; 2 all metadata but only MFU data |
| `l2arc_exclude_special` | 0 | 1 = do not cache blocks stored on special/dedup vdevs |
| `l2arc_meta_percent` | 33 (%) | limit of ARC memory used by headers of cache-only buffers; also caps rebuild |
| `l2arc_trim_ahead` | 0 (%) | trim ahead of the write hand by this percentage of the write size (minimum 64 MiB); non-zero also enables whole-device trims (5.7) and makes a header with trim state ≠ complete unacceptable (5.3) |
| `l2arc_rebuild_enabled` | 1 | rebuild the index at import / online (5.4) |
| `l2arc_rebuild_blocks_min_l2size` | 1 GiB | devices whose end E is smaller get N_e = 0 (no log blocks, 5.3) |
| `l2arc_dwpd_limit` | 100 | device writes per day × 100 allowed after the first sweep; 0 disables (present in the consulted tree only) |
| `l2arc_ext_headroom_pct` | 25 | scan-depth cap as a percentage of each ARC list (consulted tree only) |
| `l2arc_meta_cycles` | 2 | consecutive cycles metadata may use the whole write budget (consulted tree only) |
| `l2arc_write_boost` | — | **not present** in the consulted tree; in released versions it adds to the write size while the ARC is cold (Q1) |

Only `l2arc_rebuild_blocks_min_l2size` and `l2arc_trim_ahead` influence
on-disk validity rules (5.3); all others are policy.

### 7.3 ARC tunables

| Tunable | Default | Meaning |
|---|---|---|
| `zfs_arc_max` | 0 | maximum ARC size in bytes; 0 = platform default (Linux/FreeBSD in the consulted tree: the larger of 5/8 of memory and memory − 1 GiB); at least 64 MiB |
| `zfs_arc_min` | 0 | minimum ARC size; 0 = the larger of 32 MiB and memory / 32 |
| `zfs_arc_meta_balance` | 500 | weighting of metadata versus data ghost hits; > 100 favours metadata |
| `zfs_arc_dnode_limit` | 0 | byte ceiling for dnode metadata; 0 = `zfs_arc_dnode_limit_percent` of the ARC maximum |
| `zfs_arc_dnode_limit_percent` | 10 (%) | see above |
| `zfs_arc_dnode_reduce_percent` | 10 (%) | size of dnode prune requests |
| `zfs_arc_average_blocksize` | 8 KiB | assumption used to size the ARC hash table |
| `zfs_arc_grow_retry` | 0 | seconds to wait before growing after memory pressure; 0 = built-in 5 s |
| `zfs_arc_shrink_shift` | 0 | log2 fraction reclaimed per step; 0 = built-in 7 |
| `zfs_arc_no_grow_shift` | 5 | no growth if free memory < ARC target >> this |
| `zfs_arc_overflow_shift` | 8 | overflow thresholds relative to the target |
| `zfs_arc_eviction_pct` | 200 (%) | eviction requested per byte of new allocation while overflowing |
| `zfs_arc_min_prefetch_ms` | 0 (= 1 s) | minimum lifetime of prefetched buffers |
| `zfs_arc_min_prescient_prefetch_ms` | 0 (= 6 s) | same for prescient prefetch |
| `zfs_arc_lotsfree_percent` | 10 (%) | throttle I/O below this free-memory percentage |
| `zfs_arc_sys_free` | 0 | memory to keep free; 0 = platform default |
| `zfs_arc_pc_percent` | 0 | page-cache-relative reclaim limit (Linux) |
| `zfs_compressed_arc_enabled` | 1 | keep buffers compressed in memory |
| `zfs_arc_meta_limit`, `zfs_arc_meta_limit_percent`, `zfs_arc_meta_min`, `zfs_arc_meta_prune`, `zfs_arc_meta_adjust_restarts`, `zfs_arc_meta_strategy` | — | **not present** in the consulted tree (removed when `zfs_arc_meta_balance` replaced the metadata limit); older releases have them (Q2) |

None of the ARC tunables has an on-disk effect.

## 8. Invariants and ordering rules

- Cache-device GUIDs never enter the vdev tree or the GUID sum.
- Every GUID in the `l2cache` list is unique within the pool's aux lists.
- A cache device is written only in its header region and `[S, E)`, plus
  its labels as in 3.2.
- The header written by a writer names only completed log blocks; the
  newest pointer's block lies immediately before the write hand at the time
  of the header write (5.4 derives `hand` from it).
- Each log block's previous pointer names the log block committed two
  commits earlier; each committed log block has exactly N_e entries.
- A reader never returns cached bytes that do not verify against the
  requesting block pointer.
- Nothing on a cache device is needed to import, read, scrub or repair the
  pool.

## 9. Examples

Computed by the spec author from the rules above; to be confirmed on golden
pools (Q4).

**Example 1: geometry.** A 10 737 418 240-byte file used as a cache device
with ashift 12: A = 10 737 418 240, H = 4 096, S = 4 198 400,
E = 10 736 893 952. `E − S` = 10 732 695 552, `⌊/ 2^24⌋` = 639, so
N_e = 639. The header region is `[4 194 304, 4 198 400)` with its checksum
record at leaf offset 4 198 360; the 512-byte structure starts at 4 194 304.

**Example 2: log block pointer properties.** Uncompressed log block
(stored size 65 536): logical field 127, stored field 127, compression 2,
checksum 7 → properties = `0x00000702007F007F`. The same block lz4-compressed
to 7 900 bytes on a device with ashift 12: stored size 8 192 (field 15),
compression 15 → properties = `0x0000070F000F007F`.

**Example 3: log entry properties.** A 128 KiB metadata block stored with
lz4 in 16 KiB, cached from the MFU list, not prefetched, not protected:
lsize field 255, psize field 31, compression 15, type field 2, list 3 →
properties = `0x0602000F001F00FF`. The cached copy occupies 16 384 bytes at
its address on a device with ashift ≤ 14.

**Example 4: the walk.** Log blocks were committed in the order L1 … L5.
The header names L5 (newest) and L4. L5's previous pointer names L3, L4's
names L2, L3's names L1, L2's and L1's are zero. The walk of 5.4 reads
L5, L4, L3, L2, L1 and stops when `p0` becomes the zero pointer (L1's
previous) — unless a validity or loop-guard rule stops it earlier.

## 10. Open questions

| # | Question | Status |
|---|---|---|
| Q1 | The consulted tree is a development version: `l2arc_write_boost` is absent, `l2arc_write_max` is 64 MiB in code but 32 MiB in its manual page, `l2arc_headroom` is 8, and `l2arc_dwpd_limit`, `l2arc_ext_headroom_pct`, `l2arc_meta_cycles` are new. Released versions are believed to use `l2arc_write_max` = `l2arc_write_boost` = 8 MiB and `l2arc_headroom` = 2 (not verified against a released tree). Policy only; confirm when a release tree is added to the references. | open |
| Q2 | Names and defaults of the removed `zfs_arc_meta_*` tunables (limit, limit_percent, min, prune, adjust_restarts, strategy) were not verifiable in the consulted tree. Behavioural only. | open |
| Q3 | Log block checksums are computed in native byte order (5.4 step 3), so a cross-endian rebuild fails at the first log block while the header is accepted. Confirm on a big-endian golden image; libuserzfs should compute and verify in its native order to match. | open |
| Q4 | Golden examples: hexdump of a header and the first log block of a cache device with ashift 9 and 12, before and after a wrap, to confirm 3.4 (in particular that bytes 472–511 are zero when H > 512) and Example 1. | open |
| Q5 | Exact lz4 acceptance rule for log blocks ("saves at least one sector"): the reference passes a maximum output size derived from the device ashift; confirm that a block compressing to exactly 65 536 − 2^a bytes is stored compressed. Not needed by readers. | open |
| Q6 | Should libuserzfs implement persistent L2ARC writing at all? Not a format question: the minimal compliant behaviour is 3.1–3.2 plus either no header writes or a fresh header (5.5.1). | open (design) |
| Q7 | Older releases (before persistent L2ARC) leave arbitrary bytes at leaf offset 4 MiB of cache devices; the header checksum (3.4) rejects them. Confirm no released version stored a different structure there. | open |

## 11. Revision history

| Revision | Date | Change |
|---:|---|---|
| 1 | 2026-12-01 | initial draft |
