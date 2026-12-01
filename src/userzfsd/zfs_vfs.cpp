// zfs_vfs.cpp — smbfs::Vfs over a ZFS filesystem (uzfs_fs_* API).
//
// Mapping (S38 §4.6 recommendation, S36 §5.3):
//   - DOS attributes: ZPL_FLAGS bits (read-only, hidden, system, archive,
//     sparse, reparse, offline); creation time: ZPL_CRTIME.
//   - named streams: extended attributes "DosStream.<name>:$DATA" (the
//     bare form of Samba's streams_xattr names);
//   - SMB extended attributes: bare-named xattrs (Linux shows user.<name>);
//   - security descriptors: NFSv4 ACEs with FUIDs; S-1-22-1-<uid> and
//     S-1-22-2-<gid> are POSIX ids, other SIDs go to the FUID table;
//   - .zfs/snapshot/<snap>: the dataset's snapshots, read-only (hidden from
//     the root listing, reachable by name, S33 §5.5).
#include "zfs_vfs.h"

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>

namespace userzfs::daemon {
namespace {

constexpr uint64_t kVirtZfs = (uint64_t(1) << 48) - 1;       // S33 §5.5 inode numbers
constexpr uint64_t kVirtSnapdir = (uint64_t(1) << 48) - 3;
constexpr uint64_t kEpochDelta = 11644473600ull;            // 1601 → 1970 in seconds
const std::string kStreamPrefix = "DosStream.", kStreamSuffix = ":$DATA";

// ZPL_FLAGS (S34 §4.4) ↔ Windows attributes.
constexpr uint64_t kZReadonly = 1ull << 32, kZHidden = 1ull << 33, kZSystem = 1ull << 34, kZArchive = 1ull << 35,
                   kZReparse = 1ull << 43, kZOffline = 1ull << 44, kZSparse = 1ull << 45;

int errnoOf(int rc) {
    switch (rc) {
    case UZFS_OK: return 0;
    case UZFS_ENOENT: return ENOENT;
    case UZFS_EEXIST: return EEXIST;
    case UZFS_ENOMEM: return ENOMEM;
    case UZFS_ENOTSUP: case UZFS_EFEATURE: return ENOTSUP;
    case UZFS_EBUSY: return EBUSY;
    case UZFS_ENOSPC: return ENOSPC;
    case UZFS_EROFS: return EROFS;
    case UZFS_EPERM: return EPERM;
    case UZFS_ENOTDIR: return ENOTDIR;
    case UZFS_EISDIR: return EISDIR;
    case UZFS_ENOTEMPTY: return ENOTEMPTY;
    case UZFS_ENAMETOOLONG: return ENAMETOOLONG;
    case UZFS_EXDEV: return EXDEV;
    case UZFS_EINVAL: case UZFS_EILSEQ: return EINVAL;
    case UZFS_EDQUOT: return EDQUOT;
    default: return EIO;
    }
}

uint64_t filetime(const uzfs_timespec_t& t) {
    return (uint64_t(t.sec) + kEpochDelta) * 10000000ull + t.nsec / 100;
}
uzfs_timespec_t unixtime(uint64_t ft) {
    uzfs_timespec_t t;
    t.sec = int64_t(ft / 10000000ull) - int64_t(kEpochDelta);
    t.nsec = uint32_t((ft % 10000000ull) * 100);
    return t;
}

uint32_t winAttrs(uint64_t f) {
    uint32_t a = 0;
    if (f & kZReadonly) a |= smb::vfsattr::kReadOnly;
    if (f & kZHidden) a |= smb::vfsattr::kHidden;
    if (f & kZSystem) a |= smb::vfsattr::kSystem;
    if (f & kZArchive) a |= smb::vfsattr::kArchive;
    if (f & kZSparse) a |= smb::vfsattr::kSparse;
    if (f & kZReparse) a |= smb::vfsattr::kReparse;
    if (f & kZOffline) a |= smb::vfsattr::kOffline;
    return a;
}
uint64_t zflags(uint32_t a) {
    uint64_t f = 0;
    if (a & smb::vfsattr::kReadOnly) f |= kZReadonly;
    if (a & smb::vfsattr::kHidden) f |= kZHidden;
    if (a & smb::vfsattr::kSystem) f |= kZSystem;
    if (a & smb::vfsattr::kArchive) f |= kZArchive;
    if (a & smb::vfsattr::kSparse) f |= kZSparse;
    if (a & smb::vfsattr::kOffline) f |= kZOffline;
    return f;
}
constexpr uint64_t kZDosMask = kZReadonly | kZHidden | kZSystem | kZArchive | kZSparse | kZOffline;

std::vector<std::string> split(const std::string& path) {
    std::vector<std::string> out;
    size_t pos = 0;
    while (pos <= path.size()) {
        size_t next = path.find('/', pos);
        if (next == std::string::npos) next = path.size();
        if (next > pos) out.push_back(path.substr(pos, next - pos));
        pos = next + 1;
    }
    return out;
}

// Windows access-mask generic rights to specific file rights (S36 §3.3).
uint32_t specificMask(uint32_t m) {
    if (m & 0x80000000u) m |= 0x00120089;   // GENERIC_READ
    if (m & 0x40000000u) m |= 0x00120116;   // GENERIC_WRITE
    if (m & 0x20000000u) m |= 0x001200A0;   // GENERIC_EXECUTE
    if (m & 0x10000000u) m |= 0x001F01FF;   // GENERIC_ALL
    return m & 0x001F01FF;
}

class ZfsVfs;

// A location: a filesystem handle and object, or a virtual directory.
struct Loc {
    uzfs_fs_t* fs = nullptr;
    uint64_t ino = 0;
    uint64_t idBase = 0;       // added to object numbers (snapshots)
    int virt = 0;              // 1 = .zfs, 2 = .zfs/snapshot
    bool snapshot = false;
};

class ZfsFile : public smb::VfsFile {
public:
    ZfsFile(std::shared_ptr<ZfsVfs> vfs, Loc loc, std::string stream, bool write)
        : m_vfs(std::move(vfs)), m_loc(loc), m_stream(std::move(stream)), m_write(write) {}
    int getattr(smb::VfsAttr& out) override;
    int setattr(const smb::VfsSetAttr& in) override;
    int read(uint64_t offset, void* buf, size_t len, size_t& got) override;
    int write(uint64_t offset, const void* buf, size_t len, size_t& written) override;
    int setSize(uint64_t size) override;
    int flush() override;
    int zeroRange(uint64_t offset, uint64_t len) override;
    int readdir(uint64_t cookie, size_t max, std::vector<smb::VfsDirEntry>& out, bool& eof) override;

private:
    std::shared_ptr<ZfsVfs> m_vfs;
    Loc m_loc;
    std::string m_stream;   // xattr name of a stream, empty = main data
    bool m_write;
};

class ZfsVfs : public smb::Vfs, public std::enable_shared_from_this<ZfsVfs> {
public:
    ZfsVfs(uzfs_pool_t* pool, std::string dataset, bool ro, SnapshotLister snaps, std::function<void()> onClose)
        : m_pool(pool), m_dataset(std::move(dataset)), m_readOnly(ro), m_snaps(std::move(snaps)), m_onClose(std::move(onClose)) {}
    ~ZfsVfs() override {
        for (auto& [n, s] : m_snapFs) uzfs_fs_close(s.fs);
        if (m_fs) uzfs_fs_close(m_fs);
        if (m_onClose) m_onClose();
    }

    int init(std::string& error) {
        int rc = uzfs_fs_open(m_pool, m_dataset.c_str(), m_readOnly ? 1 : 0, &m_fs);
        if (rc != UZFS_OK) {
            error = uzfs_last_error();
            return errnoOf(rc);
        }
        char* info = nullptr;
        if (uzfs_fs_info(m_fs, &info) == UZFS_OK) {
            std::string j = info;
            uzfs_free(info);
            auto num = [&](const std::string& k) -> uint64_t {
                auto p = j.find("\"" + k + "\":");
                return p == std::string::npos ? 0 : std::strtoull(j.c_str() + p + k.size() + 3, nullptr, 10);
            };
            m_cs = num("casesensitivity");
            if (j.find("\"readonly\":true") != std::string::npos) m_readOnly = true;
        }
        // Lookups: an insensitive filesystem matches case-insensitively by
        // itself; a mixed one is asked to (S35 §4.3).
        m_lookupFlags = m_cs == 2 ? UZFS_LOOKUP_CASE_INSENSITIVE : 0;
        uint32_t h = 2166136261u;
        for (char c : m_dataset) h = (h ^ uint8_t(c)) * 16777619u;
        m_serial = h;
        return 0;
    }

    // --- resolution ---------------------------------------------------------
    int resolve(const std::string& path, Loc& out) {
        auto parts = split(path);
        Loc cur;
        cur.fs = m_fs;
        cur.ino = uzfs_fs_root(m_fs);
        size_t i = 0;
        if (!parts.empty() && parts[0] == ".zfs") {
            cur = Loc{};
            cur.virt = 1;
            i = 1;
            if (parts.size() > 1) {
                if (parts[1] != "snapshot") return ENOENT;
                cur.virt = 2;
                i = 2;
            }
            if (parts.size() > 2) {
                int e = snapshotRoot(parts[2], cur);
                if (e) return e;
                i = 3;
            }
        }
        for (; i < parts.size(); ++i) {
            if (cur.virt) return ENOENT;
            uint64_t next = 0;
            int rc = uzfs_fs_lookup(cur.fs, cur.ino, parts[i].c_str(), m_lookupFlags, &next, nullptr, 0);
            if (rc != UZFS_OK) return errnoOf(rc);
            cur.ino = next;
        }
        out = cur;
        return 0;
    }

    int resolveParent(const std::string& path, Loc& parent, std::string& name) {
        auto slash = path.rfind('/');
        name = slash == std::string::npos ? path : path.substr(slash + 1);
        if (name.empty()) return EINVAL;
        int e = resolve(slash == std::string::npos ? "" : path.substr(0, slash), parent);
        if (e) return e;
        if (parent.virt || parent.snapshot) return EROFS;
        if (parent.ino == uzfs_fs_root(m_fs) && name == ".zfs") return EACCES;
        return 0;
    }

    int snapshotRoot(const std::string& snap, Loc& out) {
        std::lock_guard<std::mutex> l(m_mu);
        auto it = m_snapFs.find(snap);
        if (it == m_snapFs.end()) {
            uint64_t objset = 0;
            bool found = false;
            for (auto& [n, id] : m_snaps ? m_snaps() : std::vector<std::pair<std::string, uint64_t>>{})
                if (n == snap) {
                    objset = id;
                    found = true;
                }
            if (!found) return ENOENT;
            uzfs_fs_t* fs = nullptr;
            int rc = uzfs_fs_open(m_pool, (m_dataset + "@" + snap).c_str(), 1, &fs);
            if (rc != UZFS_OK) return errnoOf(rc);
            it = m_snapFs.emplace(snap, SnapFs{fs, ((objset & 0xFFFF) + 1) << 48}).first;
        }
        out = Loc{};
        out.fs = it->second.fs;
        out.ino = uzfs_fs_root(it->second.fs);
        out.idBase = it->second.idBase;
        out.snapshot = true;
        return 0;
    }

    int attrOf(const Loc& loc, smb::VfsAttr& a) {
        a = {};
        if (loc.virt) {
            a.fileId = loc.virt == 1 ? kVirtZfs : kVirtSnapdir;
            a.directory = true;
            a.attributes = smb::vfsattr::kDirectory | smb::vfsattr::kReadOnly;
            a.mode = 040555;
            a.nlink = 2;
            return 0;
        }
        uzfs_fs_attr_t at{};
        at.size = sizeof at;
        int rc = uzfs_fs_getattr(loc.fs, loc.ino, &at);
        if (rc != UZFS_OK) return errnoOf(rc);
        const uint64_t type = at.mode & 0170000;
        a.fileId = loc.idBase | at.ino;
        a.directory = type == 0040000;
        a.symlink = type == 0120000;
        a.size = a.directory ? 0 : at.bytes;
        a.allocationSize = a.directory ? 0 : (at.bytes + 4095) / 4096 * 4096;
        a.creationTime = filetime(at.crtime);
        a.lastAccessTime = filetime(at.atime);
        a.lastWriteTime = filetime(at.mtime);
        a.changeTime = filetime(at.ctime);
        a.attributes = winAttrs(at.flags) | (a.directory ? smb::vfsattr::kDirectory : 0);
        if (loc.snapshot) a.attributes |= smb::vfsattr::kReadOnly;
        a.nlink = uint32_t(at.nlink);
        a.mode = uint32_t(at.mode);
        a.uid = uint32_t(at.uid);
        a.gid = uint32_t(at.gid);
        return 0;
    }

    int setAttrOf(const Loc& loc, const smb::VfsSetAttr& in) {
        if (loc.virt || loc.snapshot) return EROFS;
        uzfs_fs_setattr_t s{};
        s.size = sizeof s;
        if (in.creationTime && *in.creationTime) { s.mask |= UZFS_SET_CRTIME; s.crtime = unixtime(*in.creationTime); }
        if (in.lastAccessTime && *in.lastAccessTime) { s.mask |= UZFS_SET_ATIME; s.atime = unixtime(*in.lastAccessTime); }
        if (in.lastWriteTime && *in.lastWriteTime) { s.mask |= UZFS_SET_MTIME; s.mtime = unixtime(*in.lastWriteTime); }
        if (in.changeTime && *in.changeTime) { s.mask |= UZFS_SET_CTIME; s.ctime = unixtime(*in.changeTime); }
        if (in.mode) { s.mask |= UZFS_SET_MODE; s.mode = *in.mode & 07777; }
        if (in.attributes) {
            uzfs_fs_attr_t at{};
            at.size = sizeof at;
            int rc = uzfs_fs_getattr(loc.fs, loc.ino, &at);
            if (rc != UZFS_OK) return errnoOf(rc);
            s.mask |= UZFS_SET_FLAGS;
            s.flags = (at.flags & ~kZDosMask & ((1ull << 47) - (1ull << 32))) | zflags(*in.attributes);
        }
        if (!s.mask) return 0;
        return errnoOf(uzfs_fs_setattr(loc.fs, loc.ino, &s));
    }

    // --- Vfs ------------------------------------------------------------------
    int volumeInfo(smb::VfsVolumeInfo& out) override {
        out = {};
        out.label = m_dataset;
        out.fsName = "ZFS";
        out.serial = m_serial;
        uint64_t used = 0, avail = 0, ref = 0;
        uzfs_fs_statfs(m_fs, &used, &avail, &ref);
        out.totalBytes = used + avail;
        out.freeBytes = out.availableBytes = avail;
        out.blockSize = 4096;
        out.caseSensitive = m_cs == 0;
        out.casePreserving = true;
        out.readOnly = m_readOnly;
        return 0;
    }
    bool readOnly() const override { return m_readOnly; }

    int getattr(const std::string& path, smb::VfsAttr& out) override {
        Loc loc;
        if (int e = resolve(path, loc)) return e;
        return attrOf(loc, out);
    }

    int storedName(const std::string& path, std::string& name) override {
        auto slash = path.rfind('/');
        name = slash == std::string::npos ? path : path.substr(slash + 1);
        if (path.empty()) return 0;
        Loc parent;
        if (int e = resolve(slash == std::string::npos ? "" : path.substr(0, slash), parent)) return e;
        if (parent.virt) {
            Loc l;
            return resolve(path, l);
        }
        char buf[1024];
        uint64_t ino = 0;
        int rc = uzfs_fs_lookup(parent.fs, parent.ino, name.c_str(), m_lookupFlags, &ino, buf, sizeof buf);
        if (rc != UZFS_OK) return errnoOf(rc);
        name = buf;
        return 0;
    }

    int open(const std::string& path, const std::string& stream, bool write, std::shared_ptr<smb::VfsFile>& out) override {
        Loc loc;
        if (int e = resolve(path, loc)) return e;
        if (write && (loc.virt || loc.snapshot || m_readOnly)) return EROFS;
        std::string x;
        if (!stream.empty()) {
            if (loc.virt) return ENOENT;
            x = kStreamPrefix + stream + kStreamSuffix;
            void* v = nullptr;
            size_t len = 0;
            int rc = uzfs_fs_getxattr(loc.fs, loc.ino, x.c_str(), &v, &len);
            if (rc != UZFS_OK) return errnoOf(rc);
            uzfs_free(v);
        }
        out = std::make_shared<ZfsFile>(shared_from_this(), loc, x, write);
        return 0;
    }

    int create(const std::string& path, const std::string& stream, const smb::VfsCreateArgs& args,
               std::shared_ptr<smb::VfsFile>& out) override {
        if (m_readOnly) return EROFS;
        if (!stream.empty()) {
            Loc loc;
            if (int e = resolve(path, loc)) return e;
            if (loc.virt || loc.snapshot) return EROFS;
            const std::string x = kStreamPrefix + stream + kStreamSuffix;
            int rc = uzfs_fs_setxattr(loc.fs, loc.ino, x.c_str(), "", 0, 1);
            if (rc != UZFS_OK) return errnoOf(rc);
            out = std::make_shared<ZfsFile>(shared_from_this(), loc, x, true);
            return 0;
        }
        Loc parent;
        std::string name;
        if (int e = resolveParent(path, parent, name)) return e;
        if (name.size() > 255) return ENAMETOOLONG;
        uzfs_fs_create_args_t a{};
        a.size = sizeof a;
        a.mode = args.directory ? 040755 : 0100644;
        a.dos_flags = zflags(args.attributes & ~smb::vfsattr::kDirectory);
        std::vector<uzfs_ace_t> aces;
        if (args.security && args.security->hasDacl && !args.security->dacl.empty()) {
            if (!toAces(parent.fs, args.security->dacl, aces)) return EINVAL;
            a.aces = aces.data();
            a.naces = aces.size();
        }
        uint64_t ino = 0;
        int rc = uzfs_fs_create_node(parent.fs, parent.ino, name.c_str(), &a, &ino);
        if (rc != UZFS_OK) return errnoOf(rc);
        Loc loc = parent;
        loc.ino = ino;
        if (args.security && (!args.security->owner.empty() || !args.security->group.empty())) {
            uint32_t which = (args.security->owner.empty() ? 0 : smb::vfssec::kOwner) | (args.security->group.empty() ? 0 : smb::vfssec::kGroup);
            (void)setSecurityAt(loc, *args.security, which);
        }
        out = std::make_shared<ZfsFile>(shared_from_this(), loc, std::string(), true);
        return 0;
    }

    int unlink(const std::string& path) override {
        if (m_readOnly) return EROFS;
        Loc parent;
        std::string name;
        if (int e = resolveParent(path, parent, name)) return e;
        return errnoOf(uzfs_fs_unlink(parent.fs, parent.ino, name.c_str(), m_lookupFlags));
    }

    int rmdir(const std::string& path) override {
        if (m_readOnly) return EROFS;
        if (path.empty()) return EBUSY;
        Loc parent;
        std::string name;
        if (int e = resolveParent(path, parent, name)) return e;
        return errnoOf(uzfs_fs_rmdir(parent.fs, parent.ino, name.c_str(), m_lookupFlags));
    }

    int rename(const std::string& from, const std::string& to, bool replace) override {
        if (m_readOnly) return EROFS;
        if (from.empty() || to.empty()) return EBUSY;
        Loc sp, tp;
        std::string sn, tn;
        if (int e = resolveParent(from, sp, sn)) return e;
        if (int e = resolveParent(to, tp, tn)) return e;
        if (tn.size() > 255) return ENAMETOOLONG;
        // An existing directory target is never replaced (smbfs::Vfs contract).
        uint64_t tino = 0, sino = 0;
        if (uzfs_fs_lookup(tp.fs, tp.ino, tn.c_str(), m_lookupFlags, &tino, nullptr, 0) == UZFS_OK &&
            uzfs_fs_lookup(sp.fs, sp.ino, sn.c_str(), m_lookupFlags, &sino, nullptr, 0) == UZFS_OK && tino != sino) {
            if (!replace) return EEXIST;
            uzfs_fs_attr_t at{};
            at.size = sizeof at;
            if (uzfs_fs_getattr(tp.fs, tino, &at) == UZFS_OK && (at.mode & 0170000) == 0040000) return EACCES;
        }
        int rc = uzfs_fs_rename(sp.fs, sp.ino, sn.c_str(), tp.ino, tn.c_str(), (replace ? 0 : UZFS_RENAME_NOREPLACE) | m_lookupFlags);
        return errnoOf(rc);
    }

    int link(const std::string& existing, const std::string& newPath) override {
        if (m_readOnly) return EROFS;
        Loc src, parent;
        std::string name;
        if (int e = resolve(existing, src)) return e;
        if (src.virt || src.snapshot) return EROFS;
        if (int e = resolveParent(newPath, parent, name)) return e;
        return errnoOf(uzfs_fs_link(parent.fs, parent.ino, name.c_str(), src.ino));
    }

    // Names of the object's xattrs.
    int xattrNames(const Loc& loc, std::vector<std::string>& names) {
        names.clear();
        if (loc.virt) return 0;
        char* list = nullptr;
        size_t len = 0;
        int rc = uzfs_fs_listxattr(loc.fs, loc.ino, &list, &len);
        if (rc != UZFS_OK) return errnoOf(rc);
        for (size_t p = 0; p < len;) {
            std::string n(list + p);
            p += n.size() + 1;
            names.push_back(n);
        }
        uzfs_free(list);
        return 0;
    }

    int listStreams(const std::string& path, std::vector<smb::VfsStreamInfo>& out) override {
        Loc loc;
        if (int e = resolve(path, loc)) return e;
        std::vector<std::string> names;
        if (int e = xattrNames(loc, names)) return e;
        out.clear();
        for (const auto& n : names) {
            if (n.rfind(kStreamPrefix, 0) != 0 || n.size() < kStreamPrefix.size() + kStreamSuffix.size() ||
                n.compare(n.size() - kStreamSuffix.size(), kStreamSuffix.size(), kStreamSuffix) != 0)
                continue;
            void* v = nullptr;
            size_t len = 0;
            if (uzfs_fs_getxattr(loc.fs, loc.ino, n.c_str(), &v, &len) != UZFS_OK) continue;
            uzfs_free(v);
            smb::VfsStreamInfo s;
            s.name = n.substr(kStreamPrefix.size(), n.size() - kStreamPrefix.size() - kStreamSuffix.size());
            s.size = len;
            s.allocationSize = (len + 4095) / 4096 * 4096;
            out.push_back(s);
        }
        return 0;
    }

    int removeStream(const std::string& path, const std::string& stream) override {
        if (m_readOnly) return EROFS;
        Loc loc;
        if (int e = resolve(path, loc)) return e;
        if (loc.virt || loc.snapshot) return EROFS;
        return errnoOf(uzfs_fs_removexattr(loc.fs, loc.ino, (kStreamPrefix + stream + kStreamSuffix).c_str()));
    }

    int renameStream(const std::string& path, const std::string& from, const std::string& to, bool replace) override {
        if (m_readOnly) return EROFS;
        Loc loc;
        if (int e = resolve(path, loc)) return e;
        if (loc.virt || loc.snapshot) return EROFS;
        const std::string f = kStreamPrefix + from + kStreamSuffix, t = kStreamPrefix + to + kStreamSuffix;
        void* v = nullptr;
        size_t len = 0;
        int rc = uzfs_fs_getxattr(loc.fs, loc.ino, f.c_str(), &v, &len);
        if (rc != UZFS_OK) return errnoOf(rc);
        rc = uzfs_fs_setxattr(loc.fs, loc.ino, t.c_str(), v, len, replace ? 0 : 1);
        uzfs_free(v);
        if (rc != UZFS_OK) return errnoOf(rc);
        if (f != t) return errnoOf(uzfs_fs_removexattr(loc.fs, loc.ino, f.c_str()));
        return 0;
    }

    static bool hiddenXattr(const std::string& n) {
        return n.rfind(kStreamPrefix, 0) == 0 || n.rfind("system.", 0) == 0 || n.rfind("security.", 0) == 0 ||
               n.rfind("trusted.", 0) == 0 || n.rfind("freebsd:", 0) == 0;
    }

    int listXattrs(const std::string& path, std::vector<std::string>& names) override {
        Loc loc;
        if (int e = resolve(path, loc)) return e;
        std::vector<std::string> all;
        if (int e = xattrNames(loc, all)) return e;
        names.clear();
        for (const auto& n : all)   // names as stored (bare, or Linux "user." forms)
            if (!hiddenXattr(n) && std::find(names.begin(), names.end(), n) == names.end()) names.push_back(n);
        return 0;
    }

    int getXattr(const std::string& path, const std::string& name, std::vector<uint8_t>& value) override {
        Loc loc;
        if (int e = resolve(path, loc)) return e;
        if (loc.virt || hiddenXattr(name)) return ENOENT;
        void* v = nullptr;
        size_t len = 0;
        int rc = uzfs_fs_getxattr(loc.fs, loc.ino, name.c_str(), &v, &len);
        if (rc != UZFS_OK) return errnoOf(rc);
        value.assign(static_cast<uint8_t*>(v), static_cast<uint8_t*>(v) + len);
        uzfs_free(v);
        return 0;
    }

    int setXattr(const std::string& path, const std::string& name, const std::vector<uint8_t>& value) override {
        if (m_readOnly) return EROFS;
        Loc loc;
        if (int e = resolve(path, loc)) return e;
        if (loc.virt || loc.snapshot) return EROFS;
        if (hiddenXattr(name)) return EACCES;
        return errnoOf(uzfs_fs_setxattr(loc.fs, loc.ino, name.c_str(), value.data(), value.size(), 0));
    }

    int removeXattr(const std::string& path, const std::string& name) override {
        if (m_readOnly) return EROFS;
        Loc loc;
        if (int e = resolve(path, loc)) return e;
        if (loc.virt || loc.snapshot) return EROFS;
        return errnoOf(uzfs_fs_removexattr(loc.fs, loc.ino, name.c_str()));
    }

    // --- security -------------------------------------------------------------
    bool toAces(uzfs_fs_t* fs, const std::vector<smb::VfsAce>& dacl, std::vector<uzfs_ace_t>& out) {
        out.clear();
        for (const auto& a : dacl) {
            if (a.type > 1) continue;   // allow and deny only (S36 Q4)
            uzfs_ace_t z{};
            z.type = a.type;
            z.mask = specificMask(a.mask);
            uint16_t f = 0;   // NT inheritance flags → S36 §3.2
            if (a.flags & 0x01) f |= 0x0001;
            if (a.flags & 0x02) f |= 0x0002;
            if (a.flags & 0x04) f |= 0x0004;
            if (a.flags & 0x08) f |= 0x0008;
            if (a.flags & 0x10) f |= 0x0080;
            if ((f & 0x000C) && !(f & 0x0003)) f &= uint16_t(~0x000C);   // S36 §4.2
            if (a.sid == "S-1-1-0") {
                z.flags = uint16_t(f | 0x4000);
            } else if (a.sid == "S-1-3-0") {
                z.flags = uint16_t(f | 0x1000);
            } else if (a.sid == "S-1-3-1") {
                z.flags = uint16_t(f | 0x2040);
            } else {
                const bool group = a.sid.rfind("S-1-22-2-", 0) == 0;
                uint64_t fuid = 0;
                if (!sidToFuid(fs, a.sid, group, true, fuid)) return false;
                z.flags = uint16_t(f | (group ? 0x0040 : 0));
                z.who = fuid;
            }
            out.push_back(z);
        }
        return !out.empty();
    }

    int getSecurity(const std::string& path, smb::VfsSecurity& out) override {
        Loc loc;
        if (int e = resolve(path, loc)) return e;
        out = {};
        if (loc.virt) {
            out.owner = "S-1-22-1-0";
            out.group = "S-1-22-2-0";
            out.hasDacl = true;
            out.dacl.push_back({0, 0x3, 0x001200A9, "S-1-1-0"});
            return 0;
        }
        uzfs_fs_attr_t at{};
        at.size = sizeof at;
        int rc = uzfs_fs_getattr(loc.fs, loc.ino, &at);
        if (rc != UZFS_OK) return errnoOf(rc);
        out.owner = fuidToSid(loc.fs, at.uid, false);
        out.group = fuidToSid(loc.fs, at.gid, true);
        std::vector<uzfs_ace_t> aces(1024);
        size_t n = 0;
        uint64_t flags = 0;
        rc = uzfs_fs_getacl(loc.fs, loc.ino, aces.data(), aces.size(), &n, &flags);
        if (rc != UZFS_OK) return errnoOf(rc);
        out.hasDacl = true;
        for (size_t i = 0; i < n && i < aces.size(); ++i) {
            const auto& z = aces[i];
            if (z.type > 1) continue;
            smb::VfsAce a;
            a.type = uint8_t(z.type);
            a.mask = z.mask;
            if (z.flags & 0x0001) a.flags |= 0x01;
            if (z.flags & 0x0002) a.flags |= 0x02;
            if (z.flags & 0x0004) a.flags |= 0x04;
            if (z.flags & 0x0008) a.flags |= 0x08;
            if (z.flags & 0x0080) a.flags |= 0x10;
            const uint16_t kind = z.flags & 0x7040;
            const bool inheritOnly = (z.flags & 0x0008) != 0;
            if (kind == 0x1000) a.sid = inheritOnly ? "S-1-3-0" : out.owner;
            else if (kind == 0x2040) a.sid = inheritOnly ? "S-1-3-1" : out.group;
            else if (kind == 0x4000) a.sid = "S-1-1-0";
            else a.sid = fuidToSid(loc.fs, z.who, kind == 0x0040);
            out.dacl.push_back(a);
        }
        return 0;
    }

    int setSecurityAt(const Loc& loc, const smb::VfsSecurity& in, uint32_t which) {
        uzfs_fs_setattr_t s{};
        s.size = sizeof s;
        uint64_t fuid = 0;
        if ((which & smb::vfssec::kOwner) && !in.owner.empty()) {
            if (!sidToFuid(loc.fs, in.owner, false, true, fuid)) return EINVAL;
            s.mask |= UZFS_SET_UID;
            s.uid = fuid;
        }
        if ((which & smb::vfssec::kGroup) && !in.group.empty()) {
            if (!sidToFuid(loc.fs, in.group, true, true, fuid)) return EINVAL;
            s.mask |= UZFS_SET_GID;
            s.gid = fuid;
        }
        if (s.mask)
            if (int rc = uzfs_fs_setattr(loc.fs, loc.ino, &s); rc != UZFS_OK) return errnoOf(rc);
        if (which & smb::vfssec::kDacl) {
            std::vector<uzfs_ace_t> aces;
            if (!in.hasDacl) {
                aces.push_back(uzfs_ace_t{0, 0x4000, 0x001F01FF, 0});   // no DACL: everyone full access
            } else if (!toAces(loc.fs, in.dacl, aces)) {
                return EINVAL;
            }
            int rc = uzfs_fs_setacl(loc.fs, loc.ino, aces.data(), aces.size(), -1);
            if (rc != UZFS_OK) return errnoOf(rc);
        }
        return 0;
    }

    int setSecurity(const std::string& path, const smb::VfsSecurity& in, uint32_t which) override {
        if (m_readOnly) return EROFS;
        Loc loc;
        if (int e = resolve(path, loc)) return e;
        if (loc.virt || loc.snapshot) return EROFS;
        return setSecurityAt(loc, in, which);
    }

    // --- virtual directories ----------------------------------------------------
    int readVirtual(const Loc& loc, uint64_t cookie, size_t max, std::vector<smb::VfsDirEntry>& out, bool& eof) {
        out.clear();
        std::vector<std::pair<std::string, uint64_t>> names;
        if (loc.virt == 1) names.push_back({"snapshot", 0});
        else if (m_snaps) names = m_snaps();
        size_t i = size_t(cookie);
        for (; i < names.size() && out.size() < max; ++i) {
            smb::VfsDirEntry e;
            e.name = names[i].first;
            e.cookie = i + 1;
            if (loc.virt == 1) {
                Loc s;
                s.virt = 2;
                attrOf(s, e.attr);
            } else {
                Loc s;
                if (snapshotRoot(e.name, s) || attrOf(s, e.attr)) continue;
            }
            out.push_back(e);
        }
        eof = i >= names.size();
        return 0;
    }

    uzfs_fs_t* head() { return m_fs; }
    bool rootVisible() const { return false; }   // snapdir=hidden (S20 default)

private:
    struct SnapFs {
        uzfs_fs_t* fs;
        uint64_t idBase;
    };
    uzfs_pool_t* m_pool;
    std::string m_dataset;
    bool m_readOnly;
    SnapshotLister m_snaps;
    std::function<void()> m_onClose;
    uzfs_fs_t* m_fs = nullptr;
    uint64_t m_cs = 0;
    int m_lookupFlags = 0;
    uint32_t m_serial = 0;
    std::mutex m_mu;
    std::map<std::string, SnapFs> m_snapFs;
    friend class ZfsFile;
};

// --- files ------------------------------------------------------------------------

int ZfsFile::getattr(smb::VfsAttr& out) {
    int e = m_vfs->attrOf(m_loc, out);
    if (e || m_stream.empty()) return e;
    void* v = nullptr;
    size_t len = 0;
    int rc = uzfs_fs_getxattr(m_loc.fs, m_loc.ino, m_stream.c_str(), &v, &len);
    if (rc != UZFS_OK) return errnoOf(rc);
    uzfs_free(v);
    out.size = len;
    out.allocationSize = (len + 4095) / 4096 * 4096;
    out.directory = false;
    return 0;
}

int ZfsFile::setattr(const smb::VfsSetAttr& in) { return m_vfs->setAttrOf(m_loc, in); }

int ZfsFile::read(uint64_t offset, void* buf, size_t len, size_t& got) {
    got = 0;
    if (m_loc.virt) return EISDIR;
    if (!m_stream.empty()) {
        void* v = nullptr;
        size_t n = 0;
        int rc = uzfs_fs_getxattr(m_loc.fs, m_loc.ino, m_stream.c_str(), &v, &n);
        if (rc != UZFS_OK) return errnoOf(rc);
        if (offset < n) {
            got = std::min<size_t>(len, n - size_t(offset));
            std::memcpy(buf, static_cast<uint8_t*>(v) + offset, got);
        }
        uzfs_free(v);
        return 0;
    }
    return errnoOf(uzfs_fs_read(m_loc.fs, m_loc.ino, offset, buf, len, &got));
}

int ZfsFile::write(uint64_t offset, const void* buf, size_t len, size_t& written) {
    written = 0;
    if (!m_write || m_loc.virt || m_loc.snapshot) return EROFS;
    if (!m_stream.empty()) {
        void* v = nullptr;
        size_t n = 0;
        int rc = uzfs_fs_getxattr(m_loc.fs, m_loc.ino, m_stream.c_str(), &v, &n);
        if (rc != UZFS_OK) return errnoOf(rc);
        std::vector<uint8_t> data(static_cast<uint8_t*>(v), static_cast<uint8_t*>(v) + n);
        uzfs_free(v);
        if (offset + len > data.size()) data.resize(size_t(offset + len), 0);
        std::memcpy(data.data() + offset, buf, len);
        rc = uzfs_fs_setxattr(m_loc.fs, m_loc.ino, m_stream.c_str(), data.data(), data.size(), 0);
        if (rc != UZFS_OK) return errnoOf(rc);
        written = len;
        return 0;
    }
    return errnoOf(uzfs_fs_write(m_loc.fs, m_loc.ino, offset, buf, len, &written));
}

int ZfsFile::setSize(uint64_t size) {
    if (!m_write || m_loc.virt || m_loc.snapshot) return EROFS;
    if (!m_stream.empty()) {
        void* v = nullptr;
        size_t n = 0;
        int rc = uzfs_fs_getxattr(m_loc.fs, m_loc.ino, m_stream.c_str(), &v, &n);
        if (rc != UZFS_OK) return errnoOf(rc);
        std::vector<uint8_t> data(static_cast<uint8_t*>(v), static_cast<uint8_t*>(v) + n);
        uzfs_free(v);
        data.resize(size_t(size), 0);
        return errnoOf(uzfs_fs_setxattr(m_loc.fs, m_loc.ino, m_stream.c_str(), data.data(), data.size(), 0));
    }
    return errnoOf(uzfs_fs_truncate(m_loc.fs, m_loc.ino, size));
}

int ZfsFile::flush() {
    if (m_loc.virt || m_loc.snapshot || !m_write) return 0;
    return errnoOf(uzfs_fs_sync(m_loc.fs));
}

int ZfsFile::zeroRange(uint64_t offset, uint64_t len) {
    if (!m_write || m_loc.virt || m_loc.snapshot) return EROFS;
    if (!m_stream.empty()) return smb::VfsFile::zeroRange(offset, len);
    return errnoOf(uzfs_fs_punch(m_loc.fs, m_loc.ino, offset, len));
}

int ZfsFile::readdir(uint64_t cookie, size_t max, std::vector<smb::VfsDirEntry>& out, bool& eof) {
    if (m_loc.virt) return m_vfs->readVirtual(m_loc, cookie, max, out, eof);
    out.clear();
    struct Ctx {
        std::vector<std::pair<std::string, std::pair<uint64_t, uint64_t>>> list;
        size_t want;
    } ctx{{}, max + 1};
    auto cb = [](void* c, const char* name, uint64_t ino, uint32_t, uint64_t ck) -> int {
        auto* x = static_cast<Ctx*>(c);
        x->list.push_back({name, {ino, ck}});
        return x->list.size() >= x->want ? 1 : 0;
    };
    int rc = uzfs_fs_readdir(m_loc.fs, m_loc.ino, cookie, cb, &ctx);
    if (rc != UZFS_OK) return errnoOf(rc);
    eof = ctx.list.size() <= max;
    for (size_t i = 0; i < ctx.list.size() && out.size() < max; ++i) {
        smb::VfsDirEntry e;
        e.name = ctx.list[i].first;
        e.cookie = ctx.list[i].second.second;
        Loc l = m_loc;
        l.ino = ctx.list[i].second.first;
        if (m_vfs->attrOf(l, e.attr)) continue;
        out.push_back(e);
    }
    return 0;
}

} // namespace

std::string fuidToSid(uzfs_fs_t* fs, uint64_t fuid, bool group) {
    const uint32_t index = uint32_t(fuid >> 32), rid = uint32_t(fuid);
    if (index == 0) return std::string(group ? "S-1-22-2-" : "S-1-22-1-") + std::to_string(rid);
    char dom[512] = {};
    if (uzfs_fs_fuid_domain(fs, index, dom, sizeof dom) != UZFS_OK) return std::string(group ? "S-1-22-2-" : "S-1-22-1-") + std::to_string(rid);
    return std::string(dom) + "-" + std::to_string(rid);
}

bool sidToFuid(uzfs_fs_t* fs, const std::string& sid, bool group, bool create, uint64_t& fuid) {
    (void)group;
    if (sid.rfind("S-1-", 0) != 0) return false;
    for (const char* unix : {"S-1-22-1-", "S-1-22-2-"})
        if (sid.rfind(unix, 0) == 0) {
            char* end = nullptr;
            const unsigned long long id = std::strtoull(sid.c_str() + std::strlen(unix), &end, 10);
            if (!end || *end || id > 0xFFFFFFFFull) return false;
            fuid = id;
            return true;
        }
    const auto dash = sid.rfind('-');
    if (dash == std::string::npos || dash < 4) return false;
    char* end = nullptr;
    const unsigned long long rid = std::strtoull(sid.c_str() + dash + 1, &end, 10);
    if (!end || *end || rid > 0xFFFFFFFFull) return false;
    uint32_t index = 0;
    if (uzfs_fs_fuid_index(fs, sid.substr(0, dash).c_str(), create ? 1 : 0, &index) != UZFS_OK) return false;
    fuid = (uint64_t(index) << 32) | rid;
    return true;
}

std::shared_ptr<smb::Vfs> makeZfsVfs(uzfs_pool_t* pool, const std::string& dataset, bool readOnly, SnapshotLister snapshots,
                                     std::function<void()> onClose, std::string& error) {
    auto v = std::make_shared<ZfsVfs>(pool, dataset, readOnly, std::move(snapshots), std::move(onClose));
    if (v->init(error) != 0) return nullptr;
    return v;
}

} // namespace userzfs::daemon
