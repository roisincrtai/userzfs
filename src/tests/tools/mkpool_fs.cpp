// mkpool_fs.cpp — the filesystem modes of mkpool (milestone M7 interop):
//
//   mkpool --fs NAME DIR SIZE
//     creates a pool on DIR/d0.img with filesystems written by libuserzfs
//     (files of many sizes, holes, deep and large directories, long and
//     non-ASCII names, symbolic links short and spilled, hard links, FIFOs,
//     xattrs in SA and directory form, modes, owners, times, renames,
//     deletes, truncations, a snapshot, a destroyed filesystem, large
//     dnodes, a case-insensitive filesystem), exports, re-imports and
//     changes more, exports, and prints the manifest (fs-manifest.py format).
//
//   mkpool --fs-manifest NAME DIR
//     imports the pool read-only and prints the manifest; every filesystem
//     is also checked (zpl invariants) and problems go to stderr (exit 2).
//
//   mkpool --fs-reopen NAME DIR
//     imports read-write, changes every filesystem again, exports, prints
//     the manifest.
//
// Manifest line (sorted): DATASET:/PATH TYPE PERM UID GID NLINK SIZE MTIME CONTENT XATTRS
// (tab separated; CONTENT = sha256 of a file, the target of a link, else -;
// XATTRS = name=sha256 of each user xattr, sorted, comma separated, or -).

#include "codec/sha2.h"
#include "dmu/objset.h"
#include "dsl/dsl_records.h"
#include "dsl/pool_view.h"
#include "dsl/writable_pool.h"
#include "platform/device.h"
#include "pool/pool_reader.h"
#include "zpl/zpl.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <optional>
#include <random>
#include <set>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

using namespace userzfs;
using zpl::Filesystem;

namespace {

[[noreturn]] void die(const std::string& m) {
    std::fprintf(stderr, "mkpool: %s\n", m.c_str());
    std::exit(1);
}

std::string hexOf(const uint8_t* d, size_t n) {
    static const char* x = "0123456789abcdef";
    std::string s;
    for (size_t i = 0; i < n; ++i) {
        s += x[d[i] >> 4];
        s += x[d[i] & 15];
    }
    return s;
}
std::string sha(const std::vector<uint8_t>& v) {
    codec::Sha256 h;
    h.update(v.data(), v.size());
    uint8_t out[32];
    h.finish(out);
    return hexOf(out, 32);
}

std::vector<uint8_t> pattern(size_t n, uint32_t seed) {
    std::mt19937 rng(seed);
    std::vector<uint8_t> v(n);
    for (auto& b : v) b = uint8_t(rng());
    return v;
}

template <class T>
T must(Result<T> r, const std::string& what) {
    if (!r) die(what + ": " + r.error().message);
    return std::move(*r);
}
void must(Result<void> r, const std::string& what) {
    if (!r) die(what + ": " + r.error().message);
}

// --- manifest ------------------------------------------------------------------

Result<void> manifest(Filesystem& fs, const std::string& prefix, std::vector<std::string>& out) {
    std::function<Result<void>(uint64_t, const std::string&)> walk = [&](uint64_t dir, const std::string& path) -> Result<void> {
        std::vector<zpl::DirEntry> ents;
        if (auto r = fs.readdir(dir, 0, [&](const zpl::DirEntry& e) {
                ents.push_back(e);
                return true;
            });
            !r)
            return r;
        for (const auto& e : ents) {
            const std::string p = path + "/" + e.name;
            auto a = fs.getattr(e.object);
            if (!a) return a.error();
            char type = '?';
            switch (a->mode & zpl::kIfMt) {
            case zpl::kIfReg: type = 'f'; break;
            case zpl::kIfDir: type = 'd'; break;
            case zpl::kIfLnk: type = 'l'; break;
            case zpl::kIfChr: type = 'c'; break;
            case zpl::kIfBlk: type = 'b'; break;
            case zpl::kIfIfo: type = 'p'; break;
            case zpl::kIfSock: type = 's'; break;
            }
            std::string content = "-";
            if (type == 'f') {
                std::vector<uint8_t> data(a->size);
                auto n = fs.read(e.object, 0, data);
                if (!n) return n.error();
                content = sha(data);
            } else if (type == 'l') {
                auto t = fs.readlink(e.object);
                if (!t) return t.error();
                content = *t;
            }
            std::string xs = "-";
            auto names = fs.listXattrs(e.object);
            if (!names) return names.error();
            std::vector<std::string> parts;
            for (std::string n : *names) {
                // Only user-level names (bare or "user."), as fs-manifest.py lists them.
                if (n.rfind("system.", 0) == 0 || n.rfind("security.", 0) == 0 || n.rfind("trusted.", 0) == 0 ||
                    n.rfind("freebsd:", 0) == 0)
                    continue;
                auto v = fs.getXattr(e.object, n);
                if (!v) return v.error();
                if (n.rfind("user.", 0) == 0) n = n.substr(5);
                parts.push_back(n + "=" + sha(*v));
            }
            std::sort(parts.begin(), parts.end());
            if (!parts.empty()) {
                xs.clear();
                for (size_t i = 0; i < parts.size(); ++i) xs += (i ? "," : "") + parts[i];
            }
            char perm[16];
            std::snprintf(perm, sizeof perm, "%04o", unsigned(a->mode & 07777));
            const std::string size = type == 'f' || type == 'l' || type == 'd' ? std::to_string(a->size) : "0";
            out.push_back(prefix + ":" + p + "\t" + type + "\t" + perm + "\t" + std::to_string(a->uid) + "\t" + std::to_string(a->gid) +
                          "\t" + std::to_string(a->links) + "\t" + size + "\t" + std::to_string(a->mtime.sec) + "\t" + content + "\t" + xs);
            if (type == 'd')
                if (auto r = walk(e.object, p); !r) return r;
        }
        return {};
    };
    return walk(fs.root(), "");
}

std::vector<std::string> files(const std::string& dir) {
    std::vector<std::string> f;
    for (int i = 0; i < 16; ++i) {
        std::string p = dir + "/d" + std::to_string(i) + ".img";
        if (::access(p.c_str(), R_OK) == 0) f.push_back(p);
    }
    if (f.empty()) die("no d*.img in " + dir);
    return f;
}

const pool::PoolCandidate& candidate(const std::vector<pool::PoolCandidate>& pools, const std::string& name) {
    for (const auto& c : pools)
        if (c.name == name) return c;
    die("pool " + name + " not found");
}

int printManifestRo(const std::string& name, const std::string& dir) {
    auto pools = pool::findPools(pool::readLabels(files(dir)));
    auto reader = must(pool::PoolReader::open(candidate(pools, name)), "open");
    auto view = must(dsl::PoolView::open(std::move(reader)), "view");
    auto all = must(view->datasets(), "datasets");
    std::vector<std::string> lines;
    int problems = 0;
    for (const auto& d : all) {
        if (d.kind == dsl::DatasetKind::Volume || d.volumeSnapshot) continue;
        auto dn = must(view->mos().dnode(d.object), "dataset " + d.name);
        auto rec = must(dsl::DatasetRecord::decode(dn.info().bonus, dn.info().order), "dataset record");
        if (rec.rootBp.isHole()) continue;
        auto os = must(dmu::ObjectSet::open(view->blocks(), rec.rootBp), "objset " + d.name);
        auto objs = zpl::readOnlyObjects(*os);
        zpl::FsParams p;
        p.readOnly = true;
        p.poolVersion = view->version();
        auto fs = Filesystem::open(*objs, p);
        if (!fs) {
            std::fprintf(stderr, "%s: %s\n", d.name.c_str(), fs.error().message.c_str());
            ++problems;
            continue;
        }
        must(manifest(**fs, d.name, lines), "manifest " + d.name);
        auto rep = (*fs)->check();
        if (!rep) {
            std::fprintf(stderr, "%s: check: %s\n", d.name.c_str(), rep.error().message.c_str());
            ++problems;
        } else {
            for (const auto& pr : rep->problems) {
                std::fprintf(stderr, "%s: %s\n", d.name.c_str(), pr.c_str());
                ++problems;
            }
        }
    }
    std::sort(lines.begin(), lines.end());
    for (const auto& l : lines) std::printf("%s\n", l.c_str());
    return problems ? 2 : 0;
}

// --- scenario helpers ------------------------------------------------------------

struct Fs {
    dsl::WritablePool* pool;
    std::unique_ptr<dsl::WritableFilesystem> h;
    std::string name;

    template <class F>
    auto call(F f, bool modifies = true) -> decltype(f(std::declval<Filesystem&>())) {
        using R = decltype(f(std::declval<Filesystem&>()));
        std::optional<R> out;
        must(h->run(
                 [&](Filesystem& fs) -> Result<void> {
                     out.emplace(f(fs));
                     return {};
                 },
                 modifies),
             name);
        return std::move(*out);
    }
    uint64_t root() {
        return must(call([](Filesystem& fs) -> Result<uint64_t> { return fs.root(); }, false), "root");
    }
    uint64_t path(const std::string& p) {
        uint64_t cur = root();
        size_t pos = 0;
        while (pos < p.size()) {
            size_t next = p.find('/', pos);
            if (next == std::string::npos) next = p.size();
            const std::string c = p.substr(pos, next - pos);
            if (!c.empty()) cur = must(call([&](Filesystem& fs) { return fs.lookup(cur, c); }), "lookup " + p);
            pos = next + 1;
        }
        return cur;
    }
    uint64_t mk(const std::string& dirPath, const std::string& n, uint64_t mode, const std::string& target = {}) {
        const uint64_t d = path(dirPath);
        return must(call([&](Filesystem& fs) {
                        zpl::CreateArgs a;
                        a.mode = mode;
                        a.target = target;
                        return fs.create(d, n, a);
                    }),
                    "create " + dirPath + "/" + n);
    }
    void write(uint64_t obj, uint64_t off, const std::vector<uint8_t>& data) {
        // In pieces of at most 1 MiB, as a file server would.
        for (size_t done = 0; done < data.size();) {
            const size_t n = std::min<size_t>(1 << 20, data.size() - done);
            std::vector<uint8_t> part(data.begin() + done, data.begin() + done + n);
            must(call([&](Filesystem& fs) { return fs.write(obj, off + done, part); }), "write");
            done += n;
        }
    }
    void setattr(uint64_t obj, const zpl::SetAttr& s) {
        must(call([&](Filesystem& fs) { return fs.setattr(obj, s); }), "setattr");
    }
    void xattr(uint64_t obj, const std::string& n, const std::vector<uint8_t>& v) {
        must(call([&](Filesystem& fs) { return fs.setXattr(obj, n, v); }), "setxattr " + n);
    }
};

Fs openFs(dsl::WritablePool& p, const std::string& name) {
    Fs f{&p, must(p.openFilesystem(name, false), "open " + name), name};
    return f;
}

void populate(Fs& f, uint32_t seed, bool rich) {
    const uint64_t t = f.mk("", "hello.txt", zpl::kIfReg | 0644);
    const std::string hello = "hello, userzfs\n";
    f.write(t, 0, std::vector<uint8_t>(hello.begin(), hello.end()));
    f.mk("", "empty", zpl::kIfReg | 0600);
    f.write(f.mk("", "odd-1500", zpl::kIfReg | 0644), 0, pattern(1500, seed + 1));
    f.write(f.mk("", "prng-200k", zpl::kIfReg | 0644), 0, pattern(200000, seed + 2));
    const uint64_t sp = f.mk("", "sparse", zpl::kIfReg | 0644);
    f.write(sp, 0, pattern(4096, seed + 3));
    f.write(sp, 3 << 20, pattern(70000, seed + 4));
    f.mk("", "a", zpl::kIfDir | 0755);
    f.mk("a", "b", zpl::kIfDir | 0750);
    f.mk("a/b", "c", zpl::kIfDir | 0700);
    f.mk("a/b/c", "d", zpl::kIfDir | 0755);
    f.write(f.mk("a/b/c/d", "deep.bin", zpl::kIfReg | 0640), 0, pattern(12345, seed + 5));
    f.mk("", "many", zpl::kIfDir | 0755);
    for (int i = 0; i < (rich ? 400 : 60); ++i) {
        const uint64_t o = f.mk("many", "entry-number-" + std::to_string(i), zpl::kIfReg | 0644);
        if (i % 3 == 0) f.write(o, 0, pattern(size_t(i * 13 % 5000 + 1), seed + 100 + uint32_t(i)));
    }
    f.mk("", std::string(200, 'n') + ".long", zpl::kIfReg | 0644);
    if (f.call([](Filesystem& fs) -> Result<uint64_t> { return fs.dirflags(); }).value() == 0)
        f.write(f.mk("", "unicode-\xc3\xa9t\xc3\xa9-\xe6\x97\xa5\xe6\x9c\xac", zpl::kIfReg | 0644), 0, pattern(99, seed + 6));
    f.mk("", "link-short", zpl::kIfLnk | 0777, "hello.txt");
    f.mk("", "link-long", zpl::kIfLnk | 0777, "a/" + std::string(380, 'L'));
    const uint64_t hl = f.mk("", "hard1", zpl::kIfReg | 0644);
    f.write(hl, 0, pattern(3000, seed + 7));
    const uint64_t da = f.path("a"), dab = f.path("a/b");
    must(f.call([&](Filesystem& fs) { return fs.link(da, "hard2", hl); }), "link");
    must(f.call([&](Filesystem& fs) { return fs.link(dab, "hard3", hl); }), "link");
    f.mk("", "fifo", zpl::kIfIfo | 0644);
    // Xattrs: SA, spilled SA, directory form.
    const uint64_t xf = f.mk("", "xattrs", zpl::kIfReg | 0644);
    f.write(xf, 0, pattern(100, seed + 8));
    f.xattr(xf, "small", pattern(40, seed + 9));
    f.xattr(xf, "medium", pattern(2000, seed + 10));
    f.xattr(xf, "big", pattern(50000, seed + 11));
    f.xattr(f.path("a"), "on-a-dir", pattern(10, seed + 12));
    // Modes, owners, times.
    const uint64_t m1 = f.mk("", "mode-0604", zpl::kIfReg | 0644);
    zpl::SetAttr s;
    s.mode = 0604;
    f.setattr(m1, s);
    const uint64_t m2 = f.mk("", "setuid", zpl::kIfReg | 0755);
    s.mode = 04755;
    f.setattr(m2, s);
    const uint64_t m3 = f.mk("", "sticky", zpl::kIfDir | 0777);
    s.mode = 01777;
    f.setattr(m3, s);
    zpl::SetAttr own;
    own.uid = 1000;
    own.gid = 1000;
    f.setattr(f.mk("", "owned", zpl::kIfReg | 0644), own);
    zpl::SetAttr tm;
    tm.mtime = zpl::Timespec{1500000000, 250000000};
    tm.atime = zpl::Timespec{1500000001, 0};
    f.setattr(f.path("hello.txt"), tm);
    // Renames, deletes, truncations.
    const uint64_t r1 = f.mk("", "to-rename", zpl::kIfReg | 0644);
    f.write(r1, 0, pattern(777, seed + 13));
    const uint64_t root = f.root();
    must(f.call([&](Filesystem& fs) { return fs.rename(root, "to-rename", dab, "renamed"); }), "rename");
    must(f.call([&](Filesystem& fs) { return fs.rename(root, "a", root, "a-moved"); }), "rename dir");
    const uint64_t del = f.mk("", "deleted", zpl::kIfReg | 0644);
    f.write(del, 0, pattern(300000, seed + 14));
    must(f.call([&](Filesystem& fs) { return fs.unlink(fs.root(), "deleted"); }), "unlink");
    f.mk("", "gone-dir", zpl::kIfDir | 0755);
    must(f.call([&](Filesystem& fs) { return fs.rmdir(fs.root(), "gone-dir"); }), "rmdir");
    const uint64_t tr = f.mk("", "truncated", zpl::kIfReg | 0644);
    f.write(tr, 0, pattern(400000, seed + 15));
    must(f.call([&](Filesystem& fs) { return fs.truncate(tr, 123457); }), "truncate");
}

void secondRound(Fs& f, uint32_t seed) {
    const uint64_t h = f.path("hello.txt");
    const std::string more = "appended by the second round\n";
    auto a = must(f.call([&](Filesystem& fs) { return fs.getattr(h); }), "stat");
    f.write(h, a.size, std::vector<uint8_t>(more.begin(), more.end()));
    f.write(f.mk("", "round2-" + std::to_string(seed), zpl::kIfReg | 0644), 0, pattern(65536 + seed, seed));
    const uint64_t many = f.path("many"), xa = f.path("xattrs");
    must(f.call([&](Filesystem& fs) { return fs.unlink(many, "entry-number-" + std::to_string(seed % 40 + 1)); }), "unlink");
    f.xattr(xa, "round2", pattern(64, seed + 1));
    if (auto r = f.call([&](Filesystem& fs) { return fs.removeXattr(xa, "medium"); }); !r && r.error().code != UZFS_ENOENT)
        die("removexattr: " + r.error().message);
}

dsl::WritablePool::FilesystemOptions opts(std::vector<std::pair<std::string, std::string>> p) {
    dsl::WritablePool::FilesystemOptions o;
    o.props = std::move(p);
    return o;
}

std::vector<std::string> fsNames(dsl::WritablePool& p) {
    std::vector<std::string> out;
    for (const auto& d : must(p.datasets(), "datasets"))
        if (d.kind == dsl::DatasetKind::Filesystem) out.push_back(d.name);
    return out;
}

} // namespace

int fsScenario(const std::string& name, const std::string& dir, uint64_t size) {
    ::mkdir(dir.c_str(), 0755);
    const std::string f = dir + "/d0.img";
    ::unlink(f.c_str());
    must(platform::createFileDevice(f, size), f);
    dsl::CreateOptions o;
    o.name = name;
    o.hostname = "userzfs-test";
    o.tops.push_back({"file", {f}});
    {
        auto p = must(dsl::WritablePool::create(o), "create");
        {
            Fs r = openFs(*p, name);
            r.write(r.mk("", "in-root-before-upgrade", zpl::kIfReg | 0644), 0, pattern(5000, 1));
        }
        must(p->upgradeFeatures(), "upgrade");
        must(p->createFilesystem(name + "/plain", {}), "create plain");
        must(p->createFilesystem(name + "/dn", opts({{"dnodesize", "auto"}, {"xattr", "sa"}})), "create dn");
        must(p->createFilesystem(name + "/ci", opts({{"casesensitivity", "insensitive"}})), "create ci");
        must(p->createFilesystem(name + "/dirx", opts({{"xattr", "dir"}, {"recordsize", "32K"}})), "create dirx");
        auto po = opts({});
        po.parents = true;
        must(p->createFilesystem(name + "/deep/er/fs", po), "create -p");
        must(p->createFilesystem(name + "/scratch", {}), "create scratch");
        {
            Fs s = openFs(*p, name + "/scratch");
            populate(s, 900, false);
        }
        must(p->destroyVolume(name + "/scratch"), "destroy scratch");
        uint32_t seed = 10;
        for (const char* n : {"plain", "dn", "ci", "dirx", "deep/er/fs"}) {
            Fs x = openFs(*p, name + "/" + n);
            populate(x, seed, std::string(n) == "plain" || std::string(n) == "dn");
            seed += 1000;
        }
        must(p->setProperties(name + "/plain", {{"userquota@1000", "5M"}, {"groupobjquota@1000", "100"}, {"projectquota@7", "1G"}}),
             "quotas");   // S37 §2.4, checked natively with zfs get
        must(p->createSnapshot(name + "/plain@s1"), "snapshot");
        {
            Fs x = openFs(*p, name + "/plain");
            secondRound(x, 5);
        }
        must(p->exportPool(), "export");
    }
    {
        auto pools = pool::findPools(pool::readLabels({f}));
        auto p = must(dsl::WritablePool::open(candidate(pools, name)), "reimport");
        uint32_t seed = 50;
        for (const char* n : {"plain", "dn", "ci", "dirx", "deep/er/fs"}) {
            Fs x = openFs(*p, name + "/" + n);
            secondRound(x, seed++);
        }
        auto bad = must(p->checkInvariants(), "invariants");
        for (const auto& b : bad) std::fprintf(stderr, "pool invariant: %s\n", b.c_str());
        must(p->exportPool(), "export 2");
    }
    return printManifestRo(name, dir);
}

int fsReopen(const std::string& name, const std::string& dir) {
    {
        auto pools = pool::findPools(pool::readLabels(files(dir)));
        auto p = must(dsl::WritablePool::open(candidate(pools, name)), "import");
        uint32_t seed = 700;
        for (const auto& n : fsNames(*p)) {
            Fs x = openFs(*p, n);
            const uint64_t r = x.root();
            // Filesystems below ZPL version 5 are read-only to this writer.
            auto probe = x.h->run([](Filesystem& fs) -> Result<void> {
                return fs.usesSa() && fs.version() >= 5 ? Result<void>{} : makeError(UZFS_ENOTSUP, "legacy");
            }, false);
            if (!probe) {
                std::fprintf(stderr, "%s: ZPL version below 5, not written\n", n.c_str());
                continue;
            }
            {   // names this library cannot prepare make a directory read-only to it (S35 Q1)
                auto c = x.call([&](Filesystem& fs) {
                    zpl::CreateArgs a;
                    a.mode = zpl::kIfReg | 0644;
                    return fs.create(r, "reopen-" + std::to_string(seed), a);
                });
                if (!c && c.error().code == UZFS_ENOTSUP) {
                    std::fprintf(stderr, "%s: root directory not writable here (%s)\n", n.c_str(), c.error().message.c_str());
                    continue;
                }
                x.write(must(c, "create reopen"), 0, pattern(10000 + seed, seed));
                // Names that need text preparation (S35 §5.2), stock must find them.
                for (const std::string n : {"reopen-\xC3\xBCn\xC3\xAF-\xE6\x97\xA5\xE6\x9C\xAC-" + std::to_string(seed),
                                            "reopen-nfd-e\xCC\x81-" + std::to_string(seed)}) {
                    auto u = x.call([&](Filesystem& fs) {
                        zpl::CreateArgs a;
                        a.mode = zpl::kIfReg | 0644;
                        return fs.create(r, n, a);
                    });
                    if (u) x.write(*u, 0, pattern(100, seed + 7));
                    else std::fprintf(stderr, "%s: %s: %s\n", n.c_str(), n.c_str(), u.error().message.c_str());
                }
            }
            // Attribute changes of objects another writer made (legacy znodes
            // are converted to SA, S34 §5.7).
            for (const char* old : {"xattrs", "odd-1500", "a"}) {
                auto o = x.call([&](Filesystem& fs) { return fs.lookup(r, old); });
                if (!o) continue;
                zpl::SetAttr s;
                s.mode = 0750;
                x.setattr(*o, s);
                x.xattr(*o, "reopen", pattern(100, seed));
            }
            std::vector<zpl::DirEntry> ents;
            must(x.call([&](Filesystem& fs) {
                     return fs.readdir(r, 0, [&](const zpl::DirEntry& e) {
                         ents.push_back(e);
                         return true;
                     });
                 }),
                 "readdir");
            for (const auto& e : ents)   // rename one native file, delete another
                if (e.type == 8 && e.name.rfind("native-big-", 0) == 0) {
                    must(x.call([&](Filesystem& fs) { return fs.rename(r, e.name, r, "renamed-" + e.name); }), "rename");
                    break;
                }
            for (const auto& e : ents)
                if (e.type == 8 && e.name.rfind("native-del", 0) == 0) {
                    must(x.call([&](Filesystem& fs) { return fs.unlink(r, e.name); }), "unlink");
                    break;
                }
            ++seed;
        }
        auto bad = must(p->checkInvariants(), "invariants");
        for (const auto& b : bad) std::fprintf(stderr, "pool invariant: %s\n", b.c_str());
        must(p->exportPool(), "export");
    }
    return printManifestRo(name, dir);
}

int fsManifest(const std::string& name, const std::string& dir) { return printManifestRo(name, dir); }

// Imports read-write, makes every filesystem take its first modification
// with no change of its own (claimed intent logs are replayed, delete queues
// drained: S17 §5.5, S33 §5.4), exports, prints the manifest.
int fsReplay(const std::string& name, const std::string& dir) {
    {
        auto pools = pool::findPools(pool::readLabels(files(dir)));
        auto p = must(dsl::WritablePool::open(candidate(pools, name)), "import");
        for (const auto& n : fsNames(*p)) {
            auto h = p->openFilesystem(n, false);
            if (!h) {
                std::fprintf(stderr, "%s: %s\n", n.c_str(), h.error().message.c_str());
                continue;
            }
            auto r = (*h)->run([](Filesystem&) -> Result<void> { return {}; }, true);
            if (!r) std::fprintf(stderr, "%s: %s\n", n.c_str(), r.error().message.c_str());
        }
        for (const auto& d : must(p->datasets(), "datasets"))   // volumes replay when opened for writing
            if (d.kind == dsl::DatasetKind::Volume) {
                auto v = p->openVolume(d.name, false);
                if (!v) std::fprintf(stderr, "%s: %s\n", d.name.c_str(), v.error().message.c_str());
            }
        auto bad = must(p->checkInvariants(), "invariants");
        for (const auto& b : bad) std::fprintf(stderr, "pool invariant: %s\n", b.c_str());
        must(p->exportPool(), "export");
    }
    {   // the volumes' contents
        auto pools = pool::findPools(pool::readLabels(files(dir)));
        auto reader = must(pool::PoolReader::open(candidate(pools, name)), "open");
        auto view = must(dsl::PoolView::open(std::move(reader)), "view");
        for (const auto& d : must(view->datasets(), "datasets")) {
            if (d.kind != dsl::DatasetKind::Volume) continue;
            auto v = must(view->openVolume(d.name), "volume");
            std::vector<uint8_t> all(v->size());
            must(v->read(0, all), "read volume");
            std::fprintf(stderr, "%s  %s\n", sha(all).c_str(), d.name.c_str());
        }
    }
    return printManifestRo(name, dir);
}
