// test_pool_write.cpp — milestone M3 write path; see doc/design/m3-write.md.
// New vdev trees, labels, vdev writes and txg commits (specs S05, S06, S21).
// All test names start with "pool_write_".

#include "golden.h"
#include "test.h"

#include "codec/byteorder.h"
#include "codec/checksum.h"
#include "platform/device.h"
#include "pool/pool_reader.h"
#include "pool/pool_writer.h"
#include "space/space_manager.h"
#include "vdev/label.h"
#include "vdev/raidz.h"
#include "vdev/vdev.h"

#include <algorithm>
#include <cstring>
#include <random>

using namespace userzfs;
using codec::ByteOrder;
using codec::NvList;

namespace {

platform::DeviceRegistry& registry() { return platform::DeviceRegistry::instance(); }

std::vector<uint8_t> randomBytes(size_t n, uint32_t seed) {
    std::mt19937 rng(seed);
    std::vector<uint8_t> v(n);
    for (auto& b : v) b = uint8_t(rng());
    return v;
}

// RAM disks "pw-<tag>-<i>", recreated empty.
std::vector<std::string> ramDisks(const std::string& tag, size_t count, uint64_t size = 72ULL << 20,
                                  uint32_t sector = 512) {
    std::vector<std::string> specs;
    for (size_t i = 0; i < count; ++i) {
        const std::string name = "pw-" + tag + "-" + std::to_string(i);
        (void)registry().destroyRamDisk(name);
        CHECK(registry().createRamDisk(name, size, sector).ok());
        specs.push_back("ram:" + name);
    }
    return specs;
}

void dropRamDisks(const std::vector<std::string>& specs) {
    for (const auto& s : specs) (void)registry().destroyRamDisk(s.substr(4));
}

struct Layout {
    const char* name;
    std::vector<pool::TopLevelSpec> tops;   // device specs filled by makeLayout
};

// One layout per redundancy type: two single-device top-levels, a 2-way
// mirror, raidz1 of 3, raidz2 of 4, raidz3 of 5.
std::vector<pool::TopLevelSpec> makeLayout(const std::string& kind, const std::vector<std::string>& specs) {
    if (kind == "stripe") return {{"file", {specs[0]}}, {"file", {specs[1]}}};
    return {{kind, specs}};
}

size_t deviceCount(const std::string& kind) {
    if (kind == "stripe" || kind == "mirror") return 2;
    return size_t(kind.back() - '0') + 2;
}

const char* const kLayouts[] = {"stripe", "mirror", "raidz1", "raidz2", "raidz3"};

// The pool configuration a caller hands to writeLabels / commitTxg.
NvList poolConfig(const std::string& name, const NvList& vdevTree, uint64_t txg) {
    NvList c;
    c.addUint64("version", 5000);
    c.addString("name", name);
    c.addUint64("state", 0);
    c.addUint64("txg", txg);
    c.addUint64("pool_guid", vdevTree.getUint64("guid").value_or(0));
    c.addString("hostname", "unit-test");
    c.addUint64("vdev_children", vdevTree.getNvListArray("children")->size());
    c.addNvList("vdev_tree", vdevTree);
    c.addNvList("features_for_read", NvList());
    return c;
}

uint64_t allocatableOf(uint64_t deviceSize) { return vdev::dataAreaEnd(vdev::alignedDeviceSize(deviceSize)) - vdev::kDataAreaStart; }

} // namespace

TEST(pool_write_new_tree_and_labels) {
    for (const std::string kind : kLayouts) {
        const auto specs = ramDisks("lab", deviceCount(kind));
        auto nt = pool::buildNewTree(makeLayout(kind, specs), 0, false);
        CHECK(nt.ok());
        if (!nt) continue;
        const NvList& tree = nt->vdevTree;
        CHECK(tree.getString("type") == std::optional<std::string>("root"));
        const uint64_t poolGuid = tree.getUint64("guid").value_or(0);
        CHECK(poolGuid != 0);
        CHECK_EQ(pool::guidSumOf(tree), pool::vdevGuidSum(*nt->root));

        // Top-level keys (S05 §6.2) and asize (S05 §2.3, S21 §2).
        const uint64_t alloc = allocatableOf(72ULL << 20) / 512 * 512;
        for (const auto& top : *tree.getNvListArray("children")) {
            for (const char* k : {"metaslab_array", "metaslab_shift", "ashift", "asize", "is_log", "create_txg", "guid", "id"})
                if (!top.getUint64(k)) uzt::fail(__FILE__, __LINE__, kind + ": top-level without " + k);
            CHECK_EQ(top.getUint64("ashift").value_or(0), uint64_t(9));
            CHECK_EQ(top.getUint64("create_txg").value_or(0), pool::kFirstTxg);
            const uint64_t asize = top.getUint64("asize").value_or(0);
            CHECK_EQ(top.getUint64("metaslab_shift").value_or(0), space::chooseMetaslabShift(asize));
            if (kind.rfind("raidz", 0) == 0) {
                CHECK_EQ(top.getUint64("nparity").value_or(0), uint64_t(kind.back() - '0'));
                CHECK_EQ(asize, alloc * specs.size());
            } else {
                CHECK_EQ(asize, alloc);
            }
        }

        const NvList cfg = poolConfig("tank-" + kind, tree, pool::kFirstTxg);
        CHECK(pool::writeLabels(*nt->root, cfg, pool::kFirstTxg).ok());

        // Read back with the M1 reader: one pool, four valid labels per device.
        auto labels = pool::readLabels(specs);
        for (const auto& d : labels) {
            if (d.labels.size() != 4) uzt::fail(__FILE__, __LINE__, kind + ": " + d.path + ": " + d.error);
            for (const auto& l : d.labels) {
                CHECK_EQ(l.txg, pool::kFirstTxg);
                CHECK_EQ(l.config.getUint64("pool_guid").value_or(0), poolGuid);
                CHECK(l.config.getNvList("features_for_read") != nullptr);
                CHECK_EQ(l.config.getUint64("state").value_or(9), uint64_t(0));
                CHECK(!l.config.has("create_txg"));
            }
        }
        auto pools = pool::findPools(labels);
        CHECK_EQ(pools.size(), size_t(1));
        if (pools.size() == 1) {
            CHECK_EQ(pools[0].guid, poolGuid);
            CHECK_EQ(pools[0].name, "tank-" + kind);
            for (const auto& p : pools[0].problems) uzt::fail(__FILE__, __LINE__, kind + ": " + p);
            CHECK_EQ(pool::guidSumOf(*pools[0].config.getNvList("vdev_tree")), pool::guidSumOf(tree));
        }
        // The ring is empty: no uberblock can be selected yet.
        if (pools.size() == 1) CHECK_EQ(pool::PoolReader::open(pools[0]).error().code, int(UZFS_ECORRUPT));

        // Labels of a device being added: txg 0 with create_txg (S05 §5.3).
        const NvList& top0 = (*tree.getNvListArray("children"))[0];
        NvList added = pool::labelConfigFor(cfg, top0, 1234, 0);
        CHECK_EQ(added.getUint64("txg").value_or(9), uint64_t(0));
        CHECK_EQ(added.getUint64("create_txg").value_or(0), pool::kFirstTxg);
        CHECK_EQ(added.getUint64("top_guid").value_or(0), top0.getUint64("guid").value_or(1));

        // The devices now hold an active pool's labels.
        auto again = pool::buildNewTree(makeLayout(kind, specs), 0, false);
        CHECK_EQ(again.ok() ? 0 : again.error().code, int(UZFS_EBUSY));
        auto forced = pool::buildNewTree(makeLayout(kind, specs), 0, true);
        CHECK(forced.ok());
        nt = Result<pool::NewTree>(makeError(UZFS_EINVAL, "released"));
        forced = Result<pool::NewTree>(makeError(UZFS_EINVAL, "released"));
        dropRamDisks(specs);
    }
}

TEST(pool_write_new_tree_checks) {
    const auto specs = ramDisks("chk", 3);
    CHECK_EQ(pool::buildNewTree({}, 0, false).error().code, int(UZFS_EINVAL));
    CHECK_EQ(pool::buildNewTree({{"mirror", {specs[0]}}}, 0, false).error().code, int(UZFS_EINVAL));
    CHECK_EQ(pool::buildNewTree({{"raidz2", {specs[0], specs[1]}}}, 0, false).error().code, int(UZFS_EINVAL));
    CHECK_EQ(pool::buildNewTree({{"file", {specs[0]}}, {"file", {specs[0]}}}, 0, false).error().code, int(UZFS_EINVAL));
    CHECK_EQ(pool::buildNewTree({{"draid", {specs[0]}}}, 0, false).error().code, int(UZFS_ENOTSUP));
    CHECK_EQ(pool::buildNewTree({{"file", {specs[0]}}}, 17, false).error().code, int(UZFS_EINVAL));
    {
        auto forced = pool::buildNewTree({{"raidz1", {specs[0], specs[1], specs[2]}}}, 12, false);
        CHECK(forced.ok());
        if (forced) {
            const auto& top = (*forced->vdevTree.getNvListArray("children"))[0];
            CHECK_EQ(top.getUint64("ashift").value_or(0), uint64_t(12));
            CHECK_EQ(top.getUint64("asize").value_or(0), allocatableOf(72ULL << 20) / 4096 * 4096 * 3);
        }
    }
    // 4 KiB-sector devices give ashift 12 and refuse a smaller forced ashift.
    const auto big = ramDisks("chk4k", 1, 72ULL << 20, 4096);
    {
        auto t = pool::buildNewTree({{"file", big}}, 0, false);
        CHECK(t.ok() && (*t->vdevTree.getNvListArray("children"))[0].getUint64("ashift") == std::optional<uint64_t>(12));
    }
    CHECK_EQ(pool::buildNewTree({{"file", big}}, 9, false).error().code, int(UZFS_EINVAL));
    dropRamDisks(big);
    dropRamDisks(specs);
}

TEST(pool_write_allocated_size_vectors) {
    // S21 §8.7.
    struct Geometry {
        size_t n;
        uint32_t ashift;
        const char* type;
        uint64_t expect[7];
    };
    const uint64_t psizes[7] = {512, 1024, 4096, 8192, 16384, 131072, 1048576};
    const Geometry geos[] = {
        {5, 12, "raidz1", {8192, 8192, 8192, 16384, 24576, 163840, 1310720}},
        {6, 12, "raidz2", {12288, 12288, 12288, 24576, 24576, 196608, 1572864}},
        {8, 9, "raidz3", {2048, 4096, 8192, 14336, 28672, 210944, 1679360}},
    };
    for (const auto& g : geos) {
        const auto specs = ramDisks("asz", g.n);
        auto nt = pool::buildNewTree({{g.type, specs}}, g.ashift, false);
        CHECK(nt.ok());
        if (nt) {
            const vdev::Vdev& top = *nt->root->children()[0];
            for (int i = 0; i < 7; ++i) CHECK_EQ(top.allocatedSize(psizes[i]), g.expect[i]);
        }
        nt = Result<pool::NewTree>(makeError(UZFS_EINVAL, "released"));
        dropRamDisks(specs);
    }
    // Leaves and mirrors round to 2^ashift.
    const auto specs = ramDisks("asz", 2);
    auto nt = pool::buildNewTree({{"mirror", specs}}, 12, false);
    CHECK(nt.ok() && nt->root->children()[0]->allocatedSize(5000) == 8192);
    nt = Result<pool::NewTree>(makeError(UZFS_EINVAL, "released"));
    dropRamDisks(specs);
}

namespace {

// Equality stands in for the block checksum (doc/design/m1-read.md).
bool sweepFinds(vdev::Vdev& root, const format::Dva& dva, const std::vector<uint8_t>& want) {
    for (int variant = 0; variant < 100000; ++variant) {
        std::vector<uint8_t> buf(want.size());
        auto r = root.readDva(dva, buf, variant);
        if (!r && r.error().code == UZFS_ENOENT) return false;
        if (r && buf == want) return true;
    }
    return false;
}

void zeroDataArea(const std::string& spec, uint64_t bytes) {
    auto dev = registry().findRamDisk(spec.substr(4));
    std::vector<uint8_t> zeros(bytes, 0);
    CHECK(dev->write(vdev::kDataAreaStart, zeros).ok());
}

} // namespace

TEST(pool_write_dva_round_trip) {
    for (const std::string kind : kLayouts) {
        const auto specs = ramDisks("rt", deviceCount(kind));
        for (uint32_t ashift : {9u, 12u}) {
            auto nt = pool::buildNewTree(makeLayout(kind, specs), ashift, true);
            CHECK(nt.ok());
            if (!nt) continue;
            vdev::Vdev& root = *nt->root;
            const uint64_t S = uint64_t(1) << ashift;

            // Blocks of several sizes (some not sector multiples) at
            // increasing offsets, on every top-level vdev.
            struct Block {
                format::Dva dva;
                std::vector<uint8_t> data;
            };
            std::vector<Block> blocks;
            const uint64_t sizes[] = {512, 1000, 4096, 12288, 40960, 131072, 5 * 4096 + 17, 1 << 20};
            for (uint32_t t = 0; t < root.children().size(); ++t) {
                uint64_t off = 0;
                int i = 0;
                for (uint64_t psize : sizes) {
                    Block b;
                    b.dva.vdev = t;
                    b.dva.offset = off;
                    b.dva.asize = root.children()[t]->allocatedSize(psize);
                    b.data = randomBytes(psize, uint32_t(t * 100 + i++ + ashift));
                    off += b.dva.asize + 3 * S;   // gaps: blocks start on different children
                    if (auto r = root.writeDva(b.dva, b.data); !r)
                        uzt::fail(__FILE__, __LINE__, kind + ": writeDva: " + r.error().message);
                    blocks.push_back(std::move(b));
                }
            }
            CHECK(root.flush().ok());
            for (const auto& b : blocks) {
                // readDva takes the psize rounded to sectors (S07 §4.2).
                std::vector<uint8_t> buf((b.data.size() + S - 1) / S * S);
                CHECK(root.readDva(b.dva, buf, 0).ok());
                if (!std::equal(b.data.begin(), b.data.end(), buf.begin()))
                    uzt::fail(__FILE__, __LINE__, kind + ": variant 0 differs");
                // The pad up to the sector is written as zeros.
                CHECK(std::all_of(buf.begin() + std::ptrdiff_t(b.data.size()), buf.end(), [](uint8_t x) { return x == 0; }));
            }

            // Redundant layouts: the reader rebuilds what was written after
            // the contents of as many children as the layout tolerates are lost.
            size_t tolerate = 0;
            if (kind == "mirror") tolerate = 1;
            if (kind.rfind("raidz", 0) == 0) tolerate = size_t(kind.back() - '0');
            for (size_t first = 0; tolerate && first < specs.size(); ++first) {
                for (size_t k = 0; k < tolerate; ++k) zeroDataArea(specs[(first + k) % specs.size()], 8ULL << 20);
                for (const auto& b : blocks) {
                    std::vector<uint8_t> want((b.data.size() + S - 1) / S * S, 0);
                    std::memcpy(want.data(), b.data.data(), b.data.size());
                    if (!sweepFinds(root, b.dva, want))
                        uzt::fail(__FILE__, __LINE__, kind + ": block not rebuilt after losing children");
                }
                // Restore by writing again (the write path recomputes parity).
                for (const auto& b : blocks) CHECK(root.writeDva(b.dva, b.data).ok());
            }
            nt = Result<pool::NewTree>(makeError(UZFS_EINVAL, "released"));
        }
        dropRamDisks(specs);
    }
}

TEST(pool_write_degraded_writes) {
    // A mirror with one side absent and a raidz2 with two children absent
    // still take writes; one more missing child fails them.
    const auto specs = ramDisks("deg", 4);
    auto nt = pool::buildNewTree({{"raidz2", specs}}, 9, false);
    CHECK(nt.ok());
    if (!nt) return;
    NvList cfg = poolConfig("deg", nt->vdevTree, 4);
    CHECK(pool::writeLabels(*nt->root, cfg, 4).ok());
    NvList tree = nt->vdevTree;
    nt = Result<pool::NewTree>(makeError(UZFS_EINVAL, "released"));

    auto build = [&](size_t absent) {
        NvList t = tree;
        NvList top = (*t.getNvListArray("children"))[0];
        std::vector<NvList> kids = *top.getNvListArray("children");
        for (size_t i = 0; i < absent; ++i) kids[i].addString("path", "ram:pw-nonexistent");
        top.addNvListArray("children", kids);
        t.addNvListArray("children", {top});
        return vdev::VdevTreeBuilder::build(t, [](const std::string& p) { return registry().open(p, false); });
    };
    const auto data = randomBytes(4096, 9);
    format::Dva dva;
    for (size_t absent = 0; absent <= 3; ++absent) {
        auto r = build(absent);
        CHECK(r.ok());
        if (!r) continue;
        dva.asize = r.value()->children()[0]->allocatedSize(data.size());
        const bool ok = r.value()->writeDva(dva, data).ok();
        CHECK_EQ(ok, absent <= 2);
        if (ok) CHECK(sweepFinds(*r.value(), dva, data));
        dva.offset += 64 * 1024;
    }
    dropRamDisks(specs);
}

TEST(pool_write_uberblock_slot_vector) {
    // S06 §5.7: little-endian, ashift 12, label 0, slot 5 (txg 5).
    pool::Uberblock ub;
    ub.version = 5000;
    ub.txg = 5;
    ub.guidSum = 0x123456789abcdef0ULL;
    ub.timestamp = 1700000000;
    ub.order = ByteOrder::Little;
    CHECK_EQ(pool::uberblockSlotFor(ub, 32), uint64_t(5));
    auto slot = pool::encodeUberblockSlot(ub, 4096, 151552);
    const uint8_t head[16] = {0x0c, 0xb1, 0xba, 0, 0, 0, 0, 0, 0x88, 0x13, 0, 0, 0, 0, 0, 0};
    CHECK(std::memcmp(slot.data(), head, 16) == 0);
    const uint8_t mmp[16] = {0x88, 0x13, 0, 0, 0, 0, 0, 0, 0x11, 0xea, 0x1c, 0xa1, 0, 0, 0, 0};
    CHECK(std::memcmp(slot.data() + 168, mmp, 16) == 0);
    const uint64_t w[4] = {0xaf3eee7f28dbd338ULL, 0x473f48ff48c141c2ULL, 0xef459aa182eeb912ULL, 0x154fd2694c727d4fULL};
    for (int i = 0; i < 4; ++i) CHECK_EQ(codec::load64(slot.data() + 4056 + 8 + 8 * i, ByteOrder::Little), w[i]);
    auto back = pool::decodeUberblockSlot(slot, 151552);
    CHECK(back.ok() && back->txg == 5 && back->guidSum == ub.guidSum);
    // Big-endian writers round-trip too.
    ub.order = ByteOrder::Big;
    auto big = pool::decodeUberblockSlot(pool::encodeUberblockSlot(ub, 1024, 131072), 131072);
    CHECK(big.ok() && big->order == ByteOrder::Big && big->timestamp == ub.timestamp);
    // §3.3: the multihost slot and the reflow scratch state shift the slot.
    ub.mmpMagic = 0xa11cea11;
    ub.mmpDelay = 1000;
    ub.txg = 31;
    CHECK_EQ(pool::uberblockSlotFor(ub, 32), uint64_t(0));   // 31 mod 31
    ub.mmpDelay = 0;
    ub.reflowInfo = uint64_t(1) << 55;
    CHECK_EQ(pool::uberblockSlotFor(ub, 32), uint64_t(30));
}

TEST(pool_write_commit_txg) {
    for (const std::string kind : kLayouts) {
        const auto specs = ramDisks("cm", deviceCount(kind));
        auto nt = pool::buildNewTree(makeLayout(kind, specs), 12, true);
        CHECK(nt.ok());
        if (!nt) continue;
        vdev::Vdev& root = *nt->root;
        NvList cfg = poolConfig("commit-" + kind, nt->vdevTree, 4);
        CHECK(pool::writeLabels(root, cfg, 4).ok());

        pool::Uberblock ub;
        ub.version = 5000;
        ub.guidSum = pool::vdevGuidSum(root);
        ub.order = codec::hostByteOrder();
        // txgs 4 … 40: more than the 32 slots of ashift 12, so the ring wraps.
        for (uint64_t t = 4; t <= 40; ++t) {
            ub.txg = t;
            ub.timestamp = 1000 + t;
            NvList changed = cfg;
            changed.addUint64("txg", t);
            const NvList* newConfig = (t == 4 || t == 20) ? &changed : nullptr;
            if (auto r = pool::commitTxg(root, ub, newConfig); !r)
                uzt::fail(__FILE__, __LINE__, kind + ": commitTxg: " + r.error().message);
        }
        // A wrong guid sum is a caller error.
        pool::Uberblock bad = ub;
        bad.guidSum ^= 1;
        CHECK_EQ(pool::commitTxg(root, bad, nullptr).error().code, int(UZFS_EINVAL));
        nt = Result<pool::NewTree>(makeError(UZFS_EINVAL, "released"));

        auto labels = pool::readLabels(specs);
        for (const auto& d : labels)
            for (const auto& l : d.labels) CHECK_EQ(l.txg, uint64_t(20));   // rewritten at txg 20
        auto pools = pool::findPools(labels);
        CHECK_EQ(pools.size(), size_t(1));
        if (pools.size() != 1) continue;
        auto pr = pool::PoolReader::open(pools[0]);
        CHECK(pr.ok());
        if (!pr) continue;
        CHECK_EQ(pr.value()->uberblock().txg, uint64_t(40));
        CHECK_EQ(pr.value()->uberblock().slot, int(40 % 32));
        CHECK_EQ(pr.value()->nextTxg(), uint64_t(41));
        // The ring keeps the last 32 txgs: 9 … 40.
        const auto& ubs = pr.value()->uberblocks();
        CHECK_EQ(ubs.size(), size_t(32));
        CHECK_EQ(ubs.back().txg, uint64_t(9));
        for (const auto& u : ubs) CHECK_EQ(u.slot, int(u.txg % 32));
        CHECK(pool::checkGuidSum(*pools[0].config.getNvList("vdev_tree"), pr.value()->uberblock()).ok());
        // Rewinding to an older txg works from the same rings.
        auto old = pool::PoolReader::open(pools[0], {true, 25});
        CHECK(old.ok() && old.value()->uberblock().txg == 25);
        pr = Result<std::unique_ptr<pool::PoolReader>>(makeError(UZFS_EINVAL, "released"));
        old = Result<std::unique_ptr<pool::PoolReader>>(makeError(UZFS_EINVAL, "released"));
        dropRamDisks(specs);
    }
}

TEST(pool_write_reopen_read_write) {
    // A pool written here, opened read-write by PoolReader, takes further
    // block writes and commits through the reopened tree.
    const auto specs = ramDisks("rw", 2);
    std::vector<uint8_t> data = randomBytes(8192, 5);
    format::Dva dva;
    {
        auto nt = pool::buildNewTree({{"mirror", specs}}, 9, false);
        CHECK(nt.ok());
        if (!nt) return;
        NvList cfg = poolConfig("rw", nt->vdevTree, 4);
        CHECK(pool::writeLabels(*nt->root, cfg, 4).ok());
        pool::Uberblock ub;
        ub.version = 5000;
        ub.txg = 4;
        ub.guidSum = pool::vdevGuidSum(*nt->root);
        CHECK(pool::commitTxg(*nt->root, ub, &cfg).ok());
    }
    auto pools = pool::findPools(pool::readLabels(specs));
    CHECK_EQ(pools.size(), size_t(1));
    auto pr = pool::PoolReader::open(pools.at(0), {false, 0});
    CHECK(pr.ok());
    if (!pr) return;
    vdev::Vdev& root = pr.value()->root();
    dva.asize = 8192;
    CHECK(root.writeDva(dva, data).ok());
    pool::Uberblock ub = pr.value()->uberblock();
    ub.txg = pr.value()->nextTxg();
    CHECK(pool::commitTxg(root, ub, nullptr).ok());
    std::vector<uint8_t> buf(8192);
    CHECK(root.readDva(dva, buf, 1).ok() && buf == data);
    pr = Result<std::unique_ptr<pool::PoolReader>>(makeError(UZFS_EINVAL, "released"));
    auto again = pool::PoolReader::open(pool::findPools(pool::readLabels(specs)).at(0));
    CHECK(again.ok() && again.value()->uberblock().txg == 5);
    again = Result<std::unique_ptr<pool::PoolReader>>(makeError(UZFS_EINVAL, "released"));
    dropRamDisks(specs);
}

TEST(pool_write_foreign_trailing_labels) {
    // Labels 2 and 3 of another pool with a newer uberblock (a grown or
    // reused device, S05 §8.3): ignored on open, and their rings are rebuilt
    // before this pool's next configuration write (S06 §6.3).
    const auto specs = ramDisks("fl", 1);
    auto dev = registry().findRamDisk(specs[0].substr(4));
    NvList tree;
    {
        auto nt = pool::buildNewTree({{"file", specs}}, 9, false);
        CHECK(nt.ok());
        if (!nt) return;
        tree = nt->vdevTree;
        NvList cfg = poolConfig("mine", tree, 4);
        CHECK(pool::writeLabels(*nt->root, cfg, 4).ok());
        pool::Uberblock ub;
        ub.version = 5000;
        ub.txg = 4;
        ub.guidSum = pool::vdevGuidSum(*nt->root);
        CHECK(pool::commitTxg(*nt->root, ub, &cfg).ok());
    }
    const uint64_t aligned = vdev::alignedDeviceSize(dev->info().size);
    NvList foreignTree = (*tree.getNvListArray("children"))[0];
    NvList foreign = pool::labelConfigFor(poolConfig("theirs", tree, 90), foreignTree, foreignTree.getUint64("guid").value_or(0), 90);
    foreign.addUint64("pool_guid", 0x7777);
    auto packed = codec::nvPack(foreign, codec::NvEncoding::Xdr);
    CHECK(packed.ok());
    for (int l : {2, 3}) {
        std::vector<uint8_t> area(vdev::kLabelNvSize, 0);
        std::memcpy(area.data(), packed->data(), packed->size());
        const uint64_t start = vdev::labelOffset(l, aligned) + vdev::kLabelNvOffset;
        CHECK(codec::embeddedChecksumWrite(codec::EmbeddedKind::Label, area, codec::labelVerifier(start)).ok());
        CHECK(dev->write(start, area).ok());
        pool::Uberblock theirs;
        theirs.version = 5000;
        theirs.txg = 100;
        const uint64_t slot = vdev::labelOffset(l, aligned) + vdev::kLabelRingOffset + (100 % 128) * 1024;
        CHECK(dev->write(slot, pool::encodeUberblockSlot(theirs, 1024, slot)).ok());
    }
    auto pools = pool::findPools(pool::readLabels(specs));
    CHECK_EQ(pools.size(), size_t(1));
    auto pr = pool::PoolReader::open(pools.at(0), {false, 0});
    CHECK(pr.ok() && pr.value()->uberblock().txg == 4);
    if (!pr) return dropRamDisks(specs);
    NvList cfg = poolConfig("mine", tree, 5);
    pool::Uberblock ub = pr.value()->uberblock();
    ub.txg = 5;
    CHECK(pool::commitTxg(pr.value()->root(), ub, &cfg).ok());
    pr = Result<std::unique_ptr<pool::PoolReader>>(makeError(UZFS_EINVAL, "released"));

    auto labels = pool::readLabels(specs);
    CHECK_EQ(labels.at(0).labels.size(), size_t(4));
    auto again = pool::PoolReader::open(pool::findPools(labels).at(0));
    CHECK(again.ok());
    if (again) {
        CHECK_EQ(again.value()->uberblock().txg, uint64_t(5));
        for (const auto& u : again.value()->uberblocks()) CHECK(u.txg != 100);
        // Label 0's txg-4 uberblock was carried into the rebuilt rings.
        bool fromTrailing = false;
        for (const auto& u : again.value()->uberblocks()) fromTrailing |= u.txg == 4;
        CHECK(fromTrailing);
    }
    again = Result<std::unique_ptr<pool::PoolReader>>(makeError(UZFS_EINVAL, "released"));
    dropRamDisks(specs);
}
