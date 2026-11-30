# Architecture

## Processes

```
                 ┌──────────────────────────── userzfsd ─────────────────────────────┐
 userzfs_cli ───►│ control server (Unix socket, framed JSON)                         │
 (zpool/zfs      │      │                                                            │
  syntax)        │      ▼                                                            │
                 │ command layer ──► libuserzfs.so (ZFS engine, C ABI)               │
                 │                       ▲                ▲                          │
 iSCSI initiators│ iscsi-target ─────────┤ volumes        │ filesystem API           │
 ───────────────►│   (LUN backends: volume, file, ram)    │                          │
 NBD clients / VMs│ nbd-server ──────────┘                │                          │
 ───────────────►│   (export backends: volume, file, ram) │                          │
 SMB clients     │ smbfs ─────────────────────────────────┘                          │
 ───────────────►│   (SMB1/2/3 server)                                               │
                 └───────────────────────────────────────────────────────────────────┘
                                         │
                              files / raw disks (vdevs)
```

- **libuserzfs** (`src/libuserzfs/`) is the engine. It knows nothing about networks, sockets or
  configuration files. Everything goes through its C ABI ([api.md](api.md)).
- **libuserzfsd** is the daemon runtime: `start_userzfs()` owns the engine
  instance, imports pools from `userzfs.yaml`, runs the iSCSI, NBD and SMB
  services and serves the control socket ([design/daemon.md](design/daemon.md)).
  The `userzfsd` executable is only an option parser around it. The UserZFS
  app calls it in a subprocess of itself.
- **userzfs_cli** is a thin client. It parses `zpool`/`zfs` syntax, sends
  requests over the control socket and formats the replies like the official
  tools. All administration goes through it.

## Engine layers

```
 ┌──────────────────────────────────────────────────────────────────────┐
 │ C ABI (userzfs.h)  ·  C++ wrapper (userzfs.hpp)                      │  api/
 ├──────────────────────────────────────────────────────────────────────┤
 │ Filesystem (ZPL) │ Volumes │ Replication (send/recv) │ Management    │  zpl/ volume/ replication/ admin/
 ├──────────────────┴─────────┴─────────────────────────┴───────────────┤
 │ Datasets: tree, snapshots, clones, bookmarks, holds, properties,     │  dataset/
 │ space accounting, deadlists/livelists, destroy, encryption keys      │
 ├──────────────────────────────────────────────────────────────────────┤
 │ Intent log          │ Transaction engine (txg, sync tasks, throttle) │  intentlog/ txg/
 ├─────────────────────┴────────────────────────────────────────────────┤
 │ Object layer: object sets, dnodes, block trees, buffer cache, ZAP,   │  object/ zap/
 │ system attributes, dedup table, block-reference table                │  sa/ dedup/ clone/
 ├──────────────────────────────────────────────────────────────────────┤
 │ Pool: lifecycle, labels/uberblocks, config, features, history,       │  pool/
 │ error log, background jobs (scan, trim, removal, expansion, ...)     │
 ├──────────────────────────────────────────────────────────────────────┤
 │ Space: metaslabs, space maps, log space maps, allocator, classes     │  space/
 ├──────────────────────────────────────────────────────────────────────┤
 │ Block I/O engine: transforms, ditto/gang/embedded, verify, repair    │  blockio/
 ├──────────────────────────────────────────────────────────────────────┤
 │ Vdev tree: leaf, mirror, raidz, dRAID, anyRAID, indirect, spare,     │  vdev/
 │ replacing, root; per-leaf scheduler; health                          │
 ├──────────────────────────────────────────────────────────────────────┤
 │ Codecs: nvlist (XDR), checksums, compression, crypto, byte order     │  codec/
 │ Format views: endian-aware typed views over on-disk bytes            │  format/
 ├──────────────────────────────────────────────────────────────────────┤
 │ Platform: devices, executor, buffers, flush, memory budget, logging  │  platform/
 └──────────────────────────────────────────────────────────────────────┘
```

Each layer depends only on the layers below it. Upward notifications (I/O
completion, memory pressure, events) go through callbacks and the event bus,
never through direct calls.

## Source layout

```
userzfs/
  CMakeLists.txt             # self-contained project
  README.md
  doc/                       # this documentation and the format spec
  share/etc/userzfs.yaml     # sample configuration
  src/
    libuserzfs/              # the engine → libuserzfs.so / .dylib
      include/userzfs.h      #   exported C ABI (only uzfs_* symbols)
      include/userzfs.hpp    #   header-only C++ wrapper (planned)
      exports/               #   version script / exported-symbols list
      src/
        api/ platform/ codec/ format/ vdev/ blockio/ space/ pool/ object/ zap/ sa/
        dedup/ clone/ txg/ intentlog/ dataset/ zpl/ volume/ replication/ admin/ events/
      third_party/           #   lz4, zstd, blake3, mbedtls, zlib (pinned, unmodified; planned)
    userzfsd/                # libuserzfsd (start_userzfs) and the userzfsd executable
    cli/                     # userzfs_cli
    common/                  # YAML subset reader, JSON, control protocol (daemon + CLI)
    iscsi-target/            # iSCSI target (copy of the Cetus target core + service adapter)
    nbd-server/              # NBD server (exports for VMs)
    ui/                      # UserZFS macOS app (pure Swift, SwiftPM)
    smbfs/                   # SMB1/2/3 server
    tests/
      unit/                  # C++ unit tests (CTest "unit")
      product/               # end-to-end tests through userzfsd + userzfs_cli (CTest "product")
      tools/                 # test clients (nbd_probe)
```

## Zero-copy data path

Moving data without copying it is a design rule for every layer, not an
optimisation added later.

- **Buffers.** All block data lives in reference-counted, pooled buffers
  (`BufRef`): page-aligned extents that can be chained into scatter lists.
  A read hands the caller references to cached buffers, never a copy. A write
  takes ownership of the caller's buffers when it can.
- **Device I/O.** Devices read into and write from these buffers directly
  (`preadv`/`pwritev`; `F_NOCACHE` on macOS and `O_DIRECT` on Linux where
  supported; `io_uring` with registered buffers later). Alignment is
  guaranteed by the buffer pool.
- **Transforms.** A block passes through compression, encryption and checksum
  once, writing into a new buffer only when the bytes actually change.
  Uncompressed, unencrypted blocks are shared between the device buffer and
  the cache.
- **Cache to network.**
  - iSCSI Data-In PDUs and SMB READ responses are sent with `sendmsg`/`writev`
    from header bytes plus cached buffer references.
  - Writes are received into pool buffers sized for the dataset's block size,
    so a full-block write becomes the dirty buffer without a copy.
  - Where the kernel allows it, `sendfile`/`splice`-style paths are used for
    file-vdev data.
- **Server-side copy.** iSCSI EXTENDED COPY and SMB server-side copy
  (FSCTL_SRV_COPYCHUNK, FSCTL_DUPLICATE_EXTENTS_TO_FILE) use block cloning:
  no data moves at all.
- **The API.** `uzfs_vol_read`/`write` and the filesystem read/write calls
  take and return scatter lists of buffer references ([api.md](api.md)).
- **Known gap.** The copied iSCSI target core currently copies through
  `std::vector`. It moves to buffer references in M5.

## Core design choices

### Format views instead of packed structs

On-disk structures are read through **view** classes: a typed accessor over a
byte span, plus a byte order. Each field reads at its spec offset with explicit
endianness. The reasons:

- ZFS writes in the writer's native byte order and records which order it used.
  A reader must handle both. Views make the byte order a runtime property of
  the view.
- Packed structs with unaligned access and type punning are undefined
  behaviour in C++. Views avoid it.
- Every view has a static size check against the spec, and a field table that
  `zdb`-style inspection (`userzfs_cli zdb`, planned) uses to dump any structure generically.

Writers fill a view in native order. All views live in `format/`, one header
per spec document.

### Asynchronous I/O engine on an executor

All block I/O is asynchronous. A request is a small state object that moves
through **continuations** scheduled on executors:

- **I/O executor:** one submission queue per leaf device. Worker threads do
  `pread`/`pwrite`/flush. On Linux, `io_uring` can be used later.
- **CPU executor:** a worker pool for checksums, compression, encryption and
  parity, sized to the core count.
- **Sync executor:** one thread per pool that runs transaction-group sync.
- **Background executor:** scrub, resilver, trim, removal, destroy and similar
  jobs, with rate limits.

There are no fixed pipeline stages. Each request type composes the steps it
needs (see [design/io.md](design/io.md)). Waiting is never done on executor
threads. Synchronous API calls wait on a completion object in the caller's
thread.

### Concurrency

- **No process-wide lock on the I/O path.** A process-level `PoolRegistry`
  (its own mutex) maps names to `Pool` objects. Each pool owns all of its state.
- **Lock order:** pool config lock → dataset lock → object (dnode) lock →
  buffer lock. Range locks on volumes and objects are taken before dnode locks.
  Debug builds check the order.
- Buffers are reference-counted. A buffer is immutable once its transaction
  group starts syncing; writers to a newer txg get a copy (copy-on-write in memory).
- Statistics use relaxed atomics or per-thread counters.

### Memory

A process-wide `MemoryBudget` splits a configurable limit between:

- the **buffer cache**, which can shrink;
- **dirty data**, capped per pool, which drives the write throttle;
- **metadata pinned** by open pools, such as metaslab trees and dedup-table
  working sets, which can be unloaded.

Platform pressure signals (a dispatch memory-pressure source on macOS) shrink
the cache first, then unload idle metaslabs.

### Errors

- Internally: `Result<T>`, which holds a value or an `Error`: a code, a
  context chain, and an optional object reference. No exceptions cross module
  boundaries. Exceptions are disabled in hot paths, and `std::bad_alloc` is
  turned into an error at the API boundary.
- At the C ABI: `int` error codes (`UZFS_E*`) plus `uzfs_last_error()`, which
  returns per-thread detail text.
- Data integrity problems (checksum mismatch, unreadable block) are reported
  through the error log and the event bus as well as to the caller.

### Events and observability

- An **event bus** per process. Typed events include: pool state change, vdev
  fault, checksum error, scan progress, job finished, feature activated,
  throttle engaged.
- Subscribers are the C ABI callback, the target app, and the logger.
- Statistics are kept per pool, vdev, dataset and volume, and exposed as
  snapshots through the API.
- Logging goes through a sink interface; the target plugs in its own logger.

## Language and build

- The library is written in **C++20** (std::span, concepts, `std::atomic_ref`,
  designated initialisers). The public C header is **C11**. The rest of Cetus
  stays on C++17; only this target uses C++20.
- CMake `SHARED` library `userzfs` in `src/libuserzfs/`, producing `libuserzfs.so` or
  `libuserzfs.dylib`. Builds use `-fvisibility=hidden`, and only `uzfs_*` is
  exported (version script on Linux, `-exported_symbols_list` on macOS).
  Third-party libraries are linked statically with their symbols hidden.
- Versioning:
  - Linux uses a SONAME (`libuserzfs.so.1`).
  - macOS uses `-current_version` / `-compatibility_version` and the install
    name `@rpath/libuserzfs.dylib`.
  - `uzfs_version()` returns the version at run time.
- macOS app: the library is embedded in `Contents/Frameworks` and signed with
  the app's team, which hardened-runtime library validation requires. The
  deploy script copies and signs it.
- Supported compilers: Apple clang (current Xcode), clang ≥ 15, GCC ≥ 12,
  MSVC 2022 (later).
- Sanitizer builds (ASan/UBSan/TSan) run in CI. Fuzz targets use libFuzzer.

## Platform layer

| Facility | macOS | Linux |
|---|---|---|
| File vdev I/O | `pread`/`pwrite`, `F_NOCACHE` | `pread`/`pwrite`, optional `O_DIRECT` |
| Raw disk | `/dev/rdiskN`, `DKIOCGETBLOCKCOUNT`, `DKIOCGETBLOCKSIZE`, `DKIOCGETPHYSICALBLOCKSIZE` | block device, `BLKGETSIZE64`, `BLKSSZGET`, `BLKPBSZGET` |
| Durable flush | `F_FULLFSYNC`; `F_BARRIERFSYNC` for ordering only | `fdatasync` (sends a device cache flush) |
| Discard | `DKIOCUNMAP`; `F_PUNCHHOLE` on files | `BLKDISCARD`; `FALLOC_FL_PUNCH_HOLE` on files |
| Memory pressure | dispatch memory-pressure source | PSI / cgroup events (optional) |
| Exclusive open | `O_EXLOCK` / `flock` | `O_EXCL` on block devices, `flock` on files |

Test devices:

- `MemoryDevice`, which lives entirely in memory.
- `FaultDevice`, which wraps any device and injects errors, latency, torn
  writes, and loss of unflushed writes ([testing.md](testing.md)).
