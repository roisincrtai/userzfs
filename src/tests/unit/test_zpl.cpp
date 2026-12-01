// test_zpl.cpp — milestone M7: filesystems (zpl/, dsl/writable_fs.cpp).
// Every operation of the file layer on RAM pools, with the invariants of
// S33–S38 (link counts, directory sizes, ZAP entry counts, ACL flags, SA
// layouts, accounting totals) checked after each scenario, and the results
// re-read after export and re-import.  All test names start with "zpl_".

#include "test.h"

#include "dmu/objset.h"
#include "dsl/dsl_records.h"
#include "dsl/pool_view.h"
#include "dsl/writable_pool.h"
#include "platform/device.h"
#include "pool/pool_reader.h"
#include "zap/zap.h"
#include "zpl/zpl.h"

#include <algorithm>
#include <cstring>
#include <map>
#include <optional>
#include <random>
#include <set>

using namespace userzfs;
using zpl::Filesystem;

namespace {

platform::DeviceRegistry& registry() { return platform::DeviceRegistry::instance(); }

#define OK(expr)                                                                                          \
    do {                                                                                                  \
        auto&& _r = (expr);                                                                                 \
        if (!_r) uzt::fail(__FILE__, __LINE__, std::string(#expr) + ": " + _r.error().message);           \
    } while (0)
#define ERRCODE(expr, want)                                                                               \
    do {                                                                                                  \
        auto&& _r = (expr);                                                                                 \
        if (_r) uzt::fail(__FILE__, __LINE__, std::string(#expr) + " succeeded, expected an error");     \
        else if (_r.error().code != (want))                                                               \
            uzt::fail(__FILE__, __LINE__, std::string(#expr) + ": code " + std::to_string(_r.error().code) + \
                                              " (" + _r.error().message + ")");                           \
    } while (0)

std::string ramDisk(const std::string& tag, uint64_t size = 256ULL << 20) {
    const std::string name = "zpl-" + tag;
    (void)registry().destroyRamDisk(name);
    CHECK(registry().createRamDisk(name, size, 512).ok());
    return "ram:" + name;
}

std::unique_ptr<dsl::WritablePool> newPool(const std::string& name, const std::string& disk) {
    dsl::CreateOptions o;
    o.name = name;
    o.tops = {{"disk", {disk}}};
    o.force = true;
    auto p = dsl::WritablePool::create(o);
    if (!p) {
        uzt::fail(__FILE__, __LINE__, "create: " + p.error().message);
        return nullptr;
    }
    return std::move(*p);
}

std::unique_ptr<dsl::WritablePool> importRw(const std::string& disk, const std::string& name) {
    for (const auto& c : pool::findPools(pool::readLabels({disk}))) {
        if (c.name != name) continue;
        auto p = dsl::WritablePool::open(c);
        if (!p) {
            uzt::fail(__FILE__, __LINE__, "open: " + p.error().message);
            return nullptr;
        }
        return std::move(*p);
    }
    uzt::fail(__FILE__, __LINE__, "pool not found");
    return nullptr;
}

// Runs f(fs) on a handle and returns its result.
template <class F>
auto call(dsl::WritableFilesystem& h, bool modifies, F f) -> decltype(f(std::declval<Filesystem&>())) {
    using R = decltype(f(std::declval<Filesystem&>()));
    std::optional<R> out;
    auto r = h.run(
        [&](Filesystem& fs) -> Result<void> {
            out.emplace(f(fs));
            return {};
        },
        modifies);
    if (!r) return r.error();
    return std::move(*out);
}

std::vector<uint8_t> pattern(size_t n, uint32_t seed) {
    std::mt19937 rng(seed);
    std::vector<uint8_t> v(n);
    for (auto& b : v) b = uint8_t(rng());
    return v;
}

void checkFs(dsl::WritableFilesystem& h, int line) {
    if (auto c = h.commit(); !c) uzt::fail(__FILE__, line, "commit: " + c.error().message);   // flags are set at sync
    auto rep = call(h, false, [](Filesystem& fs) { return fs.check(); });
    if (!rep) {
        uzt::fail(__FILE__, line, "check: " + rep.error().message);
        return;
    }
    for (const auto& p : rep->problems) uzt::fail(__FILE__, line, "fs invariant: " + p);
}
#define CHECK_FS(h) checkFs(h, __LINE__)

void checkPool(dsl::WritablePool& p, int line) {
    auto bad = p.checkInvariants();
    if (!bad) {
        uzt::fail(__FILE__, line, "checkInvariants: " + bad.error().message);
        return;
    }
    for (const auto& b : *bad) uzt::fail(__FILE__, line, "pool invariant: " + b);
}
#define CHECK_POOL(p) checkPool(p, __LINE__)

zpl::CreateArgs fileArgs(uint64_t mode = zpl::kIfReg | 0644) {
    zpl::CreateArgs a;
    a.mode = mode;
    return a;
}

Result<uint64_t> mk(dsl::WritableFilesystem& h, uint64_t dir, const std::string& name, uint64_t mode, const std::string& target = {}) {
    return call(h, true, [&](Filesystem& fs) {
        zpl::CreateArgs a = fileArgs(mode);
        a.target = target;
        return fs.create(dir, name, a);
    });
}

Result<zpl::Attr> stat(dsl::WritableFilesystem& h, uint64_t obj) {
    return call(h, false, [&](Filesystem& fs) { return fs.getattr(obj); });
}

Result<uint64_t> look(dsl::WritableFilesystem& h, uint64_t dir, const std::string& name,
                      zpl::NameMatch m = zpl::NameMatch::Ordinary) {
    return call(h, false, [&](Filesystem& fs) { return fs.lookup(dir, name, m); });
}

Result<std::vector<uint8_t>> readAll(dsl::WritableFilesystem& h, uint64_t obj) {
    return call(h, false, [&](Filesystem& fs) -> Result<std::vector<uint8_t>> {
        auto a = fs.getattr(obj);
        if (!a) return a.error();
        std::vector<uint8_t> v(a->size);
        auto n = fs.read(obj, 0, v);
        if (!n) return n.error();
        v.resize(*n);
        return v;
    });
}

Result<size_t> put(dsl::WritableFilesystem& h, uint64_t obj, uint64_t off, const std::vector<uint8_t>& data) {
    return call(h, true, [&](Filesystem& fs) { return fs.write(obj, off, data); });
}

uint64_t rootOf(dsl::WritableFilesystem& h) {
    auto r = call(h, false, [](Filesystem& fs) -> Result<uint64_t> { return fs.root(); });
    return r ? *r : 0;
}

std::set<std::string> names(dsl::WritableFilesystem& h, uint64_t dir) {
    std::set<std::string> out;
    auto r = call(h, false, [&](Filesystem& fs) {
        return fs.readdir(dir, 0, [&](const zpl::DirEntry& e) {
            out.insert(e.name);
            return true;
        });
    });
    if (!r) uzt::fail(__FILE__, __LINE__, "readdir: " + r.error().message);
    return out;
}

} // namespace

// S33 §5.2, §7.1; S34 §7.1, §7.2: the root filesystem of a new pool.
TEST(zpl_mkfs_layout) {
    auto disk = ramDisk("mkfs");
    auto p = newPool("zmk", disk);
    CHECK(p);
    auto h = p->openFilesystem("zmk", false);
    OK(h);
    auto& fs = **h;
    auto info = call(fs, false, [](Filesystem& f) -> Result<std::vector<uint64_t>> {
        return std::vector<uint64_t>{f.version(), f.root(), f.deleteQueue(), f.casesensitivity(), f.dirflags()};
    });
    OK(info);
    CHECK_EQ((*info)[0], uint64_t(5));
    CHECK_EQ((*info)[1], uint64_t(4));   // typical numbering (S33 §5.2)
    CHECK_EQ((*info)[2], uint64_t(3));
    CHECK_EQ((*info)[3], uint64_t(0));
    auto root = stat(fs, 4);
    OK(root);
    CHECK_EQ(root->mode, uint64_t(040755));
    CHECK_EQ(root->size, uint64_t(2));
    CHECK_EQ(root->links, uint64_t(2));
    CHECK_EQ(root->parent, uint64_t(4));
    CHECK_EQ(root->gen, uint64_t(4));
    CHECK_EQ(root->flags, uint64_t(0x0000040800000144ull));   // S34 §7.1
    auto acl = call(fs, false, [](Filesystem& f) { return f.getAcl(4); });
    OK(acl);
    CHECK_EQ(acl->aces.size(), size_t(3));
    CHECK_EQ(acl->aces[0].mask, uint32_t(0x001E01FF));
    CHECK_EQ(acl->aces[1].mask, uint32_t(0x001200A9));
    CHECK_EQ(acl->aces[2].flags, uint16_t(0x4000));
    // Master node, SA objects (by the ZAPs themselves).
    auto mn = call(fs, false, [](Filesystem& f) -> Result<std::map<std::string, uint64_t>> {
        std::map<std::string, uint64_t> m;
        auto info = f.objects().info(1);
        if (!info) return info.error();
        auto bs = info->dataBlockSize;
        auto& os = f.objects();
        zap::BlockFetcher fetch = [&os, bs](uint64_t id) -> Result<dmu::BlockData> {
            auto b = std::make_shared<std::vector<uint8_t>>(bs);
            if (auto r = os.read(1, id * bs, *b); !r) return r.error();
            dmu::BlockData d;
            d.bytes = b;
            d.order = os.order();
            return d;
        };
        auto z = zap::Zap::open(fetch, bs);
        if (!z) return z.error();
        if (auto r = z->forEach([&](const zap::ZapEntry& e) {
                m[e.name] = e.values.empty() ? 0 : e.values[0];
                return true;
            });
            !r)
            return r.error();
        return m;
    });
    OK(mn);
    CHECK_EQ(mn->size(), size_t(13));
    CHECK_EQ(mn->at("SA_ATTRS"), uint64_t(2));
    CHECK_EQ(mn->at("ROOT"), uint64_t(4));
    CHECK_EQ(mn->at("VERSION"), uint64_t(5));
    auto reg = call(fs, false, [](Filesystem& f) -> Result<uint8_t> {
        auto i5 = f.objects().info(5);
        auto i6 = f.objects().info(6);
        if (!i5 || !i6) return makeError(UZFS_ENOENT, "SA objects");
        return uint8_t(i5->type * 0 + (i5->type == 46 && i6->type == 47 ? 1 : 0));
    });
    OK(reg);
    CHECK_EQ(*reg, uint8_t(1));
    CHECK_FS(fs);
    h->reset();
    CHECK_POOL(*p);
    OK(p->exportPool());
    p.reset();
    (void)registry().destroyRamDisk(disk.substr(4));
}

TEST(zpl_create_and_namespace) {
    auto disk = ramDisk("ns");
    auto p = newPool("zns", disk);
    dsl::WritablePool::FilesystemOptions fo;
    OK(p->createFilesystem("zns/fs", fo));
    auto h = p->openFilesystem("zns/fs", false);
    OK(h);
    auto& fs = **h;
    const uint64_t root = rootOf(fs);
    auto a = mk(fs, root, "a.txt", zpl::kIfReg | 0644);
    OK(a);
    auto sub = mk(fs, root, "sub", zpl::kIfDir | 0755);
    OK(sub);
    auto ln = mk(fs, root, "ln", zpl::kIfLnk | 0777, "a.txt");
    OK(ln);
    std::string longTarget(400, 'x');
    auto ln2 = mk(fs, *sub, "longlink", zpl::kIfLnk | 0777, longTarget);   // spills (S34 §5.4.4)
    OK(ln2);
    auto fifo = mk(fs, *sub, "fifo", zpl::kIfIfo | 0600);
    OK(fifo);
    auto dev = call(fs, true, [&](Filesystem& f) {
        zpl::CreateArgs c = fileArgs(zpl::kIfChr | 0600);
        c.rdev = (5u << 20) | 1;
        return f.create(*sub, "tty", c);
    });
    OK(dev);
    ERRCODE(mk(fs, root, "a.txt", zpl::kIfReg | 0644), UZFS_EEXIST);
    ERRCODE(mk(fs, root, ".zfs", zpl::kIfDir | 0755), UZFS_EINVAL);
    ERRCODE(mk(fs, root, "x/y", zpl::kIfReg | 0644), UZFS_EINVAL);
    ERRCODE(mk(fs, root, std::string(256, 'n'), zpl::kIfReg | 0644), UZFS_ENAMETOOLONG);
    // Names of 50+ bytes make the directory a fat ZAP (S11 §5.7).
    auto longName = mk(fs, *sub, std::string(100, 'L'), zpl::kIfReg | 0600);
    OK(longName);
    auto rl = call(fs, false, [&](Filesystem& f) { return f.readlink(*ln2); });
    OK(rl);
    CHECK_EQ(*rl, longTarget);
    auto rs = call(fs, false, [&](Filesystem& f) { return f.readlink(*ln); });
    OK(rs);
    CHECK_EQ(*rs, std::string("a.txt"));
    auto subAttr = stat(fs, *sub);
    OK(subAttr);
    CHECK_EQ(subAttr->size, uint64_t(2 + 4));
    CHECK_EQ(subAttr->links, uint64_t(2));
    auto rootAttr = stat(fs, root);
    OK(rootAttr);
    CHECK_EQ(rootAttr->size, uint64_t(2 + 3));
    CHECK_EQ(rootAttr->links, uint64_t(3));
    auto devAttr = stat(fs, *dev);
    OK(devAttr);
    CHECK_EQ(devAttr->rdev, uint64_t((5u << 20) | 1));
    // Hard links.
    OK(call(fs, true, [&](Filesystem& f) { return f.link(*sub, "a-again", *a); }));
    auto aAttr = stat(fs, *a);
    OK(aAttr);
    CHECK_EQ(aAttr->links, uint64_t(2));
    CHECK_EQ(aAttr->parent, *sub);
    ERRCODE(call(fs, true, [&](Filesystem& f) { return f.link(root, "subcopy", *sub); }), UZFS_EPERM);
    // Lookup and listing.
    auto l = look(fs, *sub, "a-again");
    OK(l);
    CHECK_EQ(*l, *a);
    auto dd = look(fs, *sub, "..");
    OK(dd);
    CHECK_EQ(*dd, root);
    CHECK(names(fs, *sub) == (std::set<std::string>{"longlink", "fifo", "tty", std::string(100, 'L'), "a-again"}));
    CHECK_FS(fs);
    // After export and re-import the same tree reads back.
    h->reset();
    OK(p->exportPool());
    p = importRw(disk, "zns");
    auto h2 = p->openFilesystem("zns/fs", true);
    OK(h2);
    CHECK(names(**h2, *sub).size() == 5);
    auto rl2 = call(**h2, false, [&](Filesystem& f) { return f.readlink(*ln2); });
    OK(rl2);
    CHECK_EQ(*rl2, longTarget);
    CHECK_FS(**h2);
    h2->reset();
    CHECK_POOL(*p);
    OK(p->exportPool());
    p.reset();
    (void)registry().destroyRamDisk(disk.substr(4));
}

// S34 §5.8: block size growth, holes, truncation.
TEST(zpl_data_and_block_size) {
    auto disk = ramDisk("data");
    auto p = newPool("zda", disk);
    auto h = p->openFilesystem("zda", false);
    OK(h);
    auto& fs = **h;
    const uint64_t root = rootOf(fs);
    auto f = mk(fs, root, "grow", zpl::kIfReg | 0644);
    OK(f);
    auto d100 = pattern(100, 1);
    OK(put(fs, *f, 0, d100));
    auto at = stat(fs, *f);
    OK(at);
    CHECK_EQ(at->blockSize, uint32_t(512));
    CHECK_EQ(at->size, uint64_t(100));
    auto d1000 = pattern(1000, 2);
    OK(put(fs, *f, 0, d1000));
    at = stat(fs, *f);
    CHECK_EQ(at->blockSize, uint32_t(1024));
    auto big = pattern(200000, 3);
    OK(put(fs, *f, 0, big));
    at = stat(fs, *f);
    CHECK_EQ(at->blockSize, uint32_t(131072));
    CHECK_EQ(at->size, uint64_t(200000));
    auto back = readAll(fs, *f);
    OK(back);
    CHECK(*back == big);
    // A 1500-byte file keeps a non-power-of-two block of 1536 (S34 §5.8).
    auto g = mk(fs, root, "odd", zpl::kIfReg | 0644);
    OK(put(fs, *g, 0, pattern(1500, 4)));
    at = stat(fs, *g);
    CHECK_EQ(at->blockSize, uint32_t(1536));
    // Sparse writes and holes.
    auto s = mk(fs, root, "sparse", zpl::kIfReg | 0644);
    auto tail = pattern(5000, 5);
    OK(put(fs, *s, 10 << 20, tail));
    auto sb = readAll(fs, *s);
    OK(sb);
    CHECK_EQ(sb->size(), size_t((10 << 20) + 5000));
    CHECK(std::all_of(sb->begin(), sb->begin() + (10 << 20), [](uint8_t b) { return b == 0; }));
    CHECK(std::equal(tail.begin(), tail.end(), sb->begin() + (10 << 20)));
    // Truncate down, then extend: the cut part reads as zeros.
    OK(call(fs, true, [&](Filesystem& x) { return x.truncate(*f, 70000); }));
    OK(call(fs, true, [&](Filesystem& x) { return x.truncate(*f, 150000); }));
    back = readAll(fs, *f);
    OK(back);
    CHECK_EQ(back->size(), size_t(150000));
    CHECK(std::equal(big.begin(), big.begin() + 70000, back->begin()));
    CHECK(std::all_of(back->begin() + 70000, back->end(), [](uint8_t b) { return b == 0; }));
    OK(call(fs, true, [&](Filesystem& x) { return x.punchHole(*f, 1000, 140000); }));
    back = readAll(fs, *f);
    CHECK(std::all_of(back->begin() + 1000, back->begin() + 141000, [](uint8_t b) { return b == 0; }));
    OK(p->sync());
    CHECK_FS(fs);
    h->reset();
    CHECK_POOL(*p);
    OK(p->exportPool());
    p = importRw(disk, "zda");
    auto h2 = p->openFilesystem("zda", true);
    auto again = readAll(**h2, *g);
    OK(again);
    CHECK(*again == pattern(1500, 4));
    h2->reset();
    OK(p->exportPool());
    p.reset();
    (void)registry().destroyRamDisk(disk.substr(4));
}

// S35 §5.8: unlink, rmdir and every rename case.
TEST(zpl_unlink_rmdir_rename) {
    auto disk = ramDisk("ren");
    auto p = newPool("zre", disk);
    auto h = p->openFilesystem("zre", false);
    OK(h);
    auto& fs = **h;
    const uint64_t root = rootOf(fs);
    auto d1 = mk(fs, root, "d1", zpl::kIfDir | 0755);
    auto d2 = mk(fs, root, "d2", zpl::kIfDir | 0755);
    auto f1 = mk(fs, *d1, "f1", zpl::kIfReg | 0644);
    auto f2 = mk(fs, *d2, "f2", zpl::kIfReg | 0644);
    OK(d1); OK(d2); OK(f1); OK(f2);
    OK(put(fs, *f1, 0, pattern(70000, 9)));
    // Same directory rename.
    OK(call(fs, true, [&](Filesystem& x) { return x.rename(*d1, "f1", *d1, "g1"); }));
    CHECK(names(fs, *d1) == std::set<std::string>{"g1"});
    // Across directories, replacing f2.
    OK(call(fs, true, [&](Filesystem& x) { return x.rename(*d1, "g1", *d2, "f2"); }));
    CHECK(names(fs, *d1).empty());
    CHECK(names(fs, *d2) == std::set<std::string>{"f2"});
    auto l = look(fs, *d2, "f2");
    OK(l);
    CHECK_EQ(*l, *f1);
    ERRCODE(stat(fs, *f2), UZFS_ENOENT);   // replaced object freed
    auto fa = stat(fs, *f1);
    OK(fa);
    CHECK_EQ(fa->parent, *d2);
    CHECK(fa->flags & zpl::zflag::kAvModified);
    // Moving a directory changes both parents' link counts and its '..'.
    auto d3 = mk(fs, *d1, "d3", zpl::kIfDir | 0755);
    OK(d3);
    CHECK_EQ(stat(fs, *d1)->links, uint64_t(3));
    OK(call(fs, true, [&](Filesystem& x) { return x.rename(*d1, "d3", *d2, "d3moved"); }));
    CHECK_EQ(stat(fs, *d1)->links, uint64_t(2));
    CHECK_EQ(stat(fs, *d2)->links, uint64_t(3));
    CHECK_EQ(*look(fs, *d3, ".."), *d2);
    // Into its own subtree: refused.
    ERRCODE(call(fs, true, [&](Filesystem& x) { return x.rename(root, "d2", *d3, "loop"); }), UZFS_EINVAL);
    // No-replace and type mismatches.
    auto f3 = mk(fs, *d2, "f3", zpl::kIfReg | 0644);
    ERRCODE(call(fs, true, [&](Filesystem& x) { return x.rename(*d2, "f3", *d2, "f2", zpl::kRenameNoReplace); }), UZFS_EEXIST);
    ERRCODE(call(fs, true, [&](Filesystem& x) { return x.rename(*d2, "f3", *d2, "d3moved"); }), UZFS_EEXIST);
    // Replacing an empty directory with a directory.
    auto e1 = mk(fs, root, "e1", zpl::kIfDir | 0755);
    auto e2 = mk(fs, root, "e2", zpl::kIfDir | 0755);
    OK(e1); OK(e2);
    OK(call(fs, true, [&](Filesystem& x) { return x.rename(root, "e1", root, "e2"); }));
    ERRCODE(stat(fs, *e2), UZFS_ENOENT);
    CHECK_EQ(*look(fs, root, "e2"), *e1);
    // rmdir: non-empty refused; empty works; unlink of a directory refused.
    ERRCODE(call(fs, true, [&](Filesystem& x) { return x.rmdir(root, "d2"); }), UZFS_ENOTEMPTY);
    ERRCODE(call(fs, true, [&](Filesystem& x) { return x.unlink(root, "d1"); }), UZFS_EISDIR);
    OK(call(fs, true, [&](Filesystem& x) { return x.rmdir(root, "d1"); }));
    ERRCODE(stat(fs, *d1), UZFS_ENOENT);
    // Unlink of one of two links keeps the object.
    OK(call(fs, true, [&](Filesystem& x) { return x.link(root, "f3link", *f3); }));
    OK(call(fs, true, [&](Filesystem& x) { return x.unlink(*d2, "f3"); }));
    CHECK_EQ(stat(fs, *f3)->links, uint64_t(1));
    OK(call(fs, true, [&](Filesystem& x) { return x.unlink(root, "f3link"); }));
    ERRCODE(stat(fs, *f3), UZFS_ENOENT);
    CHECK_FS(fs);
    OK(p->sync());
    CHECK_FS(fs);
    h->reset();
    CHECK_POOL(*p);
    OK(p->exportPool());
    p.reset();
    (void)registry().destroyRamDisk(disk.substr(4));
}

// S38: SA form, directory form, the limits, and the user. alias.
TEST(zpl_xattrs) {
    auto disk = ramDisk("xa");
    auto p = newPool("zxa", disk);
    auto h = p->openFilesystem("zxa", false);
    auto& fs = **h;
    const uint64_t root = rootOf(fs);
    auto f = mk(fs, root, "file", zpl::kIfReg | 0644);
    OK(f);
    auto small = pattern(100, 11), mid = pattern(3000, 12), large = pattern(100000, 13);
    OK(call(fs, true, [&](Filesystem& x) { return x.setXattr(*f, "small", small); }));
    OK(call(fs, true, [&](Filesystem& x) { return x.setXattr(*f, "mid", mid); }));   // spills
    OK(call(fs, true, [&](Filesystem& x) { return x.setXattr(*f, "large", large); }));   // directory form (> 32768)
    ERRCODE(call(fs, true, [&](Filesystem& x) { return x.setXattr(*f, "small", small, 1); }), UZFS_EEXIST);
    ERRCODE(call(fs, true, [&](Filesystem& x) { return x.setXattr(*f, "nope", small, 2); }), UZFS_ENOENT);
    auto at = stat(fs, *f);
    OK(at);
    CHECK(at->xattrDir != 0);
    auto list = call(fs, false, [&](Filesystem& x) { return x.listXattrs(*f); });
    OK(list);
    CHECK((std::set<std::string>(list->begin(), list->end())) == (std::set<std::string>{"small", "mid", "large"}));
    auto v = call(fs, false, [&](Filesystem& x) { return x.getXattr(*f, "large"); });
    OK(v);
    CHECK(*v == large);
    v = call(fs, false, [&](Filesystem& x) { return x.getXattr(*f, "mid"); });
    OK(v);
    CHECK(*v == mid);
    // A value moving from the directory form to SA leaves no copy behind.
    OK(call(fs, true, [&](Filesystem& x) { return x.setXattr(*f, "large", small); }));
    list = call(fs, false, [&](Filesystem& x) { return x.listXattrs(*f); });
    CHECK_EQ(list->size(), size_t(3));
    v = call(fs, false, [&](Filesystem& x) { return x.getXattr(*f, "large"); });
    CHECK(*v == small);
    // A Linux-style name is found through its bare form and replaced by it.
    OK(call(fs, true, [&](Filesystem& x) { return x.setXattr(*f, "user.alias", mid); }));
    v = call(fs, false, [&](Filesystem& x) { return x.getXattr(*f, "alias"); });
    OK(v);
    CHECK(*v == mid);
    OK(call(fs, true, [&](Filesystem& x) { return x.setXattr(*f, "alias", small); }));
    list = call(fs, false, [&](Filesystem& x) { return x.listXattrs(*f); });
    CHECK((std::set<std::string>(list->begin(), list->end())) == (std::set<std::string>{"small", "mid", "large", "alias"}));
    OK(call(fs, true, [&](Filesystem& x) { return x.removeXattr(*f, "mid"); }));
    ERRCODE(call(fs, true, [&](Filesystem& x) { return x.removeXattr(*f, "mid"); }), UZFS_ENOENT);
    // Xattrs on a directory, and many of them (nvlist over the limit goes to the directory form).
    auto d = mk(fs, root, "dir", zpl::kIfDir | 0755);
    for (int i = 0; i < 6; ++i)
        OK(call(fs, true, [&](Filesystem& x) { return x.setXattr(*d, "big" + std::to_string(i), pattern(30000, 20 + i)); }));
    list = call(fs, false, [&](Filesystem& x) { return x.listXattrs(*d); });
    CHECK_EQ(list->size(), size_t(6));
    for (int i = 0; i < 6; ++i) {
        auto x = call(fs, false, [&](Filesystem& y) { return y.getXattr(*d, "big" + std::to_string(i)); });
        OK(x);
        CHECK(*x == pattern(30000, 20 + i));
    }
    CHECK_FS(fs);
    // Removing the file frees its xattr directory and attribute files.
    OK(call(fs, true, [&](Filesystem& x) { return x.unlink(root, "file"); }));
    ERRCODE(stat(fs, at->xattrDir), UZFS_ENOENT);
    OK(p->sync());
    CHECK_FS(fs);
    h->reset();
    CHECK_POOL(*p);
    OK(p->exportPool());
    p.reset();
    (void)registry().destroyRamDisk(disk.substr(4));
}

// S36 §4.3, §4.6–4.8.
TEST(zpl_acls) {
    // Pure functions first: the worked examples of S36 §4.3.
    auto a644 = zpl::modeAcl(0644, false);
    CHECK_EQ(a644.size(), size_t(3));
    CHECK_EQ(a644[0].mask, uint32_t(0x001E019F));
    CHECK_EQ(a644[1].mask, uint32_t(0x00120089));
    auto a604 = zpl::modeAcl(0604, false);
    CHECK_EQ(a604.size(), size_t(5));
    CHECK_EQ(a604[0].mask, uint32_t(1));
    CHECK_EQ(a604[1].type, uint16_t(1));
    CHECK_EQ(zpl::modeFromAcl(a604, 0, 0, zpl::kIfReg).mode & 0777, uint64_t(0604));
    CHECK(zpl::aclTrivial(a604));
    auto bytes = zpl::encodeFuidAces(a644, codec::ByteOrder::Little);
    const uint8_t expect[] = {0x00, 0x00, 0x00, 0x10, 0x9f, 0x01, 0x1e, 0x00, 0x00, 0x00, 0x40, 0x20,
                              0x89, 0x00, 0x12, 0x00, 0x00, 0x00, 0x00, 0x40, 0x89, 0x00, 0x12, 0x00};
    CHECK(bytes == std::vector<uint8_t>(expect, expect + sizeof expect));

    auto disk = ramDisk("acl");
    auto p = newPool("zac", disk);
    auto h = p->openFilesystem("zac", false);
    auto& fs = **h;
    const uint64_t root = rootOf(fs);
    auto f = mk(fs, root, "f", zpl::kIfReg | 0644);
    OK(call(fs, true, [&](Filesystem& x) {
        zpl::SetAttr s;
        s.mode = 0604;
        return x.setattr(*f, s);
    }));
    auto acl = call(fs, false, [&](Filesystem& x) { return x.getAcl(*f); });
    OK(acl);
    CHECK(acl->aces == a604);
    CHECK(acl->flags & zpl::pflag::kAclTrivial);
    CHECK_EQ(stat(fs, *f)->mode, uint64_t(0100604));
    // A directory with an inheritable named-user entry: children inherit it.
    auto d = mk(fs, root, "inherit", zpl::kIfDir | 0755);
    std::vector<zpl::Ace> dacl = zpl::modeAcl(0755, true);
    zpl::Ace named;
    named.type = zpl::ace::kAllow;
    named.flags = zpl::ace::kFileInherit | zpl::ace::kDirInherit;
    named.mask = zpl::ace::kReadData | zpl::ace::kWriteData | zpl::ace::kAppendData;
    named.who = 1234;
    dacl.insert(dacl.begin(), named);
    OK(call(fs, true, [&](Filesystem& x) { return x.setAcl(*d, dacl, std::nullopt); }));
    auto da = stat(fs, *d);
    CHECK(da->flags & zpl::pflag::kInheritAce);
    CHECK(!(da->flags & zpl::pflag::kAclTrivial));
    auto child = mk(fs, *d, "child", zpl::kIfReg | 0644);
    OK(child);
    auto ca = call(fs, false, [&](Filesystem& x) { return x.getAcl(*child); });
    OK(ca);
    bool found = false;
    for (const auto& e : ca->aces)
        if (e.who == 1234 && !(e.flags & zpl::ace::kInheritBits) && (e.flags & zpl::ace::kInherited)) found = true;
    CHECK(found);
    CHECK(!(ca->flags & zpl::pflag::kAclTrivial));
    auto sub = mk(fs, *d, "subdir", zpl::kIfDir | 0755);
    auto sa = call(fs, false, [&](Filesystem& x) { return x.getAcl(*sub); });
    found = false;
    for (const auto& e : sa->aces)
        if (e.who == 1234 && (e.flags & zpl::ace::kDirInherit) && (e.flags & zpl::ace::kInherited)) found = true;
    CHECK(found);
    CHECK(stat(fs, *sub)->flags & zpl::pflag::kInheritAce);
    // FUIDs: a domain added to the table, used in an ACE (S36 §5.2).
    auto idx = call(fs, true, [](Filesystem& x) { return x.fuidIndex("S-1-5-21-1-2-3", true); });
    OK(idx);
    CHECK_EQ(*idx, uint32_t(1));
    auto idx2 = call(fs, true, [](Filesystem& x) { return x.fuidIndex("S-1-5-21-9-9-9", true); });
    CHECK_EQ(*idx2, uint32_t(2));
    zpl::Ace sid = named;
    sid.flags = 0;
    sid.who = (uint64_t(*idx) << 32) | 1105;
    std::vector<zpl::Ace> withSid = zpl::modeAcl(0644, false);
    withSid.insert(withSid.begin(), sid);
    OK(call(fs, true, [&](Filesystem& x) { return x.setAcl(*f, withSid, std::nullopt); }));
    sid.who = (uint64_t(7) << 32) | 5;   // unknown domain: refused
    std::vector<zpl::Ace> bad = {sid};
    ERRCODE(call(fs, true, [&](Filesystem& x) { return x.setAcl(*f, bad, std::nullopt); }), UZFS_EINVAL);
    // chown recomputes the mode from the ACL.
    OK(call(fs, true, [&](Filesystem& x) {
        zpl::SetAttr s;
        s.uid = 1234;
        return x.setattr(*child, s);
    }));
    CHECK_FS(fs);
    h->reset();
    OK(p->exportPool());
    p = importRw(disk, "zac");
    auto h2 = p->openFilesystem("zac", true);
    auto dom = call(**h2, false, [](Filesystem& x) { return x.fuidDomain(2); });
    OK(dom);
    CHECK_EQ(*dom, std::string("S-1-5-21-9-9-9"));
    auto fa = call(**h2, false, [&](Filesystem& x) { return x.getAcl(*f); });
    CHECK_EQ(fa->aces.size(), size_t(4));
    h2->reset();
    CHECK_POOL(*p);
    OK(p->exportPool());
    p.reset();
    (void)registry().destroyRamDisk(disk.substr(4));
}

// S37: exact accounting, with userobj_accounting and project_quota enabled.
TEST(zpl_accounting) {
    auto disk = ramDisk("acct");
    auto p = newPool("zat", disk);
    OK(p->upgradeFeatures());
    dsl::WritablePool::FilesystemOptions fo;
    OK(p->createFilesystem("zat/fs", fo));
    auto h = p->openFilesystem("zat/fs", false);
    auto& fs = **h;
    const uint64_t root = rootOf(fs);
    std::vector<uint64_t> files;
    for (int i = 0; i < 40; ++i) {
        auto f = mk(fs, root, "f" + std::to_string(i), zpl::kIfReg | 0644);
        OK(f);
        files.push_back(*f);
        OK(put(fs, *f, 0, pattern(size_t(1000 * i + 10), uint32_t(i))));
    }
    OK(p->sync());
    CHECK_FS(fs);
    // chown of half the files moves their charge to user 1000 / group 50.
    for (int i = 0; i < 20; ++i)
        OK(call(fs, true, [&](Filesystem& x) {
            zpl::SetAttr s;
            s.uid = 1000;
            s.gid = 50;
            return x.setattr(files[size_t(i)], s);
        }));
    // Project IDs.
    for (int i = 20; i < 25; ++i)
        OK(call(fs, true, [&](Filesystem& x) {
            zpl::SetAttr s;
            s.projid = 7;
            return x.setattr(files[size_t(i)], s);
        }));
    OK(p->sync());
    auto rep = call(fs, false, [](Filesystem& x) { return x.check(); });
    OK(rep);
    for (const auto& pr : rep->problems) uzt::fail(__FILE__, __LINE__, pr);
    CHECK(rep->userSpace.count("3e8"));
    CHECK_EQ(rep->userSpace.at("obj-3e8"), uint64_t(20));
    CHECK_EQ(rep->groupSpace.at("obj-32"), uint64_t(20));
    CHECK_EQ(rep->projectSpace.at("obj-7"), uint64_t(5));
    // Deletes take their charge away.
    for (int i = 0; i < 40; i += 2)
        OK(call(fs, true, [&](Filesystem& x) { return x.unlink(root, "f" + std::to_string(i)); }));
    OK(p->sync());
    rep = call(fs, false, [](Filesystem& x) { return x.check(); });
    for (const auto& pr : rep->problems) uzt::fail(__FILE__, __LINE__, pr);
    CHECK_EQ(rep->userSpace.at("obj-3e8"), uint64_t(10));
    h->reset();
    CHECK_POOL(*p);
    // Pool root (created before the features): flags 0x1, charged without counts.
    auto hr = p->openFilesystem("zat", false);
    auto r2 = mk(**hr, rootOf(**hr), "late", zpl::kIfReg | 0600);
    OK(r2);
    OK(p->sync());
    CHECK_FS(**hr);
    hr->reset();
    OK(p->exportPool());
    p = importRw(disk, "zat");
    auto h3 = p->openFilesystem("zat/fs", false);
    CHECK_FS(**h3);
    h3->reset();
    OK(p->exportPool());
    p.reset();
    (void)registry().destroyRamDisk(disk.substr(4));
}

// zfs create -o, -p, case-insensitive and mixed filesystems (S35 §4.3), destroy.
TEST(zpl_create_options_and_destroy) {
    auto disk = ramDisk("opt");
    auto p = newPool("zop", disk);
    dsl::WritablePool::FilesystemOptions fo;
    fo.props = {{"casesensitivity", "insensitive"}, {"recordsize", "16K"}, {"compression", "on"}};
    ERRCODE(p->createFilesystem("zop/a/b/ci", fo), UZFS_ENOENT);
    fo.parents = true;
    OK(p->createFilesystem("zop/a/b/ci", fo));
    auto h = p->openFilesystem("zop/a/b/ci", false);
    OK(h);
    auto& fs = **h;
    const uint64_t root = rootOf(fs);
    auto f = mk(fs, root, "Readme.TXT", zpl::kIfReg | 0644);
    OK(f);
    auto l = look(fs, root, "README.txt");
    OK(l);
    CHECK_EQ(*l, *f);
    ERRCODE(mk(fs, root, "readme.txt", zpl::kIfReg | 0644), UZFS_EEXIST);
    // Case-only rename on an insensitive filesystem renames the entry.
    OK(call(fs, true, [&](Filesystem& x) { return x.rename(root, "readme.txt", root, "README.TXT"); }));
    std::string stored;
    OK(call(fs, false, [&](Filesystem& x) { return x.lookup(root, "readme.txt", zpl::NameMatch::Ordinary, &stored); }));
    CHECK_EQ(stored, std::string("README.TXT"));
    // recordsize 16K: a big file's block size.
    auto big = mk(fs, root, "big", zpl::kIfReg | 0644);
    OK(put(fs, *big, 0, pattern(100000, 77)));
    CHECK_EQ(stat(fs, *big)->blockSize, uint32_t(16384));
    CHECK_FS(fs);
    h->reset();
    // Mixed: case variants coexist; a case-insensitive request finds one.
    dsl::WritablePool::FilesystemOptions mo;
    mo.props = {{"casesensitivity", "mixed"}};
    OK(p->createFilesystem("zop/mixed", mo));
    auto hm = p->openFilesystem("zop/mixed", false);
    auto& mfs = **hm;
    auto m1 = mk(mfs, rootOf(mfs), "Makefile", zpl::kIfReg | 0644);
    auto m2 = mk(mfs, rootOf(mfs), "makefile", zpl::kIfReg | 0644);
    OK(m1);
    OK(m2);
    auto ml = look(mfs, rootOf(mfs), "MAKEFILE", zpl::NameMatch::CaseInsensitive);
    OK(ml);
    CHECK(*ml == *m1 || *ml == *m2);
    ERRCODE(look(mfs, rootOf(mfs), "MAKEFILE"), UZFS_ENOENT);
    CHECK_FS(mfs);
    hm->reset();
    // Children inherit the parent's name rules (S33 §5.2).
    OK(p->createFilesystem("zop/a/b/ci/child", {}));
    auto hc = p->openFilesystem("zop/a/b/ci/child", true);
    auto cs = call(**hc, false, [](Filesystem& x) -> Result<uint64_t> { return x.casesensitivity(); });
    CHECK_EQ(*cs, uint64_t(1));
    hc->reset();
    ERRCODE(p->destroyVolume("zop/a/b/ci"), UZFS_EBUSY);
    OK(p->destroyVolume("zop/a/b/ci/child"));
    OK(p->destroyVolume("zop/a/b/ci"));
    OK(p->destroyVolume("zop/mixed"));
    CHECK_POOL(*p);
    OK(p->exportPool());
    p = importRw(disk, "zop");
    auto ds = p->datasets();
    OK(ds);
    std::set<std::string> left;
    for (const auto& d : *ds) left.insert(d.name);
    CHECK(left == (std::set<std::string>{"zop", "zop/a", "zop/a/b"}));
    CHECK_POOL(*p);
    OK(p->exportPool());
    p.reset();
    (void)registry().destroyRamDisk(disk.substr(4));
}

// Snapshots read through the file layer; writes to them are refused; the
// head moves on (S33 §5.5 .zfs/snapshot is presented by the layers above).
TEST(zpl_snapshots) {
    auto disk = ramDisk("snap");
    auto p = newPool("zsn", disk);
    OK(p->createFilesystem("zsn/fs", {}));
    auto h = p->openFilesystem("zsn/fs", false);
    const uint64_t root = rootOf(**h);
    auto f = mk(**h, root, "keep", zpl::kIfReg | 0644);
    OK(put(**h, *f, 0, pattern(50000, 1)));
    OK(p->createSnapshot("zsn/fs@one"));
    OK(put(**h, *f, 0, pattern(50000, 2)));
    auto g = mk(**h, root, "later", zpl::kIfReg | 0644);
    OK(g);
    OK(call(**h, true, [&](Filesystem& x) { return x.unlink(root, "keep"); }));
    auto s = p->openFilesystem("zsn/fs@one", false);
    OK(s);
    CHECK((*s)->readOnly());
    auto sf = look(**s, rootOf(**s), "keep");
    OK(sf);
    auto data = readAll(**s, *sf);
    OK(data);
    CHECK(*data == pattern(50000, 1));
    CHECK(names(**s, rootOf(**s)) == std::set<std::string>{"keep"});
    ERRCODE(mk(**s, rootOf(**s), "x", zpl::kIfReg | 0644), UZFS_EROFS);
    CHECK_FS(**s);
    OK(p->sync());
    CHECK_FS(**h);
    s->reset();
    h->reset();
    CHECK_POOL(*p);
    // Rollback brings the snapshot's tree back to the head.
    OK(p->rollback("zsn/fs@one"));
    auto h2 = p->openFilesystem("zsn/fs", false);
    CHECK(names(**h2, rootOf(**h2)) == std::set<std::string>{"keep"});
    auto k2 = mk(**h2, rootOf(**h2), "after-rollback", zpl::kIfReg | 0644);
    OK(k2);
    CHECK_FS(**h2);
    h2->reset();
    CHECK_POOL(*p);
    OK(p->exportPool());
    p.reset();
    (void)registry().destroyRamDisk(disk.substr(4));
}

// dnodesize=auto with large_dnode: 1024-byte dnodes, feature active.
TEST(zpl_large_dnodes) {
    auto disk = ramDisk("dn");
    auto p = newPool("zdn", disk);
    OK(p->upgradeFeatures());
    dsl::WritablePool::FilesystemOptions fo;
    fo.props = {{"dnodesize", "auto"}};
    OK(p->createFilesystem("zdn/fs", fo));
    auto h = p->openFilesystem("zdn/fs", false);
    auto& fs = **h;
    const uint64_t root = rootOf(fs);
    std::vector<uint64_t> objs;
    for (int i = 0; i < 100; ++i) {
        auto f = mk(fs, root, "n" + std::to_string(i), (i % 10 ? zpl::kIfReg : zpl::kIfDir) | 0755);
        OK(f);
        objs.push_back(*f);
        OK(call(fs, true, [&](Filesystem& x) { return x.setXattr(*f, "user.tag", pattern(200, uint32_t(i))); }));
    }
    auto info = call(fs, false, [&](Filesystem& x) { return x.objects().info(objs[5]); });
    OK(info);
    CHECK_EQ(info->slots(), uint32_t(2));
    // Removing every third and creating more reuses the freed slot pairs after sync.
    for (int i = 0; i < 100; i += 3)
        OK(call(fs, true, [&](Filesystem& x) {
            return (i % 10) ? x.unlink(root, "n" + std::to_string(i)) : x.rmdir(root, "n" + std::to_string(i));
        }));
    OK(p->sync());
    for (int i = 0; i < 30; ++i) OK(mk(fs, root, "m" + std::to_string(i), zpl::kIfReg | 0644));
    OK(p->sync());
    CHECK_FS(fs);
    auto states = p->featureStates();
    bool active = false;
    for (auto& [n, st] : states)
        if (n == "large_dnode" && st == "active") active = true;
    CHECK(active);
    h->reset();
    CHECK_POOL(*p);
    OK(p->exportPool());
    p = importRw(disk, "zdn");
    auto h2 = p->openFilesystem("zdn/fs", false);
    CHECK_FS(**h2);
    h2->reset();
    OK(p->exportPool());
    p.reset();
    (void)registry().destroyRamDisk(disk.substr(4));
}

// Many files: fat directories, thousands of objects, re-import, checks.
TEST(zpl_many_files) {
    auto disk = ramDisk("many", 512ULL << 20);
    auto p = newPool("zma", disk);
    OK(p->upgradeFeatures());
    OK(p->createFilesystem("zma/fs", {}));
    auto h = p->openFilesystem("zma/fs", false);
    auto& fs = **h;
    const uint64_t root = rootOf(fs);
    std::map<std::string, std::vector<uint8_t>> expect;
    for (int d = 0; d < 5; ++d) {
        auto dir = mk(fs, root, "dir" + std::to_string(d), zpl::kIfDir | 0755);
        OK(dir);
        for (int i = 0; i < 600; ++i) {
            const std::string n = "file-with-a-reasonably-long-name-" + std::to_string(i);
            auto f = mk(fs, *dir, n, zpl::kIfReg | 0644);
            OK(f);
            auto data = pattern(size_t((i * 37) % 3000), uint32_t(d * 1000 + i));
            if (!data.empty()) OK(put(fs, *f, 0, data));
            expect["dir" + std::to_string(d) + "/" + n] = data;
        }
        if (d % 2) OK(p->sync());
    }
    OK(p->sync());
    CHECK_FS(fs);
    h->reset();
    OK(p->exportPool());
    p = importRw(disk, "zma");
    auto h2 = p->openFilesystem("zma/fs", true);
    size_t checked = 0;
    for (const auto& [path, data] : expect) {
        if (checked++ % 7) continue;
        auto slash = path.find('/');
        auto dir = look(**h2, rootOf(**h2), path.substr(0, slash));
        OK(dir);
        auto f = look(**h2, *dir, path.substr(slash + 1));
        OK(f);
        auto back = readAll(**h2, *f);
        OK(back);
        CHECK(*back == data);
    }
    auto cnt = call(**h2, false, [&](Filesystem& x) -> Result<uint64_t> {
        auto d = x.lookup(x.root(), "dir3");
        if (!d) return d.error();
        return x.entryCount(*d);
    });
    CHECK_EQ(*cnt, uint64_t(600));
    CHECK_FS(**h2);
    h2->reset();
    CHECK_POOL(*p);
    OK(p->exportPool());
    p.reset();
    (void)registry().destroyRamDisk(disk.substr(4));
}

// setattr: times, DOS flags, immutable refusals.
TEST(zpl_setattr_flags) {
    auto disk = ramDisk("sat");
    auto p = newPool("zsa", disk);
    auto h = p->openFilesystem("zsa", false);
    auto& fs = **h;
    const uint64_t root = rootOf(fs);
    auto f = mk(fs, root, "f", zpl::kIfReg | 0644);
    zpl::Timespec t{1700000000, 123456789};
    OK(call(fs, true, [&](Filesystem& x) {
        zpl::SetAttr s;
        s.mtime = t;
        s.atime = t;
        s.crtime = zpl::Timespec{1600000000, 5};
        s.flags = zpl::zflag::kHidden | zpl::zflag::kSystem;
        return x.setattr(*f, s);
    }));
    auto a = stat(fs, *f);
    CHECK(a->mtime == t);
    CHECK(a->crtime == (zpl::Timespec{1600000000, 5}));
    CHECK(a->flags & zpl::zflag::kHidden);
    CHECK(a->flags & zpl::zflag::kSystem);
    OK(call(fs, true, [&](Filesystem& x) {
        zpl::SetAttr s;
        s.flags = zpl::zflag::kImmutable;
        return x.setattr(*f, s);
    }));
    ERRCODE(put(fs, *f, 0, pattern(10, 1)), UZFS_EPERM);
    ERRCODE(call(fs, true, [&](Filesystem& x) { return x.unlink(root, "f"); }), UZFS_EPERM);
    OK(call(fs, true, [&](Filesystem& x) {
        zpl::SetAttr s;
        s.flags = 0;
        return x.setattr(*f, s);
    }));
    OK(put(fs, *f, 0, pattern(10, 1)));
    CHECK_FS(fs);
    h->reset();
    OK(p->exportPool());
    p.reset();
    (void)registry().destroyRamDisk(disk.substr(4));
}

// A micro directory converted to fat keeps every earlier entry reachable.
TEST(zpl_fat_conversion_lookup) {
    auto disk = ramDisk("fat");
    auto p = newPool("zfa", disk);
    auto h = p->openFilesystem("zfa", false);
    auto& fs = **h;
    const uint64_t root = rootOf(fs);
    std::vector<std::pair<std::string, uint64_t>> made;
    for (int i = 0; i < 5; ++i) {
        auto f = mk(fs, root, "early" + std::to_string(i), zpl::kIfReg | 0644);
        OK(f);
        made.emplace_back("early" + std::to_string(i), *f);
    }
    auto lng = mk(fs, root, std::string(120, 'q'), zpl::kIfReg | 0644);
    OK(lng);
    made.emplace_back(std::string(120, 'q'), *lng);
    for (int i = 0; i < 300; ++i) {
        auto f = mk(fs, root, "late" + std::to_string(i), zpl::kIfReg | 0644);
        OK(f);
        made.emplace_back("late" + std::to_string(i), *f);
    }
    for (const auto& [n, o] : made) {
        auto l = look(fs, root, n);
        OK(l);
        if (l) CHECK_EQ(*l, o);
    }
    OK(p->sync());
    for (const auto& [n, o] : made) {
        auto l = look(fs, root, n);
        OK(l);
    }
    CHECK_FS(fs);
    h->reset();
    OK(p->exportPool());
    p.reset();
    (void)registry().destroyRamDisk(disk.substr(4));
}

// S35 §5.2.4: the text preparation's worked examples, and Hangul.
TEST(zpl_text_preparation_vectors) {
    struct V { std::string in; uint64_t flags; std::string out; };
    const V vs[] = {
        {"Readme.TXT", 0x02, "README.TXT"},
        {"\xC3\xA9", 0x10, "e\xCC\x81"},
        {"e\xCC\x81", 0x50, "\xC3\xA9"},
        {"\xC3\xA9", 0x12, "E\xCC\x81"},
        {"\xEF\xAC\x81", 0x60, "fi"},
        {"\xEF\xAC\x81", 0x50, "\xEF\xAC\x81"},
        {"stra\xC3\x9F" "e", 0x02, "STRA\xC3\x9F" "E"},
        {"\xC7\x86", 0x02, "\xC7\x84"},
        {"a\xFF" "b", 0x02, "A\xFF" "B"},
        {"\xED\x95\x9C", 0x10, "\xE1\x84\x92\xE1\x85\xA1\xE1\x86\xAB"},   // U+D55C → L V T
        {"\xE1\x84\x92\xE1\x85\xA1\xE1\x86\xAB", 0x50, "\xED\x95\x9C"},
        {"caf\xC3\xA9.txt", 0x52, "CAF\xC3\x89.TXT"},
        {"o\xCC\x88\xCC\xA3", 0x50, "\xE1\xBB\x8D\xCC\x88"},   // canonical order then composition (U+1ECD U+0308)
    };
    for (const auto& v : vs) {
        auto r = zap::zapPrepareName(v.in, v.flags);
        if (!r) {
            uzt::fail(__FILE__, __LINE__, "prepare failed for flags " + std::to_string(v.flags));
            continue;
        }
        if (*r != v.out) uzt::fail(__FILE__, __LINE__, "prepared form differs for flags " + std::to_string(v.flags));
    }
}

// Non-ASCII names in normalising and case-insensitive filesystems.
TEST(zpl_unicode_names) {
    auto disk = ramDisk("uni");
    auto p = newPool("zun", disk);
    dsl::WritablePool::FilesystemOptions fo;
    fo.props = {{"casesensitivity", "insensitive"}, {"normalization", "formD"}};
    OK(p->createFilesystem("zun/ci", fo));
    auto h = p->openFilesystem("zun/ci", false);
    auto& fs = **h;
    const uint64_t root = rootOf(fs);
    auto f = mk(fs, root, "Caf\xC3\xA9.txt", zpl::kIfReg | 0644);   // NFC é
    OK(f);
    auto l = look(fs, root, "CAFE\xCC\x81.TXT");                     // NFD É, other case
    OK(l);
    if (l) CHECK_EQ(*l, *f);
    ERRCODE(mk(fs, root, "cafe\xCC\x81.txt", zpl::kIfReg | 0644), UZFS_EEXIST);
    std::string stored;
    OK(call(fs, false, [&](Filesystem& x) { return x.lookup(root, "caf\xC3\xA9.TXT", zpl::NameMatch::Ordinary, &stored); }));
    CHECK_EQ(stored, std::string("Caf\xC3\xA9.txt"));
    auto d = mk(fs, root, "\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E", zpl::kIfDir | 0755);
    OK(d);
    for (int i = 0; i < 80; ++i) OK(mk(fs, *d, "\xC3\xBC" "ber-" + std::to_string(i) + "-\xC3\xA5", zpl::kIfReg | 0644));
    // Case-only rename with non-ASCII letters.
    OK(call(fs, true, [&](Filesystem& x) { return x.rename(root, "caf\xC3\xA9.txt", root, "CAF\xC3\x89.TXT"); }));
    OK(call(fs, false, [&](Filesystem& x) { return x.lookup(root, "cafe\xCC\x81.txt", zpl::NameMatch::Ordinary, &stored); }));
    CHECK_EQ(stored, std::string("CAF\xC3\x89.TXT"));
    CHECK_EQ(names(fs, *d).size(), size_t(80));
    OK(call(fs, true, [&](Filesystem& x) { return x.unlink(*d, "\xC3\x9C" "BER-7-\xC3\x85"); }));
    CHECK_EQ(names(fs, *d).size(), size_t(79));
    CHECK_FS(fs);
    h->reset();
    CHECK_POOL(*p);
    OK(p->exportPool());
    p.reset();
    (void)registry().destroyRamDisk(disk.substr(4));
}

// S37 §2.4, §4.4 and S20 §6.8–6.9: quotas set through zfs set, reported by
// zfs get, enforced with EDQUOT; the master-node properties in zfs get.
TEST(zpl_quotas_and_properties) {
    auto disk = ramDisk("quota");
    auto p = newPool("zqu", disk);
    OK(p->upgradeFeatures());
    dsl::WritablePool::FilesystemOptions fo;
    fo.props = {{"casesensitivity", "mixed"}, {"normalization", "formC"}};
    OK(p->createFilesystem("zqu/fs", fo));
    auto get = [&](const std::string& ds, const std::string& prop) -> std::string {
        auto v = p->getProperties(ds, {prop});
        if (!v || v->empty()) return "?";
        return (*v)[0].parsable + "/" + (*v)[0].source;
    };
    CHECK_EQ(get("zqu/fs", "casesensitivity"), std::string("mixed/-"));
    CHECK_EQ(get("zqu/fs", "normalization"), std::string("formC/-"));
    CHECK_EQ(get("zqu/fs", "utf8only"), std::string("on/-"));
    CHECK_EQ(get("zqu/fs", "version"), std::string("5/-"));
    CHECK_EQ(get("zqu", "casesensitivity"), std::string("sensitive/-"));
    ERRCODE(p->setProperties("zqu/fs", {{"casesensitivity", "sensitive"}}), UZFS_EINVAL);
    OK(p->setProperties("zqu/fs", {{"userquota@1000", "1M"}, {"userobjquota@2000", "3"}, {"groupquota@50", "3M"}}));
    CHECK_EQ(get("zqu/fs", "userquota@1000"), std::string("1048576/local"));
    CHECK_EQ(get("zqu/fs", "userquota@1001"), std::string("none/-"));
    CHECK_EQ(get("zqu/fs", "userobjquota@2000"), std::string("3/local"));
    auto h = p->openFilesystem("zqu/fs", false);
    auto& fs = **h;
    const uint64_t root = rootOf(fs);
    auto f = call(fs, true, [&](Filesystem& x) {
        zpl::CreateArgs a;
        a.uid = 1000;
        a.gid = 50;
        return x.create(root, "big", a);
    });
    OK(f);
    OK(put(fs, *f, 0, pattern(700000, 1)));
    OK(p->sync());
    OK(put(fs, *f, 700000, pattern(700000, 2)));
    OK(p->sync());
    ERRCODE(put(fs, *f, 1400000, pattern(1000, 3)), UZFS_EDQUOT);   // user 1000 over 1M
    auto used = get("zqu/fs", "userused@1000");
    CHECK(used.rfind("14", 0) == 0);   // about 1.4 MB charged
    // Object quota: 3 objects for user 2000.
    for (int i = 0; i < 3; ++i)
        OK(call(fs, true, [&](Filesystem& x) {
            zpl::CreateArgs a;
            a.uid = 2000;
            return x.create(root, "o" + std::to_string(i), a);
        }));
    OK(p->sync());
    ERRCODE(call(fs, true, [&](Filesystem& x) {
                zpl::CreateArgs a;
                a.uid = 2000;
                return x.create(root, "one-too-many", a);
            }),
            UZFS_EDQUOT);
    // Removing the quota lifts the limit.
    OK(p->setProperties("zqu/fs", {{"userquota@1000", "none"}, {"userobjquota@2000", "none"}}));
    OK(put(fs, *f, 1400000, pattern(1000, 3)));
    CHECK_EQ(get("zqu/fs", "userquota@1000"), std::string("none/-"));
    // refquota of the dataset (S20 §6.9).
    OK(p->setProperties("zqu/fs", {{"refquota", "3M"}}));
    auto g = mk(fs, root, "fill", zpl::kIfReg | 0644);
    OK(g);
    bool quotaHit = false;
    for (int i = 0; i < 20 && !quotaHit; ++i) {
        const auto data = pattern(262144, uint32_t(i));
        auto w = fs.run([&](Filesystem& x) -> Result<void> {   // as uzfs_fs_write: the bytes count against the room
            auto n = x.write(*g, uint64_t(i) * 262144, data);
            if (!n) return n.error();
            return {};
        }, true, data.size());
        if (!w) {
            CHECK_EQ(w.error().code, int(UZFS_EDQUOT));
            quotaHit = true;
        }
        OK(p->sync());
    }
    CHECK(quotaHit);
    CHECK_FS(fs);
    h->reset();
    CHECK_POOL(*p);
    OK(p->exportPool());
    p = importRw(disk, "zqu");
    CHECK_EQ(get("zqu/fs", "groupquota@50"), std::string("3145728/local"));
    OK(p->exportPool());
    p.reset();
    (void)registry().destroyRamDisk(disk.substr(4));
}
