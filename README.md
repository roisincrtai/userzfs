# userzfs

A complete ZFS implementation in user space, written in C++. It uses the
standard ZFS on-disk format of FreeBSD and Linux, with files or raw disks as
devices. `userzfsd` serves ZFS volumes over iSCSI and ZFS filesystems over
SMB. `userzfs_cli` administers it with `zpool`/`zfs` command syntax.

The project is under construction: the daemon, CLI, configuration and iSCSI
target (RAM and file LUNs) work today, while the pool engine and the SMB
server are being written. See `doc/plan.md`.

## Layout

| Directory | Contents |
|---|---|
| `src/libuserzfs/` | the ZFS engine → `libuserzfs.so` / `libuserzfs.dylib` (C ABI `userzfs.h`) |
| `src/userzfsd/` | the daemon |
| `src/cli/` | `userzfs_cli` |
| `src/smbfs/` | SMB1/2/3 server |
| `src/iscsi-target/` | iSCSI target |
| `src/common/` | YAML, JSON and control protocol shared by daemon and CLI |
| `share/etc/userzfs.yaml` | sample configuration |
| `src/tests/` | unit and product-level test suites |
| `doc/` | design documents and the on-disk format specification |

## Build

Requires CMake ≥ 3.20 and a C++20 compiler (Apple clang, clang, GCC).

```sh
cmake -S . -B build
cmake --build build -j
ctest --test-dir build --output-on-failure
```

The product suite prints the feature matrix (`src/tests/product/matrix.tsv`):
every ZFS feature with its milestone and its status (passed, failed, pending).

Results land in `build/bin` (`userzfsd`, `userzfs_cli`) and `build/lib`
(`libuserzfs`).

## Run

```sh
build/bin/userzfsd -c share/etc/userzfs.yaml        # foreground
build/bin/userzfsd -d -c /etc/userzfs/userzfs.yaml  # daemon
build/bin/userzfs_cli daemon status
build/bin/userzfs_cli zpool status
```

## Install

Install rules are off by default; the build tree is self-sufficient. To
install:

```sh
cmake -S . -B build -DUSERZFS_ENABLE_INSTALL=ON -DCMAKE_INSTALL_PREFIX=/usr/local
cmake --build build -j
cmake --install build
```

This installs `bin/userzfsd`, `bin/userzfs_cli`, `lib/libuserzfs.*`,
`include/userzfs.h` and `etc/userzfs/userzfs.yaml`.
