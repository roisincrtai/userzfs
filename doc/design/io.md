# Devices, vdev tree and block I/O

## Devices (platform/)

`Device` is the lowest abstraction. It covers one file or raw disk.

```cpp
class Device {
 public:
  virtual DeviceInfo info() const = 0;          // size, logical/physical sector, rotational, discard support
  virtual void submit(IoRequest&) = 0;          // read | write | flush | discard; completes via callback
  virtual Result<void> close() = 0;
};
```

Implementations:

| Device | Use |
|---|---|
| `FileDevice` | regular file (created sparse with `mkfile`); hole punching for discard |
| `DiskDevice` | raw block device; geometry from platform ioctls |
| `MemoryDevice` | RAM disks: sparse memory, named and managed by the device registry (`ram:NAME`), for quick test pools |
| `FaultDevice` | wraps another device to inject errors, latency, torn writes, and loss of unflushed writes |

Each device has a submission queue drained by I/O executor workers. The queue
depth limit is per device.

## Vdev tree (vdev/)

The vdev tree mirrors the configuration stored in labels and the MOS. Node
types:

| Node | Role |
|---|---|
| `RootVdev` | children are the top-level vdevs |
| `LeafVdev` | wraps a `Device`; owns the per-leaf scheduler, label I/O, health and error counters |
| `MirrorVdev` | N-way copies; read selection by load and latency; repair on bad copies |
| `RaidzVdev` | single/double/triple parity, variable stripe width; handles expansion |
| `DraidVdev` | distributed parity with distributed spares and failure domains |
| `AnyraidVdev` | mixed-size disks with tile mapping |
| `IndirectVdev` | remapped regions after device removal (read through the mapping) |
| `SpareVdev`, `ReplacingVdev` | transient nodes during spare activation and replacement |
| `MissingVdev`, `HoleVdev` | placeholders for absent or removed children |

### Interface

Every node implements the same interface:

```cpp
class Vdev {
 public:
  virtual void read (BlockIo&, const Dva&, ...) = 0;   // logical → child I/O
  virtual void write(BlockIo&, const Dva&, ...) = 0;
  virtual uint64_t asize(uint64_t psize) const = 0;    // allocated size incl. parity/padding
  virtual bool     dtlContains(TxgRange) const = 0;   // dirty-time log for resilver
  virtual VdevState state() const = 0;
};
```

Layout math for each redundancy type comes from the spec (S21, S29–S31):
parity column placement, skip sectors, dRAID permutation tables, anyRAID
tile maps. It lives in pure functions that are unit-tested against vectors
taken from pools made by other implementations.

### Health

Each vdev has a state: `healthy`, `degraded`, `faulted`, `offline`,
`removed`, `unavail`. States propagate up the tree according to redundancy.
Error counters (read, write, checksum, slow I/O) feed the fault policy:
thresholds and time windows are configurable. State changes go on the event bus.

### Dirty-time logs

Each leaf records the txg ranges it missed while it was unavailable. These are
stored as space-map-like ranges (spec S22). Resilver walks only blocks born in
those ranges.

## Leaf scheduler

Each leaf has a scheduler with priority classes:

| Class | Examples |
|---|---|
| sync read | volume reads waiting on the caller |
| sync write | intent-log writes, label/uberblock writes |
| async read | prefetch |
| async write | txg sync writes |
| scrub / resilver / rebuild | background verification and repair |
| trim / initialize | background discard and fill |
| removal / expansion | data movement |

Policy:

- Each class has a minimum and maximum share of active slots. Sync classes
  are served before async; background classes always get their minimum, so
  they make progress without hurting foreground latency.
- Adjacent requests within a class are merged up to a size limit (gap
  tolerance is configurable, larger for rotational media).
- Async writes are dispatched with a deadline (the txg sync deadline), so
  latency stays bounded under load.
- Slow I/O detection: requests over a threshold are counted and reported.

This policy is our own design. Only the class split is driven by ZFS semantics.

## Block I/O engine (blockio/)

A `BlockIo` is one logical block operation on a block pointer. It is built
from steps chosen when the request is created. There is no fixed pipeline
bitmask.

### Write

```
logical data
  → [dedup/clone lookup]          (dedup table / block-reference table hit → new reference, no write)
  → compress                     (algorithm + level from dataset props; skip if no gain)
  → [embed]                      (tiny result → embedded block pointer, no allocation)
  → encrypt + MAC                (encrypted datasets)
  → checksum                     (algorithm from props / object type rules)
  → allocate N DVAs              (copies = data copies or metadata ditto rule; gang if allocation fails)
  → issue to vdevs               (parallel per DVA)
  → fill block pointer           (DVAs, sizes, birth txg, checksum, compression, flags)
```

- **No-op write:** if the new checksum equals the old block's checksum (only
  with a cryptographically strong checksum), the write is skipped and the old
  block pointer is kept.
- **Gang blocks** are written only when a single allocation fails. The gang
  header layout is spec S07, including the dynamic gang header size.
- **Zero blocks** become holes, with a birth txg when hole births are tracked.

### Read

```
block pointer
  → embedded?  decode in place
  → hole?      zero-fill
  → choose DVA (healthy, least-loaded, local copy first)
  → issue → verify checksum
  → mismatch: try next DVA / reconstruct (mirror, raidz, dRAID combinations)
  → decrypt + MAC check → decompress
  → schedule repair writes for bad copies (self-heal)
```

### Self-healing

When a read finds a bad copy and recovers good data elsewhere, the engine:

1. queues an async repair write to the bad location;
2. increments the leaf's checksum error counter;
3. records the block in the pool error log if *no* good copy existed.

Scrub uses the same read path with "verify all copies" set.

### Transform registry

Checksums, compressors and ciphers are registered by on-disk enum value. Each
entry has:

- capability flags: whether it supports dedup, no-op write, and salt/keying;
- byte-order variants;
- a pure function interface over spans.

Unknown or unsupported algorithm values make the block unreadable and raise a
clear error naming the algorithm. That only happens if the feature check failed.

## Durability ordering

This is the most important rule for crash safety, and it maps to spec S16:

1. All blocks of txg *N* (data, metadata, MOS) are written.
2. **Flush** all leaves that received writes.
3. Write uberblock *N* to the label rings (all labels, in the order the spec
   gives for each label set).
4. **Flush** again.
5. Only after step 4 completes is txg *N* durable, and its frees may enter the
   deferred-free window.

Label updates that change the vdev configuration follow the even/odd label
ordering in S06. Then a torn update always leaves a valid label set.
