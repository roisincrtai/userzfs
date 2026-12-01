// test_cache.cpp — the ARC, prefetch and cache devices (cache/).  Policy
// tests drive a domain with synthetic block pointers; correctness tests run
// real pools with the cache on, off and limited.  All test names start
// with "arc_", "zfetch_" or "l2arc_".

#include "test.h"

#include "cache/arc.h"
#include "cache/l2arc.h"
#include "cache/prefetch.h"
#include "cache/tunables.h"
#include "codec/checksum.h"
#include "codec/compress.h"
#include "dsl/pool_view.h"
#include "dsl/writable_pool.h"
#include "platform/device.h"
#include "pool/pool_reader.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <list>
#include <random>
#include <thread>
#include <unordered_map>

using namespace userzfs;

namespace {

constexpr uint64_t MiB = 1ull << 20;

class NullSource final : public dmu::DvaSource {
public:
    dmu::TopLevelInfo topLevel(uint32_t) override { return {}; }
    Result<void> readDva(const format::Dva&, std::span<uint8_t>, int) override {
        return makeError(UZFS_EIO, "no device");
    }
};

// A block pointer for synthetic block n (16 KiB by default).
format::BlockPointer fakeBp(uint64_t n, uint64_t size = 16384, bool meta = false, uint64_t birth = 7) {
    format::BlockPointer bp;
    bp.dva[0] = format::Dva{uint32_t(n % 3), n * size * 4, size, false};
    bp.lsize = bp.psize = size;
    bp.compression = 2;   // off
    bp.checksum = 7;      // fletcher4
    bp.type = meta ? 10 : 23;   // dnode (metadata) or volume data
    bp.level = 0;
    bp.logicalBirth = birth;
    bp.cksum.w[0] = n * 2654435761u + birth;
    bp.cksum.w[1] = n;
    bp.words[0] = 1;   // not a hole
    return bp;
}

uint8_t fillOf(uint64_t n, uint64_t birth) { return uint8_t(n * 31 + birth); }

// Synthetic domain: reads count "disk" reads and return bytes derived from the block.
struct Harness {
    NullSource src;
    cache::Domain dom{src, 1234, "arc-test"};
    std::atomic<uint64_t> diskReads{0};

    bool read(uint64_t n, uint64_t size = 16384, bool meta = false, uint64_t birth = 7,
              const cache::CacheHints& h = {}) {
        auto bp = fakeBp(n, size, meta, birth);
        const uint64_t before = diskReads.load();
        auto r = dom.read(bp, h, false, [&](std::vector<uint8_t>*) -> Result<dmu::BlockData> {
            diskReads.fetch_add(1);
            return dmu::BlockData{std::make_shared<const std::vector<uint8_t>>(size_t(size), fillOf(n, birth)),
                                  ByteOrder::Little};
        });
        if (!r || r->size() != size || (*r->bytes)[0] != fillOf(n, birth) || (*r->bytes)[size - 1] != fillOf(n, birth))
            uzt::fail(__FILE__, __LINE__, "wrong bytes for block " + std::to_string(n));
        return diskReads.load() == before;   // hit
    }
};

uint64_t stat(const std::string& name) {
    for (const auto& [k, v] : cache::Arc::global().stats())
        if (k == name) return v;
    uzt::fail(__FILE__, __LINE__, "no arcstat " + name);
    return 0;
}

// Small ARC for a test; restores the defaults when it ends.
struct ArcSetup {
    explicit ArcSetup(uint64_t max) {
        cache::resetTunables();
        CHECK(cache::setTunable("zfs_arc_min", 0).ok());
        CHECK(cache::setTunable("zfs_arc_max", max).ok());
        CHECK(cache::setTunable("zfs_arc_min", std::min<uint64_t>(max, 1 * MiB)).ok());
        cache::setAvailableMemoryProbe([] { return uint64_t(1) << 40; });
        cache::Arc::global().setPromoteDelayMs(0);
        cache::Arc::global().resetForTesting();
    }
    ~ArcSetup() {
        cache::setAvailableMemoryProbe({});
        cache::Arc::global().setPromoteDelayMs(62);
        cache::resetTunables();
        cache::Arc::global().resetForTesting();
    }
};

// Reference LRU of the same byte capacity.
struct Lru {
    size_t cap;
    std::list<uint64_t> l;
    std::unordered_map<uint64_t, std::list<uint64_t>::iterator> m;
    bool access(uint64_t k) {
        auto it = m.find(k);
        if (it != m.end()) {
            l.splice(l.begin(), l, it->second);
            return true;
        }
        l.push_front(k);
        m[k] = l.begin();
        if (l.size() > cap) {
            m.erase(l.back());
            l.pop_back();
        }
        return false;
    }
};

class Zipf {
public:
    Zipf(uint64_t n, double s) : m_cdf(n) {
        double sum = 0;
        for (uint64_t i = 0; i < n; ++i) m_cdf[i] = (sum += 1.0 / std::pow(double(i + 1), s));
        for (auto& c : m_cdf) c /= sum;
    }
    uint64_t operator()(std::mt19937_64& rng) {
        const double u = std::uniform_real_distribution<double>(0, 1)(rng);
        return uint64_t(std::lower_bound(m_cdf.begin(), m_cdf.end(), u) - m_cdf.begin());
    }

private:
    std::vector<double> m_cdf;
};

} // namespace

// ---------------------------------------------------------------------------
// Policy

TEST(arc_hit_miss_and_stats) {
    ArcSetup s(16 * MiB);
    Harness h;
    const uint64_t hits0 = stat("hits"), misses0 = stat("misses");
    CHECK(!h.read(1));
    CHECK(h.read(1));
    CHECK(h.read(1));
    CHECK(!h.read(2));
    CHECK_EQ(stat("hits") - hits0, uint64_t(2));
    CHECK_EQ(stat("misses") - misses0, uint64_t(2));
    CHECK(stat("demand_data_hits") >= 2);
    CHECK(stat("mfu_size") >= 16384);   // block 1 was promoted
    CHECK(stat("size") <= stat("c"));
}

TEST(arc_identity_mismatch_is_a_miss) {
    ArcSetup s(16 * MiB);
    Harness h;
    CHECK(!h.read(5, 16384, false, 7));
    CHECK(h.read(5, 16384, false, 7));
    // Same DVA, another birth (freed and reused): must not hit.
    CHECK(!h.read(5, 16384, false, 9));
    CHECK(h.read(5, 16384, false, 9));
    CHECK(stat("stale_drops") >= 1);
    // Rewritten in place: same birth, other checksum.
    auto bp = fakeBp(5, 16384, false, 9);
    bp.cksum.w[2] = 99;
    CHECK(!cache::Arc::global().contains(h.dom, bp));
}

TEST(arc_limit_never_exceeded) {
    ArcSetup s(4 * MiB);
    Harness h;
    std::mt19937_64 rng(1);
    for (int i = 0; i < 20000; ++i) {
        const uint64_t n = rng() % 5000;
        const uint64_t size = 4096u << (rng() % 5);   // 4K..64K
        (void)h.read(n, size, (rng() & 7) == 0);
        const uint64_t sz = cache::Arc::global().size(), c = cache::Arc::global().c();
        if (sz > c || c > 4 * MiB) uzt::fail(__FILE__, __LINE__, "size " + std::to_string(sz) + " c " + std::to_string(c));
    }
    CHECK(stat("evictions") > 0);
    // Ghost bookkeeping stays bounded (|T1|+|B1| <= c, all <= 2c).
    CHECK(stat("mru_size") + stat("mru_ghost_size") <= stat("c") + 64 * 1024);
    CHECK(stat("mru_size") + stat("mfu_size") + stat("mru_ghost_size") + stat("mfu_ghost_size") <= 2 * stat("c") + 64 * 1024);
}

TEST(arc_scan_resistance) {
    // A hot set of half the cache, used repeatedly, survives a one-pass scan
    // of four times the cache; LRU loses all of it.
    ArcSetup s(8 * MiB);
    Harness h;
    const uint64_t cap = 8 * MiB / 16384;   // blocks
    const uint64_t hot = cap / 2;
    Lru lru{cap};
    for (int pass = 0; pass < 4; ++pass)
        for (uint64_t i = 0; i < hot; ++i) {
            (void)h.read(i);
            (void)lru.access(i);
        }
    for (uint64_t i = 0; i < 4 * cap; ++i) {
        (void)h.read(1000000 + i);
        (void)lru.access(1000000 + i);
    }
    uint64_t arcHits = 0, lruHits = 0;
    for (uint64_t i = 0; i < hot; ++i) {
        arcHits += h.read(i);
        lruHits += lru.access(i);
    }
    std::printf("      scan: hot-set hit rate ARC %.1f%%, LRU %.1f%%\n", 100.0 * arcHits / hot, 100.0 * lruHits / hot);
    CHECK(arcHits * 10 >= hot * 9);
    CHECK_EQ(lruHits, uint64_t(0));
}

TEST(arc_loop_pattern) {
    // A loop over 1.5 x the cache: LRU never hits; the ARC keeps part of
    // the loop in MFU once ghost hits show the re-use.
    ArcSetup s(8 * MiB);
    Harness h;
    const uint64_t cap = 8 * MiB / 16384, n = cap * 3 / 2;
    Lru lru{cap};
    uint64_t arcHits = 0, lruHits = 0, total = 0;
    for (int pass = 0; pass < 12; ++pass)
        for (uint64_t i = 0; i < n; ++i) {
            const bool a = h.read(i), l = lru.access(i);
            if (pass >= 4) {
                arcHits += a;
                lruHits += l;
                ++total;
            }
        }
    std::printf("      loop 1.5c: hit rate ARC %.1f%%, LRU %.1f%%\n", 100.0 * arcHits / total, 100.0 * lruHits / total);
    CHECK_EQ(lruHits, uint64_t(0));
    CHECK(arcHits * 100 >= total * 10);
}

TEST(arc_zipf_pattern) {
    ArcSetup s(8 * MiB);
    Harness h;
    const uint64_t cap = 8 * MiB / 16384;
    Lru lru{cap};
    Zipf z(cap * 20, 0.9);
    std::mt19937_64 rng(7);
    uint64_t arcHits = 0, lruHits = 0, total = 0;
    for (int i = 0; i < 200000; ++i) {
        const uint64_t k = z(rng);
        const bool a = h.read(k), l = lru.access(k);
        if (i >= 50000) {
            arcHits += a;
            lruHits += l;
            ++total;
        }
    }
    std::printf("      zipf 0.9 over 20c: hit rate ARC %.1f%%, LRU %.1f%%\n", 100.0 * arcHits / total, 100.0 * lruHits / total);
    CHECK(arcHits * 100 >= lruHits * 98);   // at least as good as LRU (2% slack)
    CHECK(arcHits * 100 >= total * 30);
}

// One round that produces ghost hits of one kind: a frequently used set of
// half the cache (MFU), a one-pass stream of the cache's size, then the
// stream's evicted half again (MRU ghost hits).  Returns the ghost hits seen.
static uint64_t ghostRound(Harness& h, uint64_t base, bool meta) {
    const uint64_t cap = cache::Arc::global().c() / 16384;
    const uint64_t g0 = stat("mru_ghost_hits") + stat("mfu_ghost_hits");
    for (int pass = 0; pass < 2; ++pass)
        for (uint64_t i = 0; i < cap / 2; ++i) (void)h.read(base + i, 16384, meta);
    for (uint64_t i = 0; i < cap; ++i) (void)h.read(base + 100000 + i, 16384, meta);
    for (uint64_t i = cap / 8; i < cap / 2; ++i) (void)h.read(base + 100000 + i, 16384, meta);
    return stat("mru_ghost_hits") + stat("mfu_ghost_hits") - g0;
}

TEST(arc_adaptation_moves_p) {
    ArcSetup s(4 * MiB);
    Harness h;
    const uint64_t cap = 4 * MiB / 16384;
    // MRU ghost hits (a stream re-referenced soon after eviction) raise p.
    const uint64_t p0 = cache::Arc::global().p(), g0 = stat("mru_ghost_hits");
    CHECK(ghostRound(h, 0, false) > 0);
    CHECK(stat("mru_ghost_hits") > g0);
    const uint64_t p1 = cache::Arc::global().p();
    CHECK(p1 > p0);
    // The MFU set lost ground to the larger MRU target; using it again gives
    // MFU ghost hits, which lower p.
    const uint64_t f0 = stat("mfu_ghost_hits");
    for (int pass = 0; pass < 3; ++pass)
        for (uint64_t i = 0; i < cap / 2; ++i) (void)h.read(i);
    std::printf("      p: %llu -> %llu -> %llu (c %llu)\n", (unsigned long long)p0, (unsigned long long)p1,
                (unsigned long long)cache::Arc::global().p(), (unsigned long long)cache::Arc::global().c());
    CHECK(stat("mfu_ghost_hits") > f0);
    CHECK(cache::Arc::global().p() < p1);
}

TEST(arc_meta_balance) {
    ArcSetup s(4 * MiB);
    Harness h;
    const uint64_t m0 = cache::Arc::global().metaFraction();
    CHECK(ghostRound(h, 0, true) > 0);
    const uint64_t m1 = cache::Arc::global().metaFraction();
    CHECK(m1 > m0);
    CHECK(ghostRound(h, 1000000, false) > 0);
    const uint64_t m2 = cache::Arc::global().metaFraction();
    std::printf("      metadata share (per mille): %llu -> %llu -> %llu\n", (unsigned long long)(m0 * 1000 >> 20),
                (unsigned long long)(m1 * 1000 >> 20), (unsigned long long)(m2 * 1000 >> 20));
    CHECK(m2 < m1);
    // With the default balance (500) data ghost hits move the share 5x less
    // than metadata ghost hits of the same size.
    CHECK((m1 - m0) > (m1 - m2) * 2);
}

TEST(arc_primarycache_policies) {
    ArcSetup s(16 * MiB);
    Harness h;
    cache::CacheHints none, meta;
    none.primary = cache::Policy::None;
    meta.primary = cache::Policy::Metadata;
    CHECK(!h.read(1, 16384, false, 7, none));
    CHECK(!h.read(1, 16384, false, 7, none));   // never kept
    CHECK(!h.read(2, 16384, false, 7, meta));
    CHECK(!h.read(2, 16384, false, 7, meta));   // data under metadata: not kept
    CHECK(!h.read(3, 16384, true, 7, meta));
    CHECK(h.read(3, 16384, true, 7, meta));     // metadata kept
}

TEST(arc_tunable_shrink_and_memory_pressure) {
    ArcSetup s(32 * MiB);
    Harness h;
    for (uint64_t i = 0; i < 32 * MiB / 16384; ++i) (void)h.read(i);
    CHECK(cache::Arc::global().size() > 24 * MiB);
    CHECK(cache::setTunable("zfs_arc_max", 8 * MiB).ok());   // evicts at once
    CHECK(cache::Arc::global().size() <= 8 * MiB);
    CHECK_EQ(stat("c_max"), 8 * MiB);
    CHECK(cache::setTunable("zfs_arc_max", 512 * 1024).error().code == UZFS_EINVAL);
    CHECK(cache::setTunable("zfs_arc_meta_balance", 0).error().code == UZFS_EINVAL);
    CHECK(cache::setTunable("no_such_tunable", 1).error().code == UZFS_ENOENT);
    CHECK_EQ(*cache::getTunable("vfs.zfs.arc.max"), 8 * MiB);   // FreeBSD spelling
    // Memory pressure: free memory below zfs_arc_sys_free shrinks c (not below c_min).
    CHECK(cache::setTunable("zfs_arc_max", 32 * MiB).ok());
    CHECK(cache::setTunable("zfs_arc_min", 4 * MiB).ok());
    CHECK(cache::setTunable("zfs_arc_sys_free", 64 * MiB).ok());
    cache::Arc::global().resetForTesting();
    for (uint64_t i = 0; i < 32 * MiB / 16384; ++i) (void)h.read(i);
    cache::setAvailableMemoryProbe([] { return uint64_t(16) * MiB; });
    const uint64_t throttle0 = stat("memory_throttle_count");
    for (int i = 0; i < 50; ++i) cache::Arc::global().reap();
    CHECK(stat("memory_throttle_count") > throttle0);
    CHECK_EQ(cache::Arc::global().c(), 4 * MiB);
    CHECK(cache::Arc::global().size() <= 4 * MiB);
    // No growth while pressure lasts or within zfs_arc_grow_retry.
    cache::setAvailableMemoryProbe([] { return uint64_t(1) << 40; });
    for (uint64_t i = 0; i < 1000; ++i) (void)h.read(50000 + i);
    CHECK_EQ(cache::Arc::global().c(), 4 * MiB);
}

TEST(arc_compressed_buffers) {
    ArcSetup s(16 * MiB);
    CHECK(cache::setTunable("zfs_compressed_arc_enabled", 1).ok());
    NullSource src;
    cache::Domain dom(src, 1, "cmp");
    std::vector<uint8_t> logical(16384);
    for (size_t i = 0; i < logical.size(); ++i) logical[i] = uint8_t((i / 64) & 0xff);
    std::vector<uint8_t> comp(16384);
    auto n = codec::compress(uint8_t(codec::CompressAlgo::Lz4), logical, comp, 0);
    CHECK(n.ok() && *n > 0 && *n < logical.size());
    comp.resize((*n + 511) / 512 * 512);
    auto bp = fakeBp(77);
    bp.compression = uint8_t(codec::CompressAlgo::Lz4);
    bp.psize = comp.size();
    int disk = 0;
    auto reader = [&](std::vector<uint8_t>* phys) -> Result<dmu::BlockData> {
        ++disk;
        if (phys) *phys = comp;
        return dmu::BlockData{std::make_shared<const std::vector<uint8_t>>(logical), ByteOrder::Little};
    };
    auto r1 = dom.read(bp, {}, false, reader);
    auto r2 = dom.read(bp, {}, false, reader);
    CHECK(r1.ok() && r2.ok());
    CHECK_EQ(disk, 1);
    CHECK(*r2->bytes == logical);
    CHECK(stat("size") < 16384);   // kept compressed
}

TEST(arc_concurrency_stress) {
    ArcSetup s(8 * MiB);
    Harness h;
    std::atomic<bool> stop{false};
    std::atomic<uint64_t> reads{0};
    std::vector<std::thread> ts;
    for (int t = 0; t < 8; ++t)
        ts.emplace_back([&, t] {
            std::mt19937_64 rng(uint64_t(t) * 977 + 1);
            Zipf z(4000, 0.8);
            while (!stop.load()) {
                const uint64_t n = z(rng);
                (void)h.read(n, 4096u << (n % 4), (n % 11) == 0);
                if ((rng() & 63) == 0) h.dom.freed(fakeBp(z(rng), 4096u << (n % 4)));
                reads.fetch_add(1);
            }
        });
    std::thread tuner([&] {
        for (int i = 0; i < 40 && !stop.load(); ++i) {
            (void)cache::setTunable("zfs_arc_max", (i & 1) ? 2 * MiB : 8 * MiB);
            cache::Arc::global().reap();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(600));
    stop = true;
    tuner.join();
    for (auto& t : ts) t.join();
    std::printf("      %llu concurrent reads\n", (unsigned long long)reads.load());
    CHECK(cache::Arc::global().size() <= cache::Arc::global().c() + 8 * 65536);
    CHECK(stat("hits") > 0);
}

// ---------------------------------------------------------------------------
// Prefetch streams

TEST(zfetch_sequential_stream) {
    ArcSetup s(16 * MiB);
    cache::Zfetch z;
    // First read creates a stream; the next sequential read prefetches,
    // and the distance doubles.
    CHECK(z.access(1, 5, 0, 1, 16384, 1000, 0).empty());
    auto a = z.access(1, 5, 1, 1, 16384, 1000, 0);
    CHECK(!a.empty() && a.front() == 2);
    auto b = z.access(1, 5, 2, 1, 16384, 1000, 0);
    CHECK(b.size() > a.size() || (!b.empty() && b.back() > a.back()));
    // Random reads create no prefetch.
    std::mt19937_64 rng(3);
    uint64_t issued = 0;
    for (int i = 0; i < 100; ++i) issued += z.access(2, 9, rng() % 100000, 1, 16384, ~uint64_t(0), 0).size();
    CHECK(issued < 20);
    // Reads larger than zfetch_array_rd_sz do not drive prefetch.
    CHECK(z.access(3, 1, 0, 128, 16384, 1000, 0).empty());
    CHECK(z.access(3, 1, 128, 128, 16384, 1000, 0).empty());
    // The window never passes max block id.
    for (uint64_t i = 0; i < 30; ++i)
        for (uint64_t id : z.access(4, 1, i, 1, 16384, 20, 0)) CHECK(id <= 20);
}

// ---------------------------------------------------------------------------
// Pools through the cache

namespace {

platform::DeviceRegistry& registry() { return platform::DeviceRegistry::instance(); }

std::vector<std::string> ramDisks(const std::string& tag, size_t count, uint64_t size = 256ULL << 20) {
    std::vector<std::string> specs;
    for (size_t i = 0; i < count; ++i) {
        const std::string name = "arc-" + tag + "-" + std::to_string(i);
        (void)registry().destroyRamDisk(name);
        CHECK(registry().createRamDisk(name, size, 512).ok());
        specs.push_back("ram:" + name);
    }
    return specs;
}

void dropRamDisks(const std::vector<std::string>& specs) {
    for (const auto& s : specs) (void)registry().destroyRamDisk(s.substr(4));
}

std::vector<uint8_t> semiRandom(size_t n, uint32_t seed) {
    // Compressible but not trivially: runs of random bytes and repeats.
    std::mt19937 rng(seed);
    std::vector<uint8_t> v(n);
    for (size_t i = 0; i < n; ++i) v[i] = (i / 32) % 3 == 0 ? uint8_t(rng()) : uint8_t(i / 512);
    return v;
}

struct PoolFixture {
    std::vector<std::string> specs;
    std::vector<uint8_t> data;
    std::string tag;
    PoolFixture(const std::string& t, uint64_t volBytes, const std::string& compression, uint32_t vbs = 16384) : tag(t) {
        specs = ramDisks(t, 2);
        dsl::CreateOptions o;
        o.name = "arc" + t;
        o.tops = {{"mirror", specs}};
        auto p = dsl::WritablePool::create(o);
        CHECK(p.ok());
        dsl::WritablePool::VolumeOptions vo;
        vo.props = {{"compression", compression}};
        CHECK((*p)->createVolume(o.name + "/vol", volBytes, vbs, vo).ok());
        data = semiRandom(volBytes, 42);
        auto v = (*p)->openVolume(o.name + "/vol", false);
        CHECK(v.ok());
        for (uint64_t off = 0; off < volBytes; off += 1 * MiB)
            CHECK((*v)->write(off, std::span<const uint8_t>(data).subspan(off, std::min<uint64_t>(MiB, volBytes - off))).ok());
        CHECK((*v)->flush().ok());
        v->reset();
        CHECK((*p)->exportPool().ok());
    }
    ~PoolFixture() { dropRamDisks(specs); }
    std::string name() const { return "arc" + tag; }
    std::unique_ptr<dsl::WritablePool> openRw() {
        auto pools = pool::findPools(pool::readLabels(specs));
        for (const auto& c : pools)
            if (c.name == name()) {
                auto w = dsl::WritablePool::open(c);
                if (!w) uzt::fail(__FILE__, __LINE__, w.error().message);
                return std::move(*w);
            }
        uzt::fail(__FILE__, __LINE__, "pool not found");
        return nullptr;
    }
    std::unique_ptr<dsl::PoolView> openRo() {
        auto pools = pool::findPools(pool::readLabels(specs));
        for (const auto& c : pools)
            if (c.name == name()) {
                auto r = pool::PoolReader::open(c);
                if (!r) uzt::fail(__FILE__, __LINE__, r.error().message);
                auto v = dsl::PoolView::open(std::move(*r));
                if (!v) uzt::fail(__FILE__, __LINE__, v.error().message);
                return std::move(*v);
            }
        uzt::fail(__FILE__, __LINE__, "pool not found");
        return nullptr;
    }
};

// Reads the whole volume in `chunk` pieces, sequentially then randomly, and
// compares with the expected bytes.
template <class Vol>
bool readsMatch(Vol& v, const std::vector<uint8_t>& expect, size_t chunk, uint32_t seed) {
    std::vector<uint8_t> buf(chunk);
    for (uint64_t off = 0; off + chunk <= expect.size(); off += chunk) {
        if (!v.read(off, buf).ok()) return false;
        if (std::memcmp(buf.data(), expect.data() + off, chunk) != 0) return false;
    }
    std::mt19937_64 rng(seed);
    for (int i = 0; i < 400; ++i) {
        const uint64_t off = (rng() % (expect.size() - chunk)) / 512 * 512;
        if (!v.read(off, buf).ok()) return false;
        if (std::memcmp(buf.data(), expect.data() + off, chunk) != 0) return false;
    }
    return true;
}

} // namespace

TEST(arc_pool_reads_identical_in_every_mode) {
    PoolFixture f("modes", 24 * MiB, "gzip");
    struct Mode {
        const char* name;
        uint64_t arcMax;
        int compressedArc;
        int prefetchDisable;
        const char* primarycache;
    };
    const Mode modes[] = {
        {"default", 0, 0, 0, "all"},       {"tiny arc", 2 * MiB, 0, 0, "all"},
        {"compressed arc", 0, 1, 0, "all"}, {"no prefetch", 0, 0, 1, "all"},
        {"primarycache=none", 0, 0, 0, "none"}, {"primarycache=metadata", 4 * MiB, 1, 0, "metadata"},
    };
    for (const Mode& m : modes) {
        ArcSetup s(m.arcMax ? m.arcMax : 256 * MiB);
        CHECK(cache::setTunable("zfs_compressed_arc_enabled", uint64_t(m.compressedArc)).ok());
        CHECK(cache::setTunable("zfs_prefetch_disable", uint64_t(m.prefetchDisable)).ok());
        {
            auto w = f.openRw();
            CHECK(w->setProperties(f.name() + "/vol", {{"primarycache", m.primarycache}}).ok());
            auto v = w->openVolume(f.name() + "/vol", true);
            CHECK(v.ok());
            const uint64_t h0 = stat("demand_data_hits");
            if (!readsMatch(**v, f.data, 4096, 1)) uzt::fail(__FILE__, __LINE__, std::string("rw mismatch: ") + m.name);
            if (!readsMatch(**v, f.data, 65536, 2)) uzt::fail(__FILE__, __LINE__, std::string("rw mismatch: ") + m.name);
            if (std::string(m.primarycache) == "all" && m.arcMax == 0)
                CHECK(stat("demand_data_hits") > h0);
            v->reset();
            CHECK(w->exportPool().ok());
        }
        {
            auto ro = f.openRo();
            auto v = ro->openVolume(f.name() + "/vol");
            CHECK(v.ok());
            if (!readsMatch(**v, f.data, 8192, 3)) uzt::fail(__FILE__, __LINE__, std::string("ro mismatch: ") + m.name);
            cache::flushAll();
            if (!readsMatch(**v, f.data, 8192, 4)) uzt::fail(__FILE__, __LINE__, std::string("ro mismatch after flush: ") + m.name);
        }
        CHECK(cache::Arc::global().size() <= cache::Arc::global().c());
    }
}

TEST(arc_pool_overwrites_never_serve_stale_data) {
    ArcSetup s(64 * MiB);
    PoolFixture f("stale", 8 * MiB, "off");
    auto w = f.openRw();
    auto v = w->openVolume(f.name() + "/vol", false);
    CHECK(v.ok());
    std::vector<uint8_t> expect = f.data;
    std::mt19937_64 rng(11);
    std::vector<uint8_t> buf(16384);
    for (int round = 0; round < 40; ++round) {
        // Overwrite some blocks, sometimes several times in one txg (in-place
        // rewrites), sync, and read everything back through the warm cache.
        for (int k = 0; k < 20; ++k) {
            const uint64_t off = (rng() % (expect.size() / 16384)) * 16384;
            for (auto& b : buf) b = uint8_t(rng());
            CHECK((*v)->write(off, buf).ok());
            std::memcpy(expect.data() + off, buf.data(), buf.size());
        }
        if (round % 3 != 2) CHECK((*v)->flush().ok());
        std::vector<uint8_t> all(expect.size());
        CHECK((*v)->read(0, all).ok());
        if (all != expect) uzt::fail(__FILE__, __LINE__, "stale data after round " + std::to_string(round));
    }
    CHECK(stat("invalidations") > 0);
    v->reset();
    CHECK(w->exportPool().ok());
    w.reset();
    auto ro = f.openRo();
    auto rv = ro->openVolume(f.name() + "/vol");
    std::vector<uint8_t> all(expect.size());
    CHECK((*rv)->read(0, all).ok());
    CHECK(all == expect);
}

TEST(arc_prefetch_hits_on_sequential_reads) {
    ArcSetup s(128 * MiB);
    PoolFixture f("pf", 32 * MiB, "off");
    auto ro = f.openRo();
    auto v = ro->openVolume(f.name() + "/vol");
    CHECK(v.ok());
    const uint64_t pre0 = stat("demand_hit_predictive_prefetch");
    const uint64_t zh0 = cache::zfetchCounters().hits.load();
    std::vector<uint8_t> buf(16384);
    for (uint64_t off = 0; off < f.data.size(); off += buf.size()) {
        CHECK((*v)->read(off, buf).ok());
        CHECK(std::memcmp(buf.data(), f.data.data() + off, buf.size()) == 0);
        if (off % (1 * MiB) == 0) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    cache::PrefetchPool::instance().drain();
    const uint64_t used = stat("demand_hit_predictive_prefetch") - pre0;
    std::printf("      sequential 32 MiB: %llu demand hits on prefetched blocks, %llu stream hits\n",
                (unsigned long long)used, (unsigned long long)(cache::zfetchCounters().hits.load() - zh0));
    CHECK(cache::zfetchCounters().hits.load() > zh0);
    CHECK(used > 100);
    // zfs_prefetch_disable stops it.
    cache::flushAll();
    CHECK(cache::setTunable("zfs_prefetch_disable", 1).ok());
    const uint64_t pre1 = stat("demand_hit_predictive_prefetch");
    for (uint64_t off = 0; off < f.data.size(); off += buf.size()) CHECK((*v)->read(off, buf).ok());
    CHECK_EQ(stat("demand_hit_predictive_prefetch"), pre1);
}

// ---------------------------------------------------------------------------
// Cache devices

namespace {

// A synthetic block for the cache-device tests: its stored bytes and a
// block pointer whose checksum verifies them.
struct SynthBlock {
    format::BlockPointer bp;
    cache::Bytes bytes;
};

SynthBlock synthBlock(uint64_t n, uint64_t size = 16384) {
    SynthBlock b;
    auto v = std::make_shared<std::vector<uint8_t>>(size_t(size));
    std::mt19937_64 rng(n * 7919 + 1);
    for (auto& x : *v) x = uint8_t(rng());
    b.bp = fakeBp(n, size);
    b.bp.words[0] = (uint64_t(n % 3) << 32) | (size / 512 - 1);   // vdev, asize (S07 §2.1)
    b.bp.words[1] = n * size * 4 / 512;
    b.bp.logicalBirth = 10 + n % 5;
    auto ck = codec::computeChecksum(codec::ChecksumAlgo::Fletcher4, *v, ByteOrder::Little);
    b.bp.cksum = *ck;
    b.bp.contentOrder = ByteOrder::Little;
    b.bytes = std::move(v);
    return b;
}

cache::L2Candidate candidateOf(const SynthBlock& b) {
    cache::L2Candidate c;
    c.w0 = b.bp.words[0];
    c.w1 = b.bp.words[1];
    c.birth = b.bp.effectivePhysicalBirth();
    c.lsize = b.bp.lsize;
    c.psize = b.bp.psize;
    c.compression = b.bp.compression;
    c.stored = b.bytes;
    return c;
}

} // namespace

TEST(l2arc_device_format_and_rebuild) {
    // A device of at least 1 GiB carries log blocks (S27 §5.3 step 4).
    auto specs = ramDisks("l2fmt", 1, 1100 * MiB);
    auto raw = registry().findRamDisk(specs[0].substr(4));
    cache::L2Device::Params p;
    p.poolGuid = 111;
    p.deviceGuid = 222;
    p.ashift = 9;
    auto dev = cache::L2Device::open(raw, specs[0], p);
    CHECK(dev.ok());
    const uint64_t ne = (*dev)->logEntries();
    CHECK_EQ((*dev)->regionStart(), cache::kL2HeaderOffset + 512);   // S = 4 MiB + H
    CHECK_EQ(ne, std::min<uint64_t>(((*dev)->regionEnd() - (*dev)->regionStart()) >> 24, 1022));
    CHECK(ne > 0);
    // Write 3.5 log blocks' worth of buffers.
    const uint64_t n = ne * 7 / 2;
    std::vector<SynthBlock> blocks;
    for (uint64_t i = 0; i < n; ++i) {
        blocks.push_back(synthBlock(i));
        CHECK_EQ(*(*dev)->write(candidateOf(blocks.back())), uint64_t(16384));
    }
    CHECK((*dev)->finishBatch().ok());
    CHECK_EQ((*dev)->info().logBlocks, uint64_t(3));
    auto r = (*dev)->read(blocks[5].bp);
    CHECK(r.ok() && *r->first == *blocks[5].bytes);
    dev->reset();
    // Reopen: the rebuild restores the buffers of the three committed log
    // blocks; the last half block was never persistent.
    auto again = cache::L2Device::open(raw, specs[0], p);
    CHECK(again.ok());
    std::printf("      N_e %llu, rebuild: %s\n", (unsigned long long)ne, (*again)->rebuildResult().c_str());
    CHECK_EQ((*again)->rebuiltEntries(), ne * 3);
    for (uint64_t i = 0; i < ne * 3; ++i) {
        auto got = (*again)->read(blocks[i].bp);
        if (!got || *got->first != *blocks[i].bytes) uzt::fail(__FILE__, __LINE__, "rebuilt entry " + std::to_string(i));
    }
    CHECK((*again)->read(blocks[n - 1].bp).error().code == UZFS_ENOENT);
    // Another birth at the same DVA is not this block.
    auto other = blocks[3].bp;
    other.logicalBirth += 100;
    CHECK((*again)->read(other).error().code == UZFS_ENOENT);
    // Writing continues after the newest log block; a second reopen sees both runs.
    for (uint64_t i = n; i < n + ne; ++i) {
        blocks.push_back(synthBlock(i));
        CHECK((*again)->write(candidateOf(blocks.back())).ok());
    }
    CHECK((*again)->finishBatch().ok());
    again->reset();
    auto third = cache::L2Device::open(raw, specs[0], p);
    CHECK(third.ok());
    CHECK((*third)->rebuiltEntries() >= ne * 4);
    third->reset();
    // A header of another pool is not acceptable: the cache starts empty.
    cache::L2Device::Params q = p;
    q.poolGuid = 999;
    auto foreign = cache::L2Device::open(raw, specs[0], q);
    CHECK(foreign.ok() && (*foreign)->rebuiltEntries() == 0 && (*foreign)->info().entries == 0);
    foreign->reset();
    // ... and that fresh header now belongs to pool 999: pool 111 rebuilds nothing.
    auto back = cache::L2Device::open(raw, specs[0], p);
    CHECK(back.ok() && (*back)->rebuiltEntries() == 0);
    // A damaged buffer fails the block pointer's checksum.
    blocks.push_back(synthBlock(5000));
    CHECK((*back)->write(candidateOf(blocks.back())).ok());
    std::vector<uint8_t> hdr(512);
    CHECK(raw->read(cache::kL2HeaderOffset, hdr).ok());
    std::vector<uint8_t> junk(16384, 0x77);
    CHECK(raw->write((*back)->regionStart(), junk).ok());
    CHECK((*back)->read(blocks.back().bp).error().code == UZFS_ECKSUM);
    // A damaged header is not acceptable.
    back->reset();
    hdr[100] ^= 1;
    CHECK(raw->write(cache::kL2HeaderOffset, hdr).ok());
    auto damaged = cache::L2Device::open(raw, specs[0], p);
    CHECK(damaged.ok() && (*damaged)->rebuiltEntries() == 0);
    damaged->reset();
    dropRamDisks(specs);
}

TEST(l2arc_device_ring_wraps) {
    // Below 1 GiB: no log blocks (N_e = 0), the ring still wraps and evicts.
    auto specs = ramDisks("l2ring", 1, 64 * MiB);
    auto raw = registry().findRamDisk(specs[0].substr(4));
    cache::L2Device::Params p;
    p.poolGuid = 1;
    p.deviceGuid = 2;
    auto dev = cache::L2Device::open(raw, specs[0], p);
    CHECK(dev.ok());
    CHECK_EQ((*dev)->logEntries(), uint64_t(0));
    const uint64_t room = (*dev)->info().size;
    std::vector<SynthBlock> blocks;
    for (uint64_t i = 0; i < room / 16384 + 100; ++i) {
        blocks.push_back(synthBlock(i));
        CHECK((*dev)->write(candidateOf(blocks.back())).ok());
    }
    CHECK((*dev)->wrapped());
    CHECK((*dev)->read(blocks[0].bp).error().code == UZFS_ENOENT);       // overwritten
    auto last = (*dev)->read(blocks.back().bp);
    CHECK(last.ok() && *last->first == *blocks.back().bytes);
    CHECK((*dev)->info().allocated <= room);
    dev->reset();
    dropRamDisks(specs);
}

TEST(l2arc_serves_reads_after_arc_eviction) {
    ArcSetup s(2 * MiB);   // the volume does not fit the ARC
    CHECK(cache::setTunable("zfs_prefetch_disable", 1).ok());
    CHECK(cache::setTunable("l2arc_write_max", 64 * MiB).ok());
    CHECK(cache::setTunable("l2arc_headroom", 4).ok());
    CHECK(cache::setTunable("l2arc_noprefetch", 0).ok());
    PoolFixture f("l2", 16 * MiB, "gzip");
    auto cdev = ramDisks("l2cache", 1, 96 * MiB);
    auto w = f.openRw();
    cache::Domain* dom = w->cacheDomain();
    CHECK(dom != nullptr);
    // A pool member is refused without force.
    CHECK(w->addCacheDevices({f.specs[0]}, false).error().code == UZFS_EBUSY);
    CHECK(w->addCacheDevices({cdev[0]}, false).ok());
    CHECK(w->addCacheDevices({cdev[0]}, false).error().code == UZFS_EEXIST);
    auto v = w->openVolume(f.name() + "/vol", true);
    CHECK(v.ok());
    std::vector<uint8_t> buf(16384);
    // Pass 1 reads from the pool and evicts into the feed queue; feeds write
    // the cache device.
    for (uint64_t off = 0; off < f.data.size(); off += buf.size()) {
        CHECK((*v)->read(off, buf).ok());
        if (off % (2 * MiB) == 0) cache::Arc::global().maintenanceNow();
    }
    for (int i = 0; i < 4; ++i) cache::Arc::global().maintenanceNow();
    auto infos = dom->cacheDevices();
    CHECK_EQ(infos.size(), size_t(1));
    std::printf("      cache device: %llu entries, %llu bytes written\n", (unsigned long long)infos[0].entries,
                (unsigned long long)infos[0].bytesWritten);
    CHECK(infos[0].entries > 100);
    // Pass 2: most reads come from the cache device, with identical bytes.
    const uint64_t l2h0 = stat("l2_hits");
    for (uint64_t off = 0; off < f.data.size(); off += buf.size()) {
        CHECK((*v)->read(off, buf).ok());
        CHECK(std::memcmp(buf.data(), f.data.data() + off, buf.size()) == 0);
    }
    const uint64_t l2hits = stat("l2_hits") - l2h0;
    std::printf("      pass 2: %llu L2ARC hits of %llu blocks\n", (unsigned long long)l2hits,
                (unsigned long long)(f.data.size() / buf.size()));
    CHECK(l2hits > 200);
    // Damage the cache device: reads stay correct (the block checksum rejects it).
    auto raw = registry().findRamDisk(cdev[0].substr(4));
    std::vector<uint8_t> junk(1 * MiB, 0x5a);
    CHECK(raw->write(cache::kL2HeaderOffset + 512, junk).ok());
    cache::flushAll();   // the ARC only: the cache-device index stays
    const uint64_t bad0 = stat("l2_cksum_bad");
    for (uint64_t off = 0; off < f.data.size(); off += buf.size()) {
        CHECK((*v)->read(off, buf).ok());
        CHECK(std::memcmp(buf.data(), f.data.data() + off, buf.size()) == 0);
    }
    CHECK(stat("l2_cksum_bad") > bad0);
    CHECK(w->removeCacheDevice(cdev[0]).ok());
    CHECK(w->removeCacheDevice(cdev[0]).error().code == UZFS_ENOENT);
    CHECK(dom->cacheDevices().empty());
    v->reset();
    CHECK(w->exportPool().ok());
    w.reset();
    dropRamDisks(cdev);
}

TEST(l2arc_persists_across_export) {
    ArcSetup s(2 * MiB);
    CHECK(cache::setTunable("zfs_prefetch_disable", 1).ok());
    CHECK(cache::setTunable("l2arc_write_max", 128 * MiB).ok());
    CHECK(cache::setTunable("l2arc_headroom", 4).ok());
    CHECK(cache::setTunable("l2arc_noprefetch", 0).ok());
    PoolFixture f("l2p", 24 * MiB, "gzip");
    auto cdev = ramDisks("l2pc", 2, 1100 * MiB);   // log blocks need >= 1 GiB
    {
        auto w = f.openRw();
        CHECK(w->addCacheDevices({cdev[0], cdev[1]}, false).ok());
        auto v = w->openVolume(f.name() + "/vol", true);
        std::vector<uint8_t> buf(16384);
        for (int pass = 0; pass < 2; ++pass)
            for (uint64_t off = 0; off < f.data.size(); off += buf.size()) {
                CHECK((*v)->read(off, buf).ok());
                if (off % (1 * MiB) == 0) cache::Arc::global().maintenanceNow();
            }
        for (int i = 0; i < 4; ++i) cache::Arc::global().maintenanceNow();
        uint64_t logs = 0;
        for (const auto& i : w->cacheDomain()->cacheDevices()) logs += i.logBlocks;
        CHECK(logs > 0);
        v->reset();
        CHECK(w->exportPool().ok());
    }
    // The pool's labels and the MOS list; the auxiliary labels (S05 §5.2).
    for (const auto& info : pool::readLabels({cdev[0]}))
        for (const auto& l : info.labels) {
            CHECK_EQ(l.config.getUint64("state").value_or(0), uint64_t(4));
            CHECK(!l.config.getUint64("pool_guid"));
        }
    CHECK_EQ(pool::findPools(pool::readLabels({cdev[0]})).size(), size_t(0));   // never a pool member
    cache::flushAll();
    {
        auto w = f.openRw();
        auto devs = w->cacheDomain()->cacheDevices();
        CHECK_EQ(devs.size(), size_t(2));
        uint64_t rebuilt = 0;
        for (const auto& i : devs) {
            std::printf("      %s: %s\n", i.path.c_str(), i.rebuild.c_str());
            rebuilt += i.rebuilt;
        }
        CHECK(rebuilt > 100);
        // The first reads after import are served by the cache devices.
        const uint64_t h0 = stat("l2_hits");
        auto v = w->openVolume(f.name() + "/vol", true);
        std::vector<uint8_t> buf(16384);
        for (uint64_t off = 0; off < f.data.size(); off += buf.size()) {
            CHECK((*v)->read(off, buf).ok());
            CHECK(std::memcmp(buf.data(), f.data.data() + off, buf.size()) == 0);
        }
        CHECK(stat("l2_hits") - h0 > 100);
        CHECK(w->removeCacheDevice(cdev[1]).ok());
        v->reset();
        CHECK(w->exportPool().ok());
    }
    // A read-only import reads the pool (the l2cache entry is just a list).
    {
        auto ro = f.openRo();
        auto v = ro->openVolume(f.name() + "/vol");
        CHECK(v.ok());
    }
    // A missing cache device never stops an import.
    dropRamDisks({cdev[0]});
    {
        auto w = f.openRw();
        auto devs = w->cacheDomain()->cacheDevices();
        CHECK_EQ(devs.size(), size_t(1));   // cdev[1] was removed
        CHECK_EQ(devs[0].state, std::string("UNAVAIL"));
        CHECK(w->removeCacheDevice(cdev[0]).ok());
        CHECK(w->exportPool().ok());
    }
    {
        auto w = f.openRw();
        CHECK(w->cacheDomain()->cacheDevices().empty());
        CHECK(w->exportPool().ok());
    }
    dropRamDisks(cdev);
}
