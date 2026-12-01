// test_zpl_golden.cpp — filesystems made by stock OpenZFS (golden pools,
// testdata/golden/fs-pools from make-native-fs.sh, and the files of the
// older golden pools): every object read back exactly as the stock tools
// saw it (fs.manifest / files.sha256), every invariant holding, writes into
// stock filesystems (large dnodes, project accounting, legacy znodes of an
// upgraded filesystem), and the refusal to write a dataset whose intent log
// was never replayed.  All test names start with "zpl_golden_".

#include "golden.h"
#include "test.h"

#include "codec/sha2.h"
#include "dmu/objset.h"
#include "dsl/dsl_records.h"
#include "dsl/pool_view.h"
#include "dsl/writable_pool.h"
#include "platform/device.h"
#include "pool/pool_reader.h"
#include "zpl/zpl.h"

#include <algorithm>
#include <fstream>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <sstream>

using namespace userzfs;
using zpl::Filesystem;

namespace {

std::string shaHex(const std::vector<uint8_t>& v) { return uzt::sha256Hex(v.data(), v.size()); }

// The manifest line format of tests/golden/fs-manifest.py.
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
            static const std::map<uint64_t, char> types = {{zpl::kIfReg, 'f'}, {zpl::kIfDir, 'd'}, {zpl::kIfLnk, 'l'}, {zpl::kIfChr, 'c'},
                                                           {zpl::kIfBlk, 'b'}, {zpl::kIfIfo, 'p'}, {zpl::kIfSock, 's'}};
            const char type = types.count(a->mode & zpl::kIfMt) ? types.at(a->mode & zpl::kIfMt) : '?';
            std::string content = "-";
            if (type == 'f') {
                std::vector<uint8_t> data(a->size);
                auto n = fs.read(e.object, 0, data);
                if (!n) return n.error();
                content = shaHex(data);
            } else if (type == 'l') {
                auto t = fs.readlink(e.object);
                if (!t) return t.error();
                content = *t;
            }
            auto names = fs.listXattrs(e.object);
            if (!names) return names.error();
            std::vector<std::string> parts;
            for (std::string n : *names) {
                if (n.rfind("system.", 0) == 0 || n.rfind("security.", 0) == 0 || n.rfind("trusted.", 0) == 0) continue;
                auto v = fs.getXattr(e.object, n);
                if (!v) return v.error();
                if (n.rfind("user.", 0) == 0) n = n.substr(5);
                parts.push_back(n + "=" + shaHex(*v));
            }
            std::sort(parts.begin(), parts.end());
            std::string xs = "-";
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

std::unique_ptr<dsl::PoolView> openView(const std::vector<std::string>& devices, const std::string& name) {
    for (const auto& c : pool::findPools(pool::readLabels(devices))) {
        if (c.name != name) continue;
        auto r = pool::PoolReader::open(c);
        if (!r) {
            uzt::fail(__FILE__, __LINE__, name + ": " + r.error().message);
            return nullptr;
        }
        auto v = dsl::PoolView::open(std::move(*r));
        if (!v) {
            uzt::fail(__FILE__, __LINE__, name + ": " + v.error().message);
            return nullptr;
        }
        return std::move(*v);
    }
    uzt::fail(__FILE__, __LINE__, "pool " + name + " not found");
    return nullptr;
}

// Every filesystem and filesystem snapshot of a read-only pool, opened.
struct OpenFs {
    std::string name;
    std::unique_ptr<dmu::ObjectSet> os;
    std::unique_ptr<write::ObjectWriter> objs;
    std::unique_ptr<Filesystem> fs;
};
std::vector<OpenFs> filesystems(dsl::PoolView& v) {
    std::vector<OpenFs> out;
    auto all = v.datasets();
    if (!all) {
        uzt::fail(__FILE__, __LINE__, all.error().message);
        return out;
    }
    for (const auto& d : *all) {
        if (d.kind == dsl::DatasetKind::Volume || d.volumeSnapshot) continue;
        auto dn = v.mos().dnode(d.object);
        if (!dn) continue;
        auto rec = dsl::DatasetRecord::decode(dn->info().bonus, dn->info().order);
        if (!rec || rec->rootBp.isHole()) continue;
        OpenFs o;
        o.name = d.name;
        auto os = dmu::ObjectSet::open(v.blocks(), rec->rootBp);
        if (!os) {
            uzt::fail(__FILE__, __LINE__, d.name + ": " + os.error().message);
            continue;
        }
        o.os = std::move(*os);
        o.objs = zpl::readOnlyObjects(*o.os);
        zpl::FsParams p;
        p.readOnly = true;
        p.poolVersion = v.version();
        auto fs = Filesystem::open(*o.objs, p);
        if (!fs) {
            uzt::fail(__FILE__, __LINE__, d.name + ": open: " + fs.error().message);
            continue;
        }
        o.fs = std::move(*fs);
        out.push_back(std::move(o));
    }
    return out;
}

std::vector<std::string> readLines(const std::string& path) {
    std::ifstream f(path);
    std::vector<std::string> out;
    for (std::string l; std::getline(f, l);)
        if (!l.empty()) out.push_back(l);
    return out;
}

void expectClean(Filesystem& fs, const std::string& name, int line) {
    auto rep = fs.check();
    if (!rep) {
        uzt::fail(__FILE__, line, name + ": check: " + rep.error().message);
        return;
    }
    for (const auto& p : rep->problems) uzt::fail(__FILE__, line, name + ": " + p);
}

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

} // namespace

// Stock-made filesystems read back exactly as the stock tools saw them
// (SA and legacy znodes of ZPL 1-5, spill blocks, SA and directory xattrs,
// POSIX ACL xattrs, devices, sockets, FIFOs, hard links, name rules with
// non-ASCII names, a snapshot with a queued object), every invariant holding.
TEST(zpl_golden_stock_manifests) {
    for (const char* name : {"g-fs", "g-fsv"}) {
        const auto& g = uzt::loadGolden(name, "fs-pools");
        auto v = openView(g.devices, name);
        if (!v) continue;
        auto expect = readLines(g.dir + "/fs.manifest");
        std::set<std::string> listed;   // datasets the stock tools could mount
        for (const auto& l : expect) listed.insert(l.substr(0, l.find(":/")));
        std::vector<std::string> lines;
        size_t opened = 0;
        for (auto& o : filesystems(*v)) {
            ++opened;
            expectClean(*o.fs, o.name, __LINE__);
            if (!listed.count(o.name)) continue;
            auto r = manifest(*o.fs, o.name, lines);
            if (!r) uzt::fail(__FILE__, __LINE__, o.name + ": " + r.error().message);
        }
        CHECK(opened >= 6);
        std::sort(lines.begin(), lines.end());
        CHECK_EQ(lines.size(), expect.size());
        for (size_t i = 0, j = 0; i < lines.size() || j < expect.size();) {
            if (j >= expect.size() || (i < lines.size() && lines[i] < expect[j])) {
                uzt::fail(__FILE__, __LINE__, std::string(name) + ": extra: " + lines[i++]);
            } else if (i >= lines.size() || expect[j] < lines[i]) {
                uzt::fail(__FILE__, __LINE__, std::string(name) + ": missing: " + expect[j++]);
            } else {
                ++i, ++j;
            }
        }
    }
}

// The files of the older golden pools (files.sha256 of make-golden.sh).
TEST(zpl_golden_files_sha256) {
    size_t checked = 0;
    for (const auto& name : uzt::goldenPools()) {
        const auto& g = uzt::loadGolden(name);
        auto lines = readLines(g.dir + "/files.sha256");
        if (lines.empty()) continue;
        auto v = openView(g.devices, name);
        if (!v) continue;
        auto list = filesystems(*v);
        std::map<std::string, Filesystem*> byName;
        for (auto& o : list) byName[o.name] = o.fs.get();
        for (const auto& l : lines) {
            const auto sp = l.find("  ");
            const std::string sha = l.substr(0, sp), rest = l.substr(sp + 2);
            const auto colon = rest.find(":/");
            const std::string ds = rest.substr(0, colon), path = rest.substr(colon + 2);
            auto it = byName.find(ds);
            if (it == byName.end()) {
                uzt::fail(__FILE__, __LINE__, name + ": no filesystem " + ds);
                continue;
            }
            Filesystem& fs = *it->second;
            uint64_t cur = fs.root();
            bool found = true;
            std::stringstream ss(path);
            for (std::string c; std::getline(ss, c, '/');) {
                auto n = fs.lookup(cur, c);
                if (!n) {
                    uzt::fail(__FILE__, __LINE__, rest + ": " + n.error().message);
                    found = false;
                    break;
                }
                cur = *n;
            }
            if (!found) continue;
            auto a = fs.getattr(cur);
            if (!a) {
                uzt::fail(__FILE__, __LINE__, rest + ": " + a.error().message);
                continue;
            }
            std::vector<uint8_t> data(a->size);
            auto n = fs.read(cur, 0, data);
            if (!n) uzt::fail(__FILE__, __LINE__, rest + ": " + n.error().message);
            if (shaHex(data) != sha) uzt::fail(__FILE__, __LINE__, rest + ": sha256 differs");
            ++checked;
        }
        for (auto& o : list)
            if (o.name.find('@') == std::string::npos && o.name.find('/') == std::string::npos) expectClean(*o.fs, o.name, __LINE__);
    }
    CHECK(checked > 3000);
}

// S17 §5.4, §5.5: logs left unreplayed by stock ZFS (filesystem and volume)
// are claimed at import and replayed at the first modification; the result
// equals what stock ZFS makes of the same log (fs.replayed.manifest,
// volumes.replayed.sha256; times of replayed writes differ by nature).
TEST(zpl_golden_replay) {
    const auto& g = uzt::loadGolden("g-zil", "fs-pools");
    auto devices = uzt::loadGoldenCopy("g-zil", "zil", "fs-pools");
    std::optional<pool::PoolCandidate> cand;
    for (const auto& c : pool::findPools(pool::readLabels(devices)))
        if (c.name == "g-zil") cand = c;
    CHECK(cand.has_value());
    if (!cand) return;
    {
        auto p = dsl::WritablePool::open(*cand);
        if (!p) {
            uzt::fail(__FILE__, __LINE__, "import: " + p.error().message);
            return;
        }
        auto rw = (*p)->openFilesystem("g-zil/fs", false);
        CHECK(rw.ok());
        if (rw) {
            auto r = (*rw)->run([](Filesystem&) -> Result<void> { return {}; }, true);   // replays
            if (!r) uzt::fail(__FILE__, __LINE__, "replay: " + r.error().message);
            rw->reset();
        }
        auto vol = (*p)->openVolume("g-zil/vol", false);
        CHECK(vol.ok());
        if (vol) vol->reset();
        auto bad = (*p)->checkInvariants();
        CHECK(bad.ok());
        if (bad)
            for (const auto& b : *bad) uzt::fail(__FILE__, __LINE__, "pool: " + b);
        CHECK((*p)->exportPool().ok());
    }
    auto v = openView(devices, "g-zil");
    if (!v) return;
    std::vector<std::string> lines;
    for (auto& o : filesystems(*v)) {
        if (o.name != "g-zil/fs") continue;
        CHECK(manifest(*o.fs, o.name, lines).ok());
        expectClean(*o.fs, o.name, __LINE__);
    }
    auto noTime = [](const std::string& l) {   // all fields but the mtime (8th)
        std::vector<std::string> f;
        std::stringstream ss(l);
        for (std::string x; std::getline(ss, x, '\t');) f.push_back(x);
        std::string out;
        for (size_t i = 0; i < f.size(); ++i)
            if (i != 7) out += f[i] + "\t";
        return out;
    };
    std::sort(lines.begin(), lines.end());
    auto expect = readLines(g.dir + "/fs.replayed.manifest");
    CHECK_EQ(lines.size(), expect.size());
    for (size_t i = 0; i < std::min(lines.size(), expect.size()); ++i)
        if (noTime(lines[i]) != noTime(expect[i])) uzt::fail(__FILE__, __LINE__, "replayed: " + lines[i] + " vs " + expect[i]);
    auto vexp = readLines(g.dir + "/volumes.replayed.sha256");
    CHECK_EQ(vexp.size(), size_t(1));
    auto vr = v->openVolume("g-zil/vol");
    CHECK(vr.ok());
    if (vr && !vexp.empty()) {
        std::vector<uint8_t> all((*vr)->size());
        CHECK((*vr)->read(0, all).ok());
        CHECK_EQ(shaHex(all), vexp[0].substr(0, vexp[0].find(' ')));
    }
    v.reset();
    for (const auto& d : devices) (void)platform::DeviceRegistry::instance().destroyRamDisk(d.substr(4));
}

// Writes into stock-made filesystems: large dnodes with project accounting,
// an upgraded filesystem whose legacy znodes are converted to SA (S34 §5.7),
// refusals for ZPL 4 and for directories with names this library cannot
// prepare, then the invariants and a re-import.
TEST(zpl_golden_write_stock) {
    auto devices = uzt::loadGoldenCopy("g-fs", "w", "fs-pools");
    std::optional<pool::PoolCandidate> cand;
    for (const auto& c : pool::findPools(pool::readLabels(devices)))
        if (c.name == "g-fs") cand = c;
    CHECK(cand.has_value());
    if (!cand) return;
    auto p = dsl::WritablePool::open(*cand);
    if (!p) {
        uzt::fail(__FILE__, __LINE__, "import: " + p.error().message);
        return;
    }
    auto data = std::vector<uint8_t>(123456, 0x5a);
    // g-fs/dq was rolled back, unmounted, to a snapshot holding a queued
    // object: the first modification drains it (S33 §5.4).
    {
        auto h = (*p)->openFilesystem("g-fs/dq", false);
        CHECK(h.ok());
        if (h) {
            auto before = call(**h, false, [](Filesystem& fs) -> Result<uint64_t> { return fs.entryCount(fs.deleteQueue()); });
            CHECK(before.ok() && *before == 1);
            auto w = call(**h, true, [](Filesystem& fs) -> Result<uint64_t> {
                zpl::CreateArgs a;
                return fs.create(fs.root(), "after-drain", a);
            });
            CHECK(w.ok());
            auto after = call(**h, false, [](Filesystem& fs) -> Result<uint64_t> { return fs.entryCount(fs.deleteQueue()); });
            CHECK(after.ok() && *after == 0);
            h->reset();
        }
    }
    for (const char* fsName : {"g-fs/sa", "g-fs/up", "g-fs/dirx"}) {
        auto h = (*p)->openFilesystem(fsName, false);
        if (!h) {
            uzt::fail(__FILE__, __LINE__, std::string(fsName) + ": " + h.error().message);
            continue;
        }
        auto r = call(**h, true, [&](Filesystem& fs) -> Result<void> {
            const uint64_t root = fs.root();
            zpl::CreateArgs a;
            auto f = fs.create(root, "written-by-userzfs", a);
            if (!f) return f.error();
            if (auto w = fs.write(*f, 0, data); !w) return w.error();
            if (auto x = fs.setXattr(*f, "user.mine", std::vector<uint8_t>(5000, 1)); !x) return x;
            for (const char* old : {"odd-1500", "xattrs", "a", "link-short", "hard1"}) {   // stock objects (legacy in up)
                auto o = fs.lookup(root, old);
                if (!o) return o.error();
                zpl::SetAttr s;
                s.mode = 0700;
                s.uid = 4321;
                if (auto q = fs.setattr(*o, s); !q) return q;
                if (std::string(old) != "link-short")
                    if (auto q = fs.setXattr(*o, "added", std::vector<uint8_t>(100, 2)); !q) return q;
            }
            if (auto q = fs.rename(root, "hard1", root, "hard1-renamed"); !q) return q;
            if (auto q = fs.unlink(root, "empty"); !q) return q;
            return fs.rename(root, "a", root, "a-moved");
        });
        if (!r) uzt::fail(__FILE__, __LINE__, std::string(fsName) + ": " + r.error().message);
        h->reset();
    }
    // Refusals leave nothing behind.
    {
        auto h = (*p)->openFilesystem("g-fs/v4", false);
        CHECK(h.ok());
        if (h) {
            auto r = call(**h, true, [](Filesystem& fs) {
                zpl::CreateArgs a;
                return fs.create(fs.root(), "x", a);
            });
            CHECK(!r);
            h->reset();
        }
        // Names stock ZFS made in normalising, case-insensitive filesystems
        // are found under other forms, and new ones are created next to them.
        for (const char* fsName : {"g-fs/ci", "g-fs/formd", "g-fs/kc", "g-fs/mixed"}) {
            auto c = (*p)->openFilesystem(fsName, false);
            CHECK(c.ok());
            if (!c) continue;
            const bool ci = std::string(fsName) != "g-fs/formd";
            const zpl::NameMatch m = std::string(fsName) == "g-fs/mixed" ? zpl::NameMatch::CaseInsensitive : zpl::NameMatch::Ordinary;
            auto r = call(**c, true, [&](Filesystem& fs) -> Result<void> {
                // résumé-nfc stored composed: found decomposed (and upper-case where insensitive).
                const bool norm = fs.normalization() != 0;   // only a normalisation form matches other forms
                const std::string q = norm ? (ci ? "RE\xCC\x81SUME\xCC\x81-NFC" : "re\xCC\x81sume\xCC\x81-nfc") : "R\xC3\x89SUM\xC3\x89-NFC";
                auto a = fs.lookup(fs.root(), q, m);
                if (!a) return a.error();
                auto d = fs.lookup(fs.root(), "\xC3\xA9t\xC3\xA9-dir", m);
                if (!d) return d.error();
                auto f = fs.lookup(*d, ci ? "F\xC3\x9CR-17" : "fu\xCC\x88r-17", m);
                const bool dupRefused = norm;
                if (!f) return f.error();
                zpl::CreateArgs ca;
                auto n = fs.create(fs.root(), "userzfs-\xC3\xA0-\xE4\xB8\xAD\xE6\x96\x87", ca);
                if (!n) return n.error();
                auto dup = fs.create(fs.root(), "userzfs-a\xCC\x80-\xE4\xB8\xAD\xE6\x96\x87", ca);
                if (dupRefused && dup) return makeError(UZFS_EINVAL, "a name equal after normalisation was created twice");
                if (!dupRefused && !dup) return dup.error();
                return fs.rename(*d, ci ? "F\xC3\x9CR-18" : "f\xC3\xBCr-18", fs.root(), "moved-f\xC3\xBCr-18", 0, m);
            });
            if (!r) uzt::fail(__FILE__, __LINE__, std::string(fsName) + ": " + r.error().message);
            c->reset();
        }
    }
    CHECK((*p)->sync().ok());
    for (const char* fsName : {"g-fs/sa", "g-fs/up", "g-fs/dirx", "g-fs/ci", "g-fs/formd", "g-fs/kc", "g-fs/mixed", "g-fs/v4", "g-fs/dq"}) {
        auto h = (*p)->openFilesystem(fsName, true);
        if (!h) continue;
        auto rep = call(**h, false, [](Filesystem& fs) { return fs.check(); });
        if (!rep) uzt::fail(__FILE__, __LINE__, std::string(fsName) + ": " + rep.error().message);
        else
            for (const auto& pr : rep->problems) uzt::fail(__FILE__, __LINE__, std::string(fsName) + ": " + pr);
        h->reset();
    }
    auto bad = (*p)->checkInvariants();
    CHECK(bad.ok());
    if (bad)
        for (const auto& b : *bad) uzt::fail(__FILE__, __LINE__, "pool: " + b);
    CHECK((*p)->exportPool().ok());
    p->reset();
    // Re-import read-only: the converted objects read as SA, contents intact.
    auto v = openView(devices, "g-fs");
    if (v) {
        for (auto& o : filesystems(*v)) {
            if (o.name != "g-fs/up") continue;
            auto f = o.fs->lookup(o.fs->root(), "written-by-userzfs");
            CHECK(f.ok());
            auto a = o.fs->lookup(o.fs->root(), "odd-1500");
            CHECK(a.ok());
            if (a) {
                auto at = o.fs->getattr(*a);
                CHECK(at.ok());
                if (at) {
                    CHECK(!at->legacy);
                    CHECK_EQ(at->mode & 07777, uint64_t(0700));
                    CHECK_EQ(at->uid, uint64_t(4321));
                }
            }
            auto ln = o.fs->lookup(o.fs->root(), "link-short");
            if (ln) {
                auto at = o.fs->getattr(*ln);
                CHECK(at.ok() && at->legacy);   // symbolic links stay legacy (S34 §5.7)
            }
            expectClean(*o.fs, o.name, __LINE__);
        }
    }
    v.reset();
    for (const auto& d : devices) (void)platform::DeviceRegistry::instance().destroyRamDisk(d.substr(4));
}
