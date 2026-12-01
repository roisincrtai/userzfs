// test_crash.cpp — power loss during volume writes (S16 §5.7): devices with
// a volatile write cache lose their unflushed writes (a random subset reaches
// the medium) at a chosen write; the pool must then import at the last
// committed txg or the one being committed, with exactly that txg's data,
// and accept writes again.  All test names start with "crash_".

#include "test.h"

#include "codec/sha2.h"
#include "dsl/pool_view.h"
#include "dsl/writable_pool.h"
#include "platform/device.h"
#include "pool/pool_reader.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <random>

using namespace userzfs;

namespace {

platform::DeviceRegistry& registry() { return platform::DeviceRegistry::instance(); }

// A shared power switch for all devices of a pool.
struct Power {
    std::atomic<uint64_t> writes{0};
    uint64_t cutAt = UINT64_MAX;   // the write that does not happen
    std::atomic<bool> off{false};
    std::mt19937_64 rng{1};
    std::mutex mu;
};

class CachedDevice final : public platform::Device {
public:
    CachedDevice(std::shared_ptr<platform::Device> medium, Power& power) : m_medium(std::move(medium)), m_power(power) {}
    const platform::DeviceInfo& info() const override { return m_medium->info(); }

    Result<void> read(uint64_t offset, std::span<uint8_t> out) override {
        std::lock_guard<std::mutex> l(m_mu);
        if (m_power.off) return makeError(UZFS_EIO, "power is off");
        if (auto r = m_medium->read(offset, out); !r) return r;
        for (const auto& w : m_cache) {   // the device returns its cached data
            uint64_t a = std::max(offset, w.offset), b = std::min(offset + out.size(), w.offset + w.data.size());
            if (a < b) std::memcpy(out.data() + (a - offset), w.data.data() + (a - w.offset), b - a);
        }
        return {};
    }
    Result<void> write(uint64_t offset, std::span<const uint8_t> in) override {
        std::lock_guard<std::mutex> l(m_mu);
        if (m_power.off) return makeError(UZFS_EIO, "power is off");
        if (++m_power.writes == m_power.cutAt) {
            cutLocked();
            return makeError(UZFS_EIO, "power is off");
        }
        m_cache.push_back({offset, std::vector<uint8_t>(in.begin(), in.end())});
        return {};
    }
    Result<void> flush() override {
        std::lock_guard<std::mutex> l(m_mu);
        if (m_power.off) return makeError(UZFS_EIO, "power is off");
        for (const auto& w : m_cache)
            if (auto r = m_medium->write(w.offset, w.data); !r) return r;
        m_cache.clear();
        return m_medium->flush();
    }
    Result<void> discard(uint64_t, uint64_t) override { return {}; }
    // Power fails: some cached writes reach the medium, in any order; the rest are lost.
    void cut() {
        std::lock_guard<std::mutex> l(m_mu);
        cutLocked();
    }

private:
    void cutLocked() {
        m_power.off = true;
        std::lock_guard<std::mutex> pl(m_power.mu);
        std::shuffle(m_cache.begin(), m_cache.end(), m_power.rng);
        for (const auto& w : m_cache)
            if (m_power.rng() % 2) (void)m_medium->write(w.offset, w.data);
        m_cache.clear();
    }
    struct W { uint64_t offset; std::vector<uint8_t> data; };
    std::shared_ptr<platform::Device> m_medium;
    Power& m_power;
    std::mutex m_mu;
    std::vector<W> m_cache;
};

std::string sha(const std::vector<uint8_t>& v) {
    codec::Sha256 h;
    h.update(v.data(), v.size());
    uint8_t d[32];
    h.finish(d);
    static const char* hex = "0123456789abcdef";
    std::string s;
    for (uint8_t b : d) { s += hex[b >> 4]; s += hex[b & 15]; }
    return s;
}

// One run: create, write and sync with power cut at write `cutAt` (counted
// from the start of the workload); then check the medium.
void run(const std::string& kind, size_t ndev, uint64_t cutAt, uint32_t seed) {
    const std::string tag = "cr-" + kind + "-" + std::to_string(cutAt);
    Power power;
    power.rng.seed(seed);
    std::vector<std::shared_ptr<platform::Device>> media;
    std::vector<std::shared_ptr<CachedDevice>> cached;
    std::vector<std::string> specs, mediaSpecs;
    for (size_t i = 0; i < ndev; ++i) {
        auto m = platform::makeMemoryDevice(tag + "-m" + std::to_string(i), 96ull << 20, 512);
        auto c = std::make_shared<CachedDevice>(m, power);
        const std::string cn = tag + "-c" + std::to_string(i), mn = tag + "-m" + std::to_string(i);
        (void)registry().destroyRamDisk(cn);
        (void)registry().destroyRamDisk(mn);
        CHECK(registry().addRamDisk(cn, c).ok());
        CHECK(registry().addRamDisk(mn, m).ok());
        media.push_back(m);
        cached.push_back(c);
        specs.push_back("ram:" + cn);
        mediaSpecs.push_back("ram:" + mn);
    }
    auto cleanup = [&] {
        for (const auto& s : specs) (void)registry().destroyRamDisk(s.substr(4));
        for (const auto& s : mediaSpecs) (void)registry().destroyRamDisk(s.substr(4));
    };
    const uint64_t volsize = 4ull << 20;
    std::map<uint64_t, std::string> imageAt;   // txg -> volume SHA-256 committed in it
    std::vector<uint8_t> image(volsize, 0);
    {
        dsl::CreateOptions o;
        o.name = "cr";
        if (kind == "stripe") for (auto& s : specs) o.tops.push_back({"disk", {s}});
        else o.tops.push_back({kind, specs});
        auto p = dsl::WritablePool::create(o);
        if (!p) { uzt::fail(__FILE__, __LINE__, "create: " + p.error().message); cleanup(); return; }
        CHECK((*p)->createVolume("cr/vol", volsize, 4096).ok());
        imageAt[(*p)->lastTxg()] = sha(image);
        auto vol = (*p)->openVolume("cr/vol", false);
        if (!vol) { cleanup(); return; }
        power.writes = 0;
        power.cutAt = cutAt;   // the cut may hit any write from here on
        std::mt19937_64 rng(seed);
        for (int round = 0; round < 12 && !power.off; ++round) {
            for (int w = 0; w < 6; ++w) {
                uint64_t len = 512 * (1 + rng() % 64), off = (rng() % ((volsize - len) / 512)) * 512;
                std::vector<uint8_t> d(len);
                for (auto& b : d) b = uint8_t(rng());
                auto wr = (*vol)->write(off, d);
                if (!wr && !power.off) uzt::fail(__FILE__, __LINE__, tag + ": write: " + wr.error().message);
                std::memcpy(image.data() + off, d.data(), len);
            }
            const uint64_t before = (*p)->lastTxg();
            const std::string pending = sha(image);
            imageAt[before + 1] = pending;   // whatever the next txg commits
            auto fr = (*vol)->flush();
            if (!fr && !power.off) uzt::fail(__FILE__, __LINE__, tag + ": flush: " + fr.error().message);
            if (!fr) break;
        }
        if (!power.off) for (auto& c : cached) c->cut();
        vol->reset();
        // The pool object is abandoned without export (the process "died").
    }
    // After the power returns: import from the media alone.
    auto pools = pool::findPools(pool::readLabels(mediaSpecs));
    const pool::PoolCandidate* cand = nullptr;
    for (const auto& c : pools)
        if (c.name == "cr") cand = &c;
    if (!cand) { uzt::fail(__FILE__, __LINE__, tag + ": pool not found after power loss"); cleanup(); return; }
    {
        auto r = pool::PoolReader::open(*cand);
        if (!r) { uzt::fail(__FILE__, __LINE__, tag + ": open: " + r.error().message); cleanup(); return; }
        uint64_t txg = (*r)->uberblock().txg;
        auto v = dsl::PoolView::open(std::move(*r));
        if (!v) { uzt::fail(__FILE__, __LINE__, tag + ": view: " + v.error().message); cleanup(); return; }
        auto vol = (*v)->openVolume("cr/vol");
        if (!vol) { uzt::fail(__FILE__, __LINE__, tag + ": volume: " + vol.error().message); cleanup(); return; }
        std::vector<uint8_t> got(volsize);
        CHECK((*vol)->read(0, got).ok());
        if (std::getenv("UZT_VERBOSE"))
            std::fprintf(stderr, "  %s: %llu writes before the cut, imported txg %llu (last recorded %llu)\n", tag.c_str(),
                         (unsigned long long)power.writes.load(), (unsigned long long)txg,
                         (unsigned long long)imageAt.rbegin()->first);
        auto it = imageAt.find(txg);
        if (it == imageAt.end()) uzt::fail(__FILE__, __LINE__, tag + ": imported at unexpected txg " + std::to_string(txg));
        else if (it->second != sha(got)) uzt::fail(__FILE__, __LINE__, tag + ": data of txg " + std::to_string(txg) + " differs");
    }
    // Writable again: the next writer continues and its pool re-imports.
    {
        auto w = dsl::WritablePool::open(*cand);
        if (!w) { uzt::fail(__FILE__, __LINE__, tag + ": open rw: " + w.error().message); cleanup(); return; }
        auto vol = (*w)->openVolume("cr/vol", false);
        CHECK(vol.ok());
        if (vol) {
            std::vector<uint8_t> d(65536, 0x77);
            CHECK((*vol)->write(0, d).ok());
            CHECK((*vol)->flush().ok());
            vol->reset();
        }
        CHECK((*w)->exportPool().ok());
    }
    auto again = pool::findPools(pool::readLabels(mediaSpecs));
    bool found = false;
    for (const auto& c : again)
        if (c.name == "cr") {
            auto r = pool::PoolReader::open(c);
            CHECK(r.ok());
            if (r) {
                auto v = dsl::PoolView::open(std::move(*r));
                CHECK(v.ok());
                found = v.ok();
            }
        }
    CHECK(found);
    cleanup();
}

// Power loss while a re-import rewrites the labels (first txg after the
// import, and export): every write of that sequence is tried as the cut.
bool runLabels(const std::string& kind, size_t ndev, uint64_t cutAt) {
    const std::string tag = "cl-" + kind + "-" + std::to_string(cutAt);
    Power power;
    power.rng.seed(cutAt * 7 + 1);
    std::vector<std::shared_ptr<CachedDevice>> cached;
    std::vector<std::string> specs, mediaSpecs;
    for (size_t i = 0; i < ndev; ++i) {
        auto m = platform::makeMemoryDevice(tag + "-m" + std::to_string(i), 96ull << 20, 512);
        auto c = std::make_shared<CachedDevice>(m, power);
        const std::string cn = tag + "-c" + std::to_string(i), mn = tag + "-m" + std::to_string(i);
        (void)registry().destroyRamDisk(cn);
        (void)registry().destroyRamDisk(mn);
        CHECK(registry().addRamDisk(cn, c).ok());
        CHECK(registry().addRamDisk(mn, m).ok());
        cached.push_back(c);
        specs.push_back("ram:" + cn);
        mediaSpecs.push_back("ram:" + mn);
    }
    auto cleanup = [&] {
        for (const auto& s : specs) (void)registry().destroyRamDisk(s.substr(4));
        for (const auto& s : mediaSpecs) (void)registry().destroyRamDisk(s.substr(4));
    };
    const uint64_t volsize = 1ull << 20;
    std::vector<uint8_t> before(volsize, 0x11), after(volsize, 0x11);
    std::fill(after.begin(), after.begin() + 65536, 0x22);
    {
        dsl::CreateOptions o;
        o.name = "cl";
        if (kind == "stripe") for (auto& s : specs) o.tops.push_back({"disk", {s}});
        else o.tops.push_back({kind, specs});
        auto p = dsl::WritablePool::create(o);
        if (!p) { uzt::fail(__FILE__, __LINE__, "create: " + p.error().message); cleanup(); return false; }
        CHECK((*p)->createVolume("cl/vol", volsize, 4096).ok());
        auto vol = (*p)->openVolume("cl/vol", false);
        CHECK(vol.ok() && (*vol)->write(0, before).ok() && (*vol)->flush().ok());
        vol->reset();
        CHECK((*p)->exportPool().ok());
    }
    power.writes = 0;
    power.cutAt = cutAt;
    {
        auto pools = pool::findPools(pool::readLabels(specs));
        const pool::PoolCandidate* cand = nullptr;
        for (const auto& c : pools)
            if (c.name == "cl") cand = &c;
        if (cand) {
            auto w = dsl::WritablePool::open(*cand);
            if (w) {
                auto vol = (*w)->openVolume("cl/vol", false);
                if (vol) {
                    (void)(*vol)->write(0, std::span<const uint8_t>(after.data(), 65536));
                    (void)(*vol)->flush();
                    vol->reset();
                }
                (void)(*w)->exportPool();
            }
        }
    }
    const bool cutHappened = power.off;
    if (!power.off) for (auto& c : cached) c->cut();
    auto pools = pool::findPools(pool::readLabels(mediaSpecs));
    bool ok = false;
    for (const auto& c : pools) {
        if (c.name != "cl") continue;
        auto r = pool::PoolReader::open(c);
        if (!r) { uzt::fail(__FILE__, __LINE__, tag + ": open: " + r.error().message); break; }
        auto v = dsl::PoolView::open(std::move(*r));
        if (!v) { uzt::fail(__FILE__, __LINE__, tag + ": view: " + v.error().message); break; }
        auto vol = (*v)->openVolume("cl/vol");
        if (!vol) { uzt::fail(__FILE__, __LINE__, tag + ": volume: " + vol.error().message); break; }
        std::vector<uint8_t> got(volsize);
        CHECK((*vol)->read(0, got).ok());
        if (got != before && got != after) uzt::fail(__FILE__, __LINE__, tag + ": volume is neither the old nor the new contents");
        ok = true;
    }
    if (!ok && pools.empty()) uzt::fail(__FILE__, __LINE__, tag + ": pool not found after power loss");
    cleanup();
    return cutHappened;
}

void sweep(const std::string& kind, size_t ndev) {
    // Cut points spread over the workload, from the first write on.
    std::mt19937 rng(7);
    for (int i = 0; i < 25; ++i) {
        uint64_t cut = 1 + (i < 5 ? uint64_t(i) : rng() % 1500);
        run(kind, ndev, cut, 100 + i);
    }
}

} // namespace

// Power loss during dataset operations (snapshot, rollback, clone, destroy):
// afterwards the pool imports at a committed txg with that txg's head
// contents, and every DSL identity holds.
void runDatasetOps(uint64_t cutAt, uint32_t seed) {
    const std::string tag = "cd-" + std::to_string(cutAt);
    Power power;
    power.rng.seed(seed);
    std::vector<std::string> specs, mediaSpecs;
    for (size_t i = 0; i < 2; ++i) {
        auto m = platform::makeMemoryDevice(tag + "-m" + std::to_string(i), 96ull << 20, 512);
        auto c = std::make_shared<CachedDevice>(m, power);
        const std::string cn = tag + "-c" + std::to_string(i), mn = tag + "-m" + std::to_string(i);
        (void)registry().destroyRamDisk(cn);
        (void)registry().destroyRamDisk(mn);
        CHECK(registry().addRamDisk(cn, c).ok());
        CHECK(registry().addRamDisk(mn, m).ok());
        specs.push_back("ram:" + cn);
        mediaSpecs.push_back("ram:" + mn);
    }
    auto cleanup = [&] {
        for (const auto& s : specs) (void)registry().destroyRamDisk(s.substr(4));
        for (const auto& s : mediaSpecs) (void)registry().destroyRamDisk(s.substr(4));
    };
    const uint64_t volsize = 2ull << 20;
    std::map<uint64_t, std::string> headAt;   // txg -> SHA of cd/vol committed in it
    std::vector<uint8_t> image(volsize, 0);
    std::map<std::string, std::vector<uint8_t>> snaps;
    {
        dsl::CreateOptions o;
        o.name = "cd";
        o.tops.push_back({"mirror", specs});
        auto p = dsl::WritablePool::create(o);
        if (!p) { uzt::fail(__FILE__, __LINE__, "create: " + p.error().message); cleanup(); return; }
        auto& w = **p;
        CHECK(w.createVolume("cd/vol", volsize, 4096).ok());
        headAt[w.lastTxg()] = sha(image);
        power.writes = 0;
        power.cutAt = cutAt;
        std::mt19937_64 rng(seed);
        auto writeSome = [&]() -> bool {
            auto v = w.openVolume("cd/vol", false);
            if (!v) return false;
            for (int i = 0; i < 4; ++i) {
                uint64_t len = 4096 * (1 + rng() % 16), off = (rng() % ((volsize - len) / 4096)) * 4096;
                std::vector<uint8_t> d(len);
                for (auto& b : d) b = uint8_t(rng());
                if (!(*v)->write(off, d)) return false;
                std::memcpy(image.data() + off, d.data(), len);
            }
            const uint64_t before = w.lastTxg();
            headAt[before + 1] = sha(image);
            return bool((*v)->flush());
        };
        // Each operation commits; record what the head holds after it.
        auto op = [&](Result<void> r) -> bool {
            headAt[w.lastTxg()] = sha(image);
            return bool(r);
        };
        int n = 0;
        for (int round = 0; round < 10 && !power.off; ++round) {
            if (!writeSome()) break;
            std::string s = "cd/vol@s" + std::to_string(n++);
            const uint64_t t0 = w.lastTxg();
            for (uint64_t t = t0 + 1; t <= t0 + 3; ++t) headAt[t] = sha(image);   // sync + snapshot txgs
            if (!op(w.createSnapshot(s))) break;
            snaps[s] = image;
            if (!writeSome()) break;
            if (round % 3 == 1) {
                const uint64_t t1 = w.lastTxg();
                auto newest = snaps.rbegin()->second;
                for (uint64_t t = t1 + 1; t <= t1 + 3; ++t) headAt[t] = sha(image);
                headAt[t1 + 2] = sha(newest);
                headAt[t1 + 3] = sha(newest);
                if (!w.rollback(snaps.rbegin()->first)) break;
                image = newest;
                headAt[w.lastTxg()] = sha(image);
            }
            if (round % 3 == 2 && snaps.size() > 1) {
                for (uint64_t t = w.lastTxg() + 1; t <= w.lastTxg() + 3; ++t) headAt[t] = sha(image);
                if (!op(w.destroySnapshot(snaps.begin()->first))) break;
                snaps.erase(snaps.begin());
            }
            if (round == 4) {
                for (uint64_t t = w.lastTxg() + 1; t <= w.lastTxg() + 3; ++t) headAt[t] = sha(image);
                if (!op(w.cloneSnapshot(snaps.rbegin()->first, "cd/cl"))) break;
            }
        }
        if (!power.off)
            for (const auto& s : specs) {
                auto dev = registry().findRamDisk(s.substr(4));
                if (auto c = std::dynamic_pointer_cast<CachedDevice>(dev)) c->cut();
            }
    }
    auto pools = pool::findPools(pool::readLabels(mediaSpecs));
    const pool::PoolCandidate* cand = nullptr;
    for (const auto& c : pools)
        if (c.name == "cd") cand = &c;
    if (!cand) { uzt::fail(__FILE__, __LINE__, tag + ": pool not found after power loss"); cleanup(); return; }
    auto w = dsl::WritablePool::open(*cand);
    if (!w) { uzt::fail(__FILE__, __LINE__, tag + ": open: " + w.error().message); cleanup(); return; }
    const uint64_t txg = (*w)->lastTxg();
    auto vol = (*w)->openVolume("cd/vol", true);
    if (vol) {
        std::vector<uint8_t> got(volsize);
        CHECK((*vol)->read(0, got).ok());
        auto it = headAt.find(txg);
        if (it == headAt.end()) uzt::fail(__FILE__, __LINE__, tag + ": imported at unrecorded txg " + std::to_string(txg));
        else if (it->second != sha(got)) uzt::fail(__FILE__, __LINE__, tag + ": head contents differ at txg " + std::to_string(txg));
        vol->reset();
    } else {
        uzt::fail(__FILE__, __LINE__, tag + ": volume: " + vol.error().message);
    }
    auto inv = (*w)->checkInvariants();
    if (!inv) uzt::fail(__FILE__, __LINE__, tag + ": invariants: " + inv.error().message);
    else for (const auto& m : *inv) uzt::fail(__FILE__, __LINE__, tag + ": " + m);
    CHECK((*w)->exportPool().ok());
    cleanup();
}

TEST(crash_power_loss_dataset_ops) {
    std::mt19937 rng(11);
    for (int i = 0; i < 30; ++i) runDatasetOps(1 + rng() % 2500, 300 + i);
}

TEST(crash_power_loss_labels) {
    // Every write of the re-import / write / export sequence, until a run
    // completes without reaching the cut.
    for (const auto& [kind, n] : std::vector<std::pair<std::string, size_t>>{{"mirror", 2}, {"raidz1", 3}})
        for (uint64_t cut = 1; cut < 2000; cut += (cut < 64 ? 1 : 7))
            if (!runLabels(kind, n, cut)) break;
}

TEST(crash_power_loss_stripe) { sweep("stripe", 2); }
TEST(crash_power_loss_mirror) { sweep("mirror", 2); }
TEST(crash_power_loss_raidz1) { sweep("raidz1", 3); }
