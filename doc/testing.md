# Testing

## Test tree

```
src/tests/
  CMakeLists.txt     # registers the suites with CTest
  unit/              # C++ unit tests (userzfs_unit_tests), CTest "unit"
  product/run.sh     # product-level suite, CTest "product"
```

Run everything with `ctest --test-dir <build> --output-on-failure`.

- **unit:** every component in isolation, including YAML, JSON, the control
  protocol, digests, the config loader and the C ABI. Codec, format and
  engine tests join each milestone.
- **product:** builds nothing itself. It runs the installed-style binaries
  (`userzfsd`, `userzfs_cli`) the way an administrator would, in a private
  temporary directory. It covers:
  - command-line handling and config validation;
  - foreground and `-d` daemon modes, signals, pid file and socket lifecycle;
  - all CLI groups, concurrent clients, refusal of a second daemon;
  - iSCSI portal and LUN state, port conflicts.

  From M1 on it also creates and imports pools, writes data over iSCSI and SMB
  from client VMs, and checks results with the interop oracle. Every
  user-visible behaviour gets a product test.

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

## Crash consistency (`userzfs_stress`)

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

## CI

- Unit, golden and fuzz smoke tests run on every push (macOS and Linux runners).
- Sanitizer builds run nightly.
- Interop and crash suites run nightly on a machine with the Linux VM.
