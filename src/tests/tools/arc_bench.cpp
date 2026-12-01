// arc_bench.cpp — read throughput of a volume with and without the ARC.
//
//   arc_bench [-s SIZE_MIB] [-c off|lz4|gzip] [-d ram|DIR] [-b VOLBLOCKSIZE]
//
// Creates a mirror pool on two RAM disks (or two files in DIR), writes a
// volume of SIZE MiB (half random, half compressible), exports, imports
// read-write and reads it back in several modes:
//   uncached    primarycache=none, prefetch off: every read verifies and
//               decompresses from the vdevs
//   cold+pf     empty ARC, prefetch on (sequential 128 KiB reads)
//   warm        everything resident (sequential 128 KiB reads)
//   rand4k-*    random 4 KiB reads over a hot quarter of the volume,
//               uncached and warm
// and prints MiB/s (or IOPS) for each.

#include "cache/arc.h"
#include "cache/prefetch.h"
#include "cache/tunables.h"
#include "dsl/writable_pool.h"
#include "platform/device.h"
#include "pool/pool_reader.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <random>
#include <string>
#include <vector>

using namespace userzfs;

namespace {

double now() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

[[noreturn]] void die(const std::string& what, const Error& e) {
    std::fprintf(stderr, "arc_bench: %s: %s\n", what.c_str(), e.message.c_str());
    std::exit(1);
}

} // namespace

int main(int argc, char** argv) {
    uint64_t sizeMiB = 256;
    std::string compression = "lz4", where = "ram";
    uint32_t vbs = 16384;
    for (int i = 1; i + 1 < argc; i += 2) {
        std::string a = argv[i];
        if (a == "-s") sizeMiB = std::strtoull(argv[i + 1], nullptr, 10);
        else if (a == "-c") compression = argv[i + 1];
        else if (a == "-d") where = argv[i + 1];
        else if (a == "-b") vbs = uint32_t(std::strtoul(argv[i + 1], nullptr, 10));
    }
    const uint64_t bytes = sizeMiB << 20;
    auto& reg = platform::DeviceRegistry::instance();
    std::vector<std::string> specs;
    const uint64_t devSize = std::max<uint64_t>(bytes * 2 + (256ull << 20), 512ull << 20);
    for (int i = 0; i < 2; ++i) {
        if (where == "ram") {
            const std::string n = "bench" + std::to_string(i);
            (void)reg.destroyRamDisk(n);
            if (auto r = reg.createRamDisk(n, devSize, 512); !r) die("ram disk", r.error());
            specs.push_back("ram:" + n);
        } else {
            const std::string p = where + "/bench" + std::to_string(i) + ".img";
            std::filesystem::remove(p);
            if (auto r = platform::createFileDevice(p, devSize); !r) die("file", r.error());
            specs.push_back(p);
        }
    }

    dsl::CreateOptions o;
    o.name = "bench";
    o.tops = {{"mirror", specs}};
    {
        auto p = dsl::WritablePool::create(o);
        if (!p) die("create", p.error());
        if (compression == "lz4" || compression == "zstd")
            if (auto u = (*p)->upgradeFeatures(); !u) die("upgrade", u.error());
        dsl::WritablePool::VolumeOptions vo;
        vo.props = {{"compression", compression}};
        if (auto r = (*p)->createVolume("bench/vol", bytes, vbs, vo); !r) die("volume", r.error());
        auto v = (*p)->openVolume("bench/vol", false);
        if (!v) die("open", v.error());
        std::mt19937_64 rng(1);
        std::vector<uint8_t> chunk(1 << 20);
        for (uint64_t off = 0; off < bytes; off += chunk.size()) {
            for (size_t i = 0; i < chunk.size(); i += 8) {
                const uint64_t x = (i / 4096) % 2 ? (off + i) / 4096 : rng();
                std::memcpy(chunk.data() + i, &x, 8);
            }
            if (auto r = (*v)->write(off, chunk); !r) die("write", r.error());
        }
        if (auto r = (*v)->flush(); !r) die("flush", r.error());
        v->reset();
        if (auto r = (*p)->exportPool(); !r) die("export", r.error());
    }
    auto cands = pool::findPools(pool::readLabels(specs));
    if (cands.empty()) die("import", makeError(UZFS_ENOENT, "pool not found"));
    auto w = dsl::WritablePool::open(cands.front());
    if (!w) die("import", w.error());
    auto vol = (*w)->openVolume("bench/vol", true);
    if (!vol) die("open", vol.error());
    std::printf("arc_bench: %llu MiB volume, compression=%s, volblocksize=%u, vdevs=%s, ARC max %llu MiB\n",
                (unsigned long long)sizeMiB, compression.c_str(), vbs, where.c_str(),
                (unsigned long long)(cache::effectiveArcMax() >> 20));

    std::vector<uint8_t> buf(128 << 10);
    auto seq = [&](const char* name) {
        const double t0 = now();
        for (uint64_t off = 0; off < bytes; off += buf.size())
            if (auto r = (*vol)->read(off, buf); !r) die("read", r.error());
        const double dt = now() - t0;
        std::printf("  %-12s %9.0f MiB/s\n", name, double(bytes >> 20) / dt);
    };
    auto rand4k = [&](const char* name, int n) {
        std::mt19937_64 rng(5);
        std::vector<uint8_t> small(4096);
        const uint64_t hot = bytes / 4;
        const double t0 = now();
        for (int i = 0; i < n; ++i)
            if (auto r = (*vol)->read((rng() % (hot / 4096)) * 4096, small); !r) die("read", r.error());
        const double dt = now() - t0;
        std::printf("  %-12s %9.0f IOPS (%.0f MiB/s)\n", name, n / dt, n * 4096.0 / dt / (1 << 20));
    };

    // Uncached: nothing kept, nothing read ahead.
    (void)cache::setTunable("zfs_prefetch_disable", 1);
    if (auto r = (*w)->setProperties("bench/vol", {{"primarycache", "none"}}); !r) die("set", r.error());
    cache::flushAll();
    seq("uncached");
    rand4k("rand4k-uncached", 100000);
    // Cached.
    if (auto r = (*w)->setProperties("bench/vol", {{"primarycache", "all"}}); !r) die("set", r.error());
    (void)cache::setTunable("zfs_prefetch_disable", 0);
    cache::flushAll();
    seq("cold+pf");
    seq("warm");
    rand4k("rand4k-warm", 400000);
    (void)cache::setTunable("zfs_prefetch_disable", 1);
    cache::flushAll();
    seq("cold-nopf");

    for (const auto& [k, v] : cache::Arc::global().stats())
        if (k == "hits" || k == "misses" || k == "size" || k == "demand_hit_predictive_prefetch")
            std::printf("  arcstats %-32s %llu\n", k.c_str(), (unsigned long long)v);
    vol->reset();
    (void)(*w)->exportPool();
    w->reset();
    for (const auto& s : specs) {
        if (s.rfind("ram:", 0) == 0) (void)reg.destroyRamDisk(s.substr(4));
        else std::filesystem::remove(s);
    }
    return 0;
}
