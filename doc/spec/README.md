# On-disk format specification

This directory is the only source of format facts for the implementation
(see [../clean-room.md](../clean-room.md)). Each document holds facts only:

- structure layouts as tables;
- constants and names;
- format-defined algorithms in mathematical notation or prose;
- invariants and ordering rules;
- annotated hexdumps of reference pools.

None of it contains code from another implementation.

## Document template

Each spec document has:

1. **Header:** revision number, status, and the milestone that needs it.
2. **Scope:** what the document covers and what it leaves to other documents.
3. **Structures:** one table per structure: offset, size, type, byte order,
   name, meaning, valid values.
4. **Constants and enumerations.**
5. **Algorithms:** in notation or prose, with test vectors.
6. **Invariants and ordering rules.**
7. **Examples:** annotated hexdumps from reference pools.
8. **Open questions:** questions from implementers and their answers.

## Index

Status values: **planned**, **draft**, **reviewed**.

| # | Document | Contents | Needed by | Status |
|---|---|---|---|---|
| S01 | [nvlist encoding](S01-nvlist.md) | XDR and native nvlist formats: header, pair encoding, data types, nesting, arrays, alignment, reader checks | M0 | draft |
| S02 | [Checksums](S02-checksums.md) | algorithm numbers and capabilities, fletcher-2/4, SHA-256, SHA-512/256, Skein, Edon-R, BLAKE3 (salting, output word order), byte order, embedded checksums (label, gang, intent log), crypt truncation | M0 | draft |
| S03 | [Versions and features](S03-features.md) | pool versions, feature GUIDs, flags, dependencies, feature ZAPs (for read / for write / descriptions / enabled txg), states and refcounts, label feature list, import checks, compatibility files | M0 | draft |
| S04 | [Compression](S04-compression.md) | algorithm numbers, lzjb, gzip (zlib), zle, lz4 framing, zstd framing and level/version header, decoding rules | M0 | draft |
| S05 | [Labels and device layout](S05-labels.md) | label locations and sizes, boot region, data area start/end, label nvlist keys, vdev tree nvlist (types, GUIDs, ashift, metaslab array/shift, children, state flags) | M1 | draft |
| S06 | [Uberblocks](S06-uberblocks.md) | uberblock fields, ring slot size and count by ashift, selection rule, GUID sum, multihost and checkpoint fields, label write ordering on config change | M1 | draft |
| S07 | [Block pointers](S07-block-pointers.md) | DVA layout (vdev, offset, asize, gang bit), block pointer fields (sizes, compression, checksum, type, level, flags, birth txgs, fill), embedded block pointers and their payload packing, holes and hole births, gang headers (classic and dynamic) | M1 | draft |
| S08 | [MOS and object directory](S08-mos.md) | MOS object types, object directory entries (config, root dataset, sync bplist, history, error logs, features, dedup/clone tables, removal, checkpoint, ...) | M1 | draft |
| S09 | [Object sets](S09-object-sets.md) | object-set root layout by size class, meta-dnode, accounting dnodes, object-set types, MAC fields | M1 | draft |
| S10 | [Dnodes and block trees](S10-dnodes.md) | dnode fields, slots and large dnodes, bonus area, spill pointer, indirect block shift, levels, block-id mapping, object types and bonus types list | M1 | draft |
| S11 | [ZAP](S11-zap.md) | micro ZAP (entry format, limits, large micro ZAP), fat ZAP (header, pointer table, leaves, chunks, entry chains), name hash and salt, normalisation flags, integer and array values | M1 | draft |
| S12 | [Volume objects](S12-volumes.md) | volume object set contents, data object, volume ZAP entries, volume-specific property rules | M1 | draft |
| S13 | [Metaslabs and allocation classes](S13-metaslabs.md) | metaslab array, sizing rules, vdev class assignment (normal, special, dedup, log, embedded log), slop rule | M3 | draft |
| S14 | [Space maps](S14-space-maps.md) | space map object and header (with histogram), v1/v2 entry encoding, debug entries, condensing rules | M3 | draft |
| S15 | [Log space maps](S15-log-spacemaps.md) | pool log summary, per-txg log objects, metaslab unflushed txg, replay rule on import | M3 | draft |
| S16 | [Txg and durability rules](S16-txg-durability.md) | txg numbering, deferred-free window, sync-to-convergence constraints visible on disk, write/flush ordering, bpobj (sync frees, deferred frees, empty bpobj) | M3 | draft |
| S17 | [Intent log](S17-intent-log.md) | log header in the object-set root and its states, log block pointers, header form and trailer form blocks, chain verifier and sequence numbers, record header and exact layouts of every volume and filesystem record (write with split-piece flags, truncate, clone range, create family with FUID/ACL/xattr sections, remove, link, rename variants, setattr with platform mask conventions, ACL, set SA xattr), reading and end-of-chain rules, writing, durability and freeing rules, claim at import, replay rules, destroy, discard without replay, running without a log (`sync=disabled`) | M4, M7 | draft |
| S18 | [DSL directories and datasets](S18-dsl.md) | dsl_dir and dsl_dataset layouts, flags, child/snapshot ZAPs, origin/free/MOS directories created at pool creation, initial txg, extensible-dataset fields | M6 (read in M1) | draft |
| S19 | [Deadlists, livelists, destroy](S19-deadlists.md) | deadlist structure and bucketing, merge rules on snapshot destroy, livelist layout, background destroy tree | M6 | draft |
| S20 | [Properties](S20-properties.md) | dataset and pool property names, kinds, encodings and defaults; where each value is stored; inheritance storage (local/received/explicit inherit, `$hasrecvd`, `$iuv`); user, snapshot and delegated-permission entries; set/inherit write rules, quota and reservation accounting, volume size and automatic reservation, feature activation, history records; write-time effects on blocks | M6 | draft |
| S21 | [raidz](S21-raidz.md) | column layout, parity equations (P, Q, R) over GF(2^8), skip sectors, allocation size rounding, reconstruction combinations | M9 (read in M1) | draft |
| S22 | [Scan, error logs, dirty-time logs](S22-scan.md) | scan record (24 words) and flags, scan queue, error-scrub record, `last_scrubbed_txg`, what a scrub must record for `zpool status` (start, progress/resume points, pause, cancel, completion), traversal set and txg filter, verification of every copy (DVAs, mirror children, raidz columns and parity, gang blocks), self-healing repair writes, counters, error-log rotation, dirty-time log format and when scans touch it, resilver deferral, history records, persistent vs in-memory statistics | M9 | draft |
| S23 | [Vdev ZAPs, trim, initialize, rebuild](S23-vdev-zaps-trim.md) | which vdevs have root/top/leaf ZAPs, index and sentinel rules, every ZAP entry (allocation bias, unflushed txgs, checkpoint, obsolete, rebuild, raidz expansion, vdev properties), manual trim and initialize records and states, trimmable ranges (free, outside the deferred window, data area only, raidz translation), progress offsets, autotrim, rebuild record, what `zpool clear` persists | M9 | draft |
| S24 | Send stream | record types and layouts, begin/end payloads, compound stream header, resume token, redaction, raw-stream fields, running checksum | M10 | planned |
| S25 | Dedup table | classic table objects and entry layout, log-based dedup layout, class rules | M12 | planned |
| S26 | Block-reference table | per-vdev table objects and entry layout, byte-order variant | M12 | planned |
| S27 | [Cache devices](S27-cache-devices.md) | cache devices in the MOS `l2cache` list (element keys), auxiliary labels and states, add/remove/online/offline rules, persistent L2ARC device layout, device header (fields, label checksum), log block pointers, log blocks and entries (bit layouts, fletcher-4, lz4), rebuild walk and validity rules, writer rules and ordering, cache-device trim state, persistent vs in-memory policy, ARC/L2ARC tunables, `primarycache`/`secondarycache` | M12 | draft |
| S28 | Encryption | crypto key objects, wrapping (PBKDF2 parameters), master/HMAC keys, per-block key derivation and salt rotation, IV/MAC/salt placement in block pointers, dnode and object-set authentication | M13 | planned |
| S29 | dRAID | configuration, permutation tables, group/row layout, distributed spares, failure domains | M14 | planned |
| S30 | [Device removal](S30-device-removal.md) | configuration keys while removing and after, removal state record, indirect mapping (bonus, entries), obsolete counts, births, obsolete space map and precision flag, condensing record, obsolete bpobj and remap deadlists, loading order and the indirect chain, DVA translation with split blocks and chained removals, reading, physical birth of remapped ranges, frees and obsolete tracking, optional remap and condense, performing/completing/cancelling a removal, safe refusal | M14 | draft |
| S31 | raidz expansion and anyRAID | expansion state and reflow offset, layout before/after; anyRAID tile maps | M14 (expansion read in M9) | planned |
| S32 | [Checkpoint and multihost](S32-checkpoint-multihost.md) | checkpointed uberblock entry, checkpoint space maps, states and feature refcount, taking a checkpoint, frees while it exists, discard, rewind and read-only checkpoint import, intent-log rule; `multihost` property and host ID, uberblock MMP fields per writer state, reserved slot and heartbeats, delay estimate and suspension, when an activity check is required, its duration and procedure, claim phase, tunables, safe refusal | M14 | draft |
| S33 | [Filesystem master node and versions](S33-zpl-master.md) | filesystem objects and their types, master node and every entry (`VERSION`, `ROOT`, `DELETE_QUEUE`, `SA_ATTRS`, `SHARES`, `FUID`, name-rule and default-quota entries, quota objects), ZPL versions 1–5 and pool-version map, filesystem creation (objects, initial contents, root directory attributes), version upgrade, delete queue semantics, shares directory, virtual `.zfs` directory, writer rules for object allocation, generation numbers, link counts, parent pointers | M7 | draft |
| S34 | [System attributes and znodes](S34-system-attributes.md) | SA master node, registry encoding, layouts, SA buffer header and attribute placement, layout selection, bonus/spill split and spill sizing, every ZPL attribute (mode, size, times, links, flags, parent, gen, uid/gid, symlink, rdev, xattr nvlist, DACL, projid, scanstamp, seq), fixed-offset rule, legacy znode layout, flags word, legacy-to-SA conversion, file data block size selection, holes, timestamp rules | M7 | draft |
| S35 | [Directories](S35-directories.md) | directory object, entry value encoding (object number and type bits), name limits (including `longname`), UTF-8 validation, full text-preparation transform (Unicode 5.0.0 case folding and normalisation), match modes per case-sensitivity, insert/remove/lookup rules, `.`/`..` and listing, directory size and link counts, link/unlink/rmdir/rename changes, extended-attribute directories | M7 | draft |
| S36 | [ACLs and FUIDs](S36-acls-fuids.md) | FUID-format and old ACE layouts (abstract, standard, object ACEs), every ACE type, flag and mask bit, SA DACL storage, legacy embedded ACL record and external ACL objects, ACL-related object flags, trivial (mode) ACL, mode derived from an ACL, inheritance at creation under each `aclinherit`, chmod under each `aclmode`, `acltype` effects, access-check rules, POSIX ACL xattrs (Linux), FUID encoding, FUID table object and packed nvlist, SID-to-FUID mapping | M7 | draft |
| S37 | [Accounting and quotas](S37-accounting-quotas.md) | user/group/project used objects (location, key formats, `obj-` object counts), which objects are charged and how much, per-txg delta rule, dnode and object-set flags, enabling conditions, quota objects and entries, new-filesystem and root-filesystem state, upgrade (rescan), project-0 caveat, raw-receive reset, writer duties | M7 | draft |
| S38 | [Extended attributes and streams](S38-xattrs.md) | xattr directories and attribute files, SA xattr nvlist, size limits, `xattr` property placement and fallback rules, lookup/listing/set/remove rules, Linux and FreeBSD namespace naming, cross-platform naming, conventions for SMB streams and DOS attributes and macOS resource forks and Finder info | M7 | draft |
| S39 | [Vdev configuration changes](S39-vdev-changes.md) | version and feature gates, GUID rules, operations refused under a checkpoint; `zpool add` (validation, ids, two-phase metaslab preparation, class records, spares and cache), attach (mirror insertion, top-level takeover, DTL and resilver/rebuild start), replace (replacing and spare vertices, completion), detach (leaving labels, one-child collapse and GUID takeover), device states in the configuration, resilver view, split (original and new pool, interrupted splits), reguid, labelclear, initialize rules, log/cache/spare removal (log → hole), hot spares | M9 (read side M1) | draft |

## Reference pools

The pools used for the examples are listed in `../../tests/golden/README.md`
(created with M0). Every hexdump in a spec names the pool image and the offset.
