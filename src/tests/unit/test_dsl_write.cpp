// test_dsl_write.cpp — milestone M3: pool creation, volumes, txg sync and
// read-write import (dsl/writable_pool), checked by re-importing with the
// read-only engine.  All test names start with "dsl_write_".

#include "test.h"

#include "dsl/pool_view.h"
#include "dsl/writable_pool.h"
#include "platform/device.h"
#include "pool/pool_reader.h"

#include <cstring>
#include <random>

using namespace userzfs;

namespace {

platform::DeviceRegistry& registry() { return platform::DeviceRegistry::instance(); }

std::vector<std::string> ramDisks(const std::string& tag, size_t count, uint64_t size = 128ULL << 20) {
    std::vector<std::string> specs;
    for (size_t i = 0; i < count; ++i) {
        const std::string name = "dw-" + tag + "-" + std::to_string(i);
        (void)registry().destroyRamDisk(name);
        CHECK(registry().createRamDisk(name, size, 512).ok());
        specs.push_back("ram:" + name);
    }
    return specs;
}

void dropRamDisks(const std::vector<std::string>& specs) {
    for (const auto& s : specs) (void)registry().destroyRamDisk(s.substr(4));
}

std::vector<pool::TopLevelSpec> layout(const std::string& kind, const std::vector<std::string>& d) {
    std::vector<pool::TopLevelSpec> tops;
    if (kind == "stripe") {
        for (const auto& s : d) tops.push_back({"disk", {s}});
    } else {
        tops.push_back({kind, d});
    }
    return tops;
}

size_t diskCount(const std::string& kind) {
    if (kind == "stripe" || kind == "mirror") return 2;
    if (kind == "raidz1") return 3;
    if (kind == "raidz2") return 4;
    return 5;
}

std::unique_ptr<dsl::PoolView> openReadOnly(const std::vector<std::string>& specs, const std::string& name) {
    auto pools = pool::findPools(pool::readLabels(specs));
    for (const auto& c : pools) {
        if (c.name != name) continue;
        auto r = pool::PoolReader::open(c);
        if (!r) {
            uzt::fail(__FILE__, __LINE__, "PoolReader::open: " + r.error().message);
            return nullptr;
        }
        auto v = dsl::PoolView::open(std::move(*r));
        if (!v) {
            uzt::fail(__FILE__, __LINE__, "PoolView::open: " + v.error().message);
            return nullptr;
        }
        return std::move(*v);
    }
    uzt::fail(__FILE__, __LINE__, "pool " + name + " not found");
    return nullptr;
}

std::vector<uint8_t> pattern(size_t n, uint32_t seed) {
    std::mt19937 rng(seed);
    std::vector<uint8_t> v(n);
    for (auto& b : v) b = uint8_t(rng());
    return v;
}

void checkVolume(dsl::PoolView& v, const std::string& name, const std::vector<uint8_t>& expect) {
    auto vol = v.openVolume(name);
    if (!vol) {
        uzt::fail(__FILE__, __LINE__, "openVolume: " + vol.error().message);
        return;
    }
    CHECK_EQ((*vol)->size(), uint64_t(expect.size()));
    std::vector<uint8_t> got(expect.size());
    auto r = (*vol)->read(0, got);
    if (!r) uzt::fail(__FILE__, __LINE__, "read: " + r.error().message);
    CHECK(got == expect);
}

void roundTrip(const std::string& kind) {
    const std::string pname = "dw" + kind;
    auto disks = ramDisks(kind, diskCount(kind));
    const uint64_t volsize = 8ull << 20;
    std::vector<uint8_t> image(volsize, 0);
    {
        dsl::CreateOptions o;
        o.name = pname;
        o.tops = layout(kind, disks);
        auto p = dsl::WritablePool::create(o);
        if (!p) { uzt::fail(__FILE__, __LINE__, "create " + kind + ": " + p.error().message); dropRamDisks(disks); return; }
        CHECK_EQ((*p)->lastTxg(), uint64_t(4));
        auto cv = (*p)->createVolume(pname + "/vol", volsize, 16384);
        if (!cv) { uzt::fail(__FILE__, __LINE__, "createVolume: " + cv.error().message); dropRamDisks(disks); return; }
        CHECK((*p)->createVolume(pname + "/vol", volsize, 16384).error().code == UZFS_EEXIST);
        CHECK(!(*p)->createVolume(pname + "/odd", 1000, 16384));
        auto vol = (*p)->openVolume(pname + "/vol", false);
        if (!vol) { uzt::fail(__FILE__, __LINE__, "openVolume: " + vol.error().message); dropRamDisks(disks); return; }
        // Whole blocks, a partial block, an unaligned span across blocks.
        struct W { uint64_t off; size_t len; uint32_t seed; };
        for (const W& w : {W{0, 65536, 1}, W{1 << 20, 4096, 2}, W{3 * 16384 + 100, 40000, 3}, W{volsize - 16384, 16384, 4}}) {
            auto d = pattern(w.len, w.seed);
            CHECK((*vol)->write(w.off, d).ok());
            std::memcpy(image.data() + w.off, d.data(), w.len);
        }
        std::vector<uint8_t> back(volsize);
        CHECK((*vol)->read(0, back).ok());
        CHECK(back == image);   // dirty state is visible
        CHECK((*vol)->flush().ok());
        // Overwrite (old blocks freed) and sync again.
        auto d = pattern(32768, 9);
        CHECK((*vol)->write(8192, d).ok());
        std::memcpy(image.data() + 8192, d.data(), d.size());
        CHECK((*vol)->flush().ok());
        CHECK((*vol)->read(0, back).ok());
        CHECK(back == image);
        vol->reset();
        auto list = (*p)->datasets();
        CHECK(list.ok());
        if (list) CHECK_EQ(list->size(), size_t(2));
        CHECK((*p)->exportPool().ok());
    }
    // The read-only engine sees the pool, the volume and its contents.
    {
        auto v = openReadOnly(disks, pname);
        if (!v) { dropRamDisks(disks); return; }
        auto ds = v->datasets();
        CHECK(ds.ok());
        if (ds) {
            CHECK_EQ(ds->size(), size_t(2));
            uint64_t volUsed = 0, rootUsed = 0;
            for (const auto& i : *ds) {
                if (i.name == pname + "/vol") {
                    CHECK(i.kind == dsl::DatasetKind::Volume);
                    CHECK_EQ(i.volsize, volsize);
                    CHECK_EQ(i.volblocksize, uint64_t(16384));
                    CHECK(i.referenced > 0);
                    volUsed = i.used;
                }
                if (i.name == pname) rootUsed = i.used;
            }
            CHECK(volUsed > 0);
            CHECK(rootUsed >= volUsed);
        }
        checkVolume(*v, pname + "/vol", image);
    }
    // Read-write import, more writes, export, check again.
    {
        auto pools = pool::findPools(pool::readLabels(disks));
        const pool::PoolCandidate* cand = nullptr;
        for (const auto& c : pools)
            if (c.name == pname) cand = &c;
        CHECK(cand != nullptr);
        if (!cand) { dropRamDisks(disks); return; }
        auto p = dsl::WritablePool::open(*cand);
        if (!p) { uzt::fail(__FILE__, __LINE__, "open rw: " + p.error().message); dropRamDisks(disks); return; }
        auto vol = (*p)->openVolume(pname + "/vol", false);
        CHECK(vol.ok());
        if (vol) {
            auto d = pattern(100000, 77);
            CHECK((*vol)->write(2 << 20, d).ok());
            std::memcpy(image.data() + (2 << 20), d.data(), d.size());
            CHECK((*vol)->flush().ok());
            vol->reset();
        }
        CHECK((*p)->createVolume(pname + "/vol2", 1 << 20, 4096).ok());
        // A volume filled and destroyed gives its space back.
        auto before = (*p)->spaceStats().allocated;
        CHECK((*p)->createVolume(pname + "/gone", 4 << 20, 16384).ok());
        {
            auto g = (*p)->openVolume(pname + "/gone", false);
            CHECK(g.ok());
            if (g) {
                auto d = pattern(4 << 20, 5);
                CHECK((*g)->write(0, d).ok());
                CHECK((*g)->flush().ok());
            }
        }
        const auto filled = (*p)->spaceStats().allocated;
        CHECK(filled >= before + (4u << 20));
        CHECK((*p)->destroyVolume(pname + "/gone").ok());
        CHECK((*p)->destroyVolume(pname + "/gone").error().code == UZFS_ENOENT);
        CHECK(!(*p)->destroyVolume(pname));   // not a volume
        // Freed space is no longer allocated; it stays deferred for two
        // txgs (S16 §5.5.2), then is free again.
        auto st = (*p)->spaceStats();
        CHECK(st.allocated + (4u << 20) <= filled);
        CHECK(st.deferred >= (4u << 20));
        for (int i = 0; i < 3; ++i) {
            auto v2 = (*p)->openVolume(pname + "/vol2", false);
            CHECK(v2.ok());
            if (v2) {
                auto d = pattern(512, 40 + i);
                CHECK((*v2)->write(0, d).ok());
                CHECK((*v2)->flush().ok());
            }
        }
        CHECK((*p)->spaceStats().deferred < (4u << 20));
        CHECK((*p)->exportPool().ok());
    }
    {
        auto v = openReadOnly(disks, pname);
        if (v) {
            checkVolume(*v, pname + "/vol", image);
            std::vector<uint8_t> vol2(1 << 20, 0);
            auto last = pattern(512, 42);
            std::copy(last.begin(), last.end(), vol2.begin());
            checkVolume(*v, pname + "/vol2", vol2);
            auto ds = v->datasets();
            CHECK(ds.ok());
            if (ds) CHECK_EQ(ds->size(), size_t(3));   // root, vol, vol2 (gone is gone)
        }
    }
    dropRamDisks(disks);
}

} // namespace

TEST(dsl_write_round_trip_stripe) { roundTrip("stripe"); }
TEST(dsl_write_round_trip_mirror) { roundTrip("mirror"); }
TEST(dsl_write_round_trip_raidz1) { roundTrip("raidz1"); }
TEST(dsl_write_round_trip_raidz2) { roundTrip("raidz2"); }
TEST(dsl_write_round_trip_raidz3) { roundTrip("raidz3"); }

TEST(dsl_write_create_checks) {
    auto disks = ramDisks("chk", 1);
    dsl::CreateOptions o;
    o.name = "1bad";
    o.tops = layout("stripe", disks);
    CHECK(!dsl::WritablePool::create(o));
    o.name = "mirror";
    CHECK(!dsl::WritablePool::create(o));
    o.name = "good";
    o.tops.clear();
    CHECK(!dsl::WritablePool::create(o));
    o.tops = layout("stripe", disks);
    auto p = dsl::WritablePool::create(o);
    CHECK(p.ok());
    if (p) {
        CHECK(!(*p)->createVolume("good", 1 << 20, 8192));            // no parent
        CHECK(!(*p)->createVolume("good/a/b", 1 << 20, 8192));        // missing parent
        CHECK(!(*p)->createVolume("good/v", 1 << 20, 3000));          // block size
        CHECK(!(*p)->createVolume("good/$x", 1 << 20, 8192));         // reserved name
        CHECK((*p)->exportPool().ok());
    }
    // A second create on the same devices is refused without force.
    o.name = "again";
    CHECK(!dsl::WritablePool::create(o));
    o.force = true;
    auto q = dsl::WritablePool::create(o);
    CHECK(q.ok());
    if (q) CHECK((*q)->exportPool().ok());
    dropRamDisks(disks);
}

TEST(dsl_write_out_of_space) {
    // A volume larger than the pool: writes stop with ENOSPC before the slop
    // is used, and what was written stays readable after export.
    auto disks = ramDisks("nospc", 1, 192ULL << 20);
    dsl::CreateOptions o;
    o.name = "nospc";
    o.tops = layout("stripe", disks);
    auto p = dsl::WritablePool::create(o);
    CHECK(p.ok());
    if (!p) { dropRamDisks(disks); return; }
    CHECK((*p)->createVolume("nospc/big", 512ULL << 20, 131072).ok());
    // The pattern below compresses well; with the default compression=on
    // (S20 §4.4) it would never fill the pool.
    CHECK((*p)->setProperties("nospc/big", {{"compression", "off"}}).ok());
    auto vol = (*p)->openVolume("nospc/big", false);
    CHECK(vol.ok());
    std::vector<uint8_t> d(1 << 20);
    uint64_t written = 0;
    int code = 0;
    for (uint64_t off = 0; off < (512ULL << 20); off += d.size()) {
        for (size_t i = 0; i < d.size(); ++i) d[i] = uint8_t(off / d.size() + i * 7);
        auto r = (*vol)->write(off, d);
        if (!r) { code = r.error().code; break; }
        written += d.size();
        if (written % (16 << 20) == 0) CHECK((*vol)->flush().ok());
    }
    CHECK_EQ(code, int(UZFS_ENOSPC));
    CHECK(written > (32ULL << 20));
    CHECK((*vol)->flush().ok());
    CHECK((*p)->availableBytes() < (8ULL << 20) + 0);
    vol->reset();
    CHECK((*p)->exportPool().ok());
    auto v = openReadOnly(disks, "nospc");
    if (v) {
        auto r = v->openVolume("nospc/big");
        CHECK(r.ok());
        if (r) {
            std::vector<uint8_t> got(1 << 20), want(1 << 20);
            uint64_t last = written - want.size();
            for (size_t i = 0; i < want.size(); ++i) want[i] = uint8_t(last / want.size() + i * 7);
            CHECK((*r)->read(last, got).ok());
            CHECK(got == want);
        }
    }
    dropRamDisks(disks);
}
