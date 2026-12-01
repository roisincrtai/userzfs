# userzfs — documentation

userzfs is a complete ZFS implementation in user space, written in C++. It
reads and writes the standard ZFS on-disk format used by FreeBSD and Linux.
Devices are regular files or raw disks. `userzfsd` serves volumes over iSCSI and
NBD and filesystems over SMB, and `userzfs_cli` administers it with
`zpool`/`zfs` syntax.

The ZFS engine and the SMB server are clean-room implementations. See
[clean-room.md](clean-room.md).

## Documents

| Document | Contents |
|---|---|
| [plan.md](plan.md) | Goals, deliverables, milestones, risks |
| [clean-room.md](clean-room.md) | Roles, allowed sources, provenance |
| [architecture.md](architecture.md) | Processes, layers, source layout, zero-copy, concurrency, memory, build |
| [api.md](api.md) | libuserzfs C ABI and C++ wrapper |
| [features.md](features.md) | Every pool feature flag: support level and milestone |
| [testing.md](testing.md) | Unit, product, interoperability, crash, fuzz, protocol tests |
| [design/daemon.md](design/daemon.md) | userzfsd, userzfs.yaml, control protocol, userzfs_cli commands |
| [design/io.md](design/io.md) | Devices, vdev tree, block I/O engine, scheduling, self-healing |
| [design/space.md](design/space.md) | Metaslabs, space maps, allocator, allocation classes, frees |
| [design/objects.md](design/objects.md) | Object sets, dnodes, block trees, buffer cache, ZAP |
| [design/cache.md](design/cache.md) | ARC, prefetch, cache devices (L2ARC), tunables, arcstats |
| [design/txg.md](design/txg.md) | Transaction groups, sync, write throttle, durability, intent log |
| [design/pool.md](design/pool.md) | Pool lifecycle, labels, configuration, features, background jobs |
| [design/datasets.md](design/datasets.md) | Dataset tree, snapshots, clones, properties, space, destroy, encryption |
| [design/filesystem.md](design/filesystem.md) | POSIX filesystem layer (ZPL) and the filesystem API |
| [design/replication.md](design/replication.md) | Send and receive streams |
| [design/volumes.md](design/volumes.md) | Volumes and the iSCSI target |
| [design/nbd.md](design/nbd.md) | nbd-server: NBD exports for VMs |
| [design/smb.md](design/smb.md) | smbfs: the SMB1/2/3 server |
| [design/ui.md](design/ui.md) | UserZFS macOS app |
| [spec/README.md](spec/README.md) | On-disk format specification (facts only), index and status |

## Naming

| Item | Name |
|---|---|
| Project | `userzfs` |
| Engine library | `libuserzfs.so` (Linux), `libuserzfs.dylib` (macOS) |
| Exported C symbols | `uzfs_*` in `userzfs.h` |
| C++ namespace | `userzfs` |
| Daemon | `userzfsd` |
| Admin client | `userzfs_cli` |
| Admin app | `UserZFS.app` (`com.cetuslab.userzfs.ui`) |
| Configuration | `userzfs.yaml` |
