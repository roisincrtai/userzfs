// vfs.h — the filesystem interface the SMB server serves shares from.
//
// One Vfs object represents the filesystem behind one share. Paths are UTF-8,
// relative to the share root, with '/' separators and no leading slash; ""
// is the root directory. Name lookup rules (case sensitivity, normalisation)
// belong to the filesystem: the server passes names as the client sent them.
//
// Every call returns 0 on success or a positive POSIX errno value:
//   ENOENT     the final component does not exist (stream/xattr not found)
//   ENOTDIR    a path component, or the target of a directory operation, is
//              not a directory
//   EISDIR     a file operation on a directory
//   EEXIST     the name exists (create, rename without replace, link)
//   ENOTEMPTY  rmdir/rename-over of a non-empty directory
//   EACCES / EPERM  denied;  EROFS  read-only filesystem
//   ENOSPC / EDQUOT  out of space / quota;  EFBIG  too large
//   EINVAL     bad argument;  ENAMETOOLONG;  ENOTSUP  not supported
//   EXDEV      cross-filesystem;  EBUSY  in use;  EIO  I/O error
//
// Byte-range locks, share modes, oplocks/leases and delete-on-close are kept
// by the server above this interface. Implementations must be thread-safe:
// the server calls from several threads at once.
#pragma once

#include <cerrno>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace userzfs::smb {

// Windows file attribute bits stored by the filesystem [MS-FSCC 2.6].
namespace vfsattr {
constexpr uint32_t kReadOnly = 0x0001, kHidden = 0x0002, kSystem = 0x0004, kDirectory = 0x0010,
                   kArchive = 0x0020, kNormal = 0x0080, kTemporary = 0x0100, kSparse = 0x0200,
                   kReparse = 0x0400, kCompressed = 0x0800, kOffline = 0x1000,
                   kNotContentIndexed = 0x2000, kEncrypted = 0x4000;
// The bits a client may set through SET_INFO.
constexpr uint32_t kSettable = kReadOnly | kHidden | kSystem | kArchive | kTemporary | kOffline |
                               kNotContentIndexed;
}

// Times are Windows FILETIME values: 100 ns units since 1601-01-01 UTC.
struct VfsAttr {
    uint64_t fileId = 0;          // unique and stable within the filesystem (inode number)
    bool directory = false;
    bool symlink = false;
    uint64_t size = 0;            // end of file (of the stream, for a stream handle)
    uint64_t allocationSize = 0;  // bytes allocated on disk
    uint64_t creationTime = 0;
    uint64_t lastAccessTime = 0;
    uint64_t lastWriteTime = 0;
    uint64_t changeTime = 0;
    uint32_t attributes = 0;      // vfsattr bits; kDirectory is derived from `directory`
    uint32_t nlink = 1;
    uint32_t mode = 0;            // POSIX mode bits, 0 if unknown
    uint32_t uid = 0, gid = 0;
};

// Fields to change; unset fields are left alone. A time of 0 means "leave".
struct VfsSetAttr {
    std::optional<uint64_t> creationTime, lastAccessTime, lastWriteTime, changeTime;
    std::optional<uint32_t> attributes;  // vfsattr::kSettable bits (+ kSparse)
    std::optional<uint32_t> mode;
};

struct VfsDirEntry {
    std::string name;
    VfsAttr attr;
    uint64_t cookie = 0;  // pass back to readdir() to continue after this entry
};

struct VfsStreamInfo {
    std::string name;     // without the leading ':' and the ':$DATA' suffix
    uint64_t size = 0;
    uint64_t allocationSize = 0;
};

// Security descriptor in abstract form. SIDs are strings "S-1-5-21-…".
struct VfsAce {
    uint8_t type = 0;      // 0 = access allowed, 1 = access denied, 2 = system audit
    uint8_t flags = 0;     // inheritance flags (OBJECT_INHERIT 0x1, CONTAINER_INHERIT 0x2, …)
    uint32_t mask = 0;     // access mask
    std::string sid;
};

struct VfsSecurity {
    std::string owner;     // empty = not present
    std::string group;
    bool hasDacl = false;  // false = no DACL (everyone has full access)
    std::vector<VfsAce> dacl;
    bool hasSacl = false;
    std::vector<VfsAce> sacl;
};

// Which parts of a security descriptor to set (SMB2 AdditionalInformation).
namespace vfssec {
constexpr uint32_t kOwner = 0x1, kGroup = 0x2, kDacl = 0x4, kSacl = 0x8;
}

struct VfsVolumeInfo {
    std::string label;
    std::string fsName = "ZFS";
    uint32_t serial = 0;
    uint64_t creationTime = 0;
    uint64_t totalBytes = 0;
    uint64_t freeBytes = 0;
    uint64_t availableBytes = 0;   // free bytes for this user (quota)
    uint32_t blockSize = 4096;     // allocation unit
    uint32_t sectorSize = 512;
    uint32_t maxNameLength = 255;
    bool caseSensitive = false;    // name lookup distinguishes case
    bool casePreserving = true;
    bool unicode = true;
    bool namedStreams = true;
    bool hardLinks = true;
    bool acls = true;
    bool sparseFiles = true;
    bool extendedAttributes = true;
    bool readOnly = false;
};

// A change made to the filesystem by someone other than this Vfs object's
// caller (another protocol, a local process). Paths are relative to the root.
struct VfsChange {
    enum Kind { Added = 1, Removed = 2, Modified = 3, RenamedOld = 4, RenamedNew = 5, StreamAdded = 6,
                StreamRemoved = 7, StreamModified = 8 };
    Kind kind = Modified;
    std::string path;
    bool directory = false;
    uint32_t what = 0;  // FILE_NOTIFY_CHANGE_* bits [MS-FSCC 2.7.1 / MS-SMB2 2.2.35]
};

// An open file, directory or named stream.
class VfsFile {
public:
    virtual ~VfsFile() = default;

    virtual int getattr(VfsAttr& out) = 0;
    virtual int setattr(const VfsSetAttr& in) = 0;

    // Data (file or stream). Reads stop at end of file (`got` may be short).
    virtual int read(uint64_t offset, void* buf, size_t len, size_t& got) = 0;
    virtual int write(uint64_t offset, const void* buf, size_t len, size_t& written) = 0;
    virtual int setSize(uint64_t size) = 0;
    virtual int flush() = 0;
    // Optional: reserve space; the default does nothing.
    virtual int setAllocation(uint64_t /*bytes*/) { return 0; }
    // Zero a range, deallocating it when possible. Default writes zeros.
    virtual int zeroRange(uint64_t offset, uint64_t len);
    // Allocated ranges inside [offset, offset+len). Default: the whole file.
    virtual int allocatedRanges(uint64_t offset, uint64_t len,
                                std::vector<std::pair<uint64_t, uint64_t>>& out);
    // Optional: copy-on-write clone of a range from `src`; ENOTSUP when not supported.
    virtual int cloneRange(VfsFile& /*src*/, uint64_t /*srcOff*/, uint64_t /*dstOff*/, uint64_t /*len*/) {
        return ENOTSUP;
    }

    // Directory enumeration, in a stable order. cookie 0 starts at the
    // beginning; each entry carries the cookie that resumes after it. At most
    // `max` entries are returned; `eof` is set when none remain. "." and ".."
    // are not returned.
    virtual int readdir(uint64_t cookie, size_t max, std::vector<VfsDirEntry>& out, bool& eof) = 0;
};

struct VfsCreateArgs {
    bool directory = false;
    uint32_t attributes = 0;             // initial vfsattr bits
    uint64_t allocationSize = 0;
    const VfsSecurity* security = nullptr;  // initial descriptor (or inherited)
};

class Vfs {
public:
    using ChangeListener = std::function<void(const VfsChange&)>;

    virtual ~Vfs() = default;

    virtual int volumeInfo(VfsVolumeInfo& out) = 0;
    virtual bool readOnly() const = 0;

    virtual int getattr(const std::string& path, VfsAttr& out) = 0;
    // The final component of `path` as stored (its case may differ from the
    // name looked up). The default returns the name as given.
    virtual int storedName(const std::string& path, std::string& name) {
        VfsAttr a;
        size_t slash = path.rfind('/');
        name = slash == std::string::npos ? path : path.substr(slash + 1);
        return getattr(path, a);
    }
    // Opens an existing file or directory. `stream` names an alternate data
    // stream ("" = the main data / the directory itself); `write` asks for a
    // handle that may modify data. Opening a missing stream gives ENOENT.
    virtual int open(const std::string& path, const std::string& stream, bool write,
                     std::shared_ptr<VfsFile>& out) = 0;
    // Creates a new file, directory or stream; EEXIST if it exists. A stream
    // is created on an existing file or directory.
    virtual int create(const std::string& path, const std::string& stream, const VfsCreateArgs& args,
                       std::shared_ptr<VfsFile>& out) = 0;

    virtual int unlink(const std::string& path) = 0;
    virtual int rmdir(const std::string& path) = 0;
    // Renames `from` to `to`. With `replace`, an existing non-directory
    // target is replaced; otherwise EEXIST.
    virtual int rename(const std::string& from, const std::string& to, bool replace) = 0;
    // Hard link; ENOTSUP when the filesystem has none.
    virtual int link(const std::string& existing, const std::string& newPath) = 0;

    // Named streams.
    virtual int listStreams(const std::string& path, std::vector<VfsStreamInfo>& out) = 0;
    virtual int removeStream(const std::string& path, const std::string& stream) = 0;
    virtual int renameStream(const std::string& path, const std::string& from, const std::string& to,
                             bool replace) = 0;

    // Extended attributes (SMB EAs: names are case-insensitive ASCII).
    virtual int listXattrs(const std::string& path, std::vector<std::string>& names) = 0;
    virtual int getXattr(const std::string& path, const std::string& name, std::vector<uint8_t>& value) = 0;
    virtual int setXattr(const std::string& path, const std::string& name, const std::vector<uint8_t>& value) = 0;
    virtual int removeXattr(const std::string& path, const std::string& name) = 0;

    // Security descriptors. `which` is a vfssec mask.
    virtual int getSecurity(const std::string& path, VfsSecurity& out) = 0;
    virtual int setSecurity(const std::string& path, const VfsSecurity& in, uint32_t which) = 0;

    // Changes made by others are reported through the listener (optional;
    // the server already knows about the changes it makes itself).
    virtual void setChangeListener(ChangeListener /*listener*/) {}
};

// In-memory filesystem (case-insensitive, case-preserving; streams, xattrs,
// hard links and security descriptors). `capacity` bounds the data stored.
std::shared_ptr<Vfs> makeMemoryVfs(const std::string& label, uint64_t capacity = 1ULL << 30);

} // namespace userzfs::smb
