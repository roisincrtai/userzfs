# Object layer

## On-disk model (fixed by the format)

- An **object set** is a root block holding the meta-dnode, plus optional
  user/group/project accounting dnodes and authentication data for encrypted
  object sets. Spec S09.
- The **meta-dnode** points to a block tree whose data blocks are arrays of
  **dnodes**. Object number *n* is the *n*-th dnode slot. Large dnodes use
  several consecutive slots.
- A **dnode** describes one object:
  - type and bonus type, plus a bonus buffer;
  - indirection levels, data block size, max block id;
  - up to 3 block pointers, or fewer plus a spill pointer;
  - checksum and compression overrides.
- **Block trees:** a level-*L* indirect block is an array of block pointers.
  Level 0 holds data. Holes are null block pointers with optional birth info.
- The **MOS** (meta object set) is the pool-wide object set, rooted in the
  uberblock. It holds the object directory, configuration, feature ZAPs, DSL
  objects, space maps, and the dedup and clone tables.

## Classes

| Class | Responsibility |
|---|---|
| `ObjectSet` | an open object set (MOS, dataset head, snapshot); owns dnode lookup, object allocation, dirty object lists per txg, sync |
| `Dnode` | in-memory state of one object: phys copy, block-tree access, dirty ranges per txg, size changes, frees |
| `Buffer` | a cached block of an object (or of an indirect level); reference-counted, with per-txg dirty versions |
| `BufferCache` | process-wide cache of `Buffer`s with eviction under the memory budget |
| `Zap` | key/value objects: micro, fat and large micro forms |
| `ObjectAllocator` | finds free object numbers; handles large-dnode slot runs |

## Buffer cache

The cache design is our own and does not follow other implementations.

- **Keys:** (object set id, object, level, block id). Values: `Buffer` with
  data in a pooled allocation.
- **Sharding:** many shards, each with its own lock, chosen by key hash.
- **Eviction:** an admission-filtered segmented LRU (W-TinyLFU style). A small
  window LRU sits in front of a main area of probation and protected segments,
  with a frequency sketch deciding admission. It resists scans (scrub, send,
  sequential volume reads) without per-workload tuning.
- **Sizes:** buffers are logical (decompressed, decrypted) and sized by block
  size. A secondary **compressed cache** (optional, M12) keeps on-disk-form
  blocks to multiply effective capacity.
- **Pinning:** referenced and dirty buffers are never evicted. Metadata
  priority is a weight in the admission policy.
- **Prefetch:** a per-dnode stream detector (sequential and strided). On
  volumes it prefetches data and indirect blocks; for traversal it prefetches
  indirect levels ahead.
- **Cache vdevs (L2):** optional, M12. A ring buffer on the cache device fed
  from blocks about to be evicted. The persistent header and log-block format
  follow spec S27, so contents survive re-import.

## Dirty data and copy-on-write

- A write to an object block in open txg *T*:
  1. gets the buffer;
  2. if the buffer already belongs to an earlier txg that is syncing, copies it;
  3. records the dirty range on the dnode for *T*.
- Each `Dnode` keeps dirty records per in-flight txg (at most 3: open,
  quiescing, syncing). Each `ObjectSet` keeps the list of dirty dnodes per txg.
- **Sync of an object set:**
  1. dirty level-0 buffers are written through the block I/O engine;
  2. their new block pointers dirty the parent indirect buffers, which are
     written in turn, up to the dnode;
  3. dirty dnode blocks of the meta-dnode are written, then the object-set root.

  Writes at the same level run in parallel. Each parent waits only for its own children.
- **Frees:** a freed range records holes in the indirect blocks (with hole
  births). Old block pointers go to the dataset's free handling (see
  [space.md](space.md#free-paths)).

## Block trees

- Path from block id to block pointer: indirect block shift and levels from
  the dnode (spec S10).
- Growing the tree adds a level at the top. Block size changes are allowed
  only while the object has a single block.
- Tree walkers are generic iterators with pruning by birth txg. Scrub, send,
  diff, destroy and `userzfs_cli zdb` verification all use them.

## ZAP

- **Micro ZAP:** one block of fixed-size entries; names up to a fixed length,
  values are one 64-bit integer. The large-micro-ZAP feature allows bigger
  blocks.
- **Fat ZAP:** header block, pointer table (embedded or external), and leaf
  blocks with chunked entries. Names and values of any length and integer width.
- **Hashing:** the format's salted CRC-64 name hash, plus the case-insensitive
  normalisation flags. Only the flags matter here (stored per ZAP); there is no
  ZPL directory logic. Spec S11.
- A micro ZAP is upgraded to fat automatically when an entry does not fit.
  Fat ZAP leaves split and the pointer table grows as described in the spec.
- The API covers lookup, add, update, remove, iterate (stable cursor that
  survives updates), count, and prefetch.

## Dedup table and block-reference table

### Dedup table (spec S25)

- Classic form: entries in ZAP objects, keyed by checksum, one set per
  checksum algorithm and class (unique/duplicate).
- Log-based form: a journal of recent changes flushed incrementally.

In memory there is a hash index of recently used entries plus the log.
Entries can be unloaded under memory pressure. Writes with dedup enabled
look up the checksum before allocation (see [io.md](io.md)).

### Block-reference table (spec S26)

Per top-level vdev, it holds the reference counts of cloned blocks, keyed by
offset. Block cloning (volume copy offload) adds references instead of
writing data. Frees decrement the count.
