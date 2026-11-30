# smbfs — SMB server

smbfs is an SMB file server written in C++ for userzfs filesystems. It
implements the **full protocol family**. It is written from Microsoft's
published protocol specifications (the Open Specifications: MS-SMB, MS-SMB2,
MS-FSCC, MS-DTYP, MS-ERREF, MS-NLMP, MS-SPNG, MS-KILE, MS-SRVS, MS-WKST,
MS-LSAD, MS-RPCE, MS-DFSC, MS-SWN, MS-SMBD, and the SMB over QUIC
documentation). No code or text from other SMB implementations is used
([../clean-room.md](../clean-room.md)).

## Protocol scope

| Area | Coverage |
|---|---|
| Transports | direct TCP (445); NetBIOS session service (139); SMB Direct over RDMA; SMB over QUIC (443/UDP) |
| Dialects | SMB1 (NT LM 0.12, including the CIFS command set), SMB 2.0.2, 2.1, 3.0, 3.0.2, 3.1.1, with multi-protocol negotiate |
| Authentication | NTLMv2 (and NTLMv1 only when explicitly enabled), Kerberos, SPNEGO, anonymous/guest per policy |
| Integrity | signing: HMAC-SHA256 (2.x), AES-CMAC (3.0), AES-GMAC (3.1.1); pre-authentication integrity (SHA-512) |
| Confidentiality | encryption: AES-128/256-CCM and -GCM, per session or per share |
| Compression | LZNT1, LZ77, LZ77+Huffman, Pattern_V1; chained compression |
| Sessions | session setup/binding, reauthentication, multichannel, channel sequence numbers, credits |
| Files | create (all dispositions and options), read/write (including unbuffered and write-through), flush, close, query/set info for every file, filesystem and security information class, directory enumeration (all information classes, patterns, resume) |
| Caching | oplocks (level II, exclusive, batch), leases (read/handle/write, directory leases), break notifications |
| Handles | durable handles v1/v2, persistent handles (continuous availability), resilient handles, replay detection |
| Locks | byte-range locks (shared/exclusive, ranges, lock sequence numbers) |
| Notify | change notify (recursive, all filters) |
| Streams and links | alternate data streams, hard links, symbolic links and reparse points |
| Security | Windows security descriptors mapped to and from NFSv4 ACLs; SIDs mapped through FUIDs; owner/group; access-based enumeration |
| IOCTL/FSCTL | server-side copy (copychunk, duplicate extents through block cloning), sparse files and zero data, allocated ranges, object IDs, get/set reparse, validate negotiate info, query network interfaces, pipe transceive, enumerate snapshots |
| Previous Versions | ZFS snapshots exposed through `@GMT-` tokens and snapshot enumeration |
| IPC$ and RPC | named pipes, DCE/RPC over SMB: srvsvc (share enumeration), wkssvc, lsarpc, samr (minimal), witness (MS-SWN) |
| DFS | DFS referrals (MS-DFSC) for namespaces spanning shares |
| POSIX | SMB3 POSIX extensions (POSIX create context, unix modes, case-sensitive names, symlinks) for Linux/macOS clients |
| Discovery | mDNS/DNS-SD (`_smb._tcp`) and WS-Discovery advertisements |
| Printing | not provided (out of scope for a storage server) |

## Architecture

```
 listeners (TCP 445/139, QUIC, RDMA)
        │
 connection ── transport framing ── (decrypt / verify signature / decompress)
        │
 session ── authentication (NTLM, Kerberos via SPNEGO) ── keys
        │
 tree connect ── share (filesystem dataset or IPC$)
        │
 request dispatcher ── compound requests, credits, async (STATUS_PENDING) and cancel
        │
 open table ── durable/persistent state ── lease/oplock manager ── lock manager
        │
 filesystem API of libuserzfs (design/filesystem.md)
```

- **Threads:** an event-driven network loop per core (kqueue on macOS,
  epoll/io_uring on Linux) feeds the request dispatcher. Long operations
  (large reads and writes, directory scans, change notify) complete
  asynchronously on engine threads.
- **Zero-copy:**
  - READ responses are sent with `sendmsg` from the SMB header plus cached
    buffer references;
  - WRITE payloads are received directly into engine buffers;
  - encryption and signing work in place on scatter lists;
  - server-side copy uses block cloning.
- **State:** open, lease and durable-handle state lives in memory with a
  persistent store for persistent handles, so they survive a userzfsd
  restart.
- **Identity:**
  - users and groups come from a pluggable identity provider: a local user
    database with NT hashes in the userzfsd state directory, or an AD domain
    through Kerberos and an LDAP lookup;
  - SIDs map to uid/gid through FUIDs, as on other ZFS systems, so ownership
    is portable.

## Milestones

| Milestone | Content |
|---|---|
| M8 | SMB2/3 dialects 2.0.2–3.1.1, NTLMv2 + SPNEGO, signing, encryption, all file/directory operations, oplocks/leases, byte-range locks, change notify, durable handles v1/v2, IPC$ with srvsvc/wkssvc |
| M11 | SMB1, Kerberos, compression, multichannel, SMB Direct, SMB over QUIC, persistent handles and witness, DFS, alternate data streams, Previous Versions, POSIX extensions, NetBIOS, discovery |
| M12 | server-side copy through block cloning |

## Testing

- Protocol unit tests: encoding and decoding of every PDU, using the
  examples in the specifications.
- A product suite drives real clients (Windows, macOS, Linux CIFS/SMB) inside
  VMs against userzfsd: file operations, ACL round trips, locking,
  durable-handle reconnects, multichannel, encryption, and Previous Versions.
- Black-box interoperability tools (protocol torture suites run as external
  programs) are allowed as tests; their sources are not read.
