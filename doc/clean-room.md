# Clean-room process

## What the rule covers

| Part | Rule |
|---|---|
| `src/libuserzfs/` (ZFS engine, including the filesystem layer) | clean room: written from `doc/spec/`, no code from any ZFS implementation |
| `src/smbfs/` (SMB server) | clean room: written from Microsoft's published protocol specifications; no code from, and no reading of, other SMB servers' sources |
| `src/iscsi-target/` | a copy of the Cetus iSCSI target core (our own code) plus an adapter; not subject to the rule |
| `src/userzfsd/`, `src/cli/`, `src/common/`, `src/tests/` | original code; ZFS format facts used in tests come from `doc/spec/` |

## SMB

The SMB protocols are fully documented in Microsoft's Open Specifications,
which may be used for implementation. Source code of other SMB servers and
clients, Samba included, is never read by anyone working on smbfs, not even
in the spec role. Other implementations may be run as black-box test peers.

## ZFS

libuserzfs is proprietary software. It must not contain code or other
copyrightable expression from any other ZFS implementation. Interoperability
needs facts about the on-disk format: layouts, constants, names, and the
algorithms the format defines. Facts are not expression, so the work is split
so that only facts cross from existing implementations into libuserzfs.

## Roles

### Role S: specification

- **May read:**
  - source code of existing ZFS implementations;
  - public format documents, such as the *ZFS On-Disk Specification*
    published in 2006 (outdated: it has no feature flags and no newer structures);
  - man pages;
  - the output of existing tools run on test pools.
- **Writes:** documents in `doc/spec/` only.
- **The spec contains facts only:**
  - Structure layouts as tables: offset, size, type, byte order, meaning.
  - Constants, magic numbers, enumerations, object types, ZAP attribute names,
    nvlist keys, property names, feature GUIDs.
  - Algorithms the format defines, in mathematical notation or plain prose:
    checksums, hashes, parity equations, compression formats, key derivation,
    stream records.
  - Invariants and ordering rules, such as which writes must be durable before
    others, birth-time rules, and when a feature becomes active.
  - Annotated hexdumps of small reference pools.
- **The spec never contains:** source code or pseudo-code that follows another
  implementation's code, copied comments, function or variable names from
  other implementations (except where the name is itself on disk), or
  descriptions of another implementation's internal design.

### Role I: implementation

- **May read:**
  - `doc/spec/` and the design documents in `doc/`;
  - public standards (RFCs, FIPS, algorithm papers);
  - documentation of the third-party libraries listed below;
  - hexdumps and the output of existing ZFS tools, used as black boxes.
- **Never reads** source code of another ZFS implementation.
- When a fact is missing, Role I files a spec question (see below). Role S
  answers it by adding to the spec.
- The internal design (threading, caching, allocation policy, I/O engine,
  transaction engine, API) is original and is documented in `doc/design/`.

### Separation rules

- A spec work session and an implementation session are never the same
  session. Implementation work starts from a clean context that holds only the
  spec and design documents.
- Local source checkouts of other ZFS implementations are kept outside the
  build tree and are not readable during implementation work.
- Reviews of implementation code check for clean-room violations as well as
  correctness.

## Spec questions

When an implementer needs a fact the spec lacks, they write the question down:
module, what is unknown, and why. Role S answers it in the relevant spec
document and bumps that document's revision. The question, the answer location
and the date go into the provenance record.

## Provenance record

Kept privately, outside the published repository. For each source module it
records:

- the spec documents and revisions it was written from;
- the spec questions raised while writing it;
- who wrote it (role and session), and when.

## Allowed third-party code

Only upstream projects with permissive licences, used as libraries and never
taken from the copy bundled in another ZFS implementation. Their notices are
reproduced in the product's NOTICE file.

| Purpose | Project | Licence |
|---|---|---|
| LZ4 | lz4 (upstream) | BSD-2-Clause |
| Zstandard | zstd (upstream) | BSD-3-Clause option |
| BLAKE3 | BLAKE3 reference C | CC0 / Apache-2.0 |
| AES-CCM/GCM, HMAC, HKDF, PBKDF2 | Mbed TLS | Apache-2.0 |
| SHA-256/512 | CommonCrypto (macOS), or own code from FIPS 180-4 | system / own |
| gzip (deflate) | zlib | zlib |
| Skein, Edon-R | own code from the published algorithm specifications | own |

Adding a project to this table needs a licence check first.

## Self-check before each commit

A commit to `src/libuserzfs/` or `src/smbfs/` must meet all of these:

- It contains no text copied from another implementation's source or comments.
- Every format fact it uses is in `doc/spec/`. If not, the spec is updated
  first, by Role S.
- Identifiers come from the spec's on-disk names or are our own.
