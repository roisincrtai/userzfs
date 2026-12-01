// mkpool — creates a pool with libuserzfs's writer on file devices, makes
// volumes, writes pseudo-random data into them (twice, through a read-write
// re-import), exports, and prints the SHA-256 of every volume's contents.
// The output is what native ZFS must then find (tests/golden/check-written.sh).
//
//   mkpool NAME LAYOUT DIR COUNT SIZE [VOL:SIZE:BLOCK ...]
//     LAYOUT  stripe | mirror | raidz1 | raidz2 | raidz3
//     DIR     folder for the device files d0.img ... (created)
//     SIZE    bytes per device file (suffix K, M, G)
//
//   mkpool --snap NAME LAYOUT DIR COUNT SIZE
//     one volume with snapshots, a rollback, a clone with a snapshot, and
//     snapshot destroys; prints the SHA-256 of every remaining volume,
//     clone and snapshot.
//
//   mkpool --promote NAME LAYOUT DIR COUNT SIZE
//     volumes with snapshots and clones, then renames (in place, moved under
//     a filesystem clone of the root, snapshots single and recursive) and a
//     promotion of a clone that has its own snapshot, renamed afterwards;
//     prints the SHA-256 of every remaining volume, clone and snapshot
//     under its final name.
//
//   mkpool --fs NAME DIR SIZE / --fs-manifest NAME DIR / --fs-reopen NAME DIR
//     filesystems (mkpool_fs.cpp).
//
//   mkpool --reopen NAME DIR
//     imports the pool in DIR (e.g. written by native ZFS since) read-write,
//     writes into every volume, exports, prints the SHA-256 of each volume.

#include "codec/sha2.h"
#include "dsl/writable_pool.h"
#include "platform/device.h"
#include "pool/pool_reader.h"

#include <algorithm>
#include <cstdlib>
#include <cstdio>
#include <map>
#include <cstring>
#include <random>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

using namespace userzfs;

namespace {

uint64_t parseSize(const std::string& s) {
    char* end = nullptr;
    uint64_t v = std::strtoull(s.c_str(), &end, 10);
    switch (end && *end ? *end : 0) {
    case 'K': case 'k': return v << 10;
    case 'M': case 'm': return v << 20;
    case 'G': case 'g': return v << 30;
    default: return v;
    }
}

[[noreturn]] void die(const std::string& m) {
    std::fprintf(stderr, "mkpool: %s\n", m.c_str());
    std::exit(1);
}

struct Vol { std::string name; uint64_t size; uint32_t block; std::vector<uint8_t> image; };

void scribble(dsl::WritableVolume& v, Vol& vol, uint32_t seed, int writes) {
    std::mt19937_64 rng(seed);
    for (int i = 0; i < writes; ++i) {
        uint64_t len = 1 + rng() % (256 * 1024);
        if (len > vol.size) len = vol.size;
        uint64_t off = rng() % (vol.size - len + 1);
        if (i % 3 == 0) off -= off % vol.block;   // some aligned writes
        std::vector<uint8_t> d(len);
        for (auto& b : d) b = uint8_t(rng());
        if (i % 7 == 0) std::fill(d.begin(), d.end(), 0);   // zero runs make holes
        if (auto r = v.write(off, d); !r) die("write: " + r.error().message);
        std::memcpy(vol.image.data() + off, d.data(), len);
        if (i % 25 == 24)
            if (auto r = v.flush(); !r) die("flush: " + r.error().message);
    }
    if (auto r = v.flush(); !r) die("flush: " + r.error().message);
    std::vector<uint8_t> back(vol.size);
    if (auto r = v.read(0, back); !r) die("read: " + r.error().message);
    if (back != vol.image) die("read-back mismatch on " + vol.name);
}

} // namespace

int reopen(const std::string& name, const std::string& dir, bool snaps = false);

int reopen(const std::string& name, const std::string& dir, bool snaps) {
    std::vector<std::string> files;
    for (int i = 0; i < 64; ++i) {
        std::string f = dir + "/d" + std::to_string(i) + ".img";
        struct stat st;
        if (::stat(f.c_str(), &st) != 0) break;
        files.push_back(f);
    }
    auto pools = pool::findPools(pool::readLabels(files));
    const pool::PoolCandidate* c = nullptr;
    for (const auto& x : pools)
        if (x.name == name) c = &x;
    if (!c) die("pool " + name + " not found in " + dir);
    auto p = dsl::WritablePool::open(*c);
    if (!p) die("open: " + p.error().message);
    auto list = (*p)->datasets();
    if (!list) die("datasets: " + list.error().message);
    std::vector<Vol> vols;
    uint32_t seed = 500;
    for (const auto& i : *list) {
        if (i.kind != dsl::DatasetKind::Volume) continue;
        auto h = (*p)->openVolume(i.name, false);
        if (!h) die("open " + i.name + ": " + h.error().message);
        Vol v{i.name, (*h)->size(), (*h)->blockSize(), std::vector<uint8_t>((*h)->size())};
        if (auto r = (*h)->read(0, v.image); !r) die("read: " + r.error().message);
        if (snaps) {
            // Snapshot, write, snapshot, write, destroy the first, keep the second.
            const std::string a = i.name + "@ua", b = i.name + "@ub";
            if (auto r = (*p)->createSnapshot(a); !r) die("snapshot: " + r.error().message);
            scribble(**h, v, seed++, 20);
            if (auto r = (*p)->createSnapshot(b); !r) die("snapshot: " + r.error().message);
            Vol kept{b, v.size, v.block, v.image};
            scribble(**h, v, seed++, 20);
            if (auto r = (*p)->destroySnapshot(a); !r) die("destroy snapshot: " + r.error().message);
            vols.push_back(std::move(kept));
        } else {
            scribble(**h, v, seed++, 30);
        }
        vols.push_back(std::move(v));
    }
    if (snaps) {
        auto inv = (*p)->checkInvariants();
        if (!inv) die("invariants: " + inv.error().message);
        for (const auto& m : *inv) die("invariant: " + m);
    }
    if (auto r = (*p)->exportPool(); !r) die("export: " + r.error().message);
    for (const auto& v : vols) {
        codec::Sha256 h;
        h.update(v.image.data(), v.image.size());
        uint8_t d[32];
        h.finish(d);
        for (uint8_t b : d) std::printf("%02x", b);
        std::printf("  %s\n", v.name.c_str());
    }
    return 0;
}

int snapScenario(const std::string& name, const std::string& layout, const std::string& dir, int count, uint64_t size) {
    ::mkdir(dir.c_str(), 0755);
    std::vector<std::string> files;
    for (int i = 0; i < count; ++i) {
        std::string f = dir + "/d" + std::to_string(i) + ".img";
        ::unlink(f.c_str());
        if (auto r = platform::createFileDevice(f, size); !r) die(f + ": " + r.error().message);
        files.push_back(f);
    }
    dsl::CreateOptions o;
    o.name = name;
    o.hostname = "userzfs-test";
    if (layout == "stripe") for (const auto& f : files) o.tops.push_back({"file", {f}});
    else o.tops.push_back({layout, files});
    auto p = dsl::WritablePool::create(o);
    if (!p) die("create: " + p.error().message);
    auto& w = **p;
    std::map<std::string, std::vector<uint8_t>> img;
    auto ok = [](Result<void> r, const char* what) { if (!r) die(std::string(what) + ": " + r.error().message); };
    auto write = [&](const std::string& v, uint32_t seed, int n) {
        auto h = w.openVolume(v, false);
        if (!h) die("open " + v + ": " + h.error().message);
        Vol vol{v, (*h)->size(), (*h)->blockSize(), img[v]};
        scribble(**h, vol, seed, n);
        img[v] = vol.image;
    };
    const std::string V = name + "/vol", C = name + "/clone";
    ok(w.createVolume(V, 16 << 20, 8192), "create volume");
    img[V].assign(16 << 20, 0);
    write(V, 11, 30);
    ok(w.createSnapshot(V + "@a"), "snapshot a"); img[V + "@a"] = img[V];
    write(V, 12, 30);
    ok(w.createSnapshot(V + "@b"), "snapshot b"); img[V + "@b"] = img[V];
    write(V, 13, 30);
    ok(w.createSnapshot(V + "@c"), "snapshot c"); img[V + "@c"] = img[V];
    write(V, 14, 20);
    ok(w.rollback(V + "@c"), "rollback"); img[V] = img[V + "@c"];
    write(V, 15, 20);
    ok(w.cloneSnapshot(V + "@b", C), "clone"); img[C] = img[V + "@b"];
    write(C, 16, 20);
    ok(w.createSnapshot(C + "@x"), "snapshot x"); img[C + "@x"] = img[C];
    write(C, 17, 10);
    ok(w.destroySnapshot(V + "@c"), "destroy c"); img.erase(V + "@c");
    write(V, 18, 20);
    auto inv = w.checkInvariants();
    if (!inv) die("invariants: " + inv.error().message);
    for (const auto& m : *inv) die("invariant: " + m);
    ok(w.exportPool(), "export");
    for (const auto& [n, data] : img) {
        codec::Sha256 h;
        h.update(data.data(), data.size());
        uint8_t d[32];
        h.finish(d);
        for (uint8_t b : d) std::printf("%02x", b);
        std::printf("  %s\n", n.c_str());
    }
    return 0;
}

int promoteScenario(const std::string& name, const std::string& layout, const std::string& dir, int count, uint64_t size) {
    ::mkdir(dir.c_str(), 0755);
    std::vector<std::string> files;
    for (int i = 0; i < count; ++i) {
        std::string f = dir + "/d" + std::to_string(i) + ".img";
        ::unlink(f.c_str());
        if (auto r = platform::createFileDevice(f, size); !r) die(f + ": " + r.error().message);
        files.push_back(f);
    }
    dsl::CreateOptions o;
    o.name = name;
    o.hostname = "userzfs-test";
    if (layout == "stripe") for (const auto& f : files) o.tops.push_back({"file", {f}});
    else o.tops.push_back({layout, files});
    auto p = dsl::WritablePool::create(o);
    if (!p) die("create: " + p.error().message);
    auto& w = **p;
    std::map<std::string, std::vector<uint8_t>> img;
    auto ok = [](Result<void> r, const char* what) { if (!r) die(std::string(what) + ": " + r.error().message); };
    auto write = [&](const std::string& v, uint32_t seed, int n) {
        auto h = w.openVolume(v, false);
        if (!h) die("open " + v + ": " + h.error().message);
        Vol vol{v, (*h)->size(), (*h)->blockSize(), img[v]};
        scribble(**h, vol, seed, n);
        img[v] = vol.image;
    };
    auto rename = [&](const std::string& from, const std::string& to) {
        std::map<std::string, std::vector<uint8_t>> next;
        for (auto& [n, data] : img) {
            const bool hit = n == from || n.rfind(from + "/", 0) == 0 || n.rfind(from + "@", 0) == 0;
            next[hit ? to + n.substr(from.size()) : n] = std::move(data);
        }
        img = std::move(next);
    };
    auto check = [&](const char* step) {
        auto inv = w.checkInvariants();
        if (!inv) die(std::string(step) + ": invariants: " + inv.error().message);
        for (const auto& m : *inv) die(std::string(step) + ": invariant: " + m);
    };
    const std::string V = name + "/vol", C = name + "/clone", W = name + "/other";
    ok(w.createVolume(V, 16 << 20, 8192), "create volume");
    img[V].assign(16 << 20, 0);
    write(V, 21, 30);
    ok(w.createSnapshot(V + "@a"), "snapshot a"); img[V + "@a"] = img[V];
    write(V, 22, 30);
    ok(w.createSnapshot(V + "@b"), "snapshot b"); img[V + "@b"] = img[V];
    write(V, 23, 30);
    ok(w.createSnapshot(V + "@c"), "snapshot c"); img[V + "@c"] = img[V];
    write(V, 24, 20);
    ok(w.createVolume(W, 8 << 20, 16384), "create other");
    img[W].assign(8 << 20, 0);
    write(W, 25, 20);
    // A filesystem besides the root (a clone of its snapshot) to move into.
    ok(w.createSnapshot(name + "@base"), "snapshot of the root");
    ok(w.cloneSnapshot(name + "@base", name + "/fs"), "filesystem clone");
    // Renames: a volume in place, another moved, snapshots single and -r.
    ok(w.renameDataset(V, name + "/vol2"), "rename in place"); rename(V, name + "/vol2");
    const std::string V2 = name + "/vol2";
    ok(w.renameDataset(W, name + "/fs/other"), "move"); rename(W, name + "/fs/other");
    ok(w.createSnapshots({V2 + "@r", name + "/fs/other@r"}), "snapshots r");
    img[V2 + "@r"] = img[V2]; img[name + "/fs/other@r"] = img[name + "/fs/other"];
    ok(w.renameSnapshot(V2 + "@a", V2 + "@a1", false), "snapshot rename"); rename(V2 + "@a", V2 + "@a1");
    ok(w.renameSnapshot(name + "/fs/other@r", name + "/fs/other@r1", true), "snapshot rename -r");
    rename(name + "/fs/other@r", name + "/fs/other@r1");
    check("renames");
    // A clone of b with writes and a snapshot of its own, promoted.
    ok(w.cloneSnapshot(V2 + "@b", C), "clone"); img[C] = img[V2 + "@b"];
    write(C, 26, 20);
    ok(w.createSnapshot(C + "@x"), "snapshot x"); img[C + "@x"] = img[C];
    write(C, 27, 10);
    ok(w.promote(C), "promote"); rename(V2 + "@a1", C + "@a1"); rename(V2 + "@b", C + "@b");
    check("promote");
    write(V2, 28, 20);
    write(C, 29, 20);
    // (Not moved under fs: the native check destroys clones with -r, and
    // fs is one.)
    ok(w.renameDataset(C, name + "/promoted"), "rename the promoted clone"); rename(C, name + "/promoted");
    check("final");
    ok(w.exportPool(), "export");
    for (const auto& [n, data] : img) {
        codec::Sha256 h;
        h.update(data.data(), data.size());
        uint8_t d[32];
        h.finish(d);
        for (uint8_t b : d) std::printf("%02x", b);
        std::printf("  %s\n", n.c_str());
    }
    return 0;
}

int fsScenario(const std::string& name, const std::string& dir, uint64_t size);   // mkpool_fs.cpp
int fsManifest(const std::string& name, const std::string& dir);
int fsReopen(const std::string& name, const std::string& dir);
int fsReplay(const std::string& name, const std::string& dir);

int main(int argc, char** argv) {
    if (argc == 5 && std::string(argv[1]) == "--fs") return fsScenario(argv[2], argv[3], parseSize(argv[4]));
    if (argc == 4 && std::string(argv[1]) == "--fs-manifest") return fsManifest(argv[2], argv[3]);
    if (argc == 4 && std::string(argv[1]) == "--fs-reopen") return fsReopen(argv[2], argv[3]);
    if (argc == 4 && std::string(argv[1]) == "--fs-replay") return fsReplay(argv[2], argv[3]);
    if (argc == 4 && std::string(argv[1]) == "--reopen") return reopen(argv[2], argv[3]);
    if (argc == 4 && std::string(argv[1]) == "--reopen-snap") return reopen(argv[2], argv[3], true);
    if (argc == 7 && std::string(argv[1]) == "--promote")
        return promoteScenario(argv[2], argv[3], argv[4], std::atoi(argv[5]), parseSize(argv[6]));
    if (argc == 7 && std::string(argv[1]) == "--snap")
        return snapScenario(argv[2], argv[3], argv[4], std::atoi(argv[5]), parseSize(argv[6]));
    if (argc < 6) die("usage: mkpool NAME LAYOUT DIR COUNT SIZE [VOL:SIZE:BLOCK ...]");
    std::string name = argv[1], layout = argv[2], dir = argv[3];
    int count = std::atoi(argv[4]);
    uint64_t size = parseSize(argv[5]);
    ::mkdir(dir.c_str(), 0755);
    std::vector<std::string> files;
    for (int i = 0; i < count; ++i) {
        std::string f = dir + "/d" + std::to_string(i) + ".img";
        ::unlink(f.c_str());
        if (auto r = platform::createFileDevice(f, size); !r) die(f + ": " + r.error().message);
        files.push_back(f);
    }
    dsl::CreateOptions o;
    o.name = name;
    o.hostname = "userzfs-test";
    if (layout == "stripe")
        for (const auto& f : files) o.tops.push_back({"file", {f}});
    else
        o.tops.push_back({layout, files});
    std::vector<Vol> vols;
    for (int i = 6; i < argc; ++i) {
        std::string a = argv[i];
        auto c1 = a.find(':'), c2 = a.rfind(':');
        if (c1 == std::string::npos || c2 == c1) die("bad volume spec " + a);
        Vol v{name + "/" + a.substr(0, c1), parseSize(a.substr(c1 + 1, c2 - c1 - 1)),
              static_cast<uint32_t>(parseSize(a.substr(c2 + 1))), {}};
        v.image.assign(v.size, 0);
        vols.push_back(std::move(v));
    }
    {
        auto p = dsl::WritablePool::create(o);
        if (!p) die("create: " + p.error().message);
        uint32_t seed = 1;
        // A scratch volume, filled and destroyed: its space must come back.
        {
            Vol tmp{name + "/scratch", 8 << 20, 16384, std::vector<uint8_t>(8 << 20)};
            if (auto r = (*p)->createVolume(tmp.name, tmp.size, tmp.block); !r) die("create scratch: " + r.error().message);
            auto h = (*p)->openVolume(tmp.name, false);
            if (!h) die("open scratch: " + h.error().message);
            scribble(**h, tmp, 999, 20);
            h->reset();
            if (auto r = (*p)->destroyVolume(tmp.name); !r) die("destroy scratch: " + r.error().message);
        }
        for (auto& v : vols) {
            if (auto r = (*p)->createVolume(v.name, v.size, v.block); !r) die("create " + v.name + ": " + r.error().message);
            auto h = (*p)->openVolume(v.name, false);
            if (!h) die("open " + v.name + ": " + h.error().message);
            scribble(**h, v, seed++, 60);
        }
        if (auto r = (*p)->exportPool(); !r) die("export: " + r.error().message);
    }
    {
        auto pools = pool::findPools(pool::readLabels(files));
        const pool::PoolCandidate* c = nullptr;
        for (const auto& x : pools)
            if (x.name == name) c = &x;
        if (!c) die("pool not found after export");
        auto p = dsl::WritablePool::open(*c);
        if (!p) die("reopen: " + p.error().message);
        uint32_t seed = 100;
        for (auto& v : vols) {
            auto h = (*p)->openVolume(v.name, false);
            if (!h) die("open " + v.name + ": " + h.error().message);
            scribble(**h, v, seed++, 40);
        }
        if (auto r = (*p)->exportPool(); !r) die("export: " + r.error().message);
    }
    for (const auto& v : vols) {
        codec::Sha256 h;
        h.update(v.image.data(), v.image.size());
        uint8_t d[32];
        h.finish(d);
        for (uint8_t b : d) std::printf("%02x", b);
        std::printf("  %s\n", v.name.c_str());
    }
    return 0;
}
