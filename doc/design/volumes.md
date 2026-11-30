# Volumes and the iSCSI target backend

## Volume objects (spec S12)

A volume dataset's object set contains:

- the **data object**: a block tree with block size = `volblocksize`
  (default 16 KiB);
- the **volume ZAP**, which holds `size`.

Everything else (snapshots, clones, compression, checksums, encryption, dedup)
comes from the generic layers.

## Volume I/O

`Volume` is the I/O path used by the target. Lifetime: opened by name.
Snapshots open read-only.

| Operation | Implementation |
|---|---|
| read | range lock (shared); read through the buffer cache; holes read as zeros; prefetch on sequential streams |
| write | range lock (exclusive) over the covered blocks; whole-block writes replace buffers; partial writes read-modify-write; transaction with write holds; FUA → intent-log commit before completion |
| zero (WRITE SAME with zero data) | full blocks become holes (free); partial blocks are zero-filled |
| unmap | frees full blocks in the range (holes); partial blocks are zeroed only if the caller asks |
| flush (SYNCHRONIZE CACHE) | intent-log commit of all prior writes; returns when durable |
| copy (EXTENDED COPY / ODX) | block cloning when source and target are in the same pool and aligned; otherwise read + write |
| block status (GET LBA STATUS) | walks block pointers: mapped, hole, or unknown |
| resize | updates the volume ZAP size; shrink frees blocks past the end; checked against reservations |

`sync` property semantics:

- `standard`: only FUA writes and flush go through the intent log.
- `always`: every write is logged before completion.
- `disabled`: flush returns immediately and durability waits for the txg.

The UI shows a warning for `disabled`.

### Concurrency

- Range locks are per volume, granular to `volblocksize`. Reads and writes to
  disjoint ranges run in parallel.
- Writes inside one txg merge in the dirty buffers. Repeated overwrites of one
  block within a txg cost one block write.
- The asynchronous API completes on library threads. The target's connection
  threads never wait on I/O.

## iSCSI target in userzfsd

`src/iscsi-target/` holds a copy of the Cetus iSCSI target core plus a service
adapter (`service/iscsi_service.*`). userzfsd configures it from the `iscsi`
section of `userzfs.yaml` ([daemon.md](daemon.md)). LUN backends:

| Backend | Status |
|---|---|
| `ram` | memory-backed disk (working) |
| `file` | image file, created at the configured size when missing (working) |
| `volume` | a ZFS volume `pool/dataset` through libuserzfs (M2 read-only, M5 read-write) |

### Backend interface

The target core gets an abstract interface. The existing `VirtualDiskStore`
(file/RAM) becomes its first implementation, and `ZvolBackend` the second.
`IoBuffers` are scatter lists of reference-counted buffers, so LUN I/O is
zero-copy end to end ([architecture.md](../architecture.md#zero-copy-data-path)).

```cpp
class BlockBackend {
 public:
  virtual BackendInfo info() const = 0;             // block size, block count, read-only, provisioning, limits
  virtual void read (uint64_t lba, uint32_t blocks, IoBuffers, Completion) = 0;
  virtual void write(uint64_t lba, uint32_t blocks, IoBuffers, bool fua, Completion) = 0;
  virtual void flush(Completion) = 0;
  virtual void unmap(std::span<const LbaRange>, Completion) = 0;
  virtual void writeSame(uint64_t lba, uint32_t blocks, IoBuffers one, bool unmap, Completion) = 0;
  virtual void compareAndWrite(uint64_t lba, uint32_t blocks, IoBuffers cmp, IoBuffers data, Completion) = 0;
  virtual void copy(BlockBackend& src, uint64_t srcLba, uint64_t dstLba, uint32_t blocks, Completion) = 0;
  virtual void lbaStatus(uint64_t lba, uint32_t blocks, Completion) = 0;
  virtual BackendStats stats() const = 0;
};
```

`DiskManager` and `LunManager` move to this interface. The SCSI handlers use
the completion style, so I/O no longer copies through `std::vector` per command.

### SCSI behaviour for volume LUNs

| SCSI | Behaviour |
|---|---|
| READ CAPACITY(16) | LBPME=1 (thin) or 0 (thick); LBPRZ=1 (unmapped blocks read as zero); logical-to-physical exponent from `volblocksize` |
| VPD B0 (Block Limits) | max UNMAP LBA count and descriptor count; optimal UNMAP granularity = `volblocksize`; optimal transfer length; max WRITE SAME length; max COMPARE AND WRITE length |
| VPD B2 (Logical Block Provisioning) | LBPU=1, LBPWS=1, LBPWS10=1, LBPRZ=1, provisioning type thin or full |
| UNMAP, WRITE SAME (UNMAP) | `unmap` / `zero` |
| WRITE/READ with FUA | `write(fua)`; FUA read is served normally (the cache is always coherent) |
| SYNCHRONIZE CACHE | `flush` |
| COMPARE AND WRITE | atomic under the range lock |
| EXTENDED COPY (LID1 subset) / ODX | `copy` |
| GET LBA STATUS | `lbaStatus` |
| Space exhausted | CHECK CONDITION, DATA PROTECT / SPACE ALLOCATION FAILED WRITE PROTECT; thin-provisioning threshold unit attention when configured |
| Resize | CAPACITY DATA HAS CHANGED unit attention |
| Snapshot LUN | read-only (WRITE PROTECTED) |
| Throttle at limit | BUSY or TASK SET FULL instead of blocking |

### Management

Volumes are administered with `userzfs_cli zfs create -V …`, `zfs snapshot`,
`zfs clone`, `zfs set volsize=…` and so on. LUNs are declared in
`userzfs.yaml` with `backend: volume`. Runtime LUN changes through
`userzfs_cli iscsi …` commands come with M5.
