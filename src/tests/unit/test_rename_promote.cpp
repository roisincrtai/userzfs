// test_rename_promote.cpp — zfs rename (filesystems, volumes, moves,
// snapshots, recursive) and zfs promote (S18 §6.16, §6.18, §6.19): contents
// of every volume and snapshot, the DSL identities after every step, the
// accounting of moves with reservations, the promotion round trip and a
// read-only re-import.  All test names start with "rp_".

#include "test.h"

#include "dsl/pool_view.h"
#include "dsl/writable_pool.h"
#include "platform/device.h"
#include "pool/pool_reader.h"

#include <cstring>
#include <map>
#include <random>
#include <tuple>

using namespace userzfs;

namespace {

platform::DeviceRegistry& registry() { return platform::DeviceRegistry::instance(); }

std::vector<std::string> ramDisks(const std::string& tag, size_t count) {
    std::vector<std::string> specs;
    for (size_t i = 0; i < count; ++i) {
        const std::string name = "rp-" + tag + "-" + std::to_string(i);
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

// zfs set reservation=R [quota=Q] (0 = none; quota only for filesystems).
Result<void> setLimits(dsl::WritablePool& w, const std::string& name, uint64_t reservation, uint64_t quota, bool withQuota = false) {
    std::vector<std::pair<std::string, std::string>> v{{"reservation", reservation ? std::to_string(reservation) : "none"}};
    if (withQuota) v.push_back({"quota", quota ? std::to_string(quota) : "none"});
    auto r = w.setProperties(name, v);
    if (!r) uzt::fail(__FILE__, __LINE__, "zfs set on " + name + ": " + r.error().message);
    return r;
}

// The root's used includes $MOS, which moves by a few KiB with every txg.
bool near(uint64_t a, uint64_t b) { return (a > b ? a - b : b - a) < (256u << 10); }

// What a dataset looks like from outside (names excluded).
using Acc = std::tuple<uint64_t, uint64_t, uint64_t, uint64_t, std::string, uint64_t, uint64_t, uint64_t, uint64_t>;

struct Fixture {
    std::unique_ptr<dsl::WritablePool> pool;
    std::map<std::string, std::vector<uint8_t>> expect;   // dataset or snapshot -> contents

    void check(const std::string& step) {
        auto inv = pool->checkInvariants();
        if (!inv) { uzt::fail(__FILE__, __LINE__, step + ": invariants: " + inv.error().message); return; }
        for (const auto& m : *inv) uzt::fail(__FILE__, __LINE__, step + ": " + m);
        for (const auto& [name, img] : expect) {
            auto v = pool->openVolume(name, true);
            if (!v) { uzt::fail(__FILE__, __LINE__, step + ": open " + name + ": " + v.error().message); continue; }
            std::vector<uint8_t> got(img.size());
            CHECK((*v)->read(0, got).ok());
            if (got != img) uzt::fail(__FILE__, __LINE__, step + ": contents of " + name + " differ");
        }
    }
    void scribble(const std::string& name, uint32_t seed, int writes) {
        auto v = pool->openVolume(name, false);
        if (!v) { uzt::fail(__FILE__, __LINE__, "open rw " + name + ": " + v.error().message); return; }
        std::mt19937_64 rng(seed);
        auto& img = expect[name];
        if (img.empty()) img.assign(kVol, 0);
        for (int i = 0; i < writes; ++i) {
            uint64_t len = 4096 * (1 + rng() % 40), off = (rng() % ((kVol - len) / 4096)) * 4096;
            std::vector<uint8_t> d(len);
            for (auto& b : d) b = uint8_t(rng());
            CHECK((*v)->write(off, d).ok());
            std::memcpy(img.data() + off, d.data(), len);
        }
        CHECK((*v)->flush().ok());
    }
    // Renames expectations: `from` and everything of or below it.
    void rename(const std::string& from, const std::string& to) {
        std::map<std::string, std::vector<uint8_t>> next;
        for (auto& [n, img] : expect) {
            const bool hit = n == from || n.rfind(from + "/", 0) == 0 || n.rfind(from + "@", 0) == 0;
            next[hit ? to + n.substr(from.size()) : n] = std::move(img);
        }
        expect = std::move(next);
    }
    // Records of every dataset; the root's used is left out (it includes
    // $MOS, which changes with every txg).
    std::map<std::string, Acc> accounting() {
        std::map<std::string, Acc> out;
        auto ds = pool->datasets();
        CHECK(ds.ok());
        if (!ds) return out;
        for (const auto& i : *ds)
            out[i.name] = Acc{i.name == pool->name() ? 0 : i.used, i.referenced, i.compressed, i.uncompressed, i.origin, i.guid,
                              i.creationTxg, i.object, i.directory};
        return out;
    }
    // Fails with every difference between two accounting() results.
    bool same(const std::map<std::string, Acc>& a, const std::map<std::string, Acc>& b, const std::string& step) {
        bool ok = true;
        for (const auto& [n, x] : a)
            if (!b.count(n)) { uzt::fail(__FILE__, __LINE__, step + ": " + n + " missing"); ok = false; }
            else if (b.at(n) != x) {
                const auto& y = b.at(n);
                uzt::fail(__FILE__, __LINE__, step + ": " + n + " differs: used " + std::to_string(std::get<0>(x)) + " / " +
                                                  std::to_string(std::get<0>(y)) + ", referenced " + std::to_string(std::get<1>(x)) + " / " +
                                                  std::to_string(std::get<1>(y)) + ", origin " + std::get<4>(x) + " / " + std::get<4>(y));
                ok = false;
            }
        for (const auto& [n, y] : b)
            if (!a.count(n)) { uzt::fail(__FILE__, __LINE__, step + ": " + n + " appeared"); ok = false; }
        return ok;
    }
    const dsl::DatasetInfo* info(const std::string& name, std::vector<dsl::DatasetInfo>& keep) {
        auto ds = pool->datasets();
        if (!ds) return nullptr;
        keep = std::move(*ds);
        for (const auto& i : keep)
            if (i.name == name) return &i;
        return nullptr;
    }
    uint64_t used(const std::string& name) {
        std::vector<dsl::DatasetInfo> keep;
        const auto* i = info(name, keep);
        return i ? i->used : ~uint64_t(0);
    }
    std::string origin(const std::string& name) {
        std::vector<dsl::DatasetInfo> keep;
        const auto* i = info(name, keep);
        return i ? i->origin : "<missing>";
    }
    bool exists(const std::string& name) {
        std::vector<dsl::DatasetInfo> keep;
        return info(name, keep) != nullptr;
    }
};

std::unique_ptr<dsl::WritablePool> makePool(const std::string& name, const std::string& kind, const std::vector<std::string>& disks) {
    dsl::CreateOptions o;
    o.name = name;
    if (kind == "stripe") for (auto& s : disks) o.tops.push_back({"disk", {s}});
    else o.tops.push_back({kind, disks});
    auto p = dsl::WritablePool::create(o);
    if (!p) { uzt::fail(__FILE__, __LINE__, "create: " + p.error().message); return nullptr; }
    return std::move(*p);
}

// Read-only re-import: every expected volume and snapshot reads the same,
// and the dataset names are exactly `names` (when given).
void reimportCheck(const std::vector<std::string>& disks, const std::string& poolName,
                   const std::map<std::string, std::vector<uint8_t>>& expect, const std::vector<std::string>& absent) {
    auto pools = pool::findPools(pool::readLabels(disks));
    bool found = false;
    for (const auto& c : pools) {
        if (c.name != poolName) continue;
        found = true;
        auto r = pool::PoolReader::open(c);
        CHECK(r.ok());
        if (!r) break;
        auto v = dsl::PoolView::open(std::move(*r));
        CHECK(v.ok());
        if (!v) break;
        for (const auto& [name, img] : expect) {
            auto vol = (*v)->openVolume(name);
            if (!vol) { uzt::fail(__FILE__, __LINE__, "re-import: open " + name + ": " + vol.error().message); continue; }
            std::vector<uint8_t> got(img.size());
            CHECK((*vol)->read(0, got).ok());
            if (got != img) uzt::fail(__FILE__, __LINE__, "re-import: contents of " + name + " differ");
        }
        auto ds = (*v)->datasets();
        CHECK(ds.ok());
        if (ds)
            for (const auto& i : *ds)
                for (const auto& a : absent)
                    if (i.name == a) uzt::fail(__FILE__, __LINE__, "re-import: " + a + " still listed");
    }
    CHECK(found);
}

} // namespace

// ---------------------------------------------------------------------------
// Filesystem and volume rename, moves with reservations (§6.18).

TEST(rp_rename_and_move_with_reservations) {
    auto disks = ramDisks("mv", 2);
    Fixture f;
    f.pool = makePool("rpmv", "stripe", disks);
    if (!f.pool) { dropRamDisks(disks); return; }
    auto& w = *f.pool;
    // A filesystem besides the root: a clone of the root's snapshot.
    CHECK(w.createSnapshot("rpmv@base").ok());
    CHECK(w.cloneSnapshot("rpmv@base", "rpmv/fs").ok());
    CHECK(w.cloneSnapshot("rpmv@base", "rpmv/fs/sub").ok());
    CHECK(w.createVolume("rpmv/v", kVol, 8192).ok());
    f.scribble("rpmv/v", 1, 50);
    CHECK(w.createSnapshot("rpmv/v@one").ok());
    f.expect["rpmv/v@one"] = f.expect["rpmv/v"];
    f.scribble("rpmv/v", 2, 30);
    CHECK(w.createVolume("rpmv/fs/inner", kVol, 4096).ok());
    f.scribble("rpmv/fs/inner", 3, 20);
    f.check("setup");

    // Reservations: v has an unused part, fs a small one that its children exceed.
    const uint64_t vUsed = f.used("rpmv/v");
    CHECK(setLimits(w, "rpmv/v", vUsed + (16ull << 20), 0).ok());
    CHECK(setLimits(w, "rpmv/fs", 1ull << 20, 0, true).ok());
    f.check("reservations set");
    const uint64_t rootBefore = f.used("rpmv"), fsBefore = f.used("rpmv/fs");
    auto before = f.accounting();

    // Errors leave everything unchanged.
    CHECK(w.renameDataset("rpmv/v", "rpmv/fs/inner").error().code == UZFS_EEXIST);
    CHECK(w.renameDataset("rpmv/v", "rpmv/v").error().code == UZFS_EEXIST);
    CHECK(w.renameDataset("rpmv/v", "rpmv/nope/v").error().code == UZFS_ENOENT);
    CHECK(w.renameDataset("rpmv/nope", "rpmv/x").error().code == UZFS_ENOENT);
    CHECK(w.renameDataset("rpmv/v", "rpmv/fs/inner/v").error().code == UZFS_EINVAL);   // a volume cannot be a parent
    CHECK(w.renameDataset("rpmv", "rpmv/x").error().code == UZFS_EINVAL);              // the root
    CHECK(w.renameDataset("rpmv/fs", "rpmv/fs/sub/fs").error().code == UZFS_EINVAL);   // below itself
    CHECK(w.renameDataset("rpmv/v", "other/v").error().code == UZFS_EINVAL);
    CHECK(w.renameDataset("rpmv/v", "rpmv/b@d").error().code == UZFS_EINVAL);
    CHECK(w.renameDataset("rpmv/v", "rpmv/b%d").error().code == UZFS_EINVAL);
    CHECK(w.renameDataset("rpmv/v", "rpmv/b*d").error().code == UZFS_EINVAL);
    CHECK(w.renameDataset("rpmv/v", "rpmv/..").error().code == UZFS_EINVAL);
    CHECK(w.renameDataset("rpmv/v", "rpmv//v").error().code == UZFS_EINVAL);
    CHECK(w.renameDataset("rpmv/v", "rpmv/" + std::string(260, 'x')).error().code == UZFS_EINVAL);
    CHECK(w.renameDataset("rpmv/v", "rpmv/fs/" + std::string(245, 'x')).error().code == UZFS_EINVAL);   // snapshot name too long
    f.same(before, f.accounting(), "refused renames");
    f.check("refused renames");

    // A handle open across the move follows it.
    auto handle = w.openVolume("rpmv/v", false);
    CHECK(handle.ok());

    // Move v (with its reservation) under fs.
    CHECK(w.renameDataset("rpmv/v", "rpmv/fs/v").ok());
    f.rename("rpmv/v", "rpmv/fs/v");
    f.check("moved under fs");
    CHECK(!f.exists("rpmv/v"));
    CHECK(!f.exists("rpmv/v@one"));
    CHECK(f.exists("rpmv/fs/v@one"));
    CHECK_EQ(f.used("rpmv/fs/v"), vUsed);
    // fs now holds max(v.used, reservation) more; its own reservation was
    // already exceeded, so the root's used does not change.
    CHECK_EQ(f.used("rpmv/fs"), fsBefore + vUsed + (16ull << 20));
    CHECK(near(f.used("rpmv"), rootBefore));
    if (handle) {
        std::vector<uint8_t> d(8192, 0xA5);
        CHECK((*handle)->write(0, d).ok());
        CHECK((*handle)->flush().ok());
        std::memcpy(f.expect["rpmv/fs/v"].data(), d.data(), d.size());
        handle->reset();
    }
    f.check("written through the old handle");

    // Rename in place: no accounting changes at all.
    auto inPlace = f.accounting();
    CHECK(w.renameDataset("rpmv/fs/v", "rpmv/fs/w").ok());
    f.rename("rpmv/fs/v", "rpmv/fs/w");
    f.check("renamed in place");
    auto after = f.accounting();
    for (const auto& [n, a] : inPlace) {
        std::string m = n;
        if (n.rfind("rpmv/fs/v", 0) == 0) m = "rpmv/fs/w" + n.substr(9);
        if (!after.count(m)) { uzt::fail(__FILE__, __LINE__, "missing after in-place rename: " + m); continue; }
        if (after[m] != a) uzt::fail(__FILE__, __LINE__, "in-place rename changed the records of " + n);
    }

    // Move the filesystem with everything below it to a deeper place, and back.
    CHECK(w.renameDataset("rpmv/fs", "rpmv/fs2").ok());
    f.rename("rpmv/fs", "rpmv/fs2");
    f.check("filesystem renamed");
    CHECK(f.exists("rpmv/fs2/w@one"));
    CHECK(f.exists("rpmv/fs2/sub"));
    CHECK(w.renameDataset("rpmv/fs2/w", "rpmv/fs2/sub/w").ok());
    f.rename("rpmv/fs2/w", "rpmv/fs2/sub/w");
    f.check("moved one level down");
    CHECK(w.renameDataset("rpmv/fs2/sub/w", "rpmv/v").ok());
    f.rename("rpmv/fs2/sub/w", "rpmv/v");
    f.check("moved back to the root");
    CHECK(near(f.used("rpmv"), rootBefore));
    CHECK_EQ(f.used("rpmv/fs2"), fsBefore);

    // Space: a quota on the new parent that the moved space would exceed.
    const uint64_t fs2Used = f.used("rpmv/fs2");
    CHECK(setLimits(w, "rpmv/fs2", 1ull << 20, fs2Used + 4096, true).ok());
    before = f.accounting();
    CHECK(w.renameDataset("rpmv/v", "rpmv/fs2/v").error().code == UZFS_ENOSPC);
    f.same(before, f.accounting(), "refused move (quota)");
    CHECK(setLimits(w, "rpmv/fs2", 1ull << 20, 0, true).ok());
    // Writes after all the moves.
    f.scribble("rpmv/v", 4, 20);
    f.scribble("rpmv/fs2/inner", 5, 20);
    f.check("writes after moves");

    auto expect = f.expect;
    CHECK(w.exportPool().ok());
    f.pool.reset();
    reimportCheck(disks, "rpmv", expect, {"rpmv/fs", "rpmv/fs/v", "rpmv/fs2/w"});
    dropRamDisks(disks);
}

// ---------------------------------------------------------------------------
// Snapshot rename, single and recursive (§6.19).

TEST(rp_snapshot_rename) {
    auto disks = ramDisks("sr", 1);
    Fixture f;
    f.pool = makePool("rpsr", "stripe", disks);
    if (!f.pool) { dropRamDisks(disks); return; }
    auto& w = *f.pool;
    CHECK(w.createSnapshot("rpsr@base").ok());
    CHECK(w.cloneSnapshot("rpsr@base", "rpsr/fs").ok());
    CHECK(w.createVolume("rpsr/fs/x", kVol, 8192).ok());
    CHECK(w.createVolume("rpsr/fs/y", kVol, 8192).ok());
    f.scribble("rpsr/fs/x", 1, 30);
    f.scribble("rpsr/fs/y", 2, 30);
    // §6.19.5: fs has a and b, fs/x has a, fs/y has b only.
    CHECK(w.createSnapshots({"rpsr/fs@a", "rpsr/fs/x@a"}).ok());
    f.expect["rpsr/fs/x@a"] = f.expect["rpsr/fs/x"];
    f.scribble("rpsr/fs/x", 3, 20);
    CHECK(w.createSnapshots({"rpsr/fs@b", "rpsr/fs/y@b"}).ok());
    f.expect["rpsr/fs/y@b"] = f.expect["rpsr/fs/y"];
    f.scribble("rpsr/fs/y", 4, 20);
    // x@a is the origin of a clone and is held.
    CHECK(w.cloneSnapshot("rpsr/fs/x@a", "rpsr/cx").ok());
    f.expect["rpsr/cx"] = f.expect["rpsr/fs/x@a"];
    CHECK(w.hold("rpsr/fs/x@a", "keep").ok());
    f.check("setup");
    auto before = f.accounting();

    // Refusals: nothing renamed.
    CHECK(w.renameSnapshot("rpsr/fs@a", "rpsr/fs@b", true).error().code == UZFS_EEXIST);   // because of fs itself
    CHECK(w.renameSnapshot("rpsr/fs@a", "rpsr/fs@a", false).error().code == UZFS_EEXIST);
    CHECK(w.renameSnapshot("rpsr/fs@zz", "rpsr/fs@c", true).error().code == UZFS_ENOENT);
    CHECK(w.renameSnapshot("rpsr/fs/y@a", "rpsr/fs/y@c", false).error().code == UZFS_ENOENT);
    CHECK(w.renameSnapshot("rpsr/fs@a", "rpsr/fs/x@c", false).error().code == UZFS_EINVAL);   // another dataset
    CHECK(w.renameSnapshot("rpsr/fs@a", "rpsr/fs@c/d", false).error().code == UZFS_EINVAL);
    CHECK(w.renameSnapshot("rpsr/fs@a", "rpsr/fs@c%d", false).error().code == UZFS_EINVAL);
    CHECK(w.renameSnapshot("rpsr/fs@a", "rpsr/fs@", false).error().code == UZFS_EINVAL);
    CHECK(w.renameSnapshot("rpsr/fs@a", "rpsr/fs@$x", false).error().code == UZFS_EINVAL);
    CHECK(w.renameSnapshot("rpsr/fs@a", "rpsr/fs@" + std::string(250, 'n'), true).error().code == UZFS_EINVAL);
    f.same(before, f.accounting(), "refused snapshot renames");

    // Recursive: fs and fs/x renamed, fs/y skipped.
    CHECK(w.renameSnapshot("rpsr/fs@a", "rpsr/fs@c", true).ok());
    f.rename("rpsr/fs/x@a", "rpsr/fs/x@c");
    f.check("rename -r a -> c");
    CHECK(f.exists("rpsr/fs@c"));
    CHECK(f.exists("rpsr/fs/x@c"));
    CHECK(!f.exists("rpsr/fs@a"));
    CHECK(!f.exists("rpsr/fs/x@a"));
    CHECK(f.exists("rpsr/fs/y@b"));
    CHECK_EQ(f.origin("rpsr/cx"), std::string("rpsr/fs/x@c"));
    auto holds = w.holds("rpsr/fs/x@c");
    CHECK(holds.ok() && holds->size() == 1);
    // Only names changed.
    auto after = f.accounting();
    CHECK_EQ(after.size(), before.size());
    CHECK(std::get<0>(after["rpsr/fs/x@c"]) == std::get<0>(before["rpsr/fs/x@a"]));
    CHECK(std::get<5>(after["rpsr/fs/x@c"]) == std::get<5>(before["rpsr/fs/x@a"]));
    CHECK(std::get<0>(after["rpsr/fs"]) == std::get<0>(before["rpsr/fs"]));

    // Recursive from a dataset without the snapshot below the top fails at the top.
    CHECK(w.renameSnapshot("rpsr/fs/y@c", "rpsr/fs/y@d", true).error().code == UZFS_ENOENT);
    // Single rename, and through renameDataset with snapshot names.
    CHECK(w.renameSnapshot("rpsr/fs/x@c", "rpsr/fs/x@d", false).ok());
    f.rename("rpsr/fs/x@c", "rpsr/fs/x@d");
    CHECK(w.renameDataset("rpsr/fs/y@b", "rpsr/fs/y@e").ok());
    f.rename("rpsr/fs/y@b", "rpsr/fs/y@e");
    f.check("single renames");
    // A renamed snapshot behaves as before: written over, destroyed, cloned.
    f.scribble("rpsr/fs/y", 5, 10);
    CHECK(w.createSnapshot("rpsr/fs/y@b").ok());   // the old name is free again
    f.expect["rpsr/fs/y@b"] = f.expect["rpsr/fs/y"];
    CHECK(w.destroySnapshot("rpsr/fs/y@e").ok());
    f.expect.erase("rpsr/fs/y@e");
    f.check("old name reused, renamed one destroyed");
    CHECK(w.release("rpsr/fs/x@d", "keep").ok());

    // Promotion of the root's clone: the root becomes a clone of fs@base.
    CHECK(w.promote("rpsr/fs").ok());
    f.check("root clone promoted");
    CHECK(f.exists("rpsr/fs@base"));
    CHECK(!f.exists("rpsr@base"));
    CHECK_EQ(f.origin("rpsr"), std::string("rpsr/fs@base"));
    CHECK_EQ(f.origin("rpsr/fs"), std::string(""));
    CHECK(w.promote("rpsr").ok());
    f.check("root promoted back");
    CHECK(f.exists("rpsr@base"));
    CHECK_EQ(f.origin("rpsr/fs"), std::string("rpsr@base"));

    auto expect = f.expect;
    CHECK(w.exportPool().ok());
    f.pool.reset();
    reimportCheck(disks, "rpsr", expect, {"rpsr/fs@a", "rpsr/fs/x@a", "rpsr/fs/x@c", "rpsr/fs/y@e"});
    dropRamDisks(disks);
}

// ---------------------------------------------------------------------------
// Promotion (§6.16): several snapshots, other clones, the round trip.

namespace {

void promoteScenario(const std::string& kind, size_t n) {
    auto disks = ramDisks("pr" + kind, n);
    Fixture f;
    const std::string P = "rppr" + kind;
    f.pool = makePool(P, kind, disks);
    if (!f.pool) { dropRamDisks(disks); return; }
    auto& w = *f.pool;
    const std::string V = P + "/vol", C = P + "/clone", C2 = P + "/ca", C3 = P + "/cc";
    CHECK(w.createVolume(V, kVol, 8192).ok());
    f.scribble(V, 1, 50);
    CHECK(w.createSnapshot(V + "@a").ok());
    f.expect[V + "@a"] = f.expect[V];
    f.scribble(V, 2, 40);
    CHECK(w.createSnapshot(V + "@b").ok());
    f.expect[V + "@b"] = f.expect[V];
    f.scribble(V, 3, 40);
    CHECK(w.createSnapshot(V + "@c").ok());
    f.expect[V + "@c"] = f.expect[V];
    f.scribble(V, 4, 30);
    // The clone to promote, with writes and a snapshot of its own.
    CHECK(w.cloneSnapshot(V + "@b", C).ok());
    f.expect[C] = f.expect[V + "@b"];
    f.scribble(C, 5, 40);
    CHECK(w.createSnapshot(C + "@x").ok());
    f.expect[C + "@x"] = f.expect[C];
    f.scribble(C, 6, 20);
    // Other clones: of a moved snapshot (a) and of one that stays (c).
    CHECK(w.cloneSnapshot(V + "@a", C2).ok());
    f.expect[C2] = f.expect[V + "@a"];
    f.scribble(C2, 7, 10);
    CHECK(w.cloneSnapshot(V + "@c", C3).ok());
    f.expect[C3] = f.expect[V + "@c"];
    CHECK(w.hold(V + "@a", "keep").ok());
    f.check("setup");

    // Refusals.
    CHECK(w.promote(V).error().code == UZFS_EINVAL);           // not a clone
    CHECK(w.promote(V + "@a").error().code == UZFS_EINVAL);    // a snapshot
    CHECK(w.promote(P + "/none").error().code == UZFS_ENOENT);
    CHECK(w.createSnapshot(C + "@a").ok());                    // name conflict with V@a
    f.expect[C + "@a"] = f.expect[C];
    auto before = f.accounting();
    auto r = w.promote(C);
    CHECK(!r && r.error().code == UZFS_EEXIST);
    f.same(before, f.accounting(), "refused promotion");
    CHECK(w.renameSnapshot(C + "@a", C + "@mine", false).ok());
    f.rename(C + "@a", C + "@mine");
    f.check("conflict renamed away");

    // A read handle on a moved snapshot follows the promotion.
    auto snapHandle = w.openVolume(V + "@a", true);
    CHECK(snapHandle.ok());

    const auto acc0 = f.accounting();
    const uint64_t sum0 = f.used(V) + f.used(C);
    CHECK(w.promote(C).ok());
    f.rename(V + "@a", C + "@a");
    f.rename(V + "@b", C + "@b");
    f.check("promoted");
    CHECK(f.exists(C + "@a"));
    CHECK(f.exists(C + "@b"));
    CHECK(f.exists(V + "@c"));
    CHECK(!f.exists(V + "@a"));
    CHECK_EQ(f.origin(C), std::string(""));
    CHECK_EQ(f.origin(V), C + "@b");
    CHECK_EQ(f.origin(C2), C + "@a");
    CHECK_EQ(f.origin(C3), V + "@c");
    CHECK_EQ(f.used(V) + f.used(C), sum0);
    auto holds = w.holds(C + "@a");
    CHECK(holds.ok() && holds->size() == 1);
    if (snapHandle) {
        std::vector<uint8_t> got(kVol);
        CHECK((*snapHandle)->read(0, got).ok());
        CHECK(got == f.expect[C + "@a"]);
        snapHandle->reset();
    }
    CHECK(w.promote(C).error().code == UZFS_EINVAL);   // no longer a clone

    // And back: every record and value as before (§6.16.10 round trip).
    CHECK(w.promote(V).ok());
    f.rename(C + "@a", V + "@a");
    f.rename(C + "@b", V + "@b");
    f.check("promoted back");
    f.same(acc0, f.accounting(), "round trip");

    // A clone of a clone: G is a snapshot of a third dataset.
    const std::string C4 = P + "/cx";
    CHECK(w.cloneSnapshot(C + "@x", C4).ok());
    f.expect[C4] = f.expect[C + "@x"];
    f.scribble(C4, 8, 10);
    f.check("clone of a clone");
    const auto acc2 = f.accounting();
    CHECK(w.promote(C4).ok());
    f.rename(C + "@x", C4 + "@x");
    f.check("clone of a clone promoted");
    CHECK_EQ(f.origin(C4), V + "@b");
    CHECK_EQ(f.origin(C), C4 + "@x");
    CHECK(w.promote(C).ok());
    f.rename(C4 + "@x", C + "@x");
    f.check("and back");
    f.same(acc2, f.accounting(), "clone of a clone round trip");

    // Promote again and keep going: writes, snapshots, destroys.
    CHECK(w.promote(C).ok());
    f.rename(V + "@a", C + "@a");
    f.rename(V + "@b", C + "@b");
    f.check("promoted for good");
    f.scribble(V, 9, 20);
    f.scribble(C, 10, 20);
    CHECK(w.createSnapshot(V + "@d").ok());
    f.expect[V + "@d"] = f.expect[V];
    f.scribble(V, 11, 10);
    f.check("writes after promotion");
    CHECK(w.destroySnapshot(C + "@mine").ok());
    f.expect.erase(C + "@mine");
    CHECK(w.release(C + "@a", "keep").ok());
    CHECK(w.destroyVolume(C2).ok());
    f.expect.erase(C2);
    CHECK(w.destroySnapshot(C + "@a").ok());
    f.expect.erase(C + "@a");
    f.check("destroys after promotion");
    CHECK(w.destroySnapshot(V + "@c").error().code == UZFS_EBUSY);   // C3 is its clone
    CHECK(w.destroyVolume(C3).ok());
    f.expect.erase(C3);
    CHECK(w.destroySnapshot(V + "@c").ok());
    f.expect.erase(V + "@c");
    f.check("clone of the staying snapshot gone");

    auto expect = f.expect;
    CHECK(w.exportPool().ok());
    f.pool.reset();
    reimportCheck(disks, P, expect, {V + "@a", V + "@b", C2, C3});
    dropRamDisks(disks);
}

} // namespace

TEST(rp_promote_stripe) { promoteScenario("stripe", 2); }
TEST(rp_promote_raidz1) { promoteScenario("raidz1", 3); }
