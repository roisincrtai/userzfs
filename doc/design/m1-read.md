# M1: the read path

Milestone M1 imports pools made by other implementations **read-only** and
verifies every block it reads. This document fixes the layers and their
interfaces. The headers named here are the contract; the internal design of
each layer is its owner's.

## Layers

```
 userzfsd: zpool import -o readonly=on, zpool status, zfs list, volume read
     │
 dsl/      MOS object directory, config, features, DSL dirs and datasets,
     │     properties, volumes                       (S08, S18, S12, S03)
 zap/      micro and fat ZAP lookup and iteration     (S11)
     │
 dmu/      object sets, dnodes, block trees           (S09, S10)
 dmu/      BlockReader: blkptr -> verified logical bytes (S07, S02, S04)
     │
 pool/     labels, device scan, config assembly, uberblock choice (S05, S06)
 vdev/     tree of vdevs: leaf (file, disk, ram), mirror, raidz (S05, S21)
     │
 format/   block pointer decoding (S07)
 platform/ devices
```

| Header | Contract |
|---|---|
| `format/blkptr.h` | `decodeBlockPointer`, `embeddedPayload`, `BlockPointer` |
| `vdev/vdev.h` | `Vdev::readDva(dva, out, variant)`; `VdevTreeBuilder::build(vdevTree, opener)` |
| `pool/pool_reader.h` | `readLabels`, `findPools`, `PoolReader::open` |
| `dmu/block_reader.h` | `BlockReader::read(bp)` |
| `dmu/objset.h` | `ObjectSet::open`, `ObjectSet::dnode`, `Dnode::read`, `Dnode::block`, `decodeDnode` |
| `zap/zap.h` | `Zap::open`, `lookup`, `lookupUint64`, `forEach`, `zapHash` |
| `dsl/pool_view.h` | the read-only pool: datasets, properties, volumes |

## Redundancy: variants

A vdev may be able to produce a block's bytes in several ways. Each way is a
numbered **variant**. Examples:

- a mirror tries child 0, then child 1, and so on;
- raidz tries the data columns first, then each reconstruction that leaves out
  one column, then two, then three.

`BlockReader` tries every DVA copy. For each copy it tries variants 0, 1, 2, …
until the checksum verifies, and stops at `UZFS_ENOENT` (no more variants). A
variant that cannot be produced because a device is missing answers
`UZFS_EIO`, and the loop goes on to the next.

So the checksum is the only judge of good data. Vdevs never see checksums, and
the block layer never sees layouts. Later milestones add repair writes at the
same point: when variant *n* > 0 verifies, the vdev learns which source was
bad.

## Byte order

Every decoded structure carries the byte order of the writer:
- from the uberblock magic (S06);
- for each block, from the block pointer's byte-order bit (S07).

Decoders take that order as an argument and never assume the host's.

## Tests

- **Unit tests** (`src/tests/unit/test_*.cpp`) use synthetic structures
  built from the spec's tables and vectors.
- **Golden-pool tests** load the reference pools from `src/tests/golden/pools/`
  (made by stock OpenZFS in a Linux VM: `golden/make-golden.sh`, packed by
  `golden/pack-golden.py`) into sparse RAM disks with `uzt::loadGolden`. They
  check the results against the recorded `zfs-list.tsv`, `volumes.sha256` and
  `zdb-config.txt`.
