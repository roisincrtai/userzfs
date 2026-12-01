// fs_api.cpp — the filesystem part of the C ABI (uzfs_fs_*): datasets of
// type filesystem through the file layer (zpl/zpl.h), on writable pools
// (dsl/writable_fs.cpp) and read-only imports.

#include "userzfs.h"

#include "../dmu/objset.h"
#include "../dsl/dsl_records.h"
#include "../dsl/pool_view.h"
#include "../dsl/writable_pool.h"
#include "../zpl/zpl.h"

#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>

int uzfsFail(int code, std::string detail);
void uzfsLog(int level, const char* subsystem, const std::string& msg);
userzfs::dsl::WritablePool* uzfsPoolWriter(uzfs_pool_t* p);
userzfs::dsl::PoolView* uzfsPoolView(uzfs_pool_t* p);
std::mutex* uzfsPoolMutex(uzfs_pool_t* p);

using namespace userzfs;
using zpl::Filesystem;

struct uzfs_fs {
    std::string name;
    bool readOnly = true;
    uint64_t root = 0;
    std::unique_ptr<dsl::WritableFilesystem> writable;   // writable pools
    // read-only imports
    std::mutex* poolMu = nullptr;
    std::unique_ptr<dmu::ObjectSet> os;
    std::unique_ptr<write::ObjectWriter> objects;
    std::unique_ptr<Filesystem> fs;

    Result<void> run(const std::function<Result<void>(Filesystem&)>& fn, bool modifies, uint64_t bytes = 0) {
        if (writable) return writable->run(fn, modifies, bytes);
        if (modifies) return makeError(UZFS_EROFS, "filesystem is read-only");
        std::lock_guard<std::mutex> lock(*poolMu);
        return fn(*fs);
    }
};

namespace {

int failWith(const Error& e) { return uzfsFail(e.code, e.message); }

int give(const std::string& s, char** out) {
    if (!out) return uzfsFail(UZFS_EINVAL, "out_json missing");
    *out = static_cast<char*>(std::malloc(s.size() + 1));
    if (!*out) return uzfsFail(UZFS_ENOMEM, "out of memory");
    std::memcpy(*out, s.c_str(), s.size() + 1);
    return UZFS_OK;
}

std::string jsonString(const std::string& s) {
    std::string o = "\"";
    for (unsigned char c : s) {
        if (c == '"' || c == '\\') { o += '\\'; o += char(c); }
        else if (c < 0x20) { char b[8]; std::snprintf(b, sizeof b, "\\u%04x", c); o += b; }
        else o += char(c);
    }
    return o + "\"";
}

zpl::NameMatch matchOf(int flags) {
    if (flags & UZFS_LOOKUP_CASE_INSENSITIVE) return zpl::NameMatch::CaseInsensitive;
    if (flags & UZFS_LOOKUP_EXACT_CASE) return zpl::NameMatch::ExactCase;
    return zpl::NameMatch::Ordinary;
}

zpl::Timespec ts(const uzfs_timespec_t& t) { return {t.sec, t.nsec}; }
uzfs_timespec_t cts(const zpl::Timespec& t) { return {t.sec, t.nsec}; }

zpl::Ace toAce(const uzfs_ace_t& a) {
    zpl::Ace z;
    z.type = a.type;
    z.flags = a.flags;
    z.mask = a.mask;
    z.who = a.who;
    return z;
}

// Runs `fn` and converts the result to a return code.
template <class F>
int op(uzfs_fs_t* fs, bool modifies, F fn, uint64_t bytes = 0) {
    if (!fs) return uzfsFail(UZFS_EINVAL, "filesystem handle missing");
    auto r = fs->run(fn, modifies, bytes);
    if (!r) return failWith(r.error());
    return UZFS_OK;
}

} // namespace

extern "C" {

int uzfs_fs_create(uzfs_pool_t* pool, const char* name, const char* const* props, size_t nprops, int parents) {
    if (!pool || !name) return uzfsFail(UZFS_EINVAL, "pool and name are required");
    auto* w = uzfsPoolWriter(pool);
    if (!w) return uzfsFail(UZFS_EROFS, "pool is imported read-only");
    dsl::WritablePool::FilesystemOptions o;
    o.parents = parents != 0;
    for (size_t i = 0; i < nprops; ++i) {
        if (!props || !props[i]) continue;
        std::string a = props[i];
        auto eq = a.find('=');
        if (eq == std::string::npos || eq == 0) return uzfsFail(UZFS_EINVAL, "'" + a + "' is not of the form property=value");
        o.props.emplace_back(a.substr(0, eq), a.substr(eq + 1));
    }
    auto r = w->createFilesystem(name, o);
    if (!r) return failWith(r.error());
    uzfsLog(UZFS_LOG_INFO, "pool", std::string("created filesystem ") + name);
    return UZFS_OK;
}

int uzfs_dataset_destroy(uzfs_pool_t* pool, const char* name) {
    if (!pool || !name) return uzfsFail(UZFS_EINVAL, "pool and name are required");
    auto* w = uzfsPoolWriter(pool);
    if (!w) return uzfsFail(UZFS_EROFS, "pool is imported read-only");
    auto r = w->destroyVolume(name);
    if (!r) return failWith(r.error());
    uzfsLog(UZFS_LOG_INFO, "pool", std::string("destroyed ") + name);
    return UZFS_OK;
}

int uzfs_fs_open(uzfs_pool_t* pool, const char* name, int readonly, uzfs_fs_t** out) {
    if (out) *out = nullptr;
    if (!pool || !name || !out) return uzfsFail(UZFS_EINVAL, "pool, name and out are required");
    auto h = std::make_unique<uzfs_fs>();
    h->name = name;
    if (auto* w = uzfsPoolWriter(pool)) {
        auto f = w->openFilesystem(name, readonly != 0);
        if (!f) return failWith(f.error());
        h->readOnly = (*f)->readOnly();
        h->writable = std::move(*f);
    } else {
        auto* v = uzfsPoolView(pool);
        if (!v) return uzfsFail(UZFS_ESTATE, "pool handle is not open");
        h->poolMu = uzfsPoolMutex(pool);
        std::lock_guard<std::mutex> lock(*h->poolMu);
        auto info = v->dataset(name);
        if (!info) return failWith(info.error());
        if (info->kind == dsl::DatasetKind::Volume || info->volumeSnapshot) return uzfsFail(UZFS_EINVAL, std::string(name) + " is not a filesystem");
        auto dn = v->mos().dnode(info->object);
        if (!dn) return failWith(dn.error());
        auto rec = dsl::DatasetRecord::decode(dn->info().bonus, dn->info().order);
        if (!rec) return failWith(rec.error());
        auto os = dmu::ObjectSet::open(v->blocks(), rec->rootBp);
        if (!os) return failWith(os.error());
        h->os = std::move(*os);
        h->objects = zpl::readOnlyObjects(*h->os);
        zpl::FsParams p;
        p.readOnly = true;
        p.poolVersion = v->version();
        auto fs = Filesystem::open(*h->objects, p);
        if (!fs) return failWith(fs.error());
        h->fs = std::move(*fs);
        h->readOnly = true;
    }
    auto r = h->run([&](Filesystem& f) -> Result<void> {
        h->root = f.root();
        return {};
    }, false);
    if (!r) return failWith(r.error());
    *out = h.release();
    return UZFS_OK;
}

void uzfs_fs_close(uzfs_fs_t* fs) { delete fs; }

uint64_t uzfs_fs_root(uzfs_fs_t* fs) { return fs ? fs->root : 0; }

int uzfs_fs_info(uzfs_fs_t* fs, char** out_json) {
    std::string j;
    int rc = op(fs, false, [&](Filesystem& f) -> Result<void> {
        const auto& p = f.params();
        j = "{\"name\":" + jsonString(fs->name) + ",\"version\":" + std::to_string(f.version()) +
            ",\"root\":" + std::to_string(f.root()) + ",\"casesensitivity\":" + std::to_string(f.casesensitivity()) +
            ",\"normalization\":" + std::to_string(f.normalization()) + ",\"utf8only\":" + std::to_string(f.utf8only()) +
            ",\"readonly\":" + std::string(fs->readOnly || p.readOnly ? "true" : "false") +
            ",\"xattr\":" + std::to_string(p.xattr) + ",\"recordsize\":" + std::to_string(p.recordsize) +
            ",\"dnodesize\":" + std::to_string(p.dnodeSize) + ",\"sa\":" + std::string(f.usesSa() ? "true" : "false") + "}";
        return {};
    });
    if (rc != UZFS_OK) return rc;
    return give(j, out_json);
}

int uzfs_fs_lookup(uzfs_fs_t* fs, uint64_t dir, const char* name, int flags, uint64_t* ino, char* stored, size_t cap) {
    if (!name || !ino) return uzfsFail(UZFS_EINVAL, "name and ino are required");
    return op(fs, false, [&](Filesystem& f) -> Result<void> {
        std::string s;
        auto r = f.lookup(dir, name, matchOf(flags), &s);
        if (!r) return r.error();
        *ino = *r;
        if (stored && cap) {
            const size_t n = std::min(cap - 1, s.size());
            std::memcpy(stored, s.data(), n);
            stored[n] = 0;
        }
        return {};
    });
}

int uzfs_fs_resolve(uzfs_fs_t* fs, const char* path, int flags, uint64_t* ino) {
    if (!path || !ino) return uzfsFail(UZFS_EINVAL, "path and ino are required");
    return op(fs, false, [&](Filesystem& f) -> Result<void> {
        uint64_t cur = f.root();
        std::string p = path;
        size_t pos = 0;
        while (pos <= p.size()) {
            size_t next = p.find('/', pos);
            if (next == std::string::npos) next = p.size();
            const std::string c = p.substr(pos, next - pos);
            if (!c.empty() && c != ".") {
                auto r = f.lookup(cur, c, matchOf(flags));
                if (!r) return r.error();
                cur = *r;
            }
            pos = next + 1;
        }
        *ino = cur;
        return {};
    });
}

int uzfs_fs_getattr(uzfs_fs_t* fs, uint64_t ino, uzfs_fs_attr_t* out) {
    if (!out || out->size < sizeof(uzfs_fs_attr_t)) return uzfsFail(UZFS_EINVAL, "uzfs_fs_attr_t.size too small");
    return op(fs, false, [&](Filesystem& f) -> Result<void> {
        auto a = f.getattr(ino);
        if (!a) return a.error();
        const uint32_t size = out->size;
        *out = uzfs_fs_attr_t{};
        out->size = size;
        out->ino = a->object;
        out->gen = a->gen;
        out->mode = a->mode;
        out->nlink = a->links;
        out->uid = a->uid;
        out->gid = a->gid;
        out->bytes = a->size;
        out->used = a->usedBytes;
        out->rdev = a->rdev;
        out->flags = a->flags;
        out->projid = a->projid;
        out->parent = a->parent;
        out->xattr_dir = a->xattrDir;
        out->blksize = a->blockSize;
        out->atime = cts(a->atime);
        out->mtime = cts(a->mtime);
        out->ctime = cts(a->ctime);
        out->crtime = cts(a->crtime);
        return {};
    });
}

int uzfs_fs_readdir(uzfs_fs_t* fs, uint64_t dir, uint64_t cookie, uzfs_fs_dirent_cb cb, void* ctx) {
    if (!cb) return uzfsFail(UZFS_EINVAL, "callback missing");
    // Entries are collected under the lock and handed out after it, so that
    // the callback may call back into the library.
    std::vector<zpl::DirEntry> list;
    int rc = op(fs, false, [&](Filesystem& f) {
        return f.readdir(dir, cookie, [&](const zpl::DirEntry& e) {
            list.push_back(e);
            return list.size() < 4096;
        });
    });
    if (rc != UZFS_OK) return rc;
    for (const auto& e : list)
        if (cb(ctx, e.name.c_str(), e.object, e.type, e.cookie)) break;
    return UZFS_OK;
}

int uzfs_fs_read(uzfs_fs_t* fs, uint64_t ino, uint64_t offset, void* buf, size_t len, size_t* got) {
    if (!buf && len) return uzfsFail(UZFS_EINVAL, "buffer missing");
    return op(fs, false, [&](Filesystem& f) -> Result<void> {
        auto n = f.read(ino, offset, std::span<uint8_t>(static_cast<uint8_t*>(buf), len));
        if (!n) return n.error();
        if (got) *got = *n;
        return {};
    });
}

int uzfs_fs_write(uzfs_fs_t* fs, uint64_t ino, uint64_t offset, const void* buf, size_t len, size_t* written) {
    if (!buf && len) return uzfsFail(UZFS_EINVAL, "buffer missing");
    return op(fs, true, [&](Filesystem& f) -> Result<void> {
        auto n = f.write(ino, offset, std::span<const uint8_t>(static_cast<const uint8_t*>(buf), len));
        if (!n) return n.error();
        if (written) *written = *n;
        return {};
    }, len);
}

int uzfs_fs_truncate(uzfs_fs_t* fs, uint64_t ino, uint64_t size) {
    return op(fs, true, [&](Filesystem& f) { return f.truncate(ino, size); });
}

int uzfs_fs_punch(uzfs_fs_t* fs, uint64_t ino, uint64_t offset, uint64_t len) {
    return op(fs, true, [&](Filesystem& f) { return f.punchHole(ino, offset, len); });
}

int uzfs_fs_readlink(uzfs_fs_t* fs, uint64_t ino, char* buf, size_t cap, size_t* len) {
    return op(fs, false, [&](Filesystem& f) -> Result<void> {
        auto t = f.readlink(ino);
        if (!t) return t.error();
        if (len) *len = t->size();
        if (buf && cap) {
            const size_t n = std::min(cap - 1, t->size());
            std::memcpy(buf, t->data(), n);
            buf[n] = 0;
        }
        return {};
    });
}

int uzfs_fs_create_node(uzfs_fs_t* fs, uint64_t dir, const char* name, const uzfs_fs_create_args_t* args, uint64_t* ino) {
    if (!name || !args || args->size < sizeof(uzfs_fs_create_args_t)) return uzfsFail(UZFS_EINVAL, "name and args are required");
    zpl::CreateArgs a;
    a.mode = args->mode;
    a.uid = args->uid;
    a.gid = args->gid;
    a.rdev = args->rdev;
    if (args->target) a.target = args->target;
    std::vector<zpl::Ace> aces;
    if (args->aces) {
        for (size_t i = 0; i < args->naces; ++i) aces.push_back(toAce(args->aces[i]));
        a.acl = &aces;
        a.aclWideFlags = args->acl_flags;
    }
    a.dosFlags = args->dos_flags;
    if (args->has_crtime) a.crtime = ts(args->crtime);
    return op(fs, true, [&](Filesystem& f) -> Result<void> {
        auto r = f.create(dir, name, a);
        if (!r) return r.error();
        if (ino) *ino = *r;
        return {};
    });
}

int uzfs_fs_unlink(uzfs_fs_t* fs, uint64_t dir, const char* name, int flags) {
    if (!name) return uzfsFail(UZFS_EINVAL, "name missing");
    return op(fs, true, [&](Filesystem& f) { return f.unlink(dir, name, matchOf(flags)); });
}

int uzfs_fs_rmdir(uzfs_fs_t* fs, uint64_t dir, const char* name, int flags) {
    if (!name) return uzfsFail(UZFS_EINVAL, "name missing");
    return op(fs, true, [&](Filesystem& f) { return f.rmdir(dir, name, matchOf(flags)); });
}

int uzfs_fs_rename(uzfs_fs_t* fs, uint64_t sdir, const char* sname, uint64_t tdir, const char* tname, int flags) {
    if (!sname || !tname) return uzfsFail(UZFS_EINVAL, "names missing");
    const unsigned rf = (flags & UZFS_RENAME_NOREPLACE) ? zpl::kRenameNoReplace : 0;
    const zpl::NameMatch m = matchOf(flags & ~UZFS_RENAME_NOREPLACE);
    return op(fs, true, [&](Filesystem& f) { return f.rename(sdir, sname, tdir, tname, rf, m); });
}

int uzfs_fs_link(uzfs_fs_t* fs, uint64_t dir, const char* name, uint64_t ino) {
    if (!name) return uzfsFail(UZFS_EINVAL, "name missing");
    return op(fs, true, [&](Filesystem& f) { return f.link(dir, name, ino); });
}

int uzfs_fs_setattr(uzfs_fs_t* fs, uint64_t ino, const uzfs_fs_setattr_t* set) {
    if (!set || set->size < sizeof(uzfs_fs_setattr_t)) return uzfsFail(UZFS_EINVAL, "uzfs_fs_setattr_t.size too small");
    zpl::SetAttr s;
    if (set->mask & UZFS_SET_MODE) s.mode = set->mode;
    if (set->mask & UZFS_SET_UID) s.uid = set->uid;
    if (set->mask & UZFS_SET_GID) s.gid = set->gid;
    if (set->mask & UZFS_SET_SIZE) s.size = set->bytes;
    if (set->mask & UZFS_SET_FLAGS) s.flags = set->flags;
    if (set->mask & UZFS_SET_PROJID) s.projid = set->projid;
    if (set->mask & UZFS_SET_ATIME) s.atime = ts(set->atime);
    if (set->mask & UZFS_SET_MTIME) s.mtime = ts(set->mtime);
    if (set->mask & UZFS_SET_CTIME) s.ctime = ts(set->ctime);
    if (set->mask & UZFS_SET_CRTIME) s.crtime = ts(set->crtime);
    return op(fs, true, [&](Filesystem& f) { return f.setattr(ino, s); });
}

int uzfs_fs_listxattr(uzfs_fs_t* fs, uint64_t ino, char** names, size_t* len) {
    if (!names) return uzfsFail(UZFS_EINVAL, "names missing");
    std::string all;
    int rc = op(fs, false, [&](Filesystem& f) -> Result<void> {
        auto l = f.listXattrs(ino);
        if (!l) return l.error();
        for (const auto& n : *l) {
            all += n;
            all.push_back('\0');
        }
        return {};
    });
    if (rc != UZFS_OK) return rc;
    *names = static_cast<char*>(std::malloc(all.size() + 1));
    if (!*names) return uzfsFail(UZFS_ENOMEM, "out of memory");
    std::memcpy(*names, all.data(), all.size());
    (*names)[all.size()] = 0;
    if (len) *len = all.size();
    return UZFS_OK;
}

int uzfs_fs_getxattr(uzfs_fs_t* fs, uint64_t ino, const char* name, void** value, size_t* len) {
    if (!name || !value) return uzfsFail(UZFS_EINVAL, "name and value are required");
    std::vector<uint8_t> v;
    int rc = op(fs, false, [&](Filesystem& f) -> Result<void> {
        auto r = f.getXattr(ino, name);
        if (!r) return r.error();
        v = std::move(*r);
        return {};
    });
    if (rc != UZFS_OK) return rc;
    *value = std::malloc(v.empty() ? 1 : v.size());
    if (!*value) return uzfsFail(UZFS_ENOMEM, "out of memory");
    if (!v.empty()) std::memcpy(*value, v.data(), v.size());
    if (len) *len = v.size();
    return UZFS_OK;
}

int uzfs_fs_setxattr(uzfs_fs_t* fs, uint64_t ino, const char* name, const void* value, size_t len, int flags) {
    if (!name || (!value && len)) return uzfsFail(UZFS_EINVAL, "name and value are required");
    return op(fs, true, [&](Filesystem& f) {
        return f.setXattr(ino, name, std::span<const uint8_t>(static_cast<const uint8_t*>(value), len), flags);
    }, len);
}

int uzfs_fs_removexattr(uzfs_fs_t* fs, uint64_t ino, const char* name) {
    if (!name) return uzfsFail(UZFS_EINVAL, "name missing");
    return op(fs, true, [&](Filesystem& f) { return f.removeXattr(ino, name); });
}

int uzfs_fs_getacl(uzfs_fs_t* fs, uint64_t ino, uzfs_ace_t* out, size_t cap, size_t* count, uint64_t* aclFlags) {
    return op(fs, false, [&](Filesystem& f) -> Result<void> {
        auto a = f.getAcl(ino);
        if (!a) return a.error();
        if (count) *count = a->aces.size();
        if (aclFlags) *aclFlags = a->flags;
        for (size_t i = 0; out && i < cap && i < a->aces.size(); ++i)
            out[i] = uzfs_ace_t{a->aces[i].type, a->aces[i].flags, a->aces[i].mask, a->aces[i].who};
        return {};
    });
}

int uzfs_fs_setacl(uzfs_fs_t* fs, uint64_t ino, const uzfs_ace_t* aces, size_t n, int64_t aclFlags) {
    if (!aces && n) return uzfsFail(UZFS_EINVAL, "entries missing");
    std::vector<zpl::Ace> v;
    for (size_t i = 0; i < n; ++i) v.push_back(toAce(aces[i]));
    std::optional<uint64_t> wide;
    if (aclFlags >= 0) wide = uint64_t(aclFlags);
    return op(fs, true, [&](Filesystem& f) { return f.setAcl(ino, v, wide); });
}

int uzfs_fs_fuid_domain(uzfs_fs_t* fs, uint32_t index, char* buf, size_t cap) {
    return op(fs, false, [&](Filesystem& f) -> Result<void> {
        auto d = f.fuidDomain(index);
        if (!d) return d.error();
        if (d->empty()) return makeError(UZFS_ENOENT, "no FUID domain " + std::to_string(index));
        if (buf && cap) {
            const size_t n = std::min(cap - 1, d->size());
            std::memcpy(buf, d->data(), n);
            buf[n] = 0;
        }
        return {};
    });
}

int uzfs_fs_fuid_index(uzfs_fs_t* fs, const char* domain, int create, uint32_t* index) {
    if (!domain || !index) return uzfsFail(UZFS_EINVAL, "domain and index are required");
    return op(fs, create != 0, [&](Filesystem& f) -> Result<void> {
        auto i = f.fuidIndex(domain, create != 0);
        if (!i) return i.error();
        *index = *i;
        return {};
    });
}

int uzfs_fs_sync(uzfs_fs_t* fs) {
    if (!fs) return uzfsFail(UZFS_EINVAL, "filesystem handle missing");
    if (!fs->writable) return UZFS_OK;
    auto r = fs->writable->commit();
    if (!r) return failWith(r.error());
    return UZFS_OK;
}

int uzfs_fs_statfs(uzfs_fs_t* fs, uint64_t* used, uint64_t* available, uint64_t* referenced) {
    if (!fs) return uzfsFail(UZFS_EINVAL, "filesystem handle missing");
    if (fs->writable) {
        auto s = fs->writable->space();
        if (!s) return failWith(s.error());
        if (used) *used = s->used;
        if (available) *available = s->available;
        if (referenced) *referenced = s->referenced;
        return UZFS_OK;
    }
    if (used) *used = 0;
    if (available) *available = 0;
    if (referenced) *referenced = 0;
    return UZFS_OK;
}

int uzfs_fs_check(uzfs_fs_t* fs, char** out_json) {
    std::string j;
    int rc = op(fs, false, [&](Filesystem& f) -> Result<void> {
        auto rep = f.check();
        if (!rep) return rep.error();
        j = "{\"objects\":" + std::to_string(rep->objects) + ",\"files\":" + std::to_string(rep->files) +
            ",\"dirs\":" + std::to_string(rep->dirs) + ",\"problems\":[";
        for (size_t i = 0; i < rep->problems.size(); ++i) j += (i ? "," : "") + jsonString(rep->problems[i]);
        j += "]}";
        return {};
    });
    if (rc != UZFS_OK) return rc;
    return give(j, out_json);
}

} // extern "C"
