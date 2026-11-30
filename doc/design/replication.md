# Replication: send and receive

## Stream format (spec S24)

A send stream is a sequence of records:

- a **begin** record: stream GUIDs, from/to snapshot, feature flags, and an
  optional nvlist payload (resume token, redaction, crypto parameters);
- **object** records (dnode creation and changes), **free-objects**, **free**
  (ranges), and **write** records. Write records can be compressed,
  embedded, or raw-encrypted;
- **spill**, **write-embedded**, and **object-range** records (raw streams);
- **redact** records;
- an **end** record with a checksum.

Every record carries a running checksum, so receivers detect corruption.
Compound streams (replication of a dataset tree) wrap per-snapshot streams
with a header nvlist describing the tree and properties.

## Send

The sender walks the snapshot's object set with the generic block-tree
iterator, pruned by birth txg:

- **Full send:** every block born up to the snapshot.
- **Incremental:** only blocks born after the *from* snapshot or bookmark;
  holes and freed ranges are inferred from birth info. With hole births, holes
  record when they appeared.
- **Options:**

  | Option | Effect |
  |---|---|
  | compressed | blocks stay in on-disk compressed form |
  | large-block | blocks larger than the legacy maximum are sent unsplit |
  | embedded | embedded block pointers are sent as is |
  | raw | encrypted blocks are sent as is, with crypto parameters and object-set MACs; keys are never needed |
  | redacted | blocks listed in a redaction list are left out |
  | resumable | the sender can restart from a token naming the object and offset |

- **Pull model:** the API caller reads the stream in chunks. A prefetch
  worker keeps the block-read queue full ahead of the stream position.
- **Estimate:** a dry run that sums block sizes without reading data.

## Receive

1. Validate the begin record and features.
   - Incremental: check that the target's latest snapshot matches the *from* GUID.
   - Full: the target must not exist, unless forced.
2. Create a hidden temporary clone or dataset and apply the records in
   transactions:
   - object create/reallocate;
   - write, free, and spill records;
   - for raw streams, write encrypted blocks as is and keep the stream's
     crypto parameters.
3. At the end: verify the checksum, then in one sync task rename the
   temporary dataset into place and create the snapshot.
4. **Resumable:** if the stream breaks, the partial state is kept and a resume
   token is stored in the dataset properties. A new stream with that token
   continues from where it stopped.

Receive is object-level, so filesystem datasets are received without
interpreting their contents (see [datasets.md](datasets.md#filesystem-datasets)).

## Received properties

Properties in compound streams are stored as **received** values. Local
values override them. Options can exclude properties or override them on receive.

## Uses in Cetus

- Back up volumes to another ZFS host, or receive volumes from one.
- Replicate between two Cetus targets (incremental, resumable over unreliable links).
- Seed volumes from snapshots on another machine.
