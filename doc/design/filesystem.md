# Filesystem layer (ZPL)

The filesystem layer implements POSIX files and directories on filesystem
datasets, in the standard on-disk format. A filesystem written by userzfs
mounts on FreeBSD and Linux with identical contents, attributes, ACLs and
extended attributes, and the reverse holds too. Format facts are in spec
S33–S38.

## On-disk model (fixed by the format)

- **Master node:** a ZAP object at a fixed object number. It holds the root
  directory object, the delete queue, the filesystem version, the
  system-attribute registry and layouts, the FUID table, the shares
  directory, and normalisation, case-sensitivity and UTF-8 flags.
- **Znodes:** one object per file or directory. Their attributes live in
  **system attributes** (SA): a registry maps attribute numbers to
  names/sizes, and layouts describe which attributes a bonus buffer holds and
  in what order. Older filesystems use a fixed znode layout in the bonus
  buffer, which must be read and may be upgraded.
- **Directories:** ZAP objects mapping names to object numbers, with the
  object type encoded in the top bits of the value. Case-insensitive and
  normalising directories use the ZAP's normalisation flags.
- **Files:** plain DMU objects. Symlinks store their target in the SA area or
  in the data. Device nodes store the device number.
- **ACLs:** NFSv4-style ACEs, stored in SA or in a separate ACL object. Owners
  and SIDs map through **FUIDs**: a domain table plus 32-bit ids.
- **Extended attributes:** an xattr directory (a hidden directory of files),
  or packed into an SA nvlist (`xattr=sa`).
- **Accounting:** user, group and project used-space and object counts live in
  special objects of the object set. Quotas are ZAP entries.
- **Delete queue:** unlinked but still open files are kept here until the last
  reference goes away. Entries left by a crash are processed at mount.
- **Intent-log records** for every metadata change (S17).

## Filesystem API

The layer exposes a handle-based, POSIX-like API inside libuserzfs. It is
used by smbfs today and by local mounts (FUSE, FSKit) or NFS later. It is
exported through the C ABI as `uzfs_fs_*`.

```cpp
namespace userzfs::fs {
  class Filesystem;   // an open filesystem dataset (or a snapshot, read-only)
  class Node;         // reference-counted znode handle

  struct Attr { uint64_t ino, gen, mode, nlink, uid, gid, projid, size, blocks;
                timespec atime, mtime, ctime, crtime; uint64_t flags; /* DOS/BSD flags */ };

  Result<NodeRef>  lookup(NodeRef dir, std::string_view name, LookupFlags);   // honours case/normalisation
  Result<NodeRef>  create(NodeRef dir, std::string_view name, const CreateArgs&, const Cred&);
  Result<NodeRef>  mkdir(...);  Result<NodeRef> symlink(...);  Result<NodeRef> mknod(...);
  Result<void>     link(NodeRef dir, std::string_view name, NodeRef target, const Cred&);
  Result<void>     unlink(NodeRef dir, std::string_view name, const Cred&);
  Result<void>     rmdir(...);
  Result<void>     rename(NodeRef sdir, std::string_view, NodeRef tdir, std::string_view, RenameFlags, const Cred&);
  Result<Attr>     getattr(NodeRef);
  Result<void>     setattr(NodeRef, const AttrSet&, const Cred&);
  Result<BufList>  read(NodeRef, uint64_t off, uint64_t len);                   // zero-copy: cached buffer refs
  Result<uint64_t> write(NodeRef, uint64_t off, BufList data, WriteFlags, const Cred&);  // takes ownership
  Result<void>     fsync(NodeRef, bool dataOnly);                                // intent-log commit
  Result<void>     punch(NodeRef, uint64_t off, uint64_t len);                   // free range
  Result<void>     cloneRange(NodeRef src, uint64_t soff, NodeRef dst, uint64_t doff, uint64_t len);
  Result<SeekResult> seekData(NodeRef, uint64_t off, bool hole);
  DirCursor        readdir(NodeRef dir, uint64_t cookie);                        // stable cookies
  Result<Acl>      getacl(NodeRef);  Result<void> setacl(NodeRef, const Acl&, const Cred&);
  Result<BufList>  getxattr(...);    Result<void> setxattr(...);  listxattr(...); removexattr(...);
  Result<FsStat>   statfs();
  Result<void>     setNotify(NodeRef dir, NotifyMask, NotifyCallback);           // for SMB change notify
}
```

- **Credentials:** a `Cred` carries uid, gids, and optionally Windows SIDs.
  Access checks evaluate the NFSv4 ACL in standard order and respect
  `aclmode`/`aclinherit`.
- **Locks:** byte-range locks, share modes and oplocks/leases are not
  persistent and live in a lock manager above the filesystem. smbfs and
  future local mounts share it.
- **Change notification:** filesystem operations post events to watchers per
  directory, so SMB change notify works without polling.
- **Snapshots:** opened read-only through the same API, for SMB
  Previous Versions and `.zfs/snapshot` browsing.

## Behaviour

- **Case sensitivity and normalisation** (`casesensitivity`,
  `normalization`, `utf8only`) are fixed at creation, as the format requires.
  For SMB shares the recommended setting is `casesensitivity=mixed`.
- **Timestamps:** `atime` and `relatime` updates are batched into the next
  txg. Creation time is kept.
- **DOS attributes and Windows flags** (hidden, system, archive, readonly,
  reparse, sparse) are stored in the znode flag bits defined by the format.
- **Alternate data streams** (SMB) map to extended attributes, using the
  naming convention other implementations use, so streams survive a move to
  another system (S38).
- **Quotas:** `userquota@`, `groupquota@`, `projectquota@` and object quotas
  are checked when a transaction is assigned and are accurate at sync.
- **Large files:** `recordsize` up to 16 MiB with `large_blocks`. Data blocks
  of a file share one block size, except the first block while the file grows.
- **Mount-time work:** process the delete queue, replay the intent log,
  upgrade the filesystem version only when asked (`zfs upgrade`).
