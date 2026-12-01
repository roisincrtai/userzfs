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
//   mkpool --reopen NAME DIR
//     imports the pool in DIR (e.g. written by native ZFS since) read-write,
//     writes into every volume, exports, prints the SHA-256 of each volume.

#include "codec/sha2.h"
#include "dsl/writable_pool.h"
#include "platform/device.h"
#include "pool/pool_reader.h"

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

int main(int argc, char** argv) {
    if (argc == 4 && std::string(argv[1]) == "--reopen") return reopen(argv[2], argv[3]);
    if (argc == 4 && std::string(argv[1]) == "--reopen-snap") return reopen(argv[2], argv[3], true);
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
