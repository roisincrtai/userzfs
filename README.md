# userzfs

A complete ZFS implementation in user space, written in C++. It uses the
standard ZFS on-disk format of FreeBSD and Linux, with files or raw disks as
devices. `userzfsd` serves ZFS volumes over iSCSI and NBD (so VMs can run on
them) and ZFS filesystems over SMB. `userzfs_cli` administers it with `zpool`/`zfs` command syntax.

The project is under construction: the daemon, CLI, configuration, the codec
layer, the iSCSI target and the NBD server (RAM and file backends) work today, while the pool engine and the SMB
server are being written. See `doc/plan.md`.

## Layout

| Directory | Contents |
|---|---|
| `src/libuserzfs/` | the ZFS engine → `libuserzfs.so` / `libuserzfs.dylib` (C ABI `userzfs.h`) |
| `src/userzfsd/` | libuserzfsd (`start_userzfs()`, the daemon runtime) and the `userzfsd` executable |
| `src/cli/` | `userzfs_cli` |
| `src/smbfs/` | SMB1/2/3 server |
| `src/iscsi-target/` | iSCSI target |
| `src/nbd-server/` | NBD server |
| `src/ui/` | UserZFS macOS app (pure Swift) |
| `src/common/` | YAML, JSON and control protocol shared by daemon and CLI |
| `share/etc/userzfs.yaml` | sample configuration |
| `share/icon/` | app icon designs (SVG) and `make-icns.sh` |
| `scripts/macos/` | `build.sh`, `deploy.sh`, `distribute.sh` |
| `src/tests/` | unit and product-level test suites |
| `doc/` | design documents and the on-disk format specification |

## Build

Requires CMake ≥ 3.20 and a C++20 compiler (Apple clang, clang, GCC); the
UserZFS app additionally needs Swift 5.10+ (macOS only).

```sh
scripts/macos/build.sh          # release build
scripts/macos/build.sh test     # build and run all test suites
scripts/macos/build.sh debug    # debug build
```

Nothing is built next to the sources. All output goes to `build/userzfs/`:
the superproject's `build/userzfs/` when this repository is a git submodule,
otherwise `./build/userzfs/` (`USERZFS_BUILD_DIR` overrides both).

| Path | Contents |
|---|---|
| `build/userzfs/bin/` | `userzfsd`, `userzfs_cli` |
| `build/userzfs/lib/` | `libuserzfs`, `libuserzfsd` |
| `build/userzfs/etc/` | `userzfs.yaml` (copied from `share/etc/`) |
| `build/userzfs/UserZFS.app` | the UserZFS app (macOS) |
| `build/userzfs/cmake/` | CMake and SwiftPM intermediates, test binaries |

Without `-c`, `userzfsd` and `userzfs_cli` use the installed default
configuration, or `../etc/userzfs.yaml` next to the executable when that is
missing.

The product suite prints the feature matrix (`src/tests/product/matrix.tsv`):
every ZFS feature with its milestone and its status (passed, failed, pending).

## Run

```sh
build/userzfs/bin/userzfsd                 # foreground, uses build/userzfs/etc/userzfs.yaml
build/userzfs/bin/userzfsd -d -c my.yaml   # daemon
build/userzfs/bin/userzfs_cli daemon status
build/userzfs/bin/userzfs_cli zpool status
```

## Package and distribute (macOS)

```sh
scripts/macos/deploy.sh               # signed (ad-hoc) app, DMG and tools archive in build/userzfs/dist
scripts/macos/deploy.sh --install     # also copy UserZFS.app to /Applications
scripts/macos/distribute.sh --check   # Developer ID and notary prerequisites
scripts/macos/distribute.sh           # Developer ID signing, notarization, stapling → build/userzfs/dist/direct
```

## Install

Install rules are off by default; the build tree is self-sufficient. To
install:

```sh
cmake -S . -B build/userzfs/cmake -DUSERZFS_OUTPUT_DIR="$PWD/build/userzfs" \
      -DUSERZFS_ENABLE_INSTALL=ON -DCMAKE_INSTALL_PREFIX=/usr/local
cmake --build build/userzfs/cmake -j
cmake --install build/userzfs/cmake
```

This installs `bin/userzfsd`, `bin/userzfs_cli`, `lib/libuserzfs.*`,
`include/userzfs.h` and `etc/userzfs/userzfs.yaml`.
