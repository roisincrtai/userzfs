// memory_vfs.cpp — an in-memory filesystem implementing the Vfs interface
// (used by tests and by shares configured with dataset "mem:NAME").

#include "smbfs/vfs.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <map>
#include <mutex>

namespace userzfs::smb {

// --- defaults of VfsFile ---

int VfsFile::zeroRange(uint64_t offset, uint64_t len) {
    VfsAttr a;
    if (int e = getattr(a)) return e;
    if (offset >= a.size) return 0;
    uint64_t end = std::min(a.size, offset + len);
    std::vector<uint8_t> zero(std::min<uint64_t>(end - offset, 1 << 20), 0);
    while (offset < end) {
        size_t n = size_t(std::min<uint64_t>(zero.size(), end - offset)), w = 0;
        if (int e = write(offset, zero.data(), n, w)) return e;
        offset += n;
    }
    return 0;
}

int VfsFile::allocatedRanges(uint64_t offset, uint64_t len, std::vector<std::pair<uint64_t, uint64_t>>& out) {
    VfsAttr a;
    if (int e = getattr(a)) return e;
    out.clear();
    if (offset < a.size && len) out.push_back({offset, std::min(a.size, offset + len) - offset});
    return 0;
}

namespace {

uint64_t now() {
    auto t = std::chrono::system_clock::now().time_since_epoch();
    auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(t).count();
    return uint64_t((ns / 1000000000LL + 11644473600LL) * 10000000LL + (ns % 1000000000LL) / 100);
}

// Simple case folding: ASCII, Latin-1, Greek and Cyrillic basic letters.
std::string fold(const std::string& s) {
    std::string r;
    r.reserve(s.size());
    for (size_t i = 0; i < s.size();) {
        unsigned char c = static_cast<unsigned char>(s[i]);
        if (c < 0x80) {
            r.push_back(char(c >= 'a' && c <= 'z' ? c - 32 : c));
            ++i;
            continue;
        }
        // Decode a 2-byte sequence; longer sequences are copied unchanged.
        if ((c & 0xe0) == 0xc0 && i + 1 < s.size()) {
            uint32_t cp = ((c & 0x1f) << 6) | (static_cast<unsigned char>(s[i + 1]) & 0x3f);
            if ((cp >= 0xe0 && cp <= 0xfe && cp != 0xf7)) cp -= 0x20;                  // Latin-1
            else if (cp >= 0x3b1 && cp <= 0x3c9 && cp != 0x3c2) cp -= 0x20;           // Greek
            else if (cp >= 0x430 && cp <= 0x44f) cp -= 0x20;                          // Cyrillic
            else if (cp >= 0x450 && cp <= 0x45f) cp -= 0x50;
            else if (cp >= 0x100 && cp <= 0x17f && (cp & 1) && cp != 0x131 && cp != 0x138 && cp != 0x149)
                cp -= 1;                                                               // Latin Extended-A pairs
            r.push_back(char(0xc0 | (cp >> 6)));
            r.push_back(char(0x80 | (cp & 0x3f)));
            i += 2;
            continue;
        }
        r.push_back(char(c));
        ++i;
    }
    return r;
}

std::vector<std::string> split(const std::string& path) {
    std::vector<std::string> parts;
    size_t i = 0;
    while (i < path.size()) {
        size_t j = path.find('/', i);
        if (j == std::string::npos) j = path.size();
        if (j > i) parts.push_back(path.substr(i, j - i));
        i = j + 1;
    }
    return parts;
}

struct Data {
    std::string name;  // stream name as created
    std::vector<uint8_t> bytes;
};

struct Node;
struct Entry {
    std::string name;
    std::shared_ptr<Node> node;
    uint64_t seq = 0;
};

struct Node {
    uint64_t id = 0;
    bool dir = false;
    std::shared_ptr<Data> data = std::make_shared<Data>();
    std::map<std::string, std::shared_ptr<Data>> streams;  // folded name -> stream
    std::map<std::string, std::pair<std::string, std::vector<uint8_t>>> xattrs;
    uint64_t crtime = 0, atime = 0, mtime = 0, ctime = 0;
    uint32_t attributes = 0;
    uint32_t nlink = 0;
    bool hasSec = false;
    VfsSecurity sec;
    // directories
    std::map<std::string, Entry> children;  // folded name -> entry
    std::map<uint64_t, std::string> order;  // seq -> folded name
    uint64_t nextSeq = 1;
    bool removed = false;
};

class MemoryVfs;

class MemFile : public VfsFile {
public:
    MemFile(MemoryVfs* fs, std::shared_ptr<Node> node, std::shared_ptr<Data> stream, bool write)
        : m_fs(fs), m_node(std::move(node)), m_stream(std::move(stream)), m_write(write) {}
    int getattr(VfsAttr& out) override;
    int setattr(const VfsSetAttr& in) override;
    int read(uint64_t offset, void* buf, size_t len, size_t& got) override;
    int write(uint64_t offset, const void* buf, size_t len, size_t& written) override;
    int setSize(uint64_t size) override;
    int flush() override { return 0; }
    int zeroRange(uint64_t offset, uint64_t len) override;
    int readdir(uint64_t cookie, size_t max, std::vector<VfsDirEntry>& out, bool& eof) override;

private:
    Data& data() { return m_stream ? *m_stream : *m_node->data; }
    MemoryVfs* m_fs;
    std::shared_ptr<Node> m_node;
    std::shared_ptr<Data> m_stream;
    bool m_write;
};

class MemoryVfs : public Vfs {
public:
    MemoryVfs(std::string label, uint64_t capacity) : m_label(std::move(label)), m_capacity(capacity) {
        m_root = newNode(true);
        m_root->nlink = 1;
        m_created = now();
        uint32_t h = 2166136261u;
        for (char c : m_label) h = (h ^ uint8_t(c)) * 16777619u;
        m_serial = h;
    }

    std::mutex mutex;
    uint64_t used = 0;
    uint64_t capacity() const { return m_capacity; }

    void attrOf(const Node& n, const Data* stream, VfsAttr& a) const {
        a.fileId = n.id;
        a.directory = n.dir && !stream;
        a.size = stream ? stream->bytes.size() : (n.dir ? 0 : n.data->bytes.size());
        a.allocationSize = (a.size + 4095) / 4096 * 4096;
        a.creationTime = n.crtime;
        a.lastAccessTime = n.atime;
        a.lastWriteTime = n.mtime;
        a.changeTime = n.ctime;
        a.attributes = n.attributes | (n.dir ? vfsattr::kDirectory : 0);
        a.nlink = n.nlink;
        a.mode = n.dir ? 040755 : 0100644;
    }

    int volumeInfo(VfsVolumeInfo& out) override {
        std::lock_guard<std::mutex> l(mutex);
        out = {};
        out.label = m_label;
        out.fsName = "ZFS";
        out.serial = m_serial;
        out.creationTime = m_created;
        out.totalBytes = m_capacity;
        out.freeBytes = out.availableBytes = m_capacity > used ? m_capacity - used : 0;
        return 0;
    }
    bool readOnly() const override { return false; }

    int getattr(const std::string& path, VfsAttr& out) override {
        std::lock_guard<std::mutex> l(mutex);
        std::shared_ptr<Node> n;
        if (int e = resolve(path, n)) return e;
        attrOf(*n, nullptr, out);
        return 0;
    }

    int storedName(const std::string& path, std::string& name) override {
        std::lock_guard<std::mutex> l(mutex);
        std::shared_ptr<Node> parent;
        std::string base;
        if (path.empty()) {
            name.clear();
            return 0;
        }
        if (int e = resolveParent(path, parent, base)) return e;
        auto it = parent->children.find(fold(base));
        if (it == parent->children.end()) return ENOENT;
        name = it->second.name;
        return 0;
    }

    int open(const std::string& path, const std::string& stream, bool write, std::shared_ptr<VfsFile>& out) override {
        std::lock_guard<std::mutex> l(mutex);
        std::shared_ptr<Node> n;
        if (int e = resolve(path, n)) return e;
        std::shared_ptr<Data> s;
        if (!stream.empty()) {
            auto it = n->streams.find(fold(stream));
            if (it == n->streams.end()) return ENOENT;
            s = it->second;
        }
        out = std::make_shared<MemFile>(this, n, s, write);
        return 0;
    }

    int create(const std::string& path, const std::string& stream, const VfsCreateArgs& args,
               std::shared_ptr<VfsFile>& out) override {
        std::lock_guard<std::mutex> l(mutex);
        if (!stream.empty()) {
            std::shared_ptr<Node> n;
            if (int e = resolve(path, n)) return e;
            std::string k = fold(stream);
            if (n->streams.count(k)) return EEXIST;
            auto s = std::make_shared<Data>();
            s->name = stream;
            n->streams[k] = s;
            n->ctime = now();
            out = std::make_shared<MemFile>(this, n, s, true);
            return 0;
        }
        std::shared_ptr<Node> parent;
        std::string name;
        if (int e = resolveParent(path, parent, name)) return e;
        if (name.size() > 255) return ENAMETOOLONG;
        std::string k = fold(name);
        if (parent->children.count(k)) return EEXIST;
        auto n = newNode(args.directory);
        n->attributes = args.attributes & ~vfsattr::kDirectory;
        if (!args.directory) n->attributes |= vfsattr::kArchive;
        if (args.security) {
            n->sec = *args.security;
            n->hasSec = true;
        }
        addEntry(*parent, name, n);
        out = std::make_shared<MemFile>(this, n, nullptr, true);
        return 0;
    }

    int unlink(const std::string& path) override {
        std::lock_guard<std::mutex> l(mutex);
        std::shared_ptr<Node> parent;
        std::string name;
        if (int e = resolveParent(path, parent, name)) return e;
        auto it = parent->children.find(fold(name));
        if (it == parent->children.end()) return ENOENT;
        if (it->second.node->dir) return EISDIR;
        removeEntry(*parent, it);
        return 0;
    }

    int rmdir(const std::string& path) override {
        std::lock_guard<std::mutex> l(mutex);
        std::shared_ptr<Node> parent;
        std::string name;
        if (path.empty()) return EBUSY;
        if (int e = resolveParent(path, parent, name)) return e;
        auto it = parent->children.find(fold(name));
        if (it == parent->children.end()) return ENOENT;
        if (!it->second.node->dir) return ENOTDIR;
        if (!it->second.node->children.empty()) return ENOTEMPTY;
        removeEntry(*parent, it);
        return 0;
    }

    int rename(const std::string& from, const std::string& to, bool replace) override {
        std::lock_guard<std::mutex> l(mutex);
        std::shared_ptr<Node> sp, tp;
        std::string sname, tname;
        if (from.empty() || to.empty()) return EBUSY;
        if (int e = resolveParent(from, sp, sname)) return e;
        auto sit = sp->children.find(fold(sname));
        if (sit == sp->children.end()) return ENOENT;
        if (int e = resolveParent(to, tp, tname)) return e;
        if (tname.size() > 255) return ENAMETOOLONG;
        std::shared_ptr<Node> moving = sit->second.node;
        // A directory cannot move below itself.
        if (moving->dir) {
            std::string f = fold(from) + "/", t = fold(to) + "/";
            if (t.compare(0, f.size(), f) == 0) return EINVAL;
        }
        std::string tk = fold(tname);
        auto tit = tp->children.find(tk);
        if (tit != tp->children.end()) {
            if (tit->second.node == moving) {
                // Same object: a case-only rename, or a link to the same file.
                if (sp == tp && fold(sname) == tk) {
                    tit->second.name = tname;
                    moving->ctime = now();
                    return 0;
                }
                removeEntry(*sp, sit);
                return 0;
            }
            if (!replace) return EEXIST;
            if (tit->second.node->dir && (!moving->dir || !tit->second.node->children.empty())) return EACCES;
            removeEntry(*tp, tit);
        }
        sit = sp->children.find(fold(sname));
        Entry e = sit->second;
        sp->order.erase(e.seq);
        sp->children.erase(sit);
        uint64_t t = now();
        sp->mtime = sp->ctime = t;
        e.name = tname;
        e.seq = tp->nextSeq++;
        tp->children[tk] = e;
        tp->order[e.seq] = tk;
        tp->mtime = tp->ctime = t;
        e.node->ctime = t;
        return 0;
    }

    int link(const std::string& existing, const std::string& newPath) override {
        std::lock_guard<std::mutex> l(mutex);
        std::shared_ptr<Node> n, parent;
        std::string name;
        if (int e = resolve(existing, n)) return e;
        if (n->dir) return EPERM;
        if (int e = resolveParent(newPath, parent, name)) return e;
        if (parent->children.count(fold(name))) return EEXIST;
        addEntry(*parent, name, n);
        return 0;
    }

    int listStreams(const std::string& path, std::vector<VfsStreamInfo>& out) override {
        std::lock_guard<std::mutex> l(mutex);
        std::shared_ptr<Node> n;
        if (int e = resolve(path, n)) return e;
        out.clear();
        for (auto& [k, s] : n->streams)
            out.push_back({s->name, s->bytes.size(), (s->bytes.size() + 4095) / 4096 * 4096});
        return 0;
    }

    int removeStream(const std::string& path, const std::string& stream) override {
        std::lock_guard<std::mutex> l(mutex);
        std::shared_ptr<Node> n;
        if (int e = resolve(path, n)) return e;
        auto it = n->streams.find(fold(stream));
        if (it == n->streams.end()) return ENOENT;
        used -= std::min<uint64_t>(used, it->second->bytes.size());
        n->streams.erase(it);
        n->ctime = now();
        return 0;
    }

    int renameStream(const std::string& path, const std::string& from, const std::string& to, bool replace) override {
        std::lock_guard<std::mutex> l(mutex);
        std::shared_ptr<Node> n;
        if (int e = resolve(path, n)) return e;
        auto it = n->streams.find(fold(from));
        if (it == n->streams.end()) return ENOENT;
        std::string tk = fold(to);
        if (tk == it->first) {
            it->second->name = to;
            return 0;
        }
        auto t = n->streams.find(tk);
        if (t != n->streams.end()) {
            if (!replace) return EEXIST;
            used -= std::min<uint64_t>(used, t->second->bytes.size());
            n->streams.erase(t);
        }
        auto s = n->streams[fold(from)];
        n->streams.erase(fold(from));
        s->name = to;
        n->streams[tk] = s;
        n->ctime = now();
        return 0;
    }

    int listXattrs(const std::string& path, std::vector<std::string>& names) override {
        std::lock_guard<std::mutex> l(mutex);
        std::shared_ptr<Node> n;
        if (int e = resolve(path, n)) return e;
        names.clear();
        for (auto& [k, v] : n->xattrs) names.push_back(v.first);
        return 0;
    }

    int getXattr(const std::string& path, const std::string& name, std::vector<uint8_t>& value) override {
        std::lock_guard<std::mutex> l(mutex);
        std::shared_ptr<Node> n;
        if (int e = resolve(path, n)) return e;
        auto it = n->xattrs.find(fold(name));
        if (it == n->xattrs.end()) return ENOENT;
        value = it->second.second;
        return 0;
    }

    int setXattr(const std::string& path, const std::string& name, const std::vector<uint8_t>& value) override {
        std::lock_guard<std::mutex> l(mutex);
        std::shared_ptr<Node> n;
        if (int e = resolve(path, n)) return e;
        if (value.size() > 65536) return ENOSPC;
        n->xattrs[fold(name)] = {name, value};
        n->ctime = now();
        return 0;
    }

    int removeXattr(const std::string& path, const std::string& name) override {
        std::lock_guard<std::mutex> l(mutex);
        std::shared_ptr<Node> n;
        if (int e = resolve(path, n)) return e;
        if (!n->xattrs.erase(fold(name))) return ENOENT;
        n->ctime = now();
        return 0;
    }

    int getSecurity(const std::string& path, VfsSecurity& out) override {
        std::lock_guard<std::mutex> l(mutex);
        std::shared_ptr<Node> n;
        if (int e = resolve(path, n)) return e;
        if (n->hasSec) {
            out = n->sec;
        } else {
            out = {};
            out.owner = "S-1-5-32-544";
            out.group = "S-1-5-32-545";
            out.hasDacl = true;
            uint8_t inherit = n->dir ? 0x03 : 0x00;
            out.dacl.push_back({0, inherit, 0x001f01ff, "S-1-1-0"});
        }
        return 0;
    }

    int setSecurity(const std::string& path, const VfsSecurity& in, uint32_t which) override {
        VfsSecurity cur;
        if (int e = getSecurity(path, cur)) return e;
        std::lock_guard<std::mutex> l(mutex);
        std::shared_ptr<Node> n;
        if (int e = resolve(path, n)) return e;
        if (which & vfssec::kOwner) cur.owner = in.owner;
        if (which & vfssec::kGroup) cur.group = in.group;
        if (which & vfssec::kDacl) {
            cur.hasDacl = in.hasDacl;
            cur.dacl = in.dacl;
        }
        if (which & vfssec::kSacl) {
            cur.hasSacl = in.hasSacl;
            cur.sacl = in.sacl;
        }
        n->sec = cur;
        n->hasSec = true;
        n->ctime = now();
        return 0;
    }

private:
    std::shared_ptr<Node> newNode(bool dir) {
        auto n = std::make_shared<Node>();
        n->id = m_nextId++;
        n->dir = dir;
        n->crtime = n->atime = n->mtime = n->ctime = now();
        return n;
    }

    void addEntry(Node& parent, const std::string& name, const std::shared_ptr<Node>& n) {
        Entry e;
        e.name = name;
        e.node = n;
        e.seq = parent.nextSeq++;
        std::string k = fold(name);
        parent.children[k] = e;
        parent.order[e.seq] = k;
        ++n->nlink;
        uint64_t t = now();
        parent.mtime = parent.ctime = t;
        n->ctime = t;
    }

    void removeEntry(Node& parent, std::map<std::string, Entry>::iterator it) {
        std::shared_ptr<Node> n = it->second.node;
        parent.order.erase(it->second.seq);
        parent.children.erase(it);
        uint64_t t = now();
        parent.mtime = parent.ctime = t;
        if (n->nlink) --n->nlink;
        n->ctime = t;
        if (n->nlink == 0) {
            n->removed = true;
            uint64_t bytes = n->data->bytes.size();
            for (auto& [k, s] : n->streams) bytes += s->bytes.size();
            used -= std::min(used, bytes);
        }
    }

    int resolve(const std::string& path, std::shared_ptr<Node>& out) {
        std::shared_ptr<Node> cur = m_root;
        for (const std::string& part : split(path)) {
            if (!cur->dir) return ENOTDIR;
            auto it = cur->children.find(fold(part));
            if (it == cur->children.end()) return ENOENT;
            cur = it->second.node;
        }
        out = cur;
        return 0;
    }

    int resolveParent(const std::string& path, std::shared_ptr<Node>& parent, std::string& name) {
        std::vector<std::string> parts = split(path);
        if (parts.empty()) return EINVAL;
        name = parts.back();
        std::shared_ptr<Node> cur = m_root;
        for (size_t i = 0; i + 1 < parts.size(); ++i) {
            if (!cur->dir) return ENOTDIR;
            auto it = cur->children.find(fold(parts[i]));
            if (it == cur->children.end()) return ENOENT;
            cur = it->second.node;
        }
        if (!cur->dir) return ENOTDIR;
        parent = cur;
        return 0;
    }

    std::string m_label;
    uint64_t m_capacity;
    uint64_t m_nextId = 2;  // the root's id is 2, like most POSIX filesystems
    std::shared_ptr<Node> m_root;
    uint64_t m_created = 0;
    uint32_t m_serial = 0;
};

int MemFile::getattr(VfsAttr& out) {
    std::lock_guard<std::mutex> l(m_fs->mutex);
    m_fs->attrOf(*m_node, m_stream.get(), out);
    return 0;
}

int MemFile::setattr(const VfsSetAttr& in) {
    std::lock_guard<std::mutex> l(m_fs->mutex);
    Node& n = *m_node;
    if (in.creationTime && *in.creationTime) n.crtime = *in.creationTime;
    if (in.lastAccessTime && *in.lastAccessTime) n.atime = *in.lastAccessTime;
    if (in.lastWriteTime && *in.lastWriteTime) n.mtime = *in.lastWriteTime;
    if (in.changeTime && *in.changeTime) n.ctime = *in.changeTime;
    if (in.attributes) n.attributes = *in.attributes & (vfsattr::kSettable | vfsattr::kSparse);
    return 0;
}

int MemFile::read(uint64_t offset, void* buf, size_t len, size_t& got) {
    std::lock_guard<std::mutex> l(m_fs->mutex);
    got = 0;
    if (m_node->dir && !m_stream) return EISDIR;
    const auto& b = data().bytes;
    if (offset >= b.size()) return 0;
    got = size_t(std::min<uint64_t>(len, b.size() - offset));
    std::memcpy(buf, b.data() + offset, got);
    return 0;
}

int MemFile::write(uint64_t offset, const void* buf, size_t len, size_t& written) {
    std::lock_guard<std::mutex> l(m_fs->mutex);
    written = 0;
    if (!m_write) return EBADF;
    if (m_node->dir && !m_stream) return EISDIR;
    auto& b = data().bytes;
    if (offset + len < offset || offset + len > (1ULL << 40)) return EFBIG;
    if (offset + len > b.size()) {
        uint64_t grow = offset + len - b.size();
        if (m_fs->used + grow > m_fs->capacity()) return ENOSPC;
        m_fs->used += grow;
        b.resize(size_t(offset + len));
    }
    std::memcpy(b.data() + offset, buf, len);
    written = len;
    uint64_t t = now();
    m_node->mtime = m_node->ctime = t;
    if (!m_stream) m_node->attributes |= vfsattr::kArchive;
    return 0;
}

int MemFile::setSize(uint64_t size) {
    std::lock_guard<std::mutex> l(m_fs->mutex);
    if (!m_write) return EBADF;
    if (m_node->dir && !m_stream) return EISDIR;
    auto& b = data().bytes;
    if (size > (1ULL << 40)) return EFBIG;
    if (size > b.size()) {
        if (m_fs->used + (size - b.size()) > m_fs->capacity()) return ENOSPC;
        m_fs->used += size - b.size();
    } else {
        m_fs->used -= std::min<uint64_t>(m_fs->used, b.size() - size);
    }
    b.resize(size_t(size));
    uint64_t t = now();
    m_node->mtime = m_node->ctime = t;
    return 0;
}

int MemFile::zeroRange(uint64_t offset, uint64_t len) {
    std::lock_guard<std::mutex> l(m_fs->mutex);
    auto& b = data().bytes;
    if (offset >= b.size()) return 0;
    uint64_t end = std::min<uint64_t>(b.size(), offset + len);
    std::memset(b.data() + offset, 0, size_t(end - offset));
    m_node->mtime = m_node->ctime = now();
    return 0;
}

int MemFile::readdir(uint64_t cookie, size_t max, std::vector<VfsDirEntry>& out, bool& eof) {
    std::lock_guard<std::mutex> l(m_fs->mutex);
    out.clear();
    eof = false;
    if (!m_node->dir || m_stream) return ENOTDIR;
    auto it = m_node->order.upper_bound(cookie);
    for (; it != m_node->order.end() && out.size() < max; ++it) {
        auto c = m_node->children.find(it->second);
        if (c == m_node->children.end()) continue;
        VfsDirEntry e;
        e.name = c->second.name;
        e.cookie = it->first;
        m_fs->attrOf(*c->second.node, nullptr, e.attr);
        out.push_back(std::move(e));
    }
    eof = it == m_node->order.end();
    return 0;
}

} // namespace

std::shared_ptr<Vfs> makeMemoryVfs(const std::string& label, uint64_t capacity) {
    return std::make_shared<MemoryVfs>(label, capacity);
}

} // namespace userzfs::smb
