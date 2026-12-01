// test_snapshot.cpp — snapshots, rollback and clones of volumes (S18
// §6.10–6.15, S19 §5.5–5.6): contents of every snapshot and clone, and the
// DSL identities after every step.  All test names start with "snap_".

#include "test.h"

#include "dsl/pool_view.h"
#include "dsl/writable_pool.h"
#include "platform/device.h"
#include "pool/pool_reader.h"

#include <cstring>
#include <map>
#include <random>

using namespace userzfs;

namespace {

platform::DeviceRegistry& registry() { return platform::DeviceRegistry::instance(); }

std::vector<std::string> ramDisks(const std::string& tag, size_t count) {
    std::vector<std::string> specs;
    for (size_t i = 0; i < count; ++i) {
        const std::string name = "sn-" + tag + "-" + std::to_string(i);
        (void)registry().destroyRamDisk(name);
        CHECK(registry().createRamDisk(name, 128ULL << 20, 512).ok());
        specs.push_back("ram:" + name);
    }
    return specs;
}

void dropRamDisks(const std::vector<std::string>& specs) {
    for (const auto& s : specs) (void)registry().destroyRamDisk(s.substr(4));
}

constexpr uint64_t kVol = 8ull << 20;

struct Fixture {
    std::unique_ptr<dsl::WritablePool> pool;
    std::map<std::string, std::vector<uint8_t>> expect;   // dataset or snapshot -> contents

    void check(const char* step) {
        auto inv = pool->checkInvariants();
        if (!inv) { uzt::fail(__FILE__, __LINE__, std::string(step) + ": invariants: " + inv.error().message); return; }
        for (const auto& m : *inv) uzt::fail(__FILE__, __LINE__, std::string(step) + ": " + m);
        for (const auto& [name, img] : expect) {
            auto v = pool->openVolume(name, true);
            if (!v) { uzt::fail(__FILE__, __LINE__, std::string(step) + ": open " + name + ": " + v.error().message); continue; }
            std::vector<uint8_t> got(img.size());
            CHECK((*v)->read(0, got).ok());
            if (got != img) uzt::fail(__FILE__, __LINE__, std::string(step) + ": contents of " + name + " differ");
        }
    }
    void scribble(const std::string& name, uint32_t seed, int writes) {
        auto v = pool->openVolume(name, false);
        if (!v) { uzt::fail(__FILE__, __LINE__, "open rw " + name + ": " + v.error().message); return; }
        std::mt19937_64 rng(seed);
        auto& img = expect[name];
        for (int i = 0; i < writes; ++i) {
            uint64_t len = 4096 * (1 + rng() % 40), off = (rng() % ((kVol - len) / 4096)) * 4096;
            std::vector<uint8_t> d(len);
            for (auto& b : d) b = uint8_t(rng());
            CHECK((*v)->write(off, d).ok());
            std::memcpy(img.data() + off, d.data(), len);
        }
        CHECK((*v)->flush().ok());
    }
};

void scenario(const std::string& kind, size_t n) {
    auto disks = ramDisks(kind, n);
    Fixture f;
    dsl::CreateOptions o;
    o.name = "sn" + kind;
    if (kind == "stripe") for (auto& s : disks) o.tops.push_back({"disk", {s}});
    else o.tops.push_back({kind, disks});
    auto p = dsl::WritablePool::create(o);
    if (!p) { uzt::fail(__FILE__, __LINE__, "create: " + p.error().message); dropRamDisks(disks); return; }
    f.pool = std::move(*p);
    const std::string V = o.name + "/vol";
    CHECK(f.pool->createVolume(V, kVol, 8192).ok());
    f.expect[V] = std::vector<uint8_t>(kVol, 0);
    f.scribble(V, 1, 60);
    f.check("first writes");

    CHECK(f.pool->createSnapshot(V + "@a").ok());
    f.expect[V + "@a"] = f.expect[V];
    CHECK(f.pool->createSnapshot(V + "@a").error().code == UZFS_EEXIST);
    CHECK(!f.pool->createSnapshot(V + "@bad/name"));
    f.check("snapshot a");
    f.scribble(V, 2, 50);   // kills blocks @a holds
    f.check("writes after a");
    CHECK(f.pool->createSnapshot(V + "@b").ok());
    f.expect[V + "@b"] = f.expect[V];
    f.scribble(V, 3, 50);
    CHECK(f.pool->createSnapshot(V + "@c").ok());
    f.expect[V + "@c"] = f.expect[V];
    f.scribble(V, 4, 40);
    f.check("three snapshots");

    // Rollback needs the newest snapshot.
    CHECK(!f.pool->rollback(V + "@b"));
    CHECK(f.pool->rollback(V + "@c").ok());
    f.expect[V] = f.expect[V + "@c"];
    f.check("rollback to c");
    f.scribble(V, 5, 30);
    f.check("writes after rollback");

    // A clone of b, written, with a snapshot of its own.
    const std::string C = o.name + "/clone";
    CHECK(f.pool->cloneSnapshot(V + "@b", C).ok());
    f.expect[C] = f.expect[V + "@b"];
    f.check("clone of b");
    CHECK(!f.pool->destroySnapshot(V + "@b"));   // has a clone
    f.scribble(C, 6, 40);
    CHECK(f.pool->createSnapshot(C + "@x").ok());
    f.expect[C + "@x"] = f.expect[C];
    f.scribble(C, 7, 20);
    f.check("clone written");

    // Destroy the middle snapshot of the volume, then the oldest.
    CHECK(f.pool->destroySnapshot(V + "@c").ok());
    f.expect.erase(V + "@c");
    f.check("destroy c");
    CHECK(f.pool->destroySnapshot(V + "@a").ok());
    f.expect.erase(V + "@a");
    f.check("destroy a");
    f.scribble(V, 8, 30);
    f.check("writes after destroys");

    // The clone: its snapshot, then the clone itself; then b can go.
    CHECK(!f.pool->destroyVolume(C));            // has a snapshot
    CHECK(f.pool->destroySnapshot(C + "@x").ok());
    f.expect.erase(C + "@x");
    CHECK(f.pool->destroyVolume(C).ok());
    f.expect.erase(C);
    f.check("clone destroyed");
    CHECK(f.pool->destroySnapshot(V + "@b").ok());
    f.expect.erase(V + "@b");
    f.check("destroy b");
    CHECK(f.pool->createSnapshot(V + "@keep").ok());
    f.expect[V + "@keep"] = f.expect[V];
    f.scribble(V, 9, 20);
    f.check("final");

    auto head = f.expect[V], keep = f.expect[V + "@keep"];
    CHECK(f.pool->exportPool().ok());
    f.pool.reset();
    // Read-only re-import sees the same.
    auto pools = pool::findPools(pool::readLabels(disks));
    for (const auto& c : pools) {
        if (c.name != o.name) continue;
        auto r = pool::PoolReader::open(c);
        CHECK(r.ok());
        if (!r) break;
        auto v = dsl::PoolView::open(std::move(*r));
        CHECK(v.ok());
        if (!v) break;
        for (const auto& [name, img] : std::map<std::string, std::vector<uint8_t>>{{V, head}, {V + "@keep", keep}}) {
            auto vol = (*v)->openVolume(name);
            CHECK(vol.ok());
            if (!vol) continue;
            std::vector<uint8_t> got(kVol);
            CHECK((*vol)->read(0, got).ok());
            CHECK(got == img);
        }
        auto ds = (*v)->datasets();
        CHECK(ds.ok());
        if (ds) CHECK_EQ(ds->size(), size_t(3));   // root, vol, vol@keep
    }
    dropRamDisks(disks);
}

} // namespace

TEST(snap_volume_stripe) { scenario("stripe", 2); }
TEST(snap_volume_raidz1) { scenario("raidz1", 3); }

TEST(snap_holds_and_deferred_destroy) {
    auto disks = ramDisks("hold", 1);
    dsl::CreateOptions o;
    o.name = "snhold";
    o.tops.push_back({"disk", disks});
    auto p = dsl::WritablePool::create(o);
    CHECK(p.ok());
    if (!p) { dropRamDisks(disks); return; }
    auto& w = **p;
    CHECK(w.createVolume("snhold/v", 1 << 20, 4096).ok());
    CHECK(w.createSnapshot("snhold/v@h").ok());
    CHECK(w.hold("snhold/v@h", "keep").ok());
    auto h = w.holds("snhold/v@h");
    CHECK(h.ok());
    if (h) {
        CHECK_EQ(h->size(), size_t(1));
        if (!h->empty()) CHECK_EQ((*h)[0].first, std::string("keep"));
    }
    CHECK(w.hold("snhold/v@h", "keep").error().code == UZFS_EEXIST);
    CHECK(!w.destroySnapshot("snhold/v@h"));
    CHECK(w.destroySnapshotDeferred("snhold/v@h").ok());
    auto ds = w.datasets();
    bool present = false;
    if (ds) for (const auto& i : *ds) present |= i.name == "snhold/v@h";
    CHECK(present);
    CHECK(w.release("snhold/v@h", "keep").ok());
    ds = w.datasets();
    present = false;
    if (ds) for (const auto& i : *ds) present |= i.name == "snhold/v@h";
    CHECK(!present);
    auto inv = w.checkInvariants();
    CHECK(inv.ok() && inv->empty());
    CHECK(w.exportPool().ok());
    dropRamDisks(disks);
}
