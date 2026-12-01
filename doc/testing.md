# Testing

## Test tree

```
src/tests/
  CMakeLists.txt        # registers the suites with CTest
  unit/                 # C++ unit tests (userzfs_unit_tests), CTest "unit"
  product/
    run.sh              # runner, CTest "product"
    lib.sh              # helpers shared by cases
    matrix.tsv          # the feature matrix
    cases/*.sh          # product test cases
```

Run everything with `scripts/macos/build.sh test` (or `ctest --test-dir build/userzfs/cmake --output-on-failure`).

## Feature matrix

userzfs is a full-featured ZFS, so the product suite is organised around a
**feature matrix** (`src/tests/product/matrix.tsv`) that lists everything the
product must do. One row covers each of:

- every `zpool` and `zfs` subcommand with its option groups;
- every pool feature flag (enable, activate, interop in both directions);
- every pool and dataset property (set, inherit, effect);
- every vdev type;
- every checksum and compression algorithm;
- filesystem (POSIX) semantics and SMB protocol capabilities;
- iSCSI functions;
- interop with other ZFS implementations;
- crash, fault and scale scenarios.

Each row has an ID (`ZPOO-014`), a milestone and the case script that tests
it. A case declares the rows it covers in a header line (`# covers: …`).

The runner executes every case in a private work directory and prints the
matrix:

| Status | Meaning |
|---|---|
| PASS | the covering case passed |
| FAIL | the covering case failed (the run fails) |
| PENDING | no case yet; its milestone has not landed |

A milestone is complete only when every row tagged with it is PASS. Adding a
feature means adding its cases and pointing its rows at them. The matrix
never loses rows. The suite runs on macOS and Linux (bash 3.2 or newer).

Kinds of case:

- **unit:** components in isolation (YAML, JSON, control protocol, digests,
  config loader, C ABI; codecs and engine parts as they land).
- **product:** the real `userzfsd` and `userzfs_cli`, driven the way an
  administrator would drive them. From M1 on the cases create and import
  pools, write data over iSCSI and SMB from client VMs, and check results with
  the interop oracle.

## Layers of testing

| Layer | What | When |
|---|---|---|
| Unit | codecs, format views, layout math, ZAP, space map encoding, allocator, property rules | every build |
| Golden | reading reference pools made by other implementations; byte-exact comparison of structures and data | every build |
| Interop | pools and streams exchanged with stock ZFS in both directions, checked by its own tools | every format-affecting change, nightly |
| Crash | random operations + simulated power loss + re-import + invariant checks (`userzfs_stress`) | nightly; thousands of cycles before each milestone |
| Fuzz | label/nvlist/ZAP/block pointer/stream parsers on corrupted input | continuous |
| Fault | device errors, checksum corruption, missing devices, slow devices | nightly |
| End to end | volumes as iSCSI LUNs: SCSI conformance tool, filesystem stress from guest VMs | per milestone from M2 |
| Performance | throughput and latency on file and raw-disk vdevs; sync-write latency; scrub rate | per milestone from M5 |

## Golden reference pools

A script run in the Linux VM creates a set of small reference pools with stock
ZFS:

- single, mirror, raidz1/2/3, dRAID;
- with and without each feature;
- volumes with known content patterns;
- snapshots, clones, bookmarks;
- compressed, deduplicated, and encrypted datasets with known keys.

The pool images and their expected content (checksums per volume, a `zdb`-style
JSON dump of the structure) are stored compressed under `src/tests/golden/`. They
are produced by running the tools only, as black-box observation. Each image
records the implementation version that made it.

## Interoperability oracle

A Linux VM with stock ZFS (several versions: the current release and the two
before it), reached over SSH from the test runner. Each direction has its own
check sequence.

**libuserzfs → stock:**

1. Create a pool with libuserzfs and run a workload.
2. Export the pool.
3. In the VM:
   - run a full block check (`zdb -bcc`, plus the metaslab and space checks);
   - import, scrub, verify volume content;
   - export.
4. Re-import the pool with libuserzfs and verify again.

**stock → libuserzfs:**

1. Create a pool in the VM (optionally with a compatibility file) and run a
   workload there.
2. Import with libuserzfs, `userzfs_cli zdb` verification, read and verify the data.
3. Write more with libuserzfs.
4. Check again with stock ZFS.

**Streams:** send with each implementation and receive with the other, for
every stream option.

A test passes only if both sides agree and every checker is clean.

**Pools written by libuserzfs (M3).** `src/tests/tools/mkpool` creates pools
on file devices, makes volumes and writes them twice (the second time after
a read-write re-import); the `write.sh` product case does the same through
userzfsd (`zpool create`, `zfs create -V`, NBD writes) and keeps its images
when `WRITTEN_OUT` is set. `src/tests/golden/check-written.sh` runs in the
`zfs-ref` guest (stock OpenZFS 2.2.2) on each pool: `zdb -bcc` (every block
read and verified, "No leaks"), import without mounts, scrub (nothing
repaired, healthy), volume and snapshot SHA-256 against what userzfs wrote,
a native write into a volume (with `sync=disabled`: an intent log left in a
dataset that is destroyed later shows a 4 KiB zdb "leak" even in pools made
by stock ZFS alone), export, `zdb -bcc` again, then native destroys of every
clone and snapshot and a third `zdb -bcc`. `mkpool --reopen` then
imports the natively written pools read-write with libuserzfs (processing
the frees native ZFS left in `sync_bplist`), writes more, and the check runs
a second time.

| Pools | Layouts | Result |
|---|---|---|
| mkpool | stripe of 2, mirror, raidz1, raidz2, raidz3; volblocksize 4K–128K | pass |
| natively modified, re-written by libuserzfs | the same five | pass |
| mkpool with lzjb metadata and a filled volume destroyed before export | stripe, mirror, raidz1 | pass (no leaks: the freed space is back in the space maps) |
| `write.sh` through userzfsd | stripe, mirror, raidz2 at ashift 12; NBD-written data | pass |
| native pools whose volume has snapshots (`make-native-snap.sh`), head rewritten by libuserzfs | stripe, raidz1 | pass: snapshots unchanged, killed blocks in the deadlist, no leaks |
| `mkpool --snap`: snapshots, rollback, a clone with its own snapshot, snapshot destroys (DSL identities checked by libuserzfs) | stripe, mirror, raidz1 | pass: every volume, clone and snapshot SHA-256 matches natively; native ZFS then destroys every clone and snapshot over libuserzfs's deadlists and zdb finds no leaks |
| `mkpool --promote`: volume renames in place and moved under a filesystem clone of the root, snapshot renames (single and `-r`), a clone with its own snapshot promoted and renamed | stripe, raidz1 | not run natively yet |
| pools made by a stock `zpool create` with default features (`make-native-features.sh`: log space maps, histograms, hole_birth, embedded data, per-vdev ZAPs active), re-imported read-write by libuserzfs and written (`mkpool --reopen`), twice | stripe, raidz1 | pass (both rounds) |
| the same pools with snapshots taken, written and destroyed by libuserzfs (`mkpool --reopen-snap`; shared empty bpobj references) | stripe, raidz1 | pass |
| `mkpool --promote`: renamed datasets and snapshots, a promoted clone | stripe, raidz1 | pass (and in round 2) |
| raw disks in a macOS guest (`macos-raw-server.sh`, userzfsd as an ordinary user, disks opened through `authopen`): raidz1 of four disks, served over iSCSI and NBD to the stock Linux initiator and kernel NBD client in another guest (`linux-write-client.sh`, 16/16) | raidz1 | pass |
| a pool made by stock ZFS in the Linux guest on four real disks (`make-native-shared.sh`: default features, GPT partitions, volume, snapshot, filesystem), the same disks then attached to the macOS guest: userzfs finds it inside the partitions, imports it read-write, checks contents, writes, snapshots, scrubs (`macos-native-import.sh`, 10/10); stock ZFS then verifies it (`verify-native-shared.sh`) | raidz1 | pass: no leaks, all SHA-256 match, native snapshot destroys clean |
| raw block devices in `uzfs-linux` (`linux-write-*.sh`) | raidz1 of four disks; ext4 written by open-iscsi, data by the kernel NBD client (16/16 client checks) | pass (disk leaves imported natively through loop devices) |

**macOS guest without developer tools.** `src/tests/macvm/stage-macos.sh`
copies a build and the test data; `macos-run-tests.sh` runs the unit and
product suites there as an ordinary user (all pass).

## Crash consistency (`userzfs_stress`)

Implemented so far: the `crash_*` unit tests (`src/tests/unit/test_crash.cpp`).
Devices with a volatile write cache lose power at a chosen write: a random
subset of the unflushed writes reaches the medium, every later I/O fails.
For 25 cut points per layout (stripe, mirror, raidz1), spread over a
workload of volume writes and syncs, the pool must import from the media at
the last committed txg or the one being committed, with exactly the volume
contents of that txg, then accept writes and export cleanly. A second test
cuts the power at each write of a read-write re-import, a write and an export
(the label rewrites of S06 §6.1 included): the pool must always import, with
either the old or the new volume contents. A third cuts the power during
snapshots, rollbacks, a clone and snapshot destroys: the pool imports at a
committed txg with that txg's head contents and every DSL identity holds.

- Runs against pools on `FaultDevice`s. The fault device tracks which
  writes have been flushed.
- A random operation mix: volume writes/unmaps/flushes, snapshots, clones,
  destroys, property changes, vdev attach/detach, scrub start/stop.
- At random points it **crashes**:
  - the in-memory library state is discarded;
  - every device keeps all flushed writes plus a random subset (or a random
    reordering) of unflushed writes;
  - optionally a torn write appears at a sector boundary.
- It re-imports and checks invariants:
  - the pool imports;
  - the txg is at least the last one whose sync returned;
  - every volume holds the data of all flushed or FUA writes;
  - `userzfs_cli zdb` verification passes: no leaked, double-allocated or unreadable blocks,
    and space accounting matches.
- Failing seeds are saved and replayed as regression tests.

## Fuzzing

libFuzzer targets for:

- nvlist decoding;
- label parsing;
- uberblock selection;
- block-pointer decoding;
- ZAP leaf parsing;
- space map decoding;
- send-stream parsing;
- decompressors.

Corpora start from the golden pools. The rule is that corrupted input yields
an error, never a crash or a hang.

## End to end with the target

- The existing SCSI conformance tool against volume LUNs, with the extra
  checks for UNMAP, WRITE SAME, COMPARE AND WRITE, GET LBA STATUS, and
  provisioning VPD pages.
- Filesystem erase and stress (APFS, HFS+, ExFAT) from macOS guest VMs, as for
  the current backend. After each run: export, then `userzfs_cli zdb` verification and the
  stock ZFS check.

## In virtual machines (macvm)

RAM disks and file devices are harmless and are tested on the development
Mac. **Raw disks are tested only inside VMs.** Use two macvm guests, linked
clones of a clean base snapshot:

```bash
macvm clone base uzfs-host --snapshot clean      # runs userzfsd (as a normal user)
macvm clone base uzfs-client --snapshot clean    # the tester
```

- **NBD disks in a guest:** `macvm disk NAME attach nbd://HOST:PORT/EXPORT`
  gives a guest a disk served by userzfsd. Virtualization.framework's NBD
  client runs on the host, so `HOST` is either `127.0.0.1` (userzfsd on the
  Mac) or another guest's NAT address (userzfsd in `uzfs-host`).
- **Raw device layer:** `tests/rawdisk_exercise --erase /dev/rdiskN` drives
  libuserzfs's raw-disk device inside a guest. It covers geometry, patterns at
  the first and last sectors and across the disk, flush, re-open and
  read-back, sequential throughput, refusal of out-of-range and unaligned
  requests, and discard. It refuses a disk with a mounted volume.

What has been verified this way:

| Setup | Checks |
|---|---|
| userzfsd on the Mac (RAM and file exports) → `uzfs-client` | export sizes and block sizes as configured (512 and 4096); 256 MiB of raw guest writes read back identically in the guest and on the host over NBD; APFS made on the file export, 200 files plus 512 MiB identical after remount, volume verifies |
| userzfsd in `uzfs-host`, run as the unprivileged user → `uzfs-client` | `rawdisk_exercise` passes on both exports; APFS on the file export, 301 files identical after remount, volume verifies |
| `uzfs-client` raw virtio disk | `rawdisk_exercise` passes (device layer on a real `/dev/rdiskN`) |
| Linux guest `uzfs-linux` (Ubuntu 24.04, GCC 13): full build | unit suite (101) and product suite (daemon, devices, golden, nbd; matrix 38/0) pass, as on macOS |
| `uzfs-linux`: golden `g-raidz1` vdevs served over NBD, read-only, as `/dev/vdb`–`vdd` | userzfsd, run as the unprivileged user (group `disk`, no root), finds and imports the native-ZFS pool from raw block devices; `zfs list` matches native ZFS |
| `uzfs-linux`: scratch disk `/dev/vde` | `rawdisk_exercise` passes on a Linux block device |

| Two Linux guests: `uzfs-linux` serves, `uzfs-lclient` reads (M2) | userzfsd (unprivileged) imports the native-ZFS raidz1 pool from raw block devices and serves its volumes read-only; open-iscsi 2.1.9 discovers, logs in and reads both LUNs, the kernel NBD client reads both exports: SHA-256 equal to native ZFS, devices read-only, writes refused (17/17, `src/tests/macvm/linux-client.sh`) |

Linux guests come from `macvm import` (a cloud image) and are driven on their
console. Linux is also the platform for the clients (open-iscsi, nbd-client,
SMB mounts) in later milestones.

## CI

- Unit, golden and fuzz smoke tests run on every push (macOS and Linux runners).
- Sanitizer builds run nightly.
- Interop and crash suites run nightly on a machine with the Linux VM.
