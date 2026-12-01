// test_space_features.cpp — the space manager on pools written with the
// default OpenZFS features (S03 §10.4.3–10.4.5): full space map headers and
// histograms (S14 §2.2, §4.6), two-word entries (S14 §2.3), log space map
// replay and leaving the scheme (S15 §4.3, §4.6).  Test names start with
// "space_".

#include "test.h"

#include "codec/byteorder.h"
#include "platform/device.h"
#include "pool/pool_writer.h"
#include "space/space_manager.h"
#include "write/object_writer.h"
#include "zap/zap.h"
#include "zap/zap_writer.h"

#include <map>

using namespace userzfs;
using codec::ByteOrder;

namespace {

platform::DeviceRegistry& registry() { return platform::DeviceRegistry::instance(); }

// An object set in memory.  Reads beyond the written data return zeros, as
// holes and unwritten parts of a block do.
class MemoryObjects final : public write::ObjectWriter {
public:
    struct Object {
        uint8_t type = 0, bonusType = 0, indirectShift = 0;
        uint32_t blockSize = 0;
        std::vector<uint8_t> bonus, data;
    };
    std::map<uint64_t, Object> objects;
    uint64_t next = 1;
    ByteOrder byteOrder = ByteOrder::Little;

    Result<uint64_t> createObject(uint8_t type, uint32_t bs, uint8_t bonusType, uint16_t bonusLength,
                                  uint8_t indirectShift) override {
        while (objects.count(next)) ++next;
        if (auto r = createObjectAt(next, type, bs, bonusType, bonusLength, indirectShift); !r) return r.error();
        return next++;
    }
    Result<void> createObjectAt(uint64_t obj, uint8_t type, uint32_t bs, uint8_t bonusType, uint16_t bonusLength,
                                uint8_t indirectShift) override {
        if (objects.count(obj)) return makeError(UZFS_EEXIST, "object exists");
        Object o;
        o.type = type;
        o.blockSize = bs;
        o.bonusType = bonusType;
        o.indirectShift = indirectShift;
        o.bonus.assign(bonusLength, 0);
        objects[obj] = o;
        return {};
    }
    Result<void> destroyObject(uint64_t obj) override {
        if (!objects.erase(obj)) return makeError(UZFS_ENOENT, "no object");
        return {};
    }
    Result<void> read(uint64_t obj, uint64_t offset, std::span<uint8_t> out) override {
        auto it = objects.find(obj);
        if (it == objects.end()) return makeError(UZFS_ENOENT, "no object");
        const auto& d = it->second.data;
        for (size_t i = 0; i < out.size(); ++i) out[i] = offset + i < d.size() ? d[offset + i] : 0;
        return {};
    }
    Result<void> write(uint64_t obj, uint64_t offset, std::span<const uint8_t> data) override {
        auto it = objects.find(obj);
        if (it == objects.end()) return makeError(UZFS_ENOENT, "no object");
        auto& d = it->second.data;
        if (d.size() < offset + data.size()) d.resize(offset + data.size(), 0);
        std::copy(data.begin(), data.end(), d.begin() + std::ptrdiff_t(offset));
        return {};
    }
    Result<void> freeRange(uint64_t, uint64_t, uint64_t) override { return {}; }
    Result<std::vector<uint8_t>> bonus(uint64_t obj) override {
        auto it = objects.find(obj);
        if (it == objects.end()) return makeError(UZFS_ENOENT, "no object");
        return it->second.bonus;
    }
    Result<void> setBonus(uint64_t obj, std::span<const uint8_t> b) override {
        auto it = objects.find(obj);
        if (it == objects.end()) return makeError(UZFS_ENOENT, "no object");
        if (b.size() != it->second.bonus.size()) return makeError(UZFS_EINVAL, "bonus length changed");
        it->second.bonus.assign(b.begin(), b.end());
        return {};
    }
    Result<dmu::DnodeInfo> info(uint64_t obj) override {
        auto it = objects.find(obj);
        if (it == objects.end()) return makeError(UZFS_ENOENT, "no object");
        dmu::DnodeInfo i;
        i.object = obj;
        i.type = it->second.type;
        i.bonusType = it->second.bonusType;
        i.dataBlockSize = it->second.blockSize;
        i.indirectShift = it->second.indirectShift;
        i.bonusLength = uint16_t(it->second.bonus.size());
        const uint64_t size = it->second.data.size();
        i.maxBlockId = size ? (size + i.dataBlockSize - 1) / i.dataBlockSize - 1 : 0;
        i.order = byteOrder;
        i.bonus = it->second.bonus;
        return i;
    }
    ByteOrder order() const override { return byteOrder; }

    // Test helpers.
    uint64_t makeSpaceMap(const std::vector<uint64_t>& words, int64_t alloc, uint16_t bonusLength,
                          uint32_t blockSize = 16384) {
        auto obj = createObject(8, blockSize, 7, bonusLength, 14);
        CHECK(obj.ok());
        auto& o = objects.at(*obj);
        o.data.resize(words.size() * 8);
        for (size_t i = 0; i < words.size(); ++i) codec::store64(o.data.data() + 8 * i, words[i], byteOrder);
        codec::store64(o.bonus.data(), *obj, byteOrder);
        codec::store64(o.bonus.data() + 8, words.size() * 8, byteOrder);
        codec::store64(o.bonus.data() + 16, uint64_t(alloc), byteOrder);
        return *obj;
    }
    std::vector<uint64_t> mapWords(uint64_t obj) {
        const auto& o = objects.at(obj);
        const uint64_t length = codec::load64(o.bonus.data() + 8, byteOrder);
        std::vector<uint64_t> w;
        for (uint64_t i = 0; i < length / 8; ++i) w.push_back(codec::load64(o.data.data() + 8 * i, byteOrder));
        return w;
    }
    uint64_t header(uint64_t obj, size_t word) { return codec::load64(objects.at(obj).bonus.data() + 8 * word, byteOrder); }
    uint64_t arrayEntry(uint64_t array, size_t k) {
        uint8_t b[8];
        CHECK(read(array, 8 * k, b).ok());
        return codec::load64(b, byteOrder);
    }
    uint64_t zapCount(uint64_t obj) {
        const uint32_t bs = objects.at(obj).blockSize;
        zap::BlockFetcher fetch = [this, obj, bs](uint64_t id) -> Result<dmu::BlockData> {
            auto buf = std::make_shared<std::vector<uint8_t>>(bs);
            if (auto r = read(obj, id * bs, *buf); !r) return r.error();
            dmu::BlockData d;
            d.bytes = buf;
            d.order = byteOrder;
            return d;
        };
        auto z = zap::Zap::open(fetch, bs);
        CHECK(z.ok());
        auto n = z ? z->count() : Result<uint64_t>(makeError(UZFS_EINVAL, "no zap"));
        return n ? *n : ~uint64_t(0);
    }
};

struct Pool {
    std::vector<std::string> specs;
    pool::NewTree tree;
};

// RAM disks "spf-<tag>-<i>" of 72 MiB, ashift 12: asize 67.5 MiB, shift 24,
// four 16 MiB metaslabs per top-level vdev.
Pool makePool(const std::string& tag, size_t tops) {
    Pool p;
    std::vector<pool::TopLevelSpec> spec;
    for (size_t i = 0; i < tops; ++i) {
        const std::string name = "spf-" + tag + "-" + std::to_string(i);
        (void)registry().destroyRamDisk(name);
        CHECK(registry().createRamDisk(name, 72ULL << 20, 512).ok());
        p.specs.push_back("ram:" + name);
        spec.push_back({"file", {p.specs.back()}});
    }
    auto t = pool::buildNewTree(spec, 12, true);
    CHECK(t.ok());
    if (t) p.tree = std::move(t.value());
    return p;
}

void dropPool(Pool& p) {
    p.tree.root.reset();
    for (const auto& s : p.specs) (void)registry().destroyRamDisk(s.substr(4));
}

format::Dva dva(uint32_t vdev, uint64_t offset, uint64_t asize) {
    format::Dva d;
    d.vdev = vdev;
    d.offset = offset;
    d.asize = asize;
    return d;
}

using SM = std::unique_ptr<space::SpaceManager>;
void release(Result<SM>& r) { r = Result<SM>(makeError(UZFS_EINVAL, "released")); }

std::array<uint64_t, 32> histogram(MemoryObjects& mos, uint64_t obj) {
    std::array<uint64_t, 32> h{};
    for (size_t i = 0; i < 32; ++i) h[i] = mos.header(obj, 8 + i);
    return h;
}

const char* const kLogIndexEntry = "com.delphix:log_spacemap_zap";
const char* const kUnflushedEntry = "com.delphix:ms_unflushed_phys_txgs";

} // namespace

TEST(space_two_word_and_histogram_vectors) {
    using namespace space::smap;
    // S14 §4.10 example 4.
    auto w = twoWord(0x300918, 24, 2, false);
    CHECK_EQ(w[0], uint64_t(0xC000000017000002ULL));
    CHECK_EQ(w[1], uint64_t(0x0000000000300918ULL));
    CHECK_EQ(twoWord(0x300918, 24, 2, true)[1], uint64_t(0x8000000000300918ULL));
    // Example 5: a whole 512 MiB metaslab at ashift 12.
    w = twoWord(0, 131072, 0, false);
    CHECK_EQ(w[0], uint64_t(0xC00001FFFF000000ULL));
    CHECK_EQ(w[1], uint64_t(0));
    // S15 §4.5 log words.
    CHECK_EQ(twoWord(0x300800, 16, 0, false)[0], uint64_t(0xC00000000F000000ULL));
    CHECK_EQ(twoWord(0x300080, 8, 0, true)[1], uint64_t(0x8000000000300080ULL));

    // S14 §4.10 example 7: free segments of 974 848 and 15 724 544 bytes, shift 12.
    std::array<uint64_t, 32> h{};
    addHistogramSegment(h, 974848, 12);
    addHistogramSegment(h, 15724544, 12);
    std::array<uint64_t, 32> want{};
    want[7] = 1;
    want[11] = 1;
    CHECK(h == want);
    // Bucket boundaries and the weighted last bucket (S14 §4.6).
    std::array<uint64_t, 32> g{};
    addHistogramSegment(g, 4096, 12);                      // 2^12: bucket 0
    addHistogramSegment(g, 8191 / 4096 * 4096, 12);        // 4096 again
    addHistogramSegment(g, 8192, 12);                      // bucket 1
    addHistogramSegment(g, uint64_t(1) << 40, 9);          // j = 31: +1
    addHistogramSegment(g, uint64_t(3) << 40, 9);          // j = 32: +2
    addHistogramSegment(g, uint64_t(1) << 42, 9);          // j = 33: +4
    addHistogramSegment(g, (uint64_t(1) << 40) - 512, 9);  // j = 30
    CHECK_EQ(g[0], uint64_t(2));
    CHECK_EQ(g[1], uint64_t(1));
    CHECK_EQ(g[30], uint64_t(1));
    CHECK_EQ(g[31], uint64_t(7));
}

TEST(space_full_header_histogram_recomputed) {
    // Metaslab 2 holds S14 §4.10 example 7 with a full header (as written by
    // the reference with spacemap_histogram active).
    Pool p = makePool("hist", 1);
    MemoryObjects mos;
    auto arr = mos.createObject(2, 512, 0, 0, 17);
    CHECK(arr.ok());
    mos.objects.at(*arr).data.assign(4 * 8, 0);
    const std::vector<uint64_t> ex7 = {0x8004000000000064ULL, 0x0000000000000FFFULL, 0x9004000000000064ULL,
                                       0x00000000001080EFULL, 0x0000000001018EFEULL, 0x8004000000000064ULL,
                                       0x0000000000100001ULL};
    const uint64_t map2 = mos.makeSpaceMap(ex7, 77824, 320);
    codec::store64(mos.objects.at(map2).bonus.data() + 64 + 8 * 7, 1, ByteOrder::Little);
    codec::store64(mos.objects.at(map2).bonus.data() + 64 + 8 * 11, 1, ByteOrder::Little);
    uint8_t e[8];
    codec::store64(e, map2, ByteOrder::Little);
    CHECK(mos.write(*arr, 16, e).ok());

    // Opened at txg 103: the condense frees of txg 100 are not in the
    // deferred window any more.
    auto lr = space::SpaceManager::load(*p.tree.root, mos, {*arr}, {24}, 103);
    CHECK(lr.ok());
    if (!lr) return dropPool(p);
    auto& sm = *lr.value();
    CHECK_EQ(sm.stats().allocated, uint64_t(77824));
    CHECK_EQ(sm.fullHeaderMapCount(), uint64_t(1));

    // txg 104: free [0x2100000, 0x2101000).  The exact histogram has one
    // merged free segment [0x2012000, 0x3000000) (bucket 11), not the old
    // histogram plus one count.
    sm.free(dva(0, 0x2100000, 0x1000), 104, false);
    CHECK_EQ(sm.refusedFrees(), uint64_t(0));
    CHECK(sm.syncTxg(104, mos).ok());
    sm.txgDone(104);
    CHECK_EQ(mos.objects.at(map2).bonus.size(), size_t(320));
    CHECK_EQ(mos.header(map2, 1), uint64_t(56 + 16));
    CHECK_EQ(mos.header(map2, 2), uint64_t(77824 - 4096));
    for (size_t i = 3; i < 8; ++i) CHECK_EQ(mos.header(map2, i), uint64_t(0));
    std::array<uint64_t, 32> want{};
    want[11] = 1;
    CHECK(histogram(mos, map2) == want);
    auto w = mos.mapWords(map2);
    CHECK(w.size() == 9 && w[7] == space::smap::debugWord(1, 1, 104) && w[8] == space::smap::oneWord(0x100, 1, true));

    // Fill metaslabs 0, 1 and 3, then allocate in metaslab 2: the
    // histogram is recomputed after the allocation.
    for (int i = 0; i < 3; ++i) CHECK(sm.allocate(16ULL << 20, 1, 105).ok());
    auto d = sm.allocate(0x2000, 1, 105);
    CHECK(d.ok());
    if (d) CHECK_EQ((*d)[0].offset, uint64_t(0x2012000));
    auto d2 = sm.allocate(0x1000, 1, 105);   // [0x2014000, 0x2015000)
    CHECK(d2.ok());
    sm.free((*d)[0], 105, true);             // born in 105: free at once
    CHECK(sm.syncTxg(105, mos).ok());
    // Free: [0x2012000, 0x2014000) (8 KiB, bucket 1) and [0x2015000, 0x3000000) (bucket 11).
    std::array<uint64_t, 32> want2{};
    want2[1] = 1;
    want2[11] = 1;
    CHECK(histogram(mos, map2) == want2);
    // New maps of metaslabs 0, 1, 3 have the short header: the refcount is unchanged.
    CHECK_EQ(sm.fullHeaderMapCount(), uint64_t(1));
    CHECK_EQ(sm.takeHistogramRefcountDelta(), int64_t(0));
    for (size_t k : {size_t(0), size_t(1), size_t(3)}) {
        const uint64_t obj = mos.arrayEntry(*arr, k);
        CHECK(obj != 0 && mos.objects.at(obj).bonus.size() == 24);
    }
    const uint64_t before = sm.stats().allocated;
    auto again = space::SpaceManager::load(*p.tree.root, mos, {*arr}, {24}, 105);
    CHECK(again.ok() && again.value()->stats().allocated == before);
    CHECK(again.ok() && again.value()->fullHeaderMapCount() == 1);
    release(again);
    release(lr);
    dropPool(p);
}

TEST(space_two_word_map_append) {
    // A metaslab map with two-word entries and padding (spacemap_v2), in
    // 16-byte blocks so that every two-word entry needs block alignment.
    Pool p = makePool("tw", 1);
    MemoryObjects mos;
    auto arr = mos.createObject(2, 512, 0, 0, 17);
    CHECK(arr.ok());
    mos.objects.at(*arr).data.assign(4 * 8, 0);
    using namespace space::smap;
    const auto a = twoWord(0, 100, 0, false), f = twoWord(10, 5, 0, true);
    const std::vector<uint64_t> words = {debugWord(0, 1, 10), kPadding, a[0], a[1],
                                         debugWord(1, 1, 10), kPadding, f[0], f[1]};
    const uint64_t map1 = mos.makeSpaceMap(words, 95 * 4096, 320, 16);
    uint8_t e[8];
    codec::store64(e, map1, ByteOrder::Little);
    CHECK(mos.write(*arr, 8, e).ok());

    auto lr = space::SpaceManager::load(*p.tree.root, mos, {*arr}, {24}, 20);
    CHECK(lr.ok());
    if (!lr) return dropPool(p);
    auto& sm = *lr.value();
    const uint64_t base = 1ULL << 24;
    CHECK_EQ(sm.stats().allocated, uint64_t(95 * 4096));
    sm.free(dva(0, base + 10 * 4096, 4096), 21, false);   // freed in txg 10: refused
    CHECK_EQ(sm.refusedFrees(), uint64_t(1));
    sm.free(dva(0, base + 20 * 4096, 4096), 21, false);
    CHECK_EQ(sm.refusedFrees(), uint64_t(1));
    CHECK(sm.syncTxg(21, mos).ok());
    // One-word entries follow the two-word ones directly (S03 §10.4.4).
    auto w = mos.mapWords(map1);
    CHECK_EQ(w.size(), size_t(10));
    if (w.size() == 10) {
        CHECK_EQ(w[8], debugWord(1, 1, 21));
        CHECK_EQ(w[9], oneWord(20, 1, true));
    }
    std::array<uint64_t, 32> want{};   // free: [10, 15) units, [20, 21), [100, 4096)
    want[2] = 1;                       // 5 units
    want[0] = 1;                       // 1 unit
    want[11] = 1;                      // 3 996 units
    CHECK(histogram(mos, map1) == want);
    auto again = space::SpaceManager::load(*p.tree.root, mos, {*arr}, {24}, 21);
    CHECK(again.ok() && again.value()->stats().allocated == 94 * 4096);
    release(again);
    release(lr);
    dropPool(p);
}

namespace {

// A pool in the state the reference leaves after a crash with log_spacemap
// active (S15): own maps written in txg 4 by forNewPool + syncTxg, then logs
// of txgs 8–11, unflushed txgs U(0,0) = 10, U(0,2) = 8, U(1,1) = 9.
struct LogPool {
    Pool pool;
    MemoryObjects mos;
    std::vector<uint64_t> arrays, shifts;
    space::LogSpacemapSource src;
    uint64_t index = 0, unflushed0 = 0, unflushed1 = 0;
    std::map<uint64_t, uint64_t> logs;   // txg -> object
    format::Dva ownBlock;                // allocated in txg 4 on vdev 0, freed by the log of txg 10
    uint64_t ownAllocated = 0;
};

uint64_t makeLog(MemoryObjects& mos, uint64_t txg, const std::vector<std::pair<bool, std::vector<std::array<uint64_t, 3>>>>& groups,
                 uint16_t bonusLength) {
    // groups: (isFree, [(vdev, byte offset, bytes)]) each preceded by its debug entry.
    std::vector<uint64_t> words;
    int64_t net = 0;
    for (const auto& [isFree, ranges] : groups) {
        words.push_back(space::smap::debugWord(isFree ? 1 : 0, 1, txg));
        for (const auto& r : ranges) {
            const auto w = space::smap::twoWord(r[1] / 512, r[2] / 512, uint32_t(r[0]), isFree);
            words.push_back(w[0]);
            words.push_back(w[1]);
            net += (isFree ? -1 : 1) * int64_t(r[2]);
        }
    }
    return mos.makeSpaceMap(words, net, bonusLength, 131072);
}

void buildLogPool(LogPool& lp, const std::string& tag) {
    lp.pool = makePool(tag, 2);
    auto smr = space::SpaceManager::forNewPool(*lp.pool.tree.root);
    CHECK(smr.ok());
    if (!smr) return;
    auto& sm = *smr.value();
    for (int i = 0; i < 6; ++i) {
        auto d = sm.allocate(8192, 1, 4);
        CHECK(d.ok());
        if (d && (*d)[0].vdev == 0 && lp.ownBlock.asize == 0) lp.ownBlock = (*d)[0];
    }
    CHECK(sm.syncTxg(4, lp.mos).ok());
    sm.txgDone(4);
    lp.ownAllocated = sm.stats().allocated;
    CHECK(lp.ownBlock.asize == 8192 && lp.ownBlock.offset < 0x100000);
    lp.arrays = {sm.metaslabArray(0), sm.metaslabArray(1)};
    lp.shifts = {sm.metaslabShift(0), sm.metaslabShift(1)};

    auto& mos = lp.mos;
    // Logs (S15 §2.2), full headers for txgs 8 and 10.
    lp.logs[8] = makeLog(mos, 8, {{false, {{0, 0x100000, 0x2000}, {0, 0x2000000, 0x1000}}}}, 320);
    lp.logs[9] = makeLog(mos, 9,
                         {{false, {{1, 0x1100000, 0x4000}}}, {true, {{0, 0x2000000, 0x1000}}},
                          {false, {{0, 0x2002000, 0x1000}}}},
                         24);
    lp.logs[10] = makeLog(mos, 10, {{false, {{0, 0x200000, 0x4000}}}, {true, {{0, lp.ownBlock.offset, 0x2000}}}}, 320);
    lp.logs[11] = makeLog(mos, 11, {{true, {{1, 0x1100000, 0x1000}}}}, 24);

    auto idx = zap::ZapWriter::create(mos, 0xC4);
    CHECK(idx.ok());
    lp.index = *idx;
    zap::ZapWriter iw(mos, lp.index);
    for (const auto& [t, obj] : lp.logs) {
        static const char* hex = "0123456789abcdef";
        std::string name(1, hex[t & 15]);
        CHECK(iw.setUint64(name, obj).ok());
    }
    auto dir = zap::ZapWriter::create(mos, 1);
    CHECK(dir.ok());
    CHECK(zap::ZapWriter(mos, *dir).setUint64(kLogIndexEntry, lp.index).ok());

    // Unflushed txgs (S15 §2.3); vdev 1's object holds only records 0 and 1.
    auto u0 = mos.createObject(0xC3, 131072, 0, 0, 14);
    auto u1 = mos.createObject(0xC3, 131072, 0, 0, 14);
    CHECK(u0.ok() && u1.ok());
    lp.unflushed0 = *u0;
    lp.unflushed1 = *u1;
    std::vector<uint8_t> r0(32, 0), r1(16, 0);
    codec::store64(r0.data() + 0, 10, ByteOrder::Little);
    codec::store64(r0.data() + 16, 8, ByteOrder::Little);
    codec::store64(r1.data() + 8, 9, ByteOrder::Little);
    CHECK(mos.write(lp.unflushed0, 0, r0).ok());
    CHECK(mos.write(lp.unflushed1, 0, r1).ok());
    auto z0 = zap::ZapWriter::create(mos, 0xC4);
    auto z1 = zap::ZapWriter::create(mos, 0xC4);
    CHECK(z0.ok() && z1.ok());
    CHECK(zap::ZapWriter(mos, *z0).setUint64(kUnflushedEntry, lp.unflushed0).ok());
    CHECK(zap::ZapWriter(mos, *z1).setUint64(kUnflushedEntry, lp.unflushed1).ok());
    lp.src.objectDirectory = *dir;
    lp.src.vdevZapTop = {*z0, *z1};
    release(smr);
}

} // namespace

TEST(space_log_replay_and_leave_scheme) {
    LogPool lp;
    buildLogPool(lp, "log");
    auto& mos = lp.mos;
    auto lr = space::SpaceManager::load(*lp.pool.tree.root, mos, lp.arrays, lp.shifts, 11, lp.src);
    CHECK(lr.ok());
    if (!lr) return dropPool(lp.pool);
    auto& sm = *lr.value();

    // S15 §4.3: the txg-8 entry for metaslab (0,0) is ignored (8 < U = 10);
    // the others apply: +0x1000 (0,2), +0x3000 (1,1), +0x4000 −0x2000 (0,0).
    CHECK_EQ(sm.stats().allocated, lp.ownAllocated + 0x1000 + 0x3000 + 0x4000 - 0x2000);
    CHECK(sm.logSchemePending());
    CHECK_EQ(sm.fullHeaderMapCount(), uint64_t(2));
    CHECK_EQ(sm.syncTxg(12, mos).error().code, int(UZFS_EINVAL));
    // Frees of txgs 10 and 11 (> 11 − 2) stay deferred.
    CHECK(sm.hasDeferred());
    CHECK_EQ(sm.stats().deferred, uint64_t(0x2000 + 0x1000));

    sm.free(dva(0, 0x100000, 0x2000), 12, false);   // ignored log entry: not allocated
    CHECK_EQ(sm.refusedFrees(), uint64_t(1));
    sm.free(dva(0, 0x2000000, 0x1000), 12, false);  // allocated and freed in the logs
    CHECK_EQ(sm.refusedFrees(), uint64_t(2));
    // Changes in memory before the flush: free an unflushed allocation and
    // allocate something new.
    sm.free(dva(0, 0x200000, 0x4000), 12, false);
    CHECK_EQ(sm.refusedFrees(), uint64_t(2));
    auto fresh = sm.allocate(4096, 1, 12);
    CHECK(fresh.ok());
    const uint64_t expected = sm.stats().allocated;

    // S15 §4.6 in txg 12.
    space::LogSchemeChanges ch;
    CHECK(sm.leaveLogScheme(12, mos, ch).ok());
    CHECK(ch.left);
    CHECK_EQ(ch.flushedMetaslabs, uint64_t(3));
    CHECK_EQ(ch.clearedUnflushedObjects, uint64_t(2));
    CHECK_EQ(ch.freedLogMaps, uint64_t(4));
    CHECK_EQ(ch.fullHeaderLogMapsFreed, uint64_t(2));
    CHECK(!ch.removeLogSpacemapZapEntry && !ch.setLogSpacemapRefcountZero);
    CHECK(!sm.logSchemePending());
    CHECK_EQ(sm.takeHistogramRefcountDelta(), int64_t(-2));
    CHECK_EQ(sm.takeHistogramRefcountDelta(), int64_t(0));
    CHECK_EQ(sm.fullHeaderMapCount(), uint64_t(0));
    for (const auto& [t, obj] : lp.logs) CHECK(!mos.objects.count(obj));
    CHECK_EQ(mos.zapCount(lp.index), uint64_t(0));
    for (uint64_t obj : {lp.unflushed0, lp.unflushed1})
        for (uint8_t b : mos.objects.at(obj).data) CHECK_EQ(int(b), 0);

    // Metaslab (0,2) had no map: one is created with the flush group only.
    const uint64_t m02 = mos.arrayEntry(lp.arrays[0], 2);
    CHECK(m02 != 0);
    if (m02) {
        auto w = mos.mapWords(m02);
        CHECK(w.size() == 2 && w[0] == space::smap::debugWord(0, 1, 12) && w[1] == space::smap::oneWord(2, 1, false));
        CHECK_EQ(mos.header(m02, 2), uint64_t(0x1000));
    }
    // Metaslab (0,0): flush groups (UA, UF) appended to the txg-4 entries.
    const uint64_t m00 = mos.arrayEntry(lp.arrays[0], 0);
    const auto w00 = mos.mapWords(m00);
    CHECK(w00.size() >= 4);
    if (w00.size() >= 4) {
        const size_t n = w00.size();
        CHECK_EQ(w00[n - 4], space::smap::debugWord(0, 1, 12));
        CHECK_EQ(w00[n - 3], space::smap::oneWord(0x200, 4, false));
        CHECK_EQ(w00[n - 2], space::smap::debugWord(1, 1, 12));
        CHECK_EQ(w00[n - 1], space::smap::oneWord(lp.ownBlock.offset / 4096, 2, true));
    }

    // The ordinary changes of txg 12 follow in pass 1.
    auto s = sm.syncTxg(12, mos);
    CHECK(s.ok() && *s);
    const auto w00b = mos.mapWords(m00);
    CHECK(w00b.size() > w00.size());
    if (!w00b.empty()) CHECK_EQ(w00b.back(), space::smap::oneWord(0x200, 4, true));
    CHECK(sm.syncTxg(12, mos).ok());
    sm.txgDone(12);
    CHECK_EQ(sm.stats().allocated, expected);

    // Reload: no logs, every U_m = 0; the maps alone give the same state.
    auto again = space::SpaceManager::load(*lp.pool.tree.root, mos, lp.arrays, lp.shifts, 12, lp.src);
    CHECK(again.ok());
    if (again) {
        CHECK(!again.value()->logSchemePending());
        CHECK_EQ(again.value()->stats().allocated, expected);
        space::LogSchemeChanges none;
        CHECK(again.value()->leaveLogScheme(13, mos, none).ok());
        CHECK(!none.left);
        // Full deactivation (step 4): the index is freed; the caller
        // removes the directory entry and the refcount.
        CHECK(again.value()->leaveLogScheme(13, mos, none, true).ok());
        CHECK(none.left && none.removeLogSpacemapZapEntry && none.setLogSpacemapRefcountZero);
        CHECK(!mos.objects.count(lp.index));
        CHECK(zap::ZapWriter(mos, lp.src.objectDirectory).remove(kLogIndexEntry).ok());
        CHECK(again.value()->syncTxg(13, mos).ok());
    }
    auto plain = space::SpaceManager::load(*lp.pool.tree.root, mos, lp.arrays, lp.shifts, 13, lp.src);
    CHECK(plain.ok() && plain.value()->stats().allocated == expected && !plain.value()->logSchemePending());
    release(plain);
    release(again);
    release(lr);
    dropPool(lp.pool);
}

TEST(space_log_replay_rejects_corruption) {
    LogPool lp;
    buildLogPool(lp, "logbad");
    auto& mos = lp.mos;
    auto load = [&]() { return space::SpaceManager::load(*lp.pool.tree.root, mos, lp.arrays, lp.shifts, 11, lp.src); };
    {
        auto ok = load();
        CHECK(ok.ok());
        release(ok);
    }
    // U_m after the pool's txg (S15 §5).
    {
        auto r = space::SpaceManager::load(*lp.pool.tree.root, mos, lp.arrays, lp.shifts, 9, lp.src);
        CHECK_EQ(r.error().code, int(UZFS_ECORRUPT));
    }
    // A log entry crossing a metaslab boundary (S14 §4.2).
    auto& log11 = mos.objects.at(lp.logs[11]);
    const auto saved = log11.data;
    {
        const auto w = space::smap::twoWord((0x1000000 - 0x1000) / 512, 0x2000 / 512, 1, true);
        codec::store64(log11.data.data() + 8, w[0], ByteOrder::Little);
        codec::store64(log11.data.data() + 16, w[1], ByteOrder::Little);
        CHECK_EQ(load().error().code, int(UZFS_ECORRUPT));
    }
    // An entry naming a top-level vdev that does not exist (S15 Q3).
    {
        log11.data = saved;
        const auto w = space::smap::twoWord(0x1100000 / 512, 8, 5, true);
        codec::store64(log11.data.data() + 8, w[0], ByteOrder::Little);
        CHECK_EQ(load().error().code, int(UZFS_ECORRUPT));
    }
    // A one-word entry in a log space map (S15 §2.2).
    {
        log11.data = saved;
        codec::store64(log11.data.data() + 8, space::smap::oneWord(1, 1, true), ByteOrder::Little);
        codec::store64(log11.data.data() + 16, space::smap::kPadding, ByteOrder::Little);
        CHECK_EQ(load().error().code, int(UZFS_ECORRUPT));
    }
    // An alloc field that disagrees with the entries (S14 §4.4).
    {
        log11.data = saved;
        log11.bonus[16] ^= 0x10;
        CHECK_EQ(load().error().code, int(UZFS_ECORRUPT));
        log11.bonus[16] ^= 0x10;
        auto ok = load();
        CHECK(ok.ok());
        release(ok);
    }
    // A metaslab with U_m ≠ 0 whose log is missing from the index (S15 §5).
    {
        CHECK(zap::ZapWriter(mos, lp.index).remove("9").ok());
        CHECK_EQ(load().error().code, int(UZFS_ECORRUPT));
    }
    dropPool(lp.pool);
}
