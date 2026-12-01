// test_space_write.cpp — milestone M3 write path; see doc/design/m3-write.md.
// Metaslabs, allocation, v1 space maps and deferred frees (specs S13, S14,
// S16 §5.5).  All test names start with "space_".

#include "golden.h"
#include "test.h"

#include "codec/byteorder.h"
#include "platform/device.h"
#include "pool/pool_writer.h"
#include "space/space_manager.h"
#include "write/object_writer.h"

#include <algorithm>
#include <map>
#include <set>

using namespace userzfs;
using codec::ByteOrder;

namespace {

platform::DeviceRegistry& registry() { return platform::DeviceRegistry::instance(); }

// An object set in memory: enough of write::ObjectWriter for the space manager.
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
    int writes = 0;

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
        objects.erase(obj);
        return {};
    }
    Result<void> read(uint64_t obj, uint64_t offset, std::span<uint8_t> out) override {
        auto it = objects.find(obj);
        if (it == objects.end()) return makeError(UZFS_ENOENT, "no object");
        if (offset + out.size() > it->second.data.size()) return makeError(UZFS_EINVAL, "read past the end");
        std::copy_n(it->second.data.begin() + std::ptrdiff_t(offset), out.size(), out.begin());
        return {};
    }
    Result<void> write(uint64_t obj, uint64_t offset, std::span<const uint8_t> data) override {
        auto it = objects.find(obj);
        if (it == objects.end()) return makeError(UZFS_ENOENT, "no object");
        auto& d = it->second.data;
        if (d.size() < offset + data.size()) d.resize(offset + data.size(), 0);
        std::copy(data.begin(), data.end(), d.begin() + std::ptrdiff_t(offset));
        ++writes;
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
        ++writes;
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
};

struct Pool {
    std::vector<std::string> specs;
    pool::NewTree tree;
};

// A new tree over RAM disks "sp-<tag>-<i>": `tops` single-device top-levels.
Pool makePool(const std::string& tag, size_t tops, uint64_t size = 72ULL << 20, uint32_t ashift = 12) {
    Pool p;
    std::vector<pool::TopLevelSpec> spec;
    for (size_t i = 0; i < tops; ++i) {
        const std::string name = "sp-" + tag + "-" + std::to_string(i);
        (void)registry().destroyRamDisk(name);
        CHECK(registry().createRamDisk(name, size, 512).ok());
        p.specs.push_back("ram:" + name);
        spec.push_back({"file", {p.specs.back()}});
    }
    auto t = pool::buildNewTree(spec, ashift, true);
    CHECK(t.ok());
    if (t) p.tree = std::move(t.value());
    return p;
}

void dropPool(Pool& p) {
    p.tree.root.reset();
    for (const auto& s : p.specs) (void)registry().destroyRamDisk(s.substr(4));
}

std::vector<uint64_t> words(const MemoryObjects::Object& o, uint64_t length) {
    std::vector<uint64_t> w;
    for (uint64_t i = 0; i < length / 8; ++i) w.push_back(codec::load64(o.data.data() + 8 * i, ByteOrder::Little));
    return w;
}

} // namespace

TEST(space_metaslab_shift_vectors) {
    // S13 §4.10 example 1.
    CHECK_EQ(space::chooseMetaslabShift(62390272), uint64_t(24));
    CHECK_EQ(space::chooseMetaslabShift(1069023232), uint64_t(25));
    CHECK_EQ(space::chooseMetaslabShift(10732699648ULL), uint64_t(29));
    CHECK_EQ(space::chooseMetaslabShift(107374182400ULL), uint64_t(29));
    CHECK_EQ(space::chooseMetaslabShift(uint64_t(1) << 40), uint64_t(33));
    CHECK_EQ(space::chooseMetaslabShift(uint64_t(1) << 42), uint64_t(34));
    CHECK_EQ(space::chooseMetaslabShift(uint64_t(1) << 52), uint64_t(36));
}

TEST(space_entry_vectors) {
    using namespace space::smap;
    // S14 §4.10 example 1.
    CHECK_EQ(oneWord(0x123, 3, false), uint64_t(0x0000000001230002ULL));
    CHECK_EQ(oneWord(0x123, 3, true), uint64_t(0x0000000001238002ULL));
    // Example 2.
    CHECK_EQ(debugWord(0, 1, 4), uint64_t(0x8004000000000004ULL));
    CHECK_EQ(debugWord(1, 1, 0x5A1), uint64_t(0x90040000000005A1ULL));
    CHECK_EQ(debugWord(0, 2, 0x64), uint64_t(0x8008000000000064ULL));
    CHECK_EQ(debugWord(0, 0, 0), kPadding);
    // Example 5.
    CHECK_EQ(oneWord(32768, 32768, false), uint64_t(0x0000000080007FFFULL));
    CHECK_EQ(oneWord(98304, 32768, false), uint64_t(0x0000000180007FFFULL));

    // Example 7 decoded, plus examples 3 and 4/6 (two-word entries, padding).
    const uint64_t ex7[] = {0x8004000000000064ULL, 0x0000000000000FFFULL, 0x9004000000000064ULL,
                            0x00000000001080EFULL, 0x0000000001018EFEULL, 0x8004000000000064ULL,
                            0x0000000000100001ULL};
    std::vector<uint8_t> raw(sizeof ex7);
    for (size_t i = 0; i < 7; ++i) codec::store64(raw.data() + 8 * i, ex7[i], ByteOrder::Big);
    auto e = decode(raw, ByteOrder::Big, 16384);
    CHECK(e.ok());
    if (e) {
        CHECK_EQ(e->size(), size_t(4));
        CHECK((*e)[0].offset == 0 && (*e)[0].run == 4096 && !(*e)[0].isFree && (*e)[0].txg == 100 && (*e)[0].syncPass == 1);
        CHECK((*e)[1].offset == 0x10 && (*e)[1].run == 240 && (*e)[1].isFree);
        CHECK((*e)[2].offset == 0x101 && (*e)[2].run == 3839 && (*e)[2].isFree);
        CHECK((*e)[3].offset == 0x10 && (*e)[3].run == 2 && !(*e)[3].isFree);
    }
    uint8_t one[8];
    codec::store64(one, 0x0000000200017FFFULL, ByteOrder::Little);
    auto e3 = decode(one, ByteOrder::Little, 16384);
    CHECK(e3.ok() && e3->size() == 1 && (*e3)[0].offset == 0x20001 && (*e3)[0].run == 32768);
    // Two-word entry after a padding word at a block boundary (example 6, 16-byte blocks here).
    const uint64_t tw[] = {0x0000000000000000ULL, kPadding, 0xC000000017000002ULL, 0x8000000000300918ULL};
    std::vector<uint8_t> t2(sizeof tw);
    for (size_t i = 0; i < 4; ++i) codec::store64(t2.data() + 8 * i, tw[i], ByteOrder::Little);
    auto e4 = decode(t2, ByteOrder::Little, 16);
    CHECK(e4.ok() && e4->size() == 2);
    if (e4 && e4->size() == 2) {
        CHECK((*e4)[1].twoWord && (*e4)[1].vdev == 2 && (*e4)[1].run == 24 && (*e4)[1].offset == 0x300918 && (*e4)[1].isFree);
    }
    // A two-word entry may not straddle a block boundary.
    const uint64_t straddle[] = {0, 0xC000000017000002ULL, 0x300918};
    std::vector<uint8_t> t3(sizeof straddle);
    for (size_t i = 0; i < 3; ++i) codec::store64(t3.data() + 8 * i, straddle[i], ByteOrder::Little);
    CHECK_EQ(decode(t3, ByteOrder::Little, 16).error().code, int(UZFS_ECORRUPT));
}

TEST(space_new_pool_geometry_and_slop) {
    Pool p = makePool("geo", 1, 1ULL << 30, 9);   // 1 GiB disk: S13 example 1 and example 6
    auto sm = space::SpaceManager::forNewPool(*p.tree.root);
    CHECK(sm.ok());
    if (sm) {
        CHECK_EQ((*sm)->metaslabShift(0), uint64_t(25));
        CHECK_EQ((*sm)->metaslabCount(0), uint64_t(31));
        CHECK_EQ((*sm)->metaslabArray(0), uint64_t(0));
        CHECK_EQ((*sm)->stats().size, uint64_t(31) << 25);
        CHECK_EQ((*sm)->stats().allocated, uint64_t(0));
        CHECK_EQ((*sm)->slopSpace(), uint64_t(134217728));
    }
    sm = Result<std::unique_ptr<space::SpaceManager>>(makeError(UZFS_EINVAL, "released"));
    dropPool(p);
}

TEST(space_allocate_free_defer) {
    Pool p = makePool("afd", 1);   // 72 MiB: asize 67.5 MiB, shift 24, four 16 MiB metaslabs
    auto smr = space::SpaceManager::forNewPool(*p.tree.root);
    CHECK(smr.ok());
    if (!smr) return dropPool(p);
    auto& sm = *smr.value();
    CHECK_EQ(sm.metaslabCount(0), uint64_t(4));

    // Small blocks: aligned, inside one metaslab, no overlap.
    std::set<uint64_t> seen;
    for (int i = 0; i < 50; ++i) {
        auto d = sm.allocate(1000 + uint64_t(i) * 512, 1, 4);
        CHECK(d.ok());
        if (!d) break;
        const auto& dva = (*d)[0];
        CHECK_EQ(dva.offset % 4096, uint64_t(0));
        CHECK_EQ(dva.asize, (1000 + uint64_t(i) * 512 + 4095) / 4096 * 4096);
        CHECK_EQ(dva.offset >> 24, (dva.offset + dva.asize - 1) >> 24);
        CHECK(seen.insert(dva.offset).second);
        CHECK((*d)[1].empty() && (*d)[2].empty());
    }
    CHECK_EQ(sm.allocate(1 << 20, 0, 4).error().code, int(UZFS_EINVAL));
    CHECK_EQ(sm.allocate((16ULL << 20) + 1, 1, 4).error().code, int(UZFS_ENOSPC));   // larger than a metaslab
    dropPool(p);
}

TEST(space_enospc_and_deferral_window) {
    Pool p = makePool("enospc", 1);
    auto smr = space::SpaceManager::forNewPool(*p.tree.root);
    CHECK(smr.ok());
    if (!smr) return dropPool(p);
    auto& sm = *smr.value();
    std::vector<format::Dva> full;
    for (int i = 0; i < 4; ++i) {
        auto d = sm.allocate(16ULL << 20, 1, 10);
        CHECK(d.ok());
        if (d) full.push_back((*d)[0]);
    }
    CHECK_EQ(sm.stats().allocated, uint64_t(64) << 20);
    CHECK_EQ(sm.allocate(4096, 1, 10).error().code, int(UZFS_ENOSPC));

    // S16 §5.5.2: freed in txg 10 → not allocatable in 11 and 12, allocatable from 13.
    sm.free(full[1], 10, false);
    CHECK(sm.hasDeferred());
    CHECK_EQ(sm.stats().deferred, uint64_t(16) << 20);
    CHECK_EQ(sm.stats().allocated, uint64_t(48) << 20);
    CHECK_EQ(sm.allocate(4096, 1, 11).error().code, int(UZFS_ENOSPC));
    sm.txgDone(10);
    sm.txgDone(11);
    CHECK_EQ(sm.allocate(4096, 1, 12).error().code, int(UZFS_ENOSPC));
    sm.txgDone(12);   // the next txg is 13
    CHECK(!sm.hasDeferred());
    auto again = sm.allocate(16ULL << 20, 1, 13);
    CHECK(again.ok() && (*again)[0].offset == full[1].offset);

    // A block born in the same txg is reusable at once (immediate free).
    sm.free((*again)[0], 13, true);
    CHECK(!sm.hasDeferred());
    auto same = sm.allocate(16ULL << 20, 1, 13);
    CHECK(same.ok() && (*same)[0].offset == full[1].offset);

    // Frees of unallocated space are refused and change nothing.
    sm.free(full[0], 13, false);
    sm.free(full[0], 13, false);
    CHECK_EQ(sm.refusedFrees(), uint64_t(1));
    format::Dva off;
    off.vdev = 7;
    off.asize = 4096;
    sm.free(off, 13, false);
    CHECK_EQ(sm.refusedFrees(), uint64_t(2));
    dropPool(p);
}

TEST(space_copies_on_different_vdevs) {
    Pool p = makePool("copies", 2);
    auto smr = space::SpaceManager::forNewPool(*p.tree.root);
    CHECK(smr.ok());
    if (!smr) return dropPool(p);
    auto& sm = *smr.value();
    std::map<uint32_t, int> perVdev;
    for (int i = 0; i < 20; ++i) {
        auto d = sm.allocate(8192, 2, 4);
        CHECK(d.ok());
        if (!d) break;
        CHECK((*d)[0].vdev != (*d)[1].vdev);
        CHECK((*d)[2].empty());
        ++perVdev[(*d)[0].vdev];
    }
    CHECK(perVdev[0] > 0 && perVdev[1] > 0);   // the rotor spreads first copies
    // Three copies on two vdevs: the extra copy shares a vdev, in another metaslab.
    auto three = sm.allocate(8192, 3, 4);
    CHECK(three.ok());
    if (three) {
        const auto& d = *three;
        CHECK(d[0].vdev != d[1].vdev);
        const auto& twin = d[2].vdev == d[0].vdev ? d[0] : d[1];
        CHECK_EQ(d[2].vdev, twin.vdev);
        CHECK((d[2].offset >> 24) != (twin.offset >> 24));
    }
    dropPool(p);
}

TEST(space_sync_and_load_round_trip) {
    Pool p = makePool("sync", 2);
    auto smr = space::SpaceManager::forNewPool(*p.tree.root);
    CHECK(smr.ok());
    if (!smr) return dropPool(p);
    auto& sm = *smr.value();
    MemoryObjects mos;

    // txg 4: allocations; pass 2 finds the array creation done and nothing new.
    std::vector<format::Dva> live;
    for (int i = 0; i < 30; ++i) {
        auto d = sm.allocate(4096 * uint64_t(1 + i % 5), 1, 4);
        CHECK(d.ok());
        if (d) live.push_back((*d)[0]);
    }
    auto big = sm.allocate(16ULL << 20, 1, 4);   // a whole metaslab: split into one-word runs
    CHECK(big.ok());
    if (big) live.push_back((*big)[0]);
    auto s1 = sm.syncTxg(4, mos);
    CHECK(s1.ok() && *s1);
    CHECK(sm.metaslabArray(0) != 0 && sm.metaslabArray(1) != 0);
    // Pass 2 of txg 4: a late allocation, written with pass 2 debug entries.
    auto late = sm.allocate(4096, 1, 4);
    CHECK(late.ok());
    if (late) live.push_back((*late)[0]);
    auto s2 = sm.syncTxg(4, mos);
    CHECK(s2.ok() && *s2);
    auto s3 = sm.syncTxg(4, mos);
    CHECK(s3.ok() && !*s3);   // converged
    sm.txgDone(4);

    // The metaslab array (S13 §2.2) and one space map (S14).
    const auto& arr = mos.objects.at(sm.metaslabArray(0));
    CHECK_EQ(int(arr.type), 2);
    CHECK_EQ(arr.blockSize, uint32_t(512));
    CHECK_EQ(arr.data.size(), size_t(4 * 8));
    const uint64_t sm0 = codec::load64(arr.data.data(), ByteOrder::Little);
    CHECK(sm0 != 0);
    const auto& map0 = mos.objects.at(sm0);
    CHECK_EQ(int(map0.type), 8);
    CHECK_EQ(int(map0.bonusType), 7);
    CHECK_EQ(map0.bonus.size(), size_t(24));
    CHECK_EQ(map0.blockSize, uint32_t(16384));
    CHECK_EQ(codec::load64(map0.bonus.data(), ByteOrder::Little), sm0);
    const uint64_t length = codec::load64(map0.bonus.data() + 8, ByteOrder::Little);
    const auto w = words(map0, length);
    CHECK(!w.empty() && w[0] == space::smap::debugWord(0, 1, 4));

    // txg 5: deferred frees; txg 6: an immediate free of a block born in 6.
    std::vector<format::Dva> freed;
    for (size_t i = 0; i < live.size(); i += 3) {
        sm.free(live[i], 5, false);
        freed.push_back(live[i]);
    }
    std::vector<format::Dva> kept;
    for (size_t i = 0; i < live.size(); ++i)
        if (i % 3) kept.push_back(live[i]);
    CHECK(sm.syncTxg(5, mos).ok());
    sm.txgDone(5);
    auto born = sm.allocate(8192, 1, 6);
    CHECK(born.ok());
    if (born) sm.free((*born)[0], 6, true);   // cancels within the pass: no entries at all
    auto bornKept = sm.allocate(8192, 1, 6);
    CHECK(bornKept.ok());
    if (bornKept) kept.push_back((*bornKept)[0]);
    CHECK(sm.syncTxg(6, mos).ok());
    sm.txgDone(6);
    CHECK_EQ(sm.refusedFrees(), uint64_t(0));
    const auto before = sm.stats();

    // Every header agrees with its entries (S14 §4.4), checked by load().
    std::vector<uint64_t> arrays = {sm.metaslabArray(0), sm.metaslabArray(1)};
    std::vector<uint64_t> shifts = {sm.metaslabShift(0), sm.metaslabShift(1)};
    auto loaded = space::SpaceManager::load(*p.tree.root, mos, arrays, shifts, 6);
    CHECK(loaded.ok());
    if (loaded) {
        auto& l = *loaded.value();
        CHECK_EQ(l.stats().size, before.size);
        CHECK_EQ(l.stats().allocated, before.allocated);
        CHECK_EQ(l.metaslabArray(0), arrays[0]);
        // Frees of txg 5 (> 6 − 2) stay deferred after the open (S16 §5.5.2).
        CHECK(l.hasDeferred());
        // Every kept block is allocated in the loaded state, every freed one is not.
        for (const auto& d : kept) l.free(d, 7, false);
        CHECK_EQ(l.refusedFrees(), uint64_t(0));
        for (const auto& d : freed) l.free(d, 7, false);
        CHECK_EQ(l.refusedFrees(), uint64_t(freed.size()));
    }
    // The four-argument load takes the newest debug txg (6) as the last txg.
    auto plain = space::SpaceManager::load(*p.tree.root, mos, arrays, shifts);
    CHECK(plain.ok() && plain.value()->stats().allocated == before.allocated);

    // A header whose alloc disagrees with the entries is refused.
    mos.objects.at(sm0).bonus[16] ^= 0x10;
    CHECK_EQ(space::SpaceManager::load(*p.tree.root, mos, arrays, shifts).error().code, int(UZFS_ECORRUPT));
    mos.objects.at(sm0).bonus[16] ^= 0x10;
    // So is a map that allocates a range twice.
    {
        auto& map = mos.objects.at(sm0);
        const uint64_t len = codec::load64(map.bonus.data() + 8, ByteOrder::Little);
        const auto ws = words(map, len);
        size_t first = 0;
        while (first < ws.size() && (ws[first] >> 63)) ++first;   // first range entry
        std::vector<uint8_t> dup(8);
        codec::store64(dup.data(), ws[first], ByteOrder::Little);
        map.data.insert(map.data.begin() + std::ptrdiff_t(len), dup.begin(), dup.end());
        codec::store64(map.bonus.data() + 8, len + 8, ByteOrder::Little);
        CHECK_EQ(space::SpaceManager::load(*p.tree.root, mos, arrays, shifts).error().code, int(UZFS_ECORRUPT));
    }
    loaded = Result<std::unique_ptr<space::SpaceManager>>(makeError(UZFS_EINVAL, "released"));
    plain = Result<std::unique_ptr<space::SpaceManager>>(makeError(UZFS_EINVAL, "released"));
    smr = Result<std::unique_ptr<space::SpaceManager>>(makeError(UZFS_EINVAL, "released"));
    dropPool(p);
}

TEST(space_big_endian_maps) {
    // Space maps are written in the object set's byte order and load back.
    Pool p = makePool("be", 1);
    auto smr = space::SpaceManager::forNewPool(*p.tree.root);
    CHECK(smr.ok());
    if (!smr) return dropPool(p);
    MemoryObjects mos;
    mos.byteOrder = ByteOrder::Big;
    auto d = (*smr)->allocate(12288, 1, 4);
    CHECK(d.ok());
    CHECK((*smr)->syncTxg(4, mos).ok());
    auto l = space::SpaceManager::load(*p.tree.root, mos, {(*smr)->metaslabArray(0)}, {(*smr)->metaslabShift(0)}, 4);
    CHECK(l.ok() && l.value()->stats().allocated == 12288);
    l = Result<std::unique_ptr<space::SpaceManager>>(makeError(UZFS_EINVAL, "released"));
    smr = Result<std::unique_ptr<space::SpaceManager>>(makeError(UZFS_EINVAL, "released"));
    dropPool(p);
}
