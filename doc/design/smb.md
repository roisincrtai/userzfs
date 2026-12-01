# smbfs — SMB server

smbfs (`src/smbfs/`) is the SMB2/3 file server inside userzfsd. It is
written from Microsoft's Open Specifications (MS-SMB2, MS-SMB, MS-FSCC,
MS-DTYP, MS-ERREF, MS-NLMP, MS-SPNG, MS-SRVS, MS-WKST, MS-RPCE/C706) and the
RFCs they cite. No code or text from other SMB implementations is used
([../clean-room.md](../clean-room.md)).

## Architecture

```
 SmbService (smb_service.cpp)   listener, one thread per connection, status
        │
 Connection (server.cpp)        4-byte transport header, SMB1 upgrade, NEGOTIATE,
        │                       compounding, credits, signing / TRANSFORM_HEADER,
        │                       async replies (STATUS_PENDING) and CANCEL
 Session                        SESSION_SETUP: SPNEGO + NTLMv2 (auth.cpp), key
        │                       derivation (transform.cpp), preauth integrity
 TreeConnect                    disk shares and IPC$
        │
 Open / FileState (files.cpp,   CREATE + contexts, share modes, delete-on-close,
   info.cpp)                    byte-range locks, change notify, QUERY/SET_INFO,
        │                       QUERY_DIRECTORY, IOCTL
 Vfs (include/smbfs/vfs.h)      per-share filesystem interface
        ├── memory_vfs.cpp      in-memory filesystem ("mem:NAME")
        └── ZFS filesystems     supplied by the daemon's VfsFactory (later)
 IPC$ pipes (rpc.cpp)           DCE/RPC: srvsvc, wkssvc
```

- **Threads:** each connection's requests are processed in order by its
  thread. Change-notify and blocking-lock replies are completed from the
  thread that caused them; socket writes are serialised per connection.
- **State:** one mutex (`Server::state`) guards open tables, per-file state
  (share modes, locks, delete-pending), watchers and async requests. VFS calls
  run outside it.
- **Filesystem interface:** `Vfs` is path based (UTF-8, `/`, share
  relative) with `VfsFile` handles for data, attributes and directory
  enumeration (resume cookies). It covers the four NT times, DOS attributes,
  file ids, link counts, named streams, extended attributes, security
  descriptors in abstract form (owner/group SID, DACL/SACL ACEs), hard links,
  rename with replace, volume information and an optional change listener.
  Errors are POSIX errno values; the server maps them to NTSTATUS. Locks,
  share modes and delete-on-close live in the server.
- **Crypto (crypto.cpp):** MD4, MD5, SHA-256, SHA-512, HMAC, RC4, AES (ARMv8
  instructions when available, table code otherwise), AES-CMAC, AES-GCM/GMAC,
  AES-CCM, SP 800-108 KDF. No external library is needed on macOS or Linux.

## Supported

| Area | Support |
|---|---|
| Transport | direct TCP (any port); NetBIOS session request answered positively |
| Dialects | 2.0.2, 2.1, 3.0, 3.0.2, 3.1.1 within `min_dialect`…`max_dialect`; SMB1 NEGOTIATE with SMB2 dialect strings is upgraded (0x02FF); SMB1 itself is not served |
| Negotiate contexts | preauth integrity (SHA-512), encryption (AES-128/256-CCM/GCM), signing (AES-GMAC, AES-CMAC, HMAC-SHA256); compression, RDMA and transport contexts are declined |
| Authentication | SPNEGO (NegTokenInit2, mechListMIC both ways) or raw NTLMSSP; NTLMv2 with MIC check and key exchange; accounts from config (password or NT hash); guest and anonymous only with `guest_ok` |
| Integrity | signing per dialect/algorithm; `require_signing`; client-requested signing honoured |
| Encryption | TRANSFORM_HEADER with the negotiated cipher; `require_encryption` encrypts every session (dialect ≥ 3.0) |
| Commands | all SMB2 commands; compounded (related and unrelated) requests; credits (large MTU, 8 MiB reads/writes) |
| CREATE | all dispositions, directory/non-directory, delete-on-close, share modes, read-only attribute, streams (`file:name:$DATA`); contexts MxAc, QFid, ExtA, SecD, AlSi, AAPL (server/volume caps, model); leases, oplocks and durable handles are declined (no lease context, oplock none); TWrp and durable reconnects fail cleanly |
| QUERY_DIRECTORY | Directory, FullDirectory, IdFullDirectory, BothDirectory, IdBothDirectory, Names, IdExtdDirectory; `*`, `?`, `<`, `>`, `"`; restart, reopen, single entry |
| QUERY/SET_INFO | Basic, Standard, Internal, EA, Access, Position, Mode, Alignment, All, Name, NormalizedName, AlternateName, Stream, Compression, NetworkOpen, AttributeTag, Id, FullEa, PipeLocal; set Basic, Rename(+Ex, incl. streams), Link, Disposition(+Ex), Position, Mode, FullEa, Allocation, EndOfFile; FS Volume, Size, FullSize, Device, Attribute, Control, ObjectId, SectorSize; security descriptors (owner, group, DACL) |
| Locks | shared/exclusive byte ranges, fail-immediately, blocking locks (async), unlock, I/O conflict checks |
| Change notify | per directory or tree, completion filters, buffered events, overflow → STATUS_NOTIFY_ENUM_DIR, cancel, cleanup on close; reports changes made through the server and through `Vfs::setChangeListener` hooks once a filesystem provides them |
| IOCTL | VALIDATE_NEGOTIATE_INFO, QUERY_NETWORK_INTERFACE_INFO, PIPE_TRANSCEIVE/PEEK/WAIT, SRV_REQUEST_RESUME_KEY, SRV_COPYCHUNK(_WRITE), SET_SPARSE, SET_ZERO_DATA, QUERY_ALLOCATED_RANGES, GET_REPARSE_POINT (not a reparse point), (CREATE_OR_)GET_OBJECT_ID, SRV_ENUMERATE_SNAPSHOTS (none), DUPLICATE_EXTENTS (if the Vfs clones), GET/SET_COMPRESSION (none) |
| IPC$ | srvsvc NetrShareEnum (levels 0, 1, 2, 501, 502), NetrShareGetInfo, NetrServerGetInfo (100, 101); wkssvc NetrWkstaGetInfo (100, 101); other pipes are not found |

Not yet: oplocks/leases, durable/persistent handles, multichannel,
compression, Kerberos, DFS, SMB1 commands, per-share encryption, access
checks against stored DACLs (access is per share: read-only or read-write),
quotas, Previous Versions, SMB3 POSIX extensions.

## Configuration (`smb:` in userzfs.yaml)

| Key | Meaning |
|---|---|
| `enabled` | start the service |
| `bonjour` | advertise `_smb._tcp` |
| `listen.address`, `listen.port` | listener (default 0.0.0.0:445) |
| `server_name`, `workgroup` | NetBIOS names used in NTLM and srvsvc |
| `min_dialect`, `max_dialect` | dialect range (`1.0` behaves as 2.0.2 with SMB1 upgrade) |
| `require_signing`, `require_encryption` | session policy |
| `guest_ok` | unknown users log on as guest; anonymous sessions allowed |
| `users[]` | `name` with `password` or `nt_hash` (32 hex digits) |
| `shares[]` | `name`, `dataset` (`pool/fs`, or `mem:NAME` for an in-memory filesystem), `comment`, `readonly`, `browseable` |

The daemon passes a `VfsFactory` (`SmbServiceConfig::openVfs`). Until the
ZFS filesystem engine exists it reports "filesystem datasets are not
available yet" for dataset shares; `mem:` shares are always served.

## Testing

- Unit: `test_smb_crypto.cpp` (FIPS/RFC known answers), `test_smb_proto.cpp`
  (MS-NLMP 4.2.4 NTLMv2 example, SPNEGO, KDF/signing/transform vectors from
  an independent implementation, security descriptors, wildcards, paths,
  srvsvc encoding, UTF-16, memory filesystem).
- Product: `cases/smb.sh` runs `smb_client.py` (the smbprotocol client)
  through every dialect, cipher and signing algorithm and the file,
  directory, stream, xattr, lock, notify, security and srvsvc operations,
  plus guest and require-encryption configurations. `SMB_PYTHON` selects the
  Python; `SMB_MACOS_MOUNT=1` adds `mount_smbfs`, cp/rsync and xattr checks.
- macOS `smbutil view` lists shares on port 445; on other ports the macOS
  client opens its RPC connection to port 445 and fails before contacting the
  server.
