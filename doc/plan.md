# Plan

## Goals

1. **Full ZFS in user space.** Implement every subsystem, including:
   - pools and vdevs, the block I/O path, space allocation;
   - transaction groups and the intent log;
   - datasets, snapshots, clones, bookmarks, properties;
   - **volumes** and the **POSIX filesystem layer** (ZPL);
   - send/receive, redundancy, scrub/resilver, dedup, block cloning, encryption.
2. **Standard on-disk format.** userzfs reads and writes the ZFS format used
   by FreeBSD and Linux and invents nothing new. A pool written by userzfs
   imports read-write elsewhere, and the reverse holds for every supported
   feature. Pools with unsupported features follow the feature-flag rules
   ([features.md](features.md)).
3. **Serve storage.** userzfsd serves:
   - **volumes** as iSCSI LUNs (`src/iscsi-target/`) and NBD exports
     (`src/nbd-server/`), so VMs can run on userzfs ([design/nbd.md](design/nbd.md));
   - **filesystems** over SMB (`src/smbfs/`, the full SMB1/SMB2/SMB3 protocol
     family, written in C++, see [design/smb.md](design/smb.md)).
4. **Zero-copy data path.** Data moves from devices through the cache to
   iSCSI and SMB without extra copies wherever the platform allows
   ([architecture.md](architecture.md#zero-copy-data-path)).
5. **Administration compatible with ZFS.** `userzfs_cli zpool …` and
   `userzfs_cli zfs …` take the same subcommands and options as the official
   tools ([design/daemon.md](design/daemon.md)).
6. **Clean room, C++.** The ZFS engine and smbfs are written from
   facts-only specs and public standards, with no code from other
   implementations ([clean-room.md](clean-room.md)).
7. **Self-contained project.** userzfs builds on its own; anything it needs
   from other projects is copied into it.

## Deliverables

| Item | Location | Product |
|---|---|---|
| ZFS engine | `src/libuserzfs/` | `libuserzfs.so` / `libuserzfs.dylib`, C ABI `userzfs.h` |
| Daemon | `src/userzfsd/` | `userzfsd`: foreground by default, `-d` to daemonize |
| Admin client | `src/cli/` | `userzfs_cli`: zpool/zfs syntax over the control socket |
| iSCSI target | `src/iscsi-target/` | static library linked into userzfsd |
| NBD server | `src/nbd-server/` | static library linked into userzfsd |
| Admin app | `src/ui/` | UserZFS macOS app (pure Swift) |
| SMB server | `src/smbfs/` | static library linked into userzfsd |
| Shared code | `src/common/` | YAML subset reader, JSON, control protocol |
| Configuration | `share/etc/userzfs.yaml` | YAML config of userzfsd |
| Tests | `src/tests/` | unit and product-level suites (CTest) |

## Non-goals

- **Kernel integration:** no kernel module, no `/dev/zfs`, no ioctl ABI
  compatibility. Local mounting (FUSE, FSKit) may come later through the
  filesystem API ([design/filesystem.md](design/filesystem.md)).
- **Lua channel programs:** their on-disk effects are ordinary sync tasks.
- **Inventing format extensions:** userzfs only implements features defined
  by the standard format.

## Guiding decisions

- **Read before write.** Every structure is first read from pools made by
  another implementation and checked byte-for-byte.
- **Feature by feature.** A feature counts as supported only when it is read,
  written and passes the interop tests.
- **Black-box oracle.** Stock ZFS in a Linux VM, run as a tool, checks what
  userzfs writes ([testing.md](testing.md)).
- **Own architecture.** Threads, cache, allocator, I/O engine and transactions
  are designed here.
- **Spec before code.** Each milestone's part of the format spec is written
  and reviewed before its implementation starts.
- **Product tests from day one.** Every milestone extends `src/tests/product`
  with end-to-end scenarios through userzfsd and userzfs_cli.

## Milestones

Each milestone ends with passing unit and product tests. The **Spec** column
lists the format documents needed first ([spec/README.md](spec/README.md)).

| # | Milestone | Main content | Spec | Done when |
|---|---|---|---|---|
| M0 | Foundation | project skeleton, userzfsd, userzfs_cli, control protocol, YAML config, iSCSI target and NBD server with RAM/file backends, codecs (nvlist, checksums, compression, features), test suites (**done**); then the platform layer (devices, executor, flush, buffer pool) and format views | S01–S04 | unit vectors and product tests pass |
| M1 | Read-only import | labels, uberblocks, vdev tree (single, mirror, raidz read), block pointers, object sets, dnodes, ZAP, dataset tree, volume read, `zpool import -o readonly=on`, `zpool status`, `zfs list` | S05–S12, read parts of S18, S21 | pools made by other implementations import read-only; every block verifies |
| M2 | Read-only LUN | `volume` backend in iscsi-target and nbd-server | — | a foreign volume is served read-only over iSCSI and NBD |
| M3 | Write path | txgs, dirty tracking, copy-on-write sync, allocator, space maps and log space maps, deferred frees, `zpool create/export`, `zfs create -V`, writes, frees, resize, write throttle | S13–S16 | the oracle's block check and scrub pass on pools written by userzfs |
| M4 | Crash safety and intent log | flush ordering, crash simulation, intent log write/claim/replay for volumes, log devices | S17 | thousands of simulated crashes with no damage |
| M5 | Volume backend (beta) | read-write volume LUNs and NBD exports, UNMAP, WRITE SAME, FUA, SYNCHRONIZE CACHE, NBD TLS, zero-copy I/O | — | SCSI conformance and filesystem stress over iSCSI pass; a VM boots and runs from an NBD export |
| M6 | Datasets | snapshots, clones, promote, rollback, rename, bookmarks, holds, properties, quotas, reservations, deadlists, livelists, background destroy | S18–S20 | interop matrix for all dataset operations |
| M7 | Filesystem (ZPL) | master node, znodes and system attributes, directories, files, symlinks, hard links, xattrs, NFSv4 ACLs, FUIDs, case/normalisation, user/group/project accounting and quotas, intent-log records and replay for filesystems, filesystem API | S33–S38 | trees written by userzfs mount and match on Linux/FreeBSD, and the reverse |
| M8 | smbfs core | SMB2/3 dialects 2.0.2–3.1.1, NTLMv2, signing, encryption, file/directory operations over the filesystem API, oplocks/leases, byte-range locks, change notify, durable handles, IPC$ with srvsvc/wkssvc | public specs | Windows, macOS and Linux clients pass the SMB product suite |
| M9 | Redundancy | raidz1/2/3 write, spares, scrub, resilver, sequential rebuild, self-heal, attach/detach/replace/online/offline, autoexpand, trim, initialize, error log | S21–S23 | fault-injection tests heal with no data loss |
| M10 | Replication | send/receive: full, incremental, compressed, raw, large-block, embedded, resumable, redacted | S24 | streams interchange with other implementations both ways |
| M11 | smbfs complete | SMB1 (NT LM 0.12), Kerberos/SPNEGO, compression, multichannel, SMB Direct (RDMA), SMB over QUIC, persistent handles and witness, DFS, alternate data streams, Previous Versions (snapshots), POSIX extensions, NetBIOS | public specs | full SMB protocol test matrix |
| M12 | Space efficiency | dedup (classic and log-based), block cloning (iSCSI copy offload, SMB server-side copy), allocation classes, large blocks/dnodes, all checksums | S25–S27 | interop matrix per feature |
| M13 | Encryption | key hierarchy, wrapping keys, raw send/receive, authenticated object sets | S28 | encrypted datasets interchange both ways |
| M14 | Advanced layouts | dRAID, device removal and indirect vdevs, raidz expansion, checkpoints, multihost, anyRAID | S29–S32 | interop matrix per feature |

### Feature-driven priority

Pools created with default settings by current implementations activate
some features immediately. userzfs can only import such pools **read-write**
once it supports them, so they come early (M1 read, M3 write):

- `lz4_compress`, `hole_birth`, `embedded_data`
- `spacemap_v2`, `log_spacemap`, `spacemap_histogram`
- `enabled_txg`, `extensible_dataset`, `empty_bpobj`
- `head_errlog`, `vdev_zaps_v2`, `async_destroy`

Filesystem datasets on such pools use `userobj_accounting`, `project_quota`
and `zilsaxattr`. Those features are written from M7. Before M7, pools that
contain filesystems import read-only.

## Risks

| Risk | Mitigation |
|---|---|
| Size of the scope (engine + filesystem + SMB) | strict milestone order; feature flags keep partly supported pools safe; product tests guard every step |
| Space accounting during sync | sync passes until nothing changes; oracle checks; crash tests from M3 |
| Write ordering (`fsync` does not flush the drive on macOS) | one flush primitive (`F_FULLFSYNC` / `F_BARRIERFSYNC`); crash simulation |
| Filesystem semantics (ACLs, case folding, xattrs) must match other implementations exactly | interop mounts on Linux/FreeBSD in the test matrix |
| SMB protocol breadth and client quirks | public protocol specs; Windows, macOS, Linux clients in product tests; a protocol torture suite |
| Zero-copy across layers | reference-counted buffers from the start; the copied iSCSI core is reworked to use them in M5 |
| Clean-room discipline | separate roles and a provenance record ([clean-room.md](clean-room.md)) |
| Raw disk access needs privileges | file vdevs need none; userzfsd runs with the rights its devices require |
