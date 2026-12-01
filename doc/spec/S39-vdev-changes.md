# S39 — Vdev configuration changes

| | |
|---|---|
| Revision | 1 |
| Status | draft |
| Needed by | M9 (read side M1) |

## 1. Scope

This document gives the on-disk effects and the rules of every operation
that changes a pool's vdev configuration, so that an implementation can
read pools left by them (also half-way, after a crash) and can perform them
or refuse them safely:

- `zpool add` of top-level vdevs (section 4), including the log, special and
  dedup classes, and of spares and cache devices;
- `zpool attach` / `zpool detach` (mirror conversion, 5, 7);
- `zpool replace`, `replacing` and `spare` vertices, hot-spare activation
  (6);
- `zpool online`, `offline`, fault, degrade and `clear` as they appear in the
  configuration (8);
- resilver and sequential rebuild as far as the vdev configuration is
  concerned (9);
- `zpool split` (10), `zpool reguid` (11), `zpool labelclear` (12),
  `zpool initialize` (13);
- removal of log, cache and spare devices (14); hot spares (15).

Left to other documents:

- label layout and keys: S05; uberblocks, GUID sum and the label/uberblock
  write order of a txg: S06 (in particular 6.1);
- MOS configuration object and aux lists: S08 3.4;
- metaslab array, `metaslab_shift` choice, classes: S13;
- space maps (DTL objects are space maps): S14; log space maps: S15;
- scan record, resilver range, DTL semantics, resilver deferral: S22;
- per-vdev ZAPs, trim/initialize/rebuild records, `zpool clear`: S23;
- cache devices and the persistent L2ARC: S27;
- removal of top-level data vdevs (indirect vdevs): S30;
- checkpoints and multihost: S32; raidz expansion and anyRAID attach: S31;
  dRAID distributed spares: S29.

## 2. Conventions

- "Reference implementation" and "stock tools" as in S22 2.
- A **configuration write** in txg `t` means: the MOS `config` object is
  rewritten (S08 3.4.1) and, for every top-level vdev marked dirty in `t`,
  the label nvlists of all its leaves are rewritten with `txg` = `t` in the
  order of S06 6.1 (even labels, uberblocks to all top-level vdevs, odd
  labels). "Dirty all" means every top-level vdev is dirty.
- **Initial label**: the label written on a device when it joins the pool
  (S05 5.3): member nvlist with `txg` = 0 and `create_txg`, zero boot block,
  txg-0 uberblock template.
- **Leaving label**: what the reference writes on a device that leaves the
  pool (detach, log removal, completed data removal): all four labels are
  rewritten exactly like an initial label (member nvlist of the pool with
  `txg` = 0, `create_txg` = 0, zero boot block, txg-0 uberblock template in a
  fresh 128 KiB ring). The labels are **not** erased; because `txg` = 0 they
  describe no synced configuration (S05 8.2), and an importer ignores the
  device unless no other label exists. Write failures are ignored.
- `TXG_INITIAL` = 4, the first txg of a pool (S16 5.1).

## 3. General rules

### 3.1 Version and feature gates

| Item | Requirement |
|---|---|
| hot spares | pool version ≥ 3 |
| separate log vdevs (`is_log`) | pool version ≥ 7 |
| cache devices | pool version ≥ 10 |
| `hole` top-level vdevs | pool version ≥ 19 |
| a `replacing` vertex below a `replacing` vertex | pool version ≥ 28 |
| special / dedup class | feature `allocation_classes` enabled (S13 2.5) |
| dRAID, anyRAID top-level vdevs | features `draid`, `anyraid` (S29, S31) |
| sequential rebuild (`-s`) | feature `device_rebuild` enabled (S23 3.9) |
| top-level data vdev removal | feature `device_removal` enabled (S30) |

### 3.2 GUIDs

- Every vertex of the vdev tree has a random non-zero GUID unique in the pool
  (holes: 0). Operations that insert a vertex choose a new random GUID.
- The uberblock GUID sum (S06 5.1) is recomputed every txg from the tree; any
  operation in this document that adds, removes or renames a vertex changes
  it. Spares and cache devices are not counted.
- Exceptions where a vertex **takes over** another GUID: 7.3 (a leaf
  promoted to top-level takes its former parent's GUID) and 11 (reguid).

### 3.3 Operations refused while a checkpoint exists

While feature `zpool_checkpoint` is active (a checkpoint exists or is being
discarded, S32), the reference refuses: attach (including replace and spare
activation), detach, split, reguid, and every `zpool remove` (top-level,
log, spare and cache). `zpool add`, online/offline/clear, scrub and
initialize remain allowed. A writer without checkpoint support must not open
such a pool read-write at all (S03).

### 3.4 Concurrency restrictions (reference policy)

- No attach/replace while a top-level data removal is running (S30).
- No sequential rebuild while a resilver is running or scheduled, and no
  resilvering attach while a sequential rebuild is running.
- One raidz expansion at a time (S31).

These are policy; violating them produces no invalid on-disk state that this
document defines, but a writer should follow them.

## 4. `zpool add`

### 4.1 Request validation (reference)

1. The request is a root vertex whose children are new top-level vdevs, plus
   optional `spares` and `l2cache` arrays. At least one of the three must be
   non-empty.
2. Every new leaf is checked for use (S05 labels): a label of an active pool
   member, a device already added in the same txg (initial label with the same
   `create_txg`), or a spare or cache device of this pool is "in use" and the
   add fails.
3. Each new top-level vdev's `ashift` comes from the request or the devices.
   Unless forced, if all existing top-level vdevs share one `ashift`, a new
   top-level vdev with a different `ashift` is refused.
4. While a top-level removal is running, or if any indirect vdev exists
   (S30): new top-level vdevs must not be raidz or dRAID, mirrors must have
   only leaf children, and during a running removal the new `ashift` must
   equal the pool's largest `ashift`.
5. Class gates of 3.1. A request entry may carry `is_log` = 1 (log class) or
   the string key `alloc_bias` = `special` / `dedup` on a top-level vdev
   (request only; this key is never stored in the configuration).

### 4.2 Effects, in order

**Txg A** (the add txg):

- New leaves get initial labels (S05 5.3) before the txg is synced, with
  `create_txg` = A.
- Each new top-level vdev is appended to the root: its `id` = the current
  `vdev_children`, which grows by one per new vdev. Holes are never reused.
- The new top-level vdevs appear in the MOS configuration with
  `metaslab_array` = 0, `metaslab_shift` = 0, their `asize` and `ashift`,
  `is_log`, `create_txg` = A, and per-vdev ZAPs (S23 5.1): a top ZAP for
  each new top-level vdev, a leaf ZAP for each new leaf, all listed in
  `com.delphix:vdev_zap_map`.
- Class records in the new top ZAP (S13 2.4–2.5): `org.zfsonlinux:allocation_bias`
  = `log` for log vdevs (current writers), `special` or `dedup` for those
  classes; for special and dedup the `allocation_classes` refcount is
  incremented once per vdev. dRAID/anyRAID feature refcounts are incremented
  in the same txg.
- `min_alloc` / `max_alloc` (S05 5.1) are recomputed.
- Configuration write with the new top-level vdevs dirty (their leaves'
  labels get real nvlists with `txg` = A).

**Txg B** (next configuration update): dirty all, so every label in the pool
now describes the new `vdev_children` (S05 8.4 step 3).

**Txg C** (metaslab preparation): for each concrete top-level vdev with
`metaslab_array` = 0 (and not a log vdev being removed), `metaslab_shift` is
chosen (S13 4.1) and the metaslab array object (S13 2.2) is allocated; the
configuration is written again with both values. From then on blocks may be
allocated on the vdev.

Crash rules:

- A crash after A but before C leaves a concrete top-level vdev with
  `metaslab_array` = 0. It holds no blocks. A reader ignores it for
  allocation purposes (S13 2.1); a writer completes txg C at its first
  configuration update after import.
- The two-step order exists so that no block pointer can name a vdev that is
  not yet in a durable configuration. A writer must not allocate on a new
  top-level vdev before the configuration naming it is durable.

### 4.3 Adding spares and cache devices

- Spares: each device gets an auxiliary label with `state` = 3 (S05 5.2),
  unless it already is a spare known on the system (it then keeps its GUID and
  label: spares may be shared between pools, 15). The device nvlist is
  appended to the MOS `spares` list (S08 3.4.2) in txg A.
- Cache devices: S27 5.1.
- Neither changes the vdev tree, the GUID sum or member labels.

## 5. `zpool attach`

### 5.1 Preconditions (reference)

- The target `old` is a leaf (attach to a raidz or anymirror top-level vdev
  is expansion, S31).
- For plain attach, `old`'s parent is a `mirror` or the root (i.e. `old` is
  a top-level leaf).
- The new device is a single leaf, not in use (4.1 step 2), with allocatable
  size ≥ the requirement of `old`'s position (S05 2.3), and `ashift` ≤ the
  top-level vdev's `ashift`.
- A hot spare may not be attached to a log vdev; for special and dedup
  vdevs a spare must have the same rotational kind as `old`.
- 3.3 and 3.4.

### 5.2 Tree changes

1. If `old`'s parent is not a `mirror`, a new `mirror` vertex M is inserted:
   M gets a new random GUID, takes `old`'s `id` and position, and `old`
   becomes M's child 0.
2. If `old` was top-level, M becomes the top-level vdev and **takes over**
   every top-level item from `old`: `metaslab_array`, `metaslab_shift`,
   `asize`, `ashift`, `is_log`, `non_allocating`, `removing`, `create_txg`,
   the top ZAP (`com.delphix:vdev_zap_top`, with its bias, checkpoint and
   other entries). `old` keeps only leaf keys and its leaf ZAP.
3. The new leaf is appended as the last child of the mirror (its `id` = old
   child count); its `create_txg` is copied from `old`; it gets a new leaf
   ZAP.
4. The top-level vdev is dirty: configuration write in the attach txg `t`.
   All leaves of the top-level vdev get labels whose `top_guid` is the
   top-level GUID (now M's GUID if step 1 applied at top level).

### 5.3 Resilver bookkeeping

- The new leaf's DTL (S22 3.9) is set to the txg range
  `[TXG_INITIAL, t + 3)`: a space map object is allocated, the range written,
  and the leaf's `DTL` key added, in txg `t`.
- Healing resilver (default): the leaf gets `resilver_txg` = `t` (S05 6.3)
  and a resilver is started (S22 5.2, function 2, range from the DTLs). If a
  resilver is already running and feature `resilver_defer` is enabled, the
  leaf gets `com.datto:resilver_defer` in the MOS configuration instead (S22
  5.14).
- Sequential rebuild (`-s`): the leaf gets `rebuild_txg` = `t` and the
  top-level vdev's rebuild record is started (S23 3.9).
- History record (internal, S08 3.6): `vdev attach` with text
  `attach vdev=<new path> to vdev=<old path>`.

## 6. `zpool replace` and hot spares

### 6.1 Replacing

`zpool replace pool old new` is an attach (5) with these differences:

- `old` may be any leaf, including a child of raidz (not a raidz vertex
  itself).
- The inserted vertex has type `replacing` (or `spare`, 6.2): child 0 =
  `old`, last child = `new`. A `replacing` vertex behaves as a mirror for
  reading (S21 2.1, S22 5.5.3). If `old`'s parent already is a `replacing`
  vertex, `new` is appended to it (pool version ≥ 28); if it is a `spare`
  vertex, `old` and `new` must both be spares or both non-spares.
- In-place replacement (same path for `old` and `new`): `old`'s stored
  `path` becomes `<path>/old` and its `devid` is dropped, so the two can be
  told apart; the rename is undone if `new` is detached (7.2).
- History text: `replace vdev=<new> for vdev=<old>`.

### 6.2 Activating a hot spare

- When `new` is a device in the pool's `spares` list, the inserted vertex has
  type `spare` (child 0 = `old`, child 1 = the spare). Only an inactive spare
  may replace an active spare.
- The spare's labels become ordinary member labels of this pool with
  `is_spare` = 1 (S05 5.1) and the leaf carries `is_spare` = 1 in the tree.
  The spare **stays** in the MOS `spares` list; its list element and the tree
  leaf share the GUID.
- History text: `spare in vdev=<spare> for vdev=<old>`.
- A spare shared with other pools is "in use" for them while active here
  (15).

### 6.3 Completion

When a resilver or rebuild completes (S22 5.9, S23 3.9), the reference looks
for finished vertices and detaches (7) as follows:

| Vertex | Condition | Detached |
|---|---|---|
| `replacing` | the last child's DTL is empty and child 0 holds no data that exists nowhere else | child 0 (`old`) |
| `spare` where child 0 or the last child has `unspare` = 1 | the flagged child's DTL is empty and the other one holds no only-copy data | the child that is **not** flagged (flag on child 0, the original: the spare goes away; flag on the last child: the original goes away) |
| `spare` with more than two children | the extra spares are no longer needed | spares beyond the first |
| `replacing` that was child 0 of a two-child `spare` | the replacement finished | also the spare (child 1 of the `spare` vertex) |

`unspare` = 1 is set on child 0 of a `spare` vertex when the original device
is brought back (`zpool online` with the unspare flag, or `zpool clear` of a
fault): the spare is then released once the original is resilvered. A
completed replacement of a device that has no spare simply collapses the
`replacing` vertex (7.3).

## 7. `zpool detach`

### 7.1 Preconditions (reference)

- The target is a leaf whose parent is a `mirror`, `replacing` or `spare`
  vertex (with at least two children).
- The leaf must not hold the only valid copy of any txg range (its siblings'
  DTLs must not make it required). Otherwise "device busy".
- 3.3.

### 7.2 Effects (all in the detach txg `t`)

1. The detached leaf receives leaving labels (2) before it is removed.
2. It is removed from its parent; the remaining children are compacted so
   that their `id`s equal their new array indices.
3. Its DTL space map object is freed and its `DTL` key disappears with it;
   its leaf ZAP is destroyed and removed from `com.delphix:vdev_zap_map`.
4. If it was the in-place replacement of 6.1, the `/old` path suffix of its
   sibling is removed.
5. If it was child 0 of a `spare` vertex whose last child is an ordinary
   hot spare, the spare becomes a permanent member: it is removed from the
   MOS `spares` list in the same txg (and from other pools' lists later, by
   those pools).
6. If the parent is left with one child, the parent is removed (7.3).
7. Configuration write with the top-level vdev dirty.
8. History record `detach` with text `vdev=<path>`.

### 7.3 Collapsing a one-child vertex

When a `mirror`, `replacing` or `spare` vertex P is left with a single child
C:

- C takes P's `id` and position.
- If P was top-level: C **takes P's GUID** (C's previous GUID is dropped),
  C takes over the top-level items of 5.2 step 2 back from P, and unless the
  pool property `autoexpand` is on, C keeps P's `asize`.
- The labels on C's device still carry C's old GUID until rewritten; their
  `top_guid` equals P's GUID. A reader accepts this (S05 8.5 step 4, the
  `top_guid` exception).
- If P was a `spare` vertex, C's `unspare` flag is cleared.

## 8. Device states in the configuration

All of the following are written by a configuration write of the leaf's
top-level vdev in the txg after the command (the MOS configuration and all
labels of that top-level vdev). For spares and cache devices the element in
the `spares` / `l2cache` list is rewritten instead (S27 5.8).

| Command | Keys written on the leaf (S05 6.3) | Notes |
|---|---|---|
| `zpool offline` | `offline` = 1 | refused if the leaf holds the only copy of some data (not for log vdevs) or if the top-level vdev would become unusable (not for log vdevs). For a log leaf holding the only copy, the log is first emptied. |
| `zpool offline -t` | none | temporary: not persisted, so the leaf is online again after import |
| `zpool offline -f` | `faulted` = 1, `aux_state` = `external` | persistent fault, honoured at import (S05 6.3) |
| `zpool offline -f -t` | `faulted` = 1 without `aux_state` | not honoured at import |
| automatic fault after errors | `faulted` = 1, `aux_state` = `err_exceeded` | if the leaf holds the only copy of some data it is marked `degraded` instead |
| `zpool online` | removes `offline`, `faulted`, `degraded`, `aux_state` as applicable | may set `unspare` (6.3); with `-e` or `autoexpand`: the vdev may grow (S13 4.2) and `expansion_time` is set |
| `zpool clear` | removes `faulted`, `degraded`, `aux_state` | S23 5.8; persists nothing if nothing was faulted or degraded |
| device disappeared | `removed` = 1 | |
| device missing at import | `not_present` = 1 | |

A leaf whose device fails to open is unavailable but its configuration is
not changed except by the rows above.

## 9. Resilver and rebuild (configuration view)

- **What needs it.** A leaf needs repair when its DTL (S22 3.9) is non-empty:
  after attach/replace (5.3), after it was offline or unavailable while txgs
  were written, or after failed writes. A DTL is a space map object in the
  MOS whose "allocated" ranges are txgs; it is named by the leaf's `DTL`
  key; interior vertices have no stored DTL.
- **Scan function.** A healing resilver is a scan with function 2 (S22 3.2,
  4.1) whose txg range is `[min DTL txg − 1, max DTL txg + 1]` over all
  leaves (S22 5.2 step 3). A sequential rebuild uses the per-top-level rebuild
  record instead (S23 3.9).
- **Completion** (S22 5.9, 5.13): the DTL of each repaired leaf is replaced
  by its part not covered by the scan; leaves whose DTL became empty lose
  `resilver_txg` / `rebuild_txg` (reference behaviour); deferred resilvers are
  started; then 6.3 collapses finished `replacing` and `spare` vertices
  (detaches, 7). Each of these steps is its own configuration write.
- A writer that does not implement resilvering must not change DTLs and
  should not start scans on a pool with non-empty DTLs (S22 5.13); stock
  software resilvers at its next import.

## 10. `zpool split`

`zpool split pool newpool [devices]` detaches one leaf from every mirror and
makes a new pool from those leaves.

### 10.1 Preconditions (reference)

- Every non-log, non-hole top-level vdev of the pool is a mirror (indirect
  vdevs are skipped), and exactly one leaf per mirror is named (holes and
  log positions are given as holes; trailing log vdevs are not counted).
- Each chosen leaf is healthy, writable, not a spare or cache device, its
  parent is a `mirror`, and it holds no only-copy data and needs no resilver.
- Spares and cache devices cannot be part of the split. 3.3 applies.
- Intent logs are flushed and emptied first.

### 10.2 Effects on the original pool

1. The chosen leaves are taken offline in memory, and the original pool's
   MOS configuration gets the key `splitcfg` (S05 6.6), an NVLIST holding a
   UINT64_ARRAY `guid_list` with the GUIDs of the chosen leaves, one per
   top-level position (0 for hole positions).
   Configuration write with all top-level vdevs dirty.
2. The new pool is created (10.3).
3. In one later txg: each chosen leaf is removed from its mirror (7.2 steps
   2–3: DTL freed; its leaf ZAP is handed to the new pool and not destroyed
   here); a mirror left with one child collapses (7.3), and that child is
   marked as splitting, which makes its configuration carry `orig_guid` = its
   GUID before the collapse (S05 6.3) for as long as the split bookkeeping
   lasts. `splitcfg` disappears; the vdev ZAP index is rebuilt (S23 3.2);
   history `detach` per leaf. Configuration write, dirty all.

### 10.3 The new pool

- **Pool GUID**: new random value. **Name**: the requested name.
- **Vdev tree**: root (GUID = new pool GUID) whose children, at the same
  indices as in the original pool, are the chosen leaves as top-level vdevs,
  or holes at log and hole positions. Each chosen leaf keeps **its own leaf
  GUID**, its leaf ZAP, and takes the top-level items of its former mirror:
  `metaslab_array`, `metaslab_shift`, `asize`, `ashift` and the mirror's top
  ZAP object number. These are valid because the new pool's MOS is,
  byte-for-byte, the original MOS as of the split txg (the disks are copies).
- The configuration carries `com.delphix:has_per_vdev_zaps`, and the labels
  and MOS configuration of the new pool carry `split_guid` = the original
  pool's GUID until the first configuration write of the new pool completes
  the split.
- The new pool's initial labels carry the txg of the original pool's
  current uberblock (S05 5.3 exception) rather than 0.
- In its first txgs the new pool: frees every DTL object inherited from the
  original MOS; rebuilds its vdev ZAP index (ZAPs not named by its tree are
  destroyed); writes empty `spares` and `l2cache` lists if the original had
  them; discards intent-log claims (logs were emptied); applies requested
  properties; writes a configuration with all vdevs dirty; history `split`
  with text `from pool <original name>`.
- By default the new pool is left exported (`state` = 1); stock tools keep
  it imported only when asked to (`-R`).
- The new pool's `splitcfg` (MOS only) holds just `split_guid` = the
  original pool's GUID (no `guid_list`); only the original pool's `splitcfg`
  lists leaves.

### 10.4 Interrupted splits

- A leaf whose label carries `split_guid` equal to a pool's GUID belongs to
  the split-off pool, not to that pool (S05 8.5 step 4).
- At import of the original pool, if `splitcfg` is present: the listed
  leaves are tried; if every listed leaf now reports that it was split off
  (or any listed leaf no longer exists), the split is completed (10.2 step 3)
  in memory and at the next configuration write; otherwise the leaves are
  returned to the pool and the split is abandoned.

## 11. `zpool reguid`

- Changes the pool GUID to a new random value or, with `-g`, to a given
  non-zero value not used by another imported pool.
- Refused while a checkpoint exists and unless the root vertex is healthy
  (every device present), because absent devices would keep the old GUID.
- One txg `t`: the root vertex's GUID (= the pool GUID) is replaced, so the
  GUID sum changes by `new − old` (mod 2^64); dirty all; configuration write:
  the MOS `config` and every member label get the new `pool_guid`; history
  `guid change` with text `old=<n> new=<n>`.
- Not changed: vdev GUIDs, spare and cache labels (they carry no pool GUID),
  any dataset or object.
- Side effects: persistent L2ARC headers carry the pool GUID (S27 3.4); a
  header not rewritten since the reguid is discarded at the next import.
- Crash rule: labels may hold the new GUID while a cached configuration still
  names the old one; an importer must therefore not compare label
  `pool_guid` with an untrusted configuration's GUID, only with the trusted
  MOS configuration's (S05 8.5).

## 12. `zpool labelclear`

Stock tools, on a device that is not an active member (an exported or
potentially active pool's member needs `-f`; an offline member of an active
pool may be cleared with `-f`):

1. For each of the four label positions (computed from the device size
   rounded down to 256 KiB, S05 2.2): if the 112 KiB nvlist area unpacks as
   an nvlist (no checksum check), has a non-zero `guid` and a `state` ≤ 4,
   the label bytes `[16 KiB, 256 KiB)` (nvlist area and uberblock ring) are
   overwritten with zeros. The blank area and the boot-environment block
   (`[0, 16 KiB)`) are left untouched. Labels that do not unpack are left as
   they are.
2. If any label had `state` = 4 (cache device), the 512 bytes at leaf offset
   4 MiB (the L2ARC device header, S27 3.4) are zeroed.
3. Nothing else (boot region, data area) is written.

## 13. `zpool initialize`

Records, states and pattern: S23 3.8, 4.2, 5.6. Configuration-level rules:

- Only concrete leaf members can be initialized; spares, cache devices,
  holes, indirect and missing vertices cannot (stock software fails with "no
  such device" or "invalid").
- The leaf must be writable. Offline or faulted leaves stop their run; the
  state stays 1 and the run resumes when the leaf is onlined.
- A top-level data removal (S30), split (10) or raidz expansion (S31)
  stops running initializations without changing their state; a log-vdev
  removal cancels them (state 2).
- Detach destroys the leaf ZAP, and with it the record (7.2).

## 14. Removing log, cache and spare devices

`zpool remove <pool> <device>` (refused while a checkpoint exists, 3.3):

| Device | Effect |
|---|---|
| inactive hot spare | removed from the MOS `spares` list (rewritten in that txg). An active spare is refused ("busy"). Labels untouched. dRAID distributed spares cannot be removed. |
| cache device | S27 5.2 |
| log top-level vdev | 14.1 |
| other top-level vdev | S30 |

### 14.1 Log vdev removal

1. Allocation from the log vdev stops; the intent logs of all datasets are
   flushed and emptied so that no block remains on it (if any block cannot be
   moved, the removal fails and allocation resumes).
2. Running initialize and trim on its leaves are cancelled (state 2).
3. In one txg: the vdev is marked removing (in memory; log vdevs never carry
   the `removing` key, S05 6.2), its leaves' DTL objects and leaf ZAPs are
   freed/destroyed, its metaslab space maps, metaslab array, unflushed-txg
   object (S15) and top ZAP are freed and the ZAPs removed from the index.
4. The vertex is replaced by a `hole` at the same `id` (GUID 0, listed in
   `hole_array`, S05 6.5); configuration write, dirty all.
5. After that configuration is durable, the removed device gets leaving
   labels (2). (Writing them earlier could lose a device that the durable
   configuration still names.)

History: `vdev remove` with text `<pool> vdev (<type>) <path>` for spares,
cache and log devices.

## 15. Hot spares

- **MOS list.** Object-directory entry `spares` → packed-nvlist object with
  one key `spares` (NVLIST_ARRAY), element keys as for cache devices (S27
  3.1) plus `is_spare` = 1; dRAID distributed spares appear with type
  `dspare` (S29).
- **Labels of an inactive spare**: auxiliary label, `state` = 3, keys
  `version`, `state`, `guid`, and path hints (no `ashift`). Like cache
  devices they carry no pool GUID.
- **Sharing.** The same spare device (same GUID) may be listed by several
  pools. While it is active in one pool (6.2) its labels are that pool's
  member labels with `is_spare` = 1; the other pools see it as in use.
- **Activation and release**: 6.2, 6.3, 7.2 step 5.
- **Import.** Spares that cannot be opened stay in the list. An active spare
  is recognised by its GUID appearing both in the tree and in the list.
- A spare is never counted in the GUID sum unless it is active (then as a
  tree leaf).

## 16. Persistent versus in-memory state

| Item | Persistent? | Where |
|---|---|---|
| tree shape, GUIDs, ids, top-level items | yes | MOS `config`, labels |
| per-leaf state keys (8) | yes | MOS `config`, labels |
| temporary offline / fault | no | memory only |
| DTLs | yes | space maps named by `DTL` |
| resilver progress | yes | scan record (S22) |
| rebuild progress | yes | top ZAP rebuild record (S23) |
| split bookkeeping | yes | `splitcfg` (MOS only), `split_guid`, `orig_guid` |
| spares and cache device lists | yes | MOS `spares`, `l2cache` |
| which spare is "in use" by another pool | no | derived from labels and imported pools |
| error counters | no | reset at import and by `zpool clear` |

## 17. Invariants and ordering rules

- Top-level `id`s never change and are never reused; removed log vdevs
  become holes, removed data vdevs become indirect (S30).
- Interior children's `id`s always equal their array index (renumbered on
  detach).
- No block is ever allocated on a top-level vdev before a durable
  configuration names it and before its metaslab array exists.
- A device leaves the pool only after a durable configuration no longer
  names it; its leaving labels are written after that (14.1) or are harmless
  because their `txg` is 0 (detach).
- Every vertex insertion or removal is accompanied, in the same txg, by the
  creation or destruction of the affected per-vdev ZAPs and DTL objects and
  the matching index changes (S23 7).
- The GUID sum of the tree written in txg `t` matches the uberblock of `t`.

## 18. Examples

To be filled from golden pools: the MOS configuration and a leaf label
(a) after `zpool add` (between txg A and C, and after C), (b) during a
`zpool replace` (replacing vertex with DTL), (c) after `zpool attach` of a
top-level disk (mirror vertex taking over the metaslab array), (d) after
detach back to a single disk (GUID takeover), (e) the original and new pool
after `zpool split`, (f) a hole after log removal, (g) labels after
`zpool labelclear`.

## 19. Open questions

| # | Question | Status |
|---|---|---|
| Q1 | 4.2: confirm on a golden pool that txg A writes `metaslab_shift` = 0 and `metaslab_array` = 0, and that a crash between A and C leaves a pool stock software opens and completes. | open |
| Q2 | 5.3: the DTL range `[4, t + 3)` makes the first resilver after attach cover almost all txgs (range lower bound 3). Confirm on a golden pool; it matches "resilver everything" semantics. | open |
| Q3 | 6.3 table, second row: the reference keeps the child flagged `unspare` and detaches the other. Confirm with a golden pool of `zpool online` after a spare activation. | open |
| Q4 | 10.3: the exact moment `split_guid` disappears from the new pool's labels, and whether `orig_guid` (10.2 step 3) ever reaches labels after the split completes. | open |
| Q5 | 2 "leaving labels": a detached device keeps a member label with `txg` = 0 and `create_txg` = 0. Confirm that stock import tools ignore such a device when the pool's real members are present (S05 8.2), and that `zpool import` does not list it as a separate pool. | open |
| Q6 | 4.1 step 2 lists "a spare or cache device of this pool" as in use for add; confirm the reference message and whether a device that is a spare of another imported pool may be added as a normal vdev (believed refused at creation only). | open |
| Q7 | Should libuserzfs implement split and reguid in M9, or refuse them? Not a format question. | open (design) |
| Q8 | Older releases performed reguid outside syncing context; the on-disk result (one txg with new GUID, dirty all) is believed identical. | open |

## 20. Revision history

| Revision | Date | Change |
|---:|---|---|
| 1 | 2026-12-01 | initial draft |
