// test_pool_read.cpp — pool and vdev layers of the M1 read path: labels,
// configuration assembly, uberblock choice, vdev trees and raidz (specs S05,
// S06, S21; see doc/design/m1-read.md).  All test names start with "pool_".

#include "golden.h"
#include "test.h"

#include "codec/byteorder.h"
#include "codec/checksum.h"
#include "codec/nvlist.h"
#include "platform/device.h"
#include "pool/pool_reader.h"
#include "vdev/label.h"
#include "vdev/raidz.h"
#include "vdev/vdev.h"

#include <algorithm>
#include <cstring>
#include <optional>
#include <random>
#include <set>
#include <sstream>

using namespace userzfs;
using codec::ByteOrder;
using codec::NvList;

namespace {

// ---------------------------------------------------------------------------
// Helpers: GF(2^8) written independently of the library (bit by bit, S21 §5)

uint8_t slowMul(uint8_t a, uint8_t b) {
    uint8_t r = 0;
    while (b) {
        if (b & 1) r ^= a;
        const bool carry = a & 0x80;
        a = uint8_t(a << 1);
        if (carry) a ^= 0x1d;
        b >>= 1;
    }
    return r;
}

uint8_t slowPow(uint8_t base, unsigned e) {
    uint8_t r = 1;
    for (unsigned i = 0; i < e; ++i) r = slowMul(r, base);
    return r;
}

std::vector<uint8_t> randomBytes(size_t n, uint32_t seed) {
    std::mt19937 rng(seed);
    std::vector<uint8_t> v(n);
    for (auto& b : v) b = uint8_t(rng());
    return v;
}

platform::DeviceRegistry& registry() { return platform::DeviceRegistry::instance(); }

std::shared_ptr<platform::Device> makeRam(const std::string& name, uint64_t size = 72ULL << 20) {
    (void)registry().destroyRamDisk(name);
    auto d = registry().createRamDisk(name, size, 512);
    CHECK(d.ok());
    return d.value();
}

// Writes the same label nvlist into all four labels (S05 §2.2, §3.3, §4).
void writeLabels(platform::Device& dev, const NvList& cfg, ByteOrder order = ByteOrder::Little) {
    auto packed = codec::nvPack(cfg, codec::NvEncoding::Xdr, order);
    CHECK(packed.ok());
    const uint64_t aligned = vdev::alignedDeviceSize(dev.info().size);
    for (int l = 0; l < 4; ++l) {
        std::vector<uint8_t> area(vdev::kLabelNvSize, 0);
        CHECK(packed->size() <= area.size() - 40);
        std::memcpy(area.data(), packed->data(), packed->size());
        const uint64_t start = vdev::labelOffset(l, aligned) + vdev::kLabelNvOffset;
        CHECK(codec::embeddedChecksumWrite(codec::EmbeddedKind::Label, area, codec::labelVerifier(start), order).ok());
        CHECK(dev.write(start, area).ok());
    }
}

struct UbFields {
    uint64_t txg = 0, guidSum = 0, timestamp = 0;
    uint64_t version = 5000;
    uint64_t mmpConfig = 0;
};

// One uberblock slot (S06 §2, §3.2) with an all-zero root block pointer.
std::vector<uint8_t> makeSlot(const UbFields& f, uint64_t slotSize, uint64_t slotOffset, ByteOrder order) {
    std::vector<uint8_t> slot(slotSize, 0);
    auto put = [&](size_t word, uint64_t v) { codec::store64(slot.data() + word * 8, v, order); };
    put(0, 0x00bab10c);
    put(1, f.version);
    put(2, f.txg);
    put(3, f.guidSum);
    put(4, f.timestamp);
    put(21, 5000);
    put(22, 0xa11cea11);
    put(24, f.mmpConfig);
    CHECK(codec::embeddedChecksumWrite(codec::EmbeddedKind::Label, slot, codec::labelVerifier(slotOffset), order).ok());
    return slot;
}

void writeUberblock(platform::Device& dev, int label, uint64_t slotIndex, uint32_t ashift, const UbFields& f,
                    ByteOrder order = ByteOrder::Little) {
    const uint64_t slotSize = uint64_t(1) << vdev::uberblockSlotShift(ashift);
    const uint64_t aligned = vdev::alignedDeviceSize(dev.info().size);
    const uint64_t off = vdev::labelOffset(label, aligned) + vdev::kLabelRingOffset + slotIndex * slotSize;
    CHECK(dev.write(off, makeSlot(f, slotSize, off, order)).ok());
}

NvList fileLeaf(uint64_t id, uint64_t guid, const std::string& path) {
    NvList v;
    v.addString("type", "file");
    v.addUint64("id", id);
    v.addUint64("guid", guid);
    v.addString("path", path);
    return v;
}

NvList labelConfig(const std::string& name, uint64_t poolGuid, uint64_t txg, uint64_t topGuid, uint64_t guid,
                   uint64_t children, const NvList& tree) {
    NvList c;
    c.addUint64("version", 5000);
    c.addString("name", name);
    c.addUint64("state", 0);
    c.addUint64("txg", txg);
    c.addUint64("pool_guid", poolGuid);
    c.addUint64("top_guid", topGuid);
    c.addUint64("guid", guid);
    c.addUint64("vdev_children", children);
    c.addNvList("vdev_tree", tree);
    c.addNvList("features_for_read", NvList());
    return c;
}

vdev::VdevTreeBuilder::Opener registryOpener() {
    return [](const std::string& path) { return registry().open(path, true); };
}

// ---------------------------------------------------------------------------
// Helpers: golden pools

// The vdev vertices of zdb's `vdev_tree:` section, in print order.
struct ZdbVdev {
    std::string type;
    uint64_t guid = 0;
    int64_t nparity = -1, ashift = -1;
};

std::string zdbValue(const std::string& text, const std::string& key) {
    std::istringstream in(text);
    for (std::string line; std::getline(in, line);) {
        auto pos = line.find_first_not_of(' ');
        if (pos == std::string::npos || line.compare(pos, key.size() + 1, key + ":") != 0) continue;
        std::string v = line.substr(pos + key.size() + 1);
        v.erase(0, v.find_first_not_of(' '));
        if (v.size() >= 2 && v.front() == '\'') v = v.substr(1, v.size() - 2);
        return v;
    }
    return {};
}

std::vector<ZdbVdev> zdbVdevs(const std::string& text) {
    std::vector<ZdbVdev> out;
    auto start = text.find("vdev_tree:");
    auto end = text.find("features_for_read:");
    std::istringstream in(text.substr(start, end == std::string::npos ? std::string::npos : end - start));
    for (std::string line; std::getline(in, line);) {
        auto pos = line.find_first_not_of(' ');
        if (pos == std::string::npos) continue;
        auto colon = line.find(':', pos);
        if (colon == std::string::npos) continue;
        const std::string key = line.substr(pos, colon - pos);
        std::string v = line.substr(colon + 1);
        v.erase(0, v.find_first_not_of(' '));
        if (key == "type") out.push_back({v.substr(1, v.size() - 2)});
        else if (out.empty()) continue;
        else if (key == "guid") out.back().guid = std::stoull(v);
        else if (key == "nparity") out.back().nparity = std::stoll(v);
        else if (key == "ashift") out.back().ashift = std::stoll(v);
    }
    return out;
}

void flattenConfig(const NvList& v, std::vector<ZdbVdev>& out) {
    ZdbVdev z;
    z.type = v.getString("type").value_or("");
    z.guid = v.getUint64("guid").value_or(0);
    if (auto p = v.getUint64("nparity")) z.nparity = int64_t(*p);
    if (auto a = v.getUint64("ashift")) z.ashift = int64_t(*a);
    out.push_back(z);
    if (const auto* kids = v.getNvListArray("children"))
        for (const auto& k : *kids) flattenConfig(k, out);
}

void flattenTree(const vdev::Vdev& v, bool top, std::vector<ZdbVdev>& out) {
    ZdbVdev z;
    z.type = v.typeName();
    if (v.kind() == vdev::VdevKind::Raidz) {
        z.type = "raidz";
        z.nparity = v.nparity();
    }
    z.guid = v.guid();
    if (top) z.ashift = v.ashift();
    out.push_back(z);
    for (const auto& c : v.children()) flattenTree(*c, v.kind() == vdev::VdevKind::Root, out);
}

// Root block pointer fields needed to read and verify the MOS root.
struct RootBlock {
    std::vector<format::Dva> dvas;
    uint64_t psize = 0;
    uint8_t checksum = 0;
    ByteOrder order = ByteOrder::Little;
    codec::Cksum cksum;
};

RootBlock rootBlock(const pool::Uberblock& ub) {
    RootBlock rb;
    const auto& bp = ub.rootBp;
    if (bp.psize != 0) {
        for (const auto& d : bp.dva)
            if (d.asize != 0) rb.dvas.push_back(d);
        rb.psize = bp.psize;
        rb.checksum = bp.checksum;
        rb.order = bp.contentOrder;
        rb.cksum = bp.cksum;
        return rb;
    }
    // Decoder unavailable: the S07 §2.2–2.4 words, in the uberblock's order.
    auto w = [&](int i) { return codec::load64(bp.raw.data() + i * 8, ub.order); };
    for (int d = 0; d < 3; ++d) {
        format::Dva dva;
        dva.asize = (w(2 * d) & 0xffffff) * 512;
        dva.vdev = uint32_t((w(2 * d) >> 32) & 0xffffff);
        dva.offset = (w(2 * d + 1) & ~(uint64_t(1) << 63)) * 512;
        dva.gang = w(2 * d + 1) >> 63;
        if (dva.asize != 0) rb.dvas.push_back(dva);
    }
    const uint64_t props = w(6);
    rb.psize = (((props >> 16) & 0xffff) + 1) * 512;
    rb.checksum = uint8_t(props >> 40);
    rb.order = (props >> 63) ? ByteOrder::Little : ByteOrder::Big;
    for (int i = 0; i < 4; ++i) rb.cksum.w[i] = w(12 + i);
    return rb;
}

bool checksumOk(const RootBlock& rb, const std::vector<uint8_t>& data) {
    auto c = codec::computeChecksum(codec::ChecksumAlgo(rb.checksum), data, rb.order);
    return c.ok() && c.value() == rb.cksum;
}

struct SweepResult {
    int ok = 0, eio = 0, verified = 0;
    bool ended = false;
    std::vector<int> verifiedVariants;
};

// Tries every variant of one DVA, the way the block layer does.
SweepResult sweep(vdev::Vdev& root, const format::Dva& dva, const RootBlock& rb) {
    SweepResult s;
    for (int v = 0; v < 20000; ++v) {
        std::vector<uint8_t> buf(rb.psize);
        auto r = root.readDva(dva, buf, v);
        if (!r) {
            if (r.error().code == UZFS_ENOENT) {
                s.ended = true;
                break;
            }
            if (r.error().code == UZFS_EIO) ++s.eio;
            continue;
        }
        ++s.ok;
        if (checksumOk(rb, buf)) {
            ++s.verified;
            s.verifiedVariants.push_back(v);
        }
    }
    return s;
}

std::unique_ptr<pool::PoolReader> openGolden(const std::string& name, const std::vector<std::string>& specs) {
    auto pools = pool::findPools(pool::readLabels(specs));
    CHECK_EQ(pools.size(), size_t(1));
    if (pools.size() != 1) return nullptr;
    auto r = pool::PoolReader::open(pools[0]);
    if (!r) uzt::fail(__FILE__, __LINE__, name + ": " + r.error().message);
    return std::move(r.value());
}

} // namespace

// ===========================================================================
// Geometry and math vectors

TEST(pool_label_offsets) {
    // S05 §8.1.
    struct V { uint64_t d, a, l2, l3, alloc; };
    const V vs[] = {{67108864, 67108864, 66584576, 66846720, 62390272},
                    {1000000000, 999817216, 999292928, 999555072, 995098624},
                    {10737518240ULL, 10737418240ULL, 10736893952ULL, 10737156096ULL, 10732699648ULL}};
    for (const auto& v : vs) {
        const uint64_t a = vdev::alignedDeviceSize(v.d);
        CHECK_EQ(a, v.a);
        CHECK_EQ(vdev::labelOffset(0, a), uint64_t(0));
        CHECK_EQ(vdev::labelOffset(1, a), uint64_t(262144));
        CHECK_EQ(vdev::labelOffset(2, a), v.l2);
        CHECK_EQ(vdev::labelOffset(3, a), v.l3);
        CHECK_EQ(vdev::dataAreaEnd(a) - vdev::kDataAreaStart, v.alloc);
    }
    // S06 §3.1 slot shifts.
    CHECK_EQ(vdev::uberblockSlotShift(9), 10u);
    CHECK_EQ(vdev::uberblockSlotShift(11), 11u);
    CHECK_EQ(vdev::uberblockSlotShift(12), 12u);
    CHECK_EQ(vdev::uberblockSlotShift(16), 13u);
}

TEST(pool_gf256_vectors) {
    // S21 §5 powers of 2 and of 4, inverses, one product.
    const uint8_t pow2[] = {0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80, 0x1d,
                            0x3a, 0x74, 0xe8, 0xcd, 0x87, 0x13, 0x26, 0x4c};
    for (unsigned e = 0; e < 17; ++e) {
        CHECK_EQ(int(vdev::gf::pow2(e)), int(pow2[e]));
        CHECK_EQ(int(slowPow(2, e)), int(pow2[e]));
    }
    CHECK_EQ(int(vdev::gf::pow2(254)), 0x8e);
    CHECK_EQ(int(vdev::gf::pow2(255)), 0x01);
    const uint8_t pow4[] = {0x01, 0x04, 0x10, 0x40, 0x1d, 0x74, 0xcd, 0x13, 0x4c};
    for (unsigned e = 0; e < 9; ++e) CHECK_EQ(int(vdev::gf::pow2(2 * e)), int(pow4[e]));
    CHECK_EQ(int(vdev::gf::inv(0x02)), 0x8e);
    CHECK_EQ(int(vdev::gf::inv(0x03)), 0xf4);
    CHECK_EQ(int(vdev::gf::inv(0x53)), 0x8c);
    CHECK_EQ(int(vdev::gf::mul(0x53, 0xca)), 0x8f);
    // The table multiply agrees with the bitwise one everywhere.
    for (unsigned a = 0; a < 256; ++a)
        for (unsigned b = 0; b < 256; b += 7) CHECK_EQ(int(vdev::gf::mul(uint8_t(a), uint8_t(b))), int(slowMul(uint8_t(a), uint8_t(b))));
}

TEST(pool_raidz_parity_and_rebuild_vectors) {
    // S21 §9: parity of one byte position, then the two reconstruction cases.
    auto parity = [](const std::vector<uint8_t>& d, unsigned row) {
        uint8_t acc = 0;
        for (size_t j = 0; j < d.size(); ++j) acc ^= slowMul(slowPow(row == 0 ? 1 : row == 1 ? 2 : 4, unsigned(d.size() - 1 - j)), d[j]);
        return acc;
    };
    const std::vector<uint8_t> a = {0x01, 0x02, 0x03, 0x04};
    CHECK_EQ(int(parity(a, 0)), 0x04);
    CHECK_EQ(int(parity(a, 1)), 0x02);
    CHECK_EQ(int(parity(a, 2)), 0x68);
    const std::vector<uint8_t> d = {0xde, 0xad, 0xbe, 0xef, 0x55};
    CHECK_EQ(int(parity(d, 0)), 0x77);
    CHECK_EQ(int(parity(d, 1)), 0x34);
    CHECK_EQ(int(parity(d, 2)), 0xb7);

    // Columns: P, Q, R, D0..D4, one byte each.
    auto columns = [&]() {
        std::vector<std::vector<uint8_t>> c = {{0x77}, {0x34}, {0xb7}};
        for (uint8_t b : d) c.push_back({b});
        return c;
    };
    {
        auto c = columns();
        c[3 + 1] = {0};
        c[3 + 3] = {0};
        std::vector<bool> usable(8, true);
        usable[4] = usable[6] = false;
        CHECK(vdev::raidzRebuild(3, c, usable, {4, 6}).ok());
        CHECK_EQ(int(c[4][0]), 0xad);
        CHECK_EQ(int(c[6][0]), 0xef);
    }
    {
        auto c = columns();
        std::vector<bool> usable(8, true);
        for (uint32_t x : {3u, 5u, 7u}) {
            c[x] = {0};
            usable[x] = false;
        }
        CHECK(vdev::raidzRebuild(3, c, usable, {3, 5, 7}).ok());
        CHECK_EQ(int(c[3][0]), 0xde);
        CHECK_EQ(int(c[5][0]), 0xbe);
        CHECK_EQ(int(c[7][0]), 0x55);
    }
    {
        // Two unknowns with only R usable: not enough parity.
        auto c = columns();
        std::vector<bool> usable(8, true);
        usable[0] = usable[1] = false;
        CHECK_EQ(vdev::raidzRebuild(3, c, usable, {3, 4}).error().code, int(UZFS_EIO));
        // One unknown from R alone works (§7.2 "from R").
        c[4] = {0};
        usable[4] = false;
        CHECK(vdev::raidzRebuild(3, c, usable, {4}).ok());
        CHECK_EQ(int(c[4][0]), 0xad);
    }
}

TEST(pool_raidz_map_examples) {
    auto map = [](uint32_t n, uint32_t p, uint32_t a, uint64_t off, uint64_t psize) {
        auto m = vdev::raidzMapBlock(n, p, a, off, psize);
        CHECK(m.ok());
        return m.value();
    };
    struct C { uint32_t child; uint64_t offset, size; };
    auto expect = [](const vdev::RaidzMap& m, std::vector<C> cols) {
        CHECK_EQ(m.columns.size(), cols.size());
        for (size_t i = 0; i < std::min(cols.size(), m.columns.size()); ++i) {
            CHECK_EQ(m.columns[i].child, cols[i].child);
            CHECK_EQ(m.columns[i].offset, cols[i].offset);
            CHECK_EQ(m.columns[i].size, cols[i].size);
        }
    };
    // S21 §8.1
    auto m1 = map(5, 1, 12, 0x40000, 131072);
    expect(m1, {{4, 49152, 32768}, {0, 53248, 32768}, {1, 53248, 32768}, {2, 53248, 32768}, {3, 53248, 32768}});
    CHECK_EQ(m1.asize(), uint64_t(163840));
    // §8.2: the raidz1 swap
    auto m2 = map(5, 1, 12, 0x103000, 131072);
    expect(m2, {{0, 212992, 32768}, {4, 208896, 32768}, {1, 212992, 32768}, {2, 212992, 32768}, {3, 212992, 32768}});
    CHECK_EQ(m2.asize(), uint64_t(163840));
    // §8.3
    auto m3 = map(5, 1, 12, 0x2000, 12288);
    expect(m3, {{2, 0, 4096}, {3, 0, 4096}, {4, 0, 4096}, {0, 4096, 4096}});
    CHECK_EQ(m3.asize(), uint64_t(16384));
    auto m4 = map(5, 1, 12, 0x5000, 8192);
    expect(m4, {{0, 4096, 4096}, {1, 4096, 4096}, {2, 4096, 4096}});
    CHECK_EQ(m4.asize(), uint64_t(16384));
    // §8.4
    auto m5 = map(6, 2, 12, 0x9000, 40960);
    expect(m5, {{3, 4096, 12288}, {4, 4096, 12288}, {5, 4096, 12288}, {0, 8192, 12288}, {1, 8192, 8192}, {2, 8192, 8192}});
    CHECK_EQ(m5.asize(), uint64_t(73728));
    // §8.5
    auto m6 = map(4, 2, 9, 0, 1536);
    expect(m6, {{0, 0, 1024}, {1, 0, 1024}, {2, 0, 1024}, {3, 0, 512}});
    CHECK_EQ(m6.asize(), uint64_t(4608));
    auto m7 = map(4, 2, 9, 0, 1024);
    expect(m7, {{0, 0, 512}, {1, 0, 512}, {2, 0, 512}, {3, 0, 512}});
    CHECK_EQ(m7.allocatedSectors, uint64_t(6));
    // §8.6
    auto m8 = map(5, 3, 9, 0x1000, 512);
    expect(m8, {{3, 512, 512}, {4, 512, 512}, {0, 1024, 512}, {1, 1024, 512}});
    CHECK_EQ(m8.asize(), uint64_t(2048));
    // §8.7 allocation sizes
    const uint64_t psizes[] = {512, 1024, 4096, 8192, 16384, 131072, 1048576};
    const uint64_t rz1[] = {8192, 8192, 8192, 16384, 24576, 163840, 1310720};
    const uint64_t rz2[] = {12288, 12288, 12288, 24576, 24576, 196608, 1572864};
    const uint64_t rz3[] = {2048, 4096, 8192, 14336, 28672, 210944, 1679360};
    for (int i = 0; i < 7; ++i) {
        CHECK_EQ(map(5, 1, 12, 0, psizes[i]).asize(), rz1[i]);
        CHECK_EQ(map(6, 2, 12, 0, psizes[i]).asize(), rz2[i]);
        CHECK_EQ(map(8, 3, 9, 0, psizes[i]).asize(), rz3[i]);
    }
    // Bad inputs.
    CHECK_EQ(vdev::raidzMapBlock(5, 1, 12, 0x1000 + 512, 4096).error().code, int(UZFS_ECORRUPT));
    CHECK_EQ(vdev::raidzMapBlock(2, 2, 12, 0, 4096).error().code, int(UZFS_EINVAL));
}

TEST(pool_uberblock_slot_vector) {
    // S06 §5.7: label 0, slot 5 at ashift 12 → absolute offset 151 552.
    UbFields f;
    f.txg = 5;
    f.guidSum = 0x123456789abcdef0ULL;
    f.timestamp = 1700000000;
    auto slot = makeSlot(f, 4096, 151552, ByteOrder::Little);
    const uint8_t head[] = {0x0c, 0xb1, 0xba, 0, 0, 0, 0, 0, 0x88, 0x13, 0, 0, 0, 0, 0, 0,
                            0x05, 0, 0, 0, 0, 0, 0, 0, 0xf0, 0xde, 0xbc, 0x9a, 0x78, 0x56, 0x34, 0x12,
                            0x00, 0xf1, 0x53, 0x65, 0, 0, 0, 0};
    CHECK(std::memcmp(slot.data(), head, sizeof head) == 0);
    const uint64_t w[] = {0xaf3eee7f28dbd338ULL, 0x473f48ff48c141c2ULL, 0xef459aa182eeb912ULL, 0x154fd2694c727d4fULL};
    CHECK_EQ(codec::load64(slot.data() + 4056, ByteOrder::Little), codec::kEmbeddedMagic);
    for (int i = 0; i < 4; ++i) CHECK_EQ(codec::load64(slot.data() + 4064 + i * 8, ByteOrder::Little), w[i]);

    auto ub = pool::decodeUberblockSlot(slot, 151552);
    CHECK(ub.ok());
    CHECK(ub->order == ByteOrder::Little);
    CHECK_EQ(ub->version, uint64_t(5000));
    CHECK_EQ(ub->txg, uint64_t(5));
    CHECK_EQ(ub->guidSum, 0x123456789abcdef0ULL);
    CHECK_EQ(ub->timestamp, uint64_t(1700000000));
    CHECK_EQ(ub->softwareVersion, uint64_t(5000));
    CHECK(ub->mmpValid());
    CHECK_EQ(ub->mmpSequence(), uint16_t(0));

    // The verifier is the absolute offset: the same slot elsewhere fails.
    CHECK_EQ(pool::decodeUberblockSlot(slot, 151552 + 4096).error().code, int(UZFS_ECKSUM));
    // An empty slot holds no uberblock.
    std::vector<uint8_t> zero(4096, 0);
    CHECK_EQ(pool::decodeUberblockSlot(zero, 0).error().code, int(UZFS_ENOENT));
    // The other byte order decodes to the same fields.
    auto big = makeSlot(f, 1024, 132096, ByteOrder::Big);
    auto ubBig = pool::decodeUberblockSlot(big, 132096);
    CHECK(ubBig.ok());
    CHECK(ubBig->order == ByteOrder::Big);
    CHECK_EQ(ubBig->txg, uint64_t(5));
    CHECK_EQ(ubBig->guidSum, 0x123456789abcdef0ULL);
}

TEST(pool_uberblock_ordering) {
    pool::Uberblock a, b;
    a.txg = b.txg = 9;
    a.timestamp = b.timestamp = 100;
    CHECK_EQ(pool::compareUberblocks(a, b), 0);
    b.timestamp = 101;
    CHECK(pool::compareUberblocks(a, b) < 0);
    a.txg = 10;
    CHECK(pool::compareUberblocks(a, b) > 0);
    // Multihost sequence (S06 §2.2 vector: sequence 3).
    pool::Uberblock c = b, d = b;
    c.mmpMagic = d.mmpMagic = 0xa11cea11;
    c.mmpConfig = 0x000a00030003e807ULL;
    CHECK_EQ(c.mmpSequence(), uint16_t(3));
    CHECK(pool::compareUberblocks(c, d) > 0);
    c.mmpMagic = 0;   // without the magic the fields mean nothing
    CHECK_EQ(pool::compareUberblocks(c, d), 0);
    // vdevGuidSum wraps (S06 §5.1 vector) — checked through a built tree below.
}

// ===========================================================================
// Synthetic pools

TEST(pool_synthetic_uberblock_selection) {
    const uint64_t poolGuid = 0xF000000000000001ULL, leafGuid = 0x1111111111111111ULL;
    auto dev = makeRam("pooltest-ub-0");
    NvList tree = fileLeaf(0, leafGuid, "/old/place/d0.img");
    tree.addUint64("ashift", 9);
    tree.addUint64("asize", 60ULL << 20);
    tree.addUint64("metaslab_array", 0);
    tree.addUint64("metaslab_shift", 24);
    tree.addUint64("is_log", 0);
    writeLabels(*dev, labelConfig("synth", poolGuid, 4, leafGuid, leafGuid, 1, tree));
    const uint64_t sum = poolGuid + leafGuid;
    writeUberblock(*dev, 0, 5, 9, {5, sum, 100});
    writeUberblock(*dev, 0, 6, 9, {6, sum, 100});
    writeUberblock(*dev, 1, 6, 9, {6, sum, 200});            // same txg, newer timestamp
    writeUberblock(*dev, 3, 8, 9, {8, sum, 150}, ByteOrder::Big);
    {
        // txg 9 with a broken checksum is ignored.
        const uint64_t off = vdev::labelOffset(0, vdev::alignedDeviceSize(dev->info().size)) + vdev::kLabelRingOffset + 9 * 1024;
        auto slot = makeSlot({9, sum, 300}, 1024, off, ByteOrder::Little);
        slot[100] ^= 1;
        CHECK(dev->write(off, slot).ok());
    }

    auto labels = pool::readLabels({"ram:pooltest-ub-0", "ram:pooltest-nonexistent"});
    CHECK_EQ(labels.size(), size_t(2));
    CHECK(labels[0].readable);
    CHECK_EQ(labels[0].labels.size(), size_t(4));
    CHECK(!labels[1].readable);
    auto pools = pool::findPools(labels);
    CHECK_EQ(pools.size(), size_t(1));
    const auto& cand = pools[0];
    CHECK_EQ(cand.name, std::string("synth"));
    CHECK_EQ(cand.guid, poolGuid);
    CHECK(cand.problems.empty());
    const NvList* root = cand.config.getNvList("vdev_tree");
    CHECK(root && root->getString("type") == std::optional<std::string>("root"));
    CHECK_EQ((*root->getNvListArray("children"))[0].getString("path").value_or(""), std::string("ram:pooltest-ub-0"));

    auto pr = pool::PoolReader::open(cand);
    CHECK(pr.ok());
    if (!pr) return;
    auto& r = *pr.value();
    CHECK_EQ(r.uberblock().txg, uint64_t(8));
    CHECK(r.uberblock().order == ByteOrder::Big);
    CHECK_EQ(r.uberblock().label, 3);
    CHECK(r.warnings().empty());
    CHECK_EQ(pool::vdevGuidSum(r.root()), sum);
    CHECK_EQ(r.uberblocks().size(), size_t(4));   // 8, 6@200, 6@100, 5
    for (size_t i = 1; i < r.uberblocks().size(); ++i)
        CHECK(pool::compareUberblocks(r.uberblocks()[i - 1], r.uberblocks()[i]) > 0);
    CHECK(r.labelConfig().getString("name") == std::optional<std::string>("synth"));
    CHECK(r.featuresForRead().empty());
    CHECK(r.topLevel(0) && r.topLevel(0)->kind() == vdev::VdevKind::File);
    CHECK(r.topLevel(1) == nullptr);

    // Rewind (OpenOptions::maxTxg).
    auto r7 = pool::PoolReader::open(cand, {true, 7});
    CHECK(r7.ok() && r7.value()->uberblock().txg == 6 && r7.value()->uberblock().timestamp == 200);
    auto r5 = pool::PoolReader::open(cand, {true, 5});
    CHECK(r5.ok() && r5.value()->uberblock().txg == 5);
    CHECK_EQ(pool::PoolReader::open(cand, {true, 4}).error().code, int(UZFS_ENOENT));
    {
        // Read-write opens (M3) open the devices writable; nextTxg follows S16 §5.1.
        auto rw = pool::PoolReader::open(cand, {false, 0});
        CHECK(rw.ok());
        if (rw) CHECK_EQ(rw.value()->nextTxg(), uint64_t(9));
    }

    // A label written after every uberblock (S06 §6.2) cannot describe them.
    writeLabels(*dev, labelConfig("synth", poolGuid, 20, leafGuid, leafGuid, 1, tree));
    auto cand2 = pool::findPools(pool::readLabels({"ram:pooltest-ub-0"}));
    CHECK_EQ(pool::PoolReader::open(cand2.at(0)).error().code, int(UZFS_ECORRUPT));
    (void)registry().destroyRamDisk("pooltest-ub-0");
}

TEST(pool_synthetic_holes_and_missing_top_levels) {
    // Three top-level vdevs: 0 present, 1 a hole, 2 missing.
    const uint64_t poolGuid = 0x5151, g0 = 0x7000;
    auto dev = makeRam("pooltest-hole-0");
    NvList tree = fileLeaf(0, g0, "/x");
    tree.addUint64("ashift", 12);
    NvList cfg = labelConfig("holey", poolGuid, 7, g0, g0, 3, tree);
    cfg.addUint64Array("hole_array", {1});
    writeLabels(*dev, cfg);
    writeUberblock(*dev, 0, 3, 12, {10, poolGuid + g0 + 0x9999, 1});

    auto pools = pool::findPools(pool::readLabels({"ram:pooltest-hole-0"}));
    CHECK_EQ(pools.size(), size_t(1));
    const auto& cand = pools[0];
    CHECK_EQ(cand.problems.size(), size_t(1));   // top-level 2 missing
    const auto* kids = cand.config.getNvList("vdev_tree")->getNvListArray("children");
    CHECK_EQ(kids->size(), size_t(3));
    CHECK((*kids)[1].getString("type") == std::optional<std::string>("hole"));
    CHECK((*kids)[2].getString("type") == std::optional<std::string>("missing"));

    auto pr = pool::PoolReader::open(cand);
    CHECK(pr.ok());
    if (!pr) return;
    auto& r = *pr.value();
    CHECK_EQ(r.uberblock().txg, uint64_t(10));
    CHECK_EQ(r.warnings().size(), size_t(1));    // guid sum: the missing vdev's guid is unknown
    std::vector<uint8_t> buf(4096);
    format::Dva dva;
    dva.vdev = 1;
    CHECK_EQ(r.root().readDva(dva, buf, 0).error().code, int(UZFS_EIO));
    CHECK_EQ(r.root().readDva(dva, buf, 1).error().code, int(UZFS_ENOENT));
    dva.vdev = 2;
    CHECK_EQ(r.root().readDva(dva, buf, 0).error().code, int(UZFS_EIO));
    CHECK_EQ(r.root().readDva(dva, buf, 1).error().code, int(UZFS_ENOENT));
    dva.vdev = 7;
    CHECK_EQ(r.root().readDva(dva, buf, 0).error().code, int(UZFS_ECORRUPT));
    CHECK_EQ(r.root().readDva(dva, buf, 1).error().code, int(UZFS_ENOENT));
    // A leaf top-level reads the data area (S05 §2.3) as variant 0 only.
    std::vector<uint8_t> pattern = randomBytes(8192, 3);
    CHECK(dev->write(vdev::kDataAreaStart + 0x3000, pattern).ok());
    dva.vdev = 0;
    dva.offset = 0x3000;
    CHECK(r.root().readDva(dva, buf, 0).ok());
    CHECK(std::equal(buf.begin(), buf.end(), pattern.begin()));
    CHECK_EQ(r.root().readDva(dva, buf, 1).error().code, int(UZFS_ENOENT));
    // Unaligned lengths go through a temporary.
    std::vector<uint8_t> odd(1000);
    CHECK(r.root().readDva(dva, odd, 0).ok());
    CHECK(std::equal(odd.begin(), odd.end(), pattern.begin()));
    (void)registry().destroyRamDisk("pooltest-hole-0");
}

TEST(pool_vdev_builder_checks) {
    auto dev = makeRam("pooltest-b-0");
    NvList tree = fileLeaf(0, 0xabc, "ram:pooltest-b-0");
    tree.addUint64("ashift", 9);
    writeLabels(*dev, labelConfig("b", 0x1, 3, 0xabc, 0xabc, 1, tree));

    auto ok = vdev::VdevTreeBuilder::build(tree, registryOpener());
    CHECK(ok.ok() && ok.value()->state().open);
    CHECK_EQ(ok.value()->typeName(), std::string("file"));

    // A leaf whose label names another vdev is not opened, and reads fail with EIO.
    NvList wrong = fileLeaf(0, 0xdef, "ram:pooltest-b-0");
    wrong.addUint64("ashift", 9);
    auto w = vdev::VdevTreeBuilder::build(wrong, registryOpener());
    CHECK(w.ok() && !w.value()->state().open);
    std::vector<uint8_t> buf(512);
    CHECK_EQ(w.value()->readDva(format::Dva{}, buf, 0).error().code, int(UZFS_EIO));
    CHECK_EQ(w.value()->readDva(format::Dva{}, buf, 1).error().code, int(UZFS_ENOENT));

    // Unsupported layouts fail clearly.
    for (const char* type : {"draid", "indirect", "anymirror", "bogus"}) {
        NvList t;
        t.addString("type", type);
        t.addUint64("id", 0);
        t.addUint64("guid", 5);
        t.addUint64("ashift", 12);
        t.addNvListArray("children", {fileLeaf(0, 0xabc, "ram:pooltest-b-0")});
        CHECK_EQ(vdev::VdevTreeBuilder::build(t, registryOpener()).error().code, int(UZFS_ENOTSUP));
    }
    NvList rz;
    rz.addString("type", "raidz");
    rz.addUint64("id", 0);
    rz.addUint64("guid", 5);
    rz.addUint64("ashift", 12);
    rz.addUint64("nparity", 1);
    rz.addNvListArray("children", {fileLeaf(0, 1, "a"), fileLeaf(1, 2, "b"), fileLeaf(2, 3, "c")});
    CHECK(vdev::VdevTreeBuilder::build(rz, registryOpener()).ok());
    NvList expanding = rz;
    expanding.addBoolean("raidz_expanding");
    CHECK_EQ(vdev::VdevTreeBuilder::build(expanding, registryOpener()).error().code, int(UZFS_ENOTSUP));
    NvList p4 = rz;
    p4.addUint64("nparity", 4);
    CHECK_EQ(vdev::VdevTreeBuilder::build(p4, registryOpener()).error().code, int(UZFS_ECORRUPT));   // S05 §6.4
    // Child ids must equal their positions.
    NvList badId = rz;
    badId.addNvListArray("children", {fileLeaf(0, 1, "a"), fileLeaf(2, 2, "b"), fileLeaf(1, 3, "c")});
    CHECK_EQ(vdev::VdevTreeBuilder::build(badId, registryOpener()).error().code, int(UZFS_ECORRUPT));

    // Mirror of an open and an absent leaf: variant per child; replacing behaves the same.
    for (const char* type : {"mirror", "replacing", "spare"}) {
        NvList m;
        m.addString("type", type);
        m.addUint64("id", 0);
        m.addUint64("guid", 77);
        m.addUint64("ashift", 9);
        m.addNvListArray("children", {fileLeaf(0, 0xdead, "ram:pooltest-absent"), fileLeaf(1, 0xabc, "ram:pooltest-b-0")});
        auto mv = vdev::VdevTreeBuilder::build(m, registryOpener());
        CHECK(mv.ok());
        if (!mv) continue;
        CHECK_EQ(mv.value()->typeName(), std::string(type));
        CHECK_EQ(mv.value()->variantCount(), 2);
        CHECK_EQ(mv.value()->readDva(format::Dva{}, buf, 0).error().code, int(UZFS_EIO));
        CHECK(mv.value()->readDva(format::Dva{}, buf, 1).ok());
        CHECK_EQ(mv.value()->readDva(format::Dva{}, buf, 2).error().code, int(UZFS_ENOENT));
    }
    // S06 §5.1 guid sum vector, over a root/mirror/two-leaf tree.
    {
        NvList m;
        m.addString("type", "mirror");
        m.addUint64("id", 0);
        m.addUint64("guid", 0x8000000000000002ULL);
        m.addUint64("ashift", 9);
        m.addNvListArray("children", {fileLeaf(0, 0x1111111111111111ULL, "x"), fileLeaf(1, 0x2222222222222222ULL, "y")});
        NvList root;
        root.addString("type", "root");
        root.addUint64("id", 0);
        root.addUint64("guid", 0xF000000000000001ULL);
        root.addNvListArray("children", {m});
        auto t = vdev::VdevTreeBuilder::build(root, registryOpener());
        CHECK(t.ok());
        if (t) CHECK_EQ(pool::vdevGuidSum(*t.value()), 0xa333333333333336ULL);
    }
    (void)registry().destroyRamDisk("pooltest-b-0");
}

namespace {

// A raidz block written by the test from S21's "equivalent statement" (§4.4):
// the block occupies raidz sectors b … b+tot−1; sector k is on child k mod n
// at child offset ⌊k/n⌋·S; column c is the sectors on child (f+c) mod n.
struct WrittenBlock {
    std::vector<std::vector<std::pair<uint32_t, uint64_t>>> columns;   // (child, child offset) per sector
    uint32_t parity = 0;
};

WrittenBlock writeRaidzBlock(const std::vector<std::shared_ptr<platform::Device>>& kids, uint32_t p, uint32_t ashift,
                             uint64_t off, const std::vector<uint8_t>& data) {
    const uint32_t n = uint32_t(kids.size());
    const uint64_t S = uint64_t(1) << ashift;
    const uint64_t d = n - p, s = (data.size() + S - 1) / S, q = s / d, r = s % d;
    const uint64_t tot = s + p * (q + (r ? 1 : 0));
    const uint64_t b = off / S, f = b % n;

    WrittenBlock wb;
    wb.parity = p;
    wb.columns.resize(n);
    for (uint64_t k = b; k < b + tot; ++k) {
        const uint32_t child = uint32_t(k % n);
        wb.columns[(child + n - f) % n].emplace_back(child, (k / n) * S);
    }
    while (!wb.columns.empty() && wb.columns.back().empty()) wb.columns.pop_back();
    const size_t m = wb.columns.size() - p;

    // Contents: data column by column, then parity from §6.
    std::vector<uint8_t> padded(s * S, 0);
    std::memcpy(padded.data(), data.data(), data.size());
    std::vector<std::vector<uint8_t>> content(wb.columns.size());
    size_t pos = 0;
    for (size_t c = p; c < wb.columns.size(); ++c) {
        content[c].assign(padded.begin() + std::ptrdiff_t(pos), padded.begin() + std::ptrdiff_t(pos + wb.columns[c].size() * S));
        pos += content[c].size();
    }
    CHECK_EQ(pos, padded.size());
    const size_t L = wb.columns[0].size() * S;
    const uint8_t base[3] = {1, 2, 4};
    for (uint32_t i = 0; i < p; ++i) {
        content[i].assign(L, 0);
        for (size_t j = 0; j < m; ++j) {
            const uint8_t coef = slowPow(base[i], unsigned(m - 1 - j));
            const auto& col = content[p + j];
            for (size_t t = 0; t < col.size(); ++t) content[i][t] ^= slowMul(coef, col[t]);
        }
    }
    // §4.6: raidz1 exchanges where P and D0 are stored when bit 20 is set.
    if (p == 1 && (off & (1u << 20))) std::swap(wb.columns[0], wb.columns[1]);
    for (size_t c = 0; c < wb.columns.size(); ++c)
        for (size_t i = 0; i < wb.columns[c].size(); ++i) {
            auto [child, coff] = wb.columns[c][i];
            CHECK(kids[child]->write(vdev::kDataAreaStart + coff, std::span<const uint8_t>(content[c].data() + i * S, S)).ok());
        }
    return wb;
}

void zeroColumn(const std::vector<std::shared_ptr<platform::Device>>& kids, const WrittenBlock& wb, size_t c,
                uint64_t S) {
    std::vector<uint8_t> zeros(S, 0);
    for (auto [child, coff] : wb.columns[c]) CHECK(kids[child]->write(vdev::kDataAreaStart + coff, zeros).ok());
}

// Variant sweep with equality standing in for the block checksum.
bool sweepFinds(vdev::Vdev& v, const format::Dva& dva, const std::vector<uint8_t>& want, int* firstGood = nullptr) {
    for (int variant = 0; variant < 100000; ++variant) {
        std::vector<uint8_t> buf(want.size());
        auto r = v.readDva(dva, buf, variant);
        if (!r && r.error().code == UZFS_ENOENT) return false;
        if (r && buf == want) {
            if (firstGood) *firstGood = variant;
            return true;
        }
    }
    CHECK(!"variant sweep did not end");
    return false;
}

} // namespace

TEST(pool_raidz_synthetic_reconstruction) {
    struct Case { uint32_t n, p, ashift; uint64_t off, psize; };
    const Case cases[] = {
        {5, 1, 12, 0x40000, 131072},   // S21 §8.1
        {5, 1, 12, 0x103000, 131072},  // §8.2: swapped columns
        {5, 1, 12, 0x2000, 12288},     // §8.3: short block
        {5, 1, 12, 0x5000, 8192},      // §8.3: with a skip sector
        {6, 2, 12, 0x9000, 40960},     // §8.4: big and small columns
        {4, 2, 9, 0, 1536},            // §8.5: wrapping skip sectors
        {5, 3, 9, 0x1000, 512},        // §8.6
        {6, 3, 9, 0xe00, 9 * 512},     // raidz3 over several rows
        {8, 3, 9, 0x7e00, 41 * 512},   // raidz3, partial row
        {5, 2, 12, 0x3000, 5120},      // psize not a sector multiple
        {3, 1, 9, 0x100200, 7 * 512},  // raidz1 swap on a short block
    };
    int caseNo = 0;
    for (const auto& cs : cases) {
        ++caseNo;
        const uint64_t S = uint64_t(1) << cs.ashift;
        std::vector<std::shared_ptr<platform::Device>> kids;
        std::vector<NvList> kidCfg;
        const uint64_t poolGuid = 0x100, rzGuid = 0x200;
        for (uint32_t i = 0; i < cs.n; ++i) {
            const std::string name = "pooltest-rz-" + std::to_string(i);
            kids.push_back(makeRam(name));
            kidCfg.push_back(fileLeaf(i, 0x300 + i, "ram:" + name));
        }
        NvList tree;
        tree.addString("type", "raidz");
        tree.addUint64("id", 0);
        tree.addUint64("guid", rzGuid);
        tree.addUint64("nparity", cs.p);
        tree.addUint64("ashift", cs.ashift);
        tree.addNvListArray("children", kidCfg);
        for (uint32_t i = 0; i < cs.n; ++i)
            writeLabels(*kids[i], labelConfig("rz", poolGuid, 5, rzGuid, 0x300 + i, 1, tree));

        auto built = vdev::VdevTreeBuilder::build(tree, registryOpener());
        CHECK(built.ok());
        if (!built) continue;
        vdev::Vdev& rz = *built.value();
        CHECK(rz.kind() == vdev::VdevKind::Raidz);
        CHECK_EQ(rz.typeName(), "raidz" + std::to_string(cs.p));
        for (const auto& c : rz.children()) CHECK(c->state().open);

        const auto data = randomBytes(cs.psize, uint32_t(caseNo));
        auto wb = writeRaidzBlock(kids, cs.p, cs.ashift, cs.off, data);
        format::Dva dva;
        dva.offset = cs.off;
        dva.asize = vdev::raidzMapBlock(cs.n, cs.p, cs.ashift, cs.off, cs.psize)->asize();

        // Variant 0 reads the data columns.
        std::vector<uint8_t> buf(cs.psize);
        CHECK(rz.readDva(dva, buf, 0).ok());
        if (buf != data) uzt::fail(__FILE__, __LINE__, "raidz case " + std::to_string(caseNo) + ": variant 0 differs");

        // Damage every set of up to p columns (data and parity) and find a variant that rebuilds it.
        const size_t ncols = wb.columns.size();
        std::vector<std::vector<size_t>> sets;
        for (size_t a = 0; a < ncols; ++a) {
            sets.push_back({a});
            if (cs.p >= 2)
                for (size_t b = a + 1; b < ncols; ++b) {
                    sets.push_back({a, b});
                    if (cs.p >= 3)
                        for (size_t c = b + 1; c < ncols; ++c) sets.push_back({a, b, c});
                }
        }
        for (const auto& set : sets) {
            for (size_t c : set) zeroColumn(kids, wb, c, S);
            if (!sweepFinds(rz, dva, data)) {
                std::string s;
                for (size_t c : set) s += " " + std::to_string(c);
                uzt::fail(__FILE__, __LINE__, "raidz case " + std::to_string(caseNo) + ": columns" + s + " not rebuilt");
            }
            writeRaidzBlock(kids, cs.p, cs.ashift, cs.off, data);
        }

        // A smaller asize than the layout needs is refused (S21 Q3).
        format::Dva tight = dva;
        tight.asize = dva.asize - S;
        CHECK_EQ(rz.readDva(tight, buf, 0).error().code, int(UZFS_ECORRUPT));

        // Missing children: build again with up to p children absent.
        for (uint32_t gone = 1; gone <= cs.p; ++gone) {
            NvList t2 = tree;
            std::vector<NvList> kc = kidCfg;
            for (uint32_t i = 0; i < gone; ++i) kc[(i * 2) % cs.n] = fileLeaf((i * 2) % cs.n, 0x300 + (i * 2) % cs.n, "ram:pooltest-absent");
            t2.addNvListArray("children", kc);
            auto b2 = vdev::VdevTreeBuilder::build(t2, registryOpener());
            CHECK(b2.ok());
            if (!b2) continue;
            int good = -1;
            if (!sweepFinds(*b2.value(), dva, data, &good))
                uzt::fail(__FILE__, __LINE__, "raidz case " + std::to_string(caseNo) + ": missing children not rebuilt");
        }
        for (uint32_t i = 0; i < cs.n; ++i) (void)registry().destroyRamDisk("pooltest-rz-" + std::to_string(i));
    }
}

// ===========================================================================
// Golden pools

TEST(pool_golden_labels_and_config) {
    for (const auto& name : uzt::goldenPools()) {
        const auto& g = uzt::loadGolden(name);
        auto labels = pool::readLabels(g.devices);
        CHECK_EQ(labels.size(), g.devices.size());
        for (const auto& d : labels) {
            CHECK(d.readable);
            if (d.labels.size() != 4) uzt::fail(__FILE__, __LINE__, name + ": " + d.path + ": " + d.error);
        }
        auto pools = pool::findPools(labels);
        CHECK_EQ(pools.size(), size_t(1));
        if (pools.size() != 1) continue;
        const auto& c = pools[0];
        CHECK_EQ(c.name, zdbValue(g.zdbConfig, "name"));
        CHECK_EQ(std::to_string(c.guid), zdbValue(g.zdbConfig, "pool_guid"));
        CHECK_EQ(c.paths.size(), g.devices.size());
        for (const auto& p : c.problems) uzt::fail(__FILE__, __LINE__, name + ": problem: " + p);
        CHECK_EQ(c.config.getUint64("version").value_or(0), std::stoull(zdbValue(g.zdbConfig, "version")));

        // The assembled tree matches zdb's vertex by vertex.
        const auto want = zdbVdevs(g.zdbConfig);
        std::vector<ZdbVdev> got;
        flattenConfig(*c.config.getNvList("vdev_tree"), got);
        CHECK_EQ(got.size(), want.size());
        for (size_t i = 0; i < std::min(got.size(), want.size()); ++i) {
            CHECK_EQ(got[i].type, want[i].type);
            CHECK_EQ(got[i].guid, want[i].guid);
            CHECK_EQ(got[i].nparity, want[i].nparity);
            CHECK_EQ(got[i].ashift, want[i].ashift);
        }
    }
}

TEST(pool_golden_open) {
    for (const auto& name : uzt::goldenPools()) {
        const auto& g = uzt::loadGolden(name);
        auto pr = openGolden(name, g.devices);
        if (!pr) continue;
        auto& r = *pr;
        CHECK_EQ(r.name(), name);
        for (const auto& w : r.warnings()) uzt::fail(__FILE__, __LINE__, name + ": warning: " + w);

        // The chosen uberblock is the newest; the list is sorted newest first.
        const auto& ubs = r.uberblocks();
        CHECK(!ubs.empty());
        CHECK_EQ(r.uberblock().txg, ubs.front().txg);
        for (const auto& u : ubs) CHECK(u.txg <= r.uberblock().txg);
        for (size_t i = 1; i < ubs.size(); ++i) CHECK(pool::compareUberblocks(ubs[i - 1], ubs[i]) > 0);
        CHECK_EQ(r.uberblock().guidSum, pool::vdevGuidSum(r.root()));
        CHECK(r.uberblock().txg >= std::stoull(zdbValue(g.zdbConfig, "txg")));
        CHECK(r.labelConfig().getUint64("pool_guid") == r.guid());

        // The built tree matches zdb too.
        const auto want = zdbVdevs(g.zdbConfig);
        std::vector<ZdbVdev> got;
        flattenTree(r.root(), false, got);
        CHECK_EQ(got.size(), want.size());
        for (size_t i = 0; i < std::min(got.size(), want.size()); ++i) {
            CHECK_EQ(got[i].type, want[i].type);
            CHECK_EQ(got[i].guid, want[i].guid);
            CHECK_EQ(got[i].nparity, want[i].nparity);
            if (want[i].ashift >= 0) CHECK_EQ(got[i].ashift, want[i].ashift);
        }
        if (zdbValue(g.zdbConfig, "version") == "5000") CHECK(!r.featuresForRead().empty());

        // Rewind to the uberblock before the newest.
        if (ubs.size() > 1) {
            auto older = pool::findPools(pool::readLabels(g.devices));
            const uint64_t limit = r.uberblock().txg - 1;
            auto rr = pool::PoolReader::open(older.at(0), {true, limit});
            if (!rr) {
                // Allowed only when every label is newer than the older uberblock
                // (an exported pool rewrites its labels late), S06 §5.5 step 5.
                CHECK_EQ(rr.error().code, int(UZFS_ECORRUPT));
                CHECK(r.labelConfig().getUint64("txg").value_or(0) > limit);
                pool::OpenOptions extreme;
                extreme.maxTxg = limit;
                extreme.extremeRewind = true;
                rr = pool::PoolReader::open(older.at(0), extreme);
            }
            if (!rr) uzt::fail(__FILE__, __LINE__, name + ": rewind: " + rr.error().message);
            else CHECK(rr.value()->uberblock().txg <= limit);
        }
    }
}

TEST(pool_golden_root_block_variants) {
    // Read the MOS root block through every variant of every copy: each
    // variant that produces data must verify against the block checksum.  For
    // raidz this checks the column layout (variant 0) and every reconstruction.
    for (const auto& name : uzt::goldenPools()) {
        const auto& g = uzt::loadGolden(name);
        auto pr = openGolden(name, g.devices);
        if (!pr) continue;
        auto rb = rootBlock(pr->uberblock());
        CHECK(!rb.dvas.empty());
        for (const auto& dva : rb.dvas) {
            if (dva.gang) continue;
            auto s = sweep(pr->root(), dva, rb);
            CHECK(s.ended);
            if (s.verified != s.ok || s.ok == 0)
                uzt::fail(__FILE__, __LINE__, name + ": " + std::to_string(s.verified) + " of " + std::to_string(s.ok) +
                                                  " variants verified");
            CHECK(!s.verifiedVariants.empty() && s.verifiedVariants.front() == 0);
            vdev::Vdev* top = pr->topLevel(dva.vdev);
            CHECK(top != nullptr);
            if (top && top->kind() == vdev::VdevKind::Mirror) CHECK_EQ(s.ok, int(top->children().size()));
            if (top && top->kind() == vdev::VdevKind::Raidz) CHECK(s.ok > int(top->nparity()));
        }
    }
}

TEST(pool_golden_missing_device) {
    // g-mirror with one side absent: still opens; that child's variant fails
    // with EIO and the other verifies.
    {
        const auto& g = uzt::loadGolden("g-mirror");
        std::vector<std::string> specs = {g.devices.at(0)};
        auto pools = pool::findPools(pool::readLabels(specs));
        CHECK_EQ(pools.size(), size_t(1));
        CHECK(!pools.at(0).problems.empty());
        auto pr = pool::PoolReader::open(pools.at(0));
        CHECK(pr.ok());
        if (pr) {
            auto& r = *pr.value();
            CHECK(!r.warnings().empty());
            vdev::Vdev* m = r.topLevel(0);
            CHECK(m && m->kind() == vdev::VdevKind::Mirror && m->children().size() == 2);
            int missing = -1;
            for (size_t i = 0; i < m->children().size(); ++i)
                if (!m->children()[i]->state().open) missing = int(i);
            CHECK(missing >= 0);
            auto rb = rootBlock(r.uberblock());
            for (const auto& dva : rb.dvas) {
                std::vector<uint8_t> buf(rb.psize);
                CHECK_EQ(r.root().readDva(dva, buf, missing).error().code, int(UZFS_EIO));
                CHECK(r.root().readDva(dva, buf, 1 - missing).ok());
                CHECK(checksumOk(rb, buf));
                CHECK_EQ(r.root().readDva(dva, buf, 2).error().code, int(UZFS_ENOENT));
            }
        }
    }
    // raidz pools with nparity devices absent still produce verified data.
    for (const char* name : {"g-raidz1", "g-raidz2", "g-raidz3"}) {
        const auto& g = uzt::loadGolden(name);
        auto full = openGolden(name, g.devices);
        if (!full) continue;
        const uint32_t p = full->topLevel(0)->nparity();
        std::vector<std::string> specs(g.devices.begin() + p, g.devices.end());
        auto pools = pool::findPools(pool::readLabels(specs));
        CHECK_EQ(pools.size(), size_t(1));
        auto pr = pool::PoolReader::open(pools.at(0));
        CHECK(pr.ok());
        if (!pr) continue;
        auto rb = rootBlock(pr.value()->uberblock());
        for (const auto& dva : rb.dvas) {
            auto s = sweep(pr.value()->root(), dva, rb);
            CHECK(s.ended);
            if (s.verified == 0) uzt::fail(__FILE__, __LINE__, std::string(name) + ": degraded read did not verify");
        }
    }
}

// ===========================================================================
// Revision-2 rules (S05 §2.3, §6.3, §6.4; S06 §5.1, §5.3, §5.5; S21 §2.1)

namespace {

NvList raidzTree(std::optional<uint64_t> nparity, size_t children) {
    NvList rz;
    rz.addString("type", "raidz");
    rz.addUint64("id", 0);
    rz.addUint64("guid", 5);
    rz.addUint64("ashift", 9);
    if (nparity) rz.addUint64("nparity", *nparity);
    std::vector<NvList> kids;
    for (size_t i = 0; i < children; ++i) kids.push_back(fileLeaf(i, 100 + i, "ram:pooltest-absent"));
    rz.addNvListArray("children", kids);
    return rz;
}

vdev::VdevTreeBuilder::Options atVersion(uint64_t v) {
    vdev::VdevTreeBuilder::Options o;
    o.poolVersion = v;
    return o;
}

} // namespace

TEST(pool_rev2_raidz_nparity_rules) {
    const auto open = registryOpener();
    // Absent nparity: invalid from version 3 on, also when the version is unknown.
    CHECK_EQ(vdev::VdevTreeBuilder::build(raidzTree(std::nullopt, 3), open).error().code, int(UZFS_ECORRUPT));
    CHECK_EQ(vdev::VdevTreeBuilder::build(raidzTree(std::nullopt, 3), open, atVersion(5000)).error().code,
             int(UZFS_ECORRUPT));
    auto old = vdev::VdevTreeBuilder::build(raidzTree(std::nullopt, 3), open, atVersion(2));
    CHECK(old.ok() && old.value()->nparity() == 1);
    CHECK_EQ(vdev::VdevTreeBuilder::build(raidzTree(0, 3), open).error().code, int(UZFS_ECORRUPT));
    CHECK_EQ(vdev::VdevTreeBuilder::build(raidzTree(2, 3), open, atVersion(2)).error().code, int(UZFS_ECORRUPT));
    CHECK_EQ(vdev::VdevTreeBuilder::build(raidzTree(3, 4), open, atVersion(16)).error().code, int(UZFS_ECORRUPT));
    CHECK(vdev::VdevTreeBuilder::build(raidzTree(3, 4), open, atVersion(17)).ok());
    // Fewer than nparity + 1 children: built, but the vdev is unavailable.
    auto few = vdev::VdevTreeBuilder::build(raidzTree(2, 2), open);
    CHECK(few.ok());
    if (few) {
        std::vector<uint8_t> buf(512);
        format::Dva dva;
        CHECK_EQ(few.value()->readDva(dva, buf, 0).error().code, int(UZFS_EIO));
        CHECK_EQ(few.value()->readDva(dva, buf, 1).error().code, int(UZFS_ENOENT));
    }
}

TEST(pool_rev2_flagged_leaves) {
    auto dev = makeRam("pooltest-flag-0");
    NvList tree = fileLeaf(0, 0xf1, "ram:pooltest-flag-0");
    tree.addUint64("ashift", 9);
    writeLabels(*dev, labelConfig("f", 0x1, 3, 0xf1, 0xf1, 1, tree));
    struct Case {
        const char* flag;
        const char* aux;
        bool opened;
    };
    for (const Case& c : {Case{"offline", nullptr, false}, Case{"faulted", "external", false},
                          Case{"faulted", "err_exceeded", true}, Case{"faulted", nullptr, true},
                          Case{"degraded", "external", true}, Case{"removed", nullptr, true},
                          Case{"not_present", nullptr, true}}) {
        NvList t = tree;
        t.addUint64(c.flag, 1);
        if (c.aux) t.addString("aux_state", c.aux);
        auto v = vdev::VdevTreeBuilder::build(t, registryOpener());
        CHECK(v.ok());
        if (v && v.value()->state().open != c.opened)
            uzt::fail(__FILE__, __LINE__, std::string(c.flag) + (c.aux ? std::string("/") + c.aux : "") + ": wrong open state");
    }
    (void)registry().destroyRamDisk("pooltest-flag-0");
}

TEST(pool_rev2_leaf_size_and_dva_bound) {
    auto dev = makeRam("pooltest-sz-0");   // 72 MiB: allocatable 72 MiB − 4.5 MiB
    const uint64_t allocatable = (72ULL << 20) - 4718592;
    auto leafTop = [&](uint64_t asize, uint64_t shift) {
        NvList t = fileLeaf(0, 0x51, "ram:pooltest-sz-0");
        t.addUint64("ashift", 12);
        t.addUint64("asize", asize);
        t.addUint64("metaslab_shift", shift);
        return t;
    };
    writeLabels(*dev, labelConfig("s", 0x1, 3, 0x51, 0x51, 1, leafTop(allocatable, 24)));
    // Requirement M = ⌊asize / 2^s⌋ · 2^s (S05 §2.3): a too-large tail is fine.
    auto ok = vdev::VdevTreeBuilder::build(leafTop(allocatable + (1 << 20), 24), registryOpener());
    CHECK(ok.ok() && ok.value()->state().open);
    auto small = vdev::VdevTreeBuilder::build(leafTop(80ULL << 20, 24), registryOpener());
    CHECK(small.ok() && !small.value()->state().open);
    // The same requirement through a mirror; raidz children need ⌈M / n⌉.
    {
        NvList m;
        m.addString("type", "mirror");
        m.addUint64("id", 0);
        m.addUint64("guid", 0x52);
        m.addUint64("ashift", 12);
        m.addUint64("asize", 80ULL << 20);
        m.addUint64("metaslab_shift", 24);
        m.addNvListArray("children", {fileLeaf(0, 0x51, "ram:pooltest-sz-0")});
        auto mv = vdev::VdevTreeBuilder::build(m, registryOpener());
        CHECK(mv.ok() && !mv.value()->children()[0]->state().open);
        NvList rz = m;
        rz.addString("type", "raidz");
        rz.addUint64("nparity", 1);
        rz.addNvListArray("children", {fileLeaf(0, 0x51, "ram:pooltest-sz-0"), fileLeaf(1, 0x53, "ram:pooltest-absent")});
        auto rv = vdev::VdevTreeBuilder::build(rz, registryOpener());   // needs 40 MiB per child
        CHECK(rv.ok() && rv.value()->children()[0]->state().open);
    }

    // DVA bound (S05 §2.3 rule 1): offset + extent ≤ top-level asize.
    NvList root;
    root.addString("type", "root");
    root.addUint64("id", 0);
    root.addUint64("guid", 0x1);
    root.addNvListArray("children", {leafTop(8ULL << 20, 24)});
    auto r = vdev::VdevTreeBuilder::build(root, registryOpener());
    CHECK(r.ok());
    if (r) {
        std::vector<uint8_t> buf(4096);
        format::Dva dva;
        dva.offset = (8ULL << 20) - 4096;
        dva.asize = 4096;
        CHECK(r.value()->readDva(dva, buf, 0).ok());
        dva.asize = 8192;
        CHECK_EQ(r.value()->readDva(dva, buf, 0).error().code, int(UZFS_ECORRUPT));
        CHECK_EQ(r.value()->readDva(dva, buf, 1).error().code, int(UZFS_ENOENT));
        CHECK_EQ(r.value()->writeDva(dva, buf).error().code, int(UZFS_ECORRUPT));
        dva.offset = 8ULL << 20;
        dva.asize = 0;
        dva.gang = true;   // a gang DVA is checked with the 512-byte header allocation
        CHECK_EQ(r.value()->readDva(dva, std::span<uint8_t>(buf.data(), 512), 0).error().code, int(UZFS_ECORRUPT));
    }
    (void)registry().destroyRamDisk("pooltest-sz-0");
}

TEST(pool_rev2_label_features_and_guid_sum) {
    NvList cfg;
    NvList features;
    features.addBoolean("com.delphix:hole_birth");
    cfg.addNvList("features_for_read", features);
    CHECK(pool::checkLabelFeatures(cfg, 5000).ok());
    CHECK(pool::checkLabelFeatures(cfg, 28).ok());
    CHECK_EQ(pool::checkLabelFeatures(cfg, 29).error().code, int(UZFS_ENOTSUP));
    CHECK_EQ(pool::checkLabelFeatures(NvList(), 5000).error().code, int(UZFS_ECORRUPT));
    features.addBoolean("com.delphix:device_removal");   // known, not readable
    cfg.addNvList("features_for_read", features);
    CHECK_EQ(pool::checkLabelFeatures(cfg, 5000).error().code, int(UZFS_EFEATURE));
    NvList unknown;
    unknown.addBoolean("com.example:not_a_feature");
    cfg.addNvList("features_for_read", unknown);
    CHECK_EQ(pool::checkLabelFeatures(cfg, 5000).error().code, int(UZFS_EFEATURE));

    // A pool whose label needs an unknown feature is refused before any block is read.
    auto dev = makeRam("pooltest-feat-0");
    NvList tree = fileLeaf(0, 0x61, "/x");
    tree.addUint64("ashift", 9);
    NvList lc = labelConfig("feat", 0x60, 4, 0x61, 0x61, 1, tree);
    lc.addNvList("features_for_read", unknown);
    writeLabels(*dev, lc);
    writeUberblock(*dev, 0, 5, 9, {5, 0x60 + 0x61, 1});
    auto pools = pool::findPools(pool::readLabels({"ram:pooltest-feat-0"}));
    CHECK_EQ(pools.size(), size_t(1));
    CHECK_EQ(pool::PoolReader::open(pools.at(0)).error().code, int(UZFS_EFEATURE));
    (void)registry().destroyRamDisk("pooltest-feat-0");

    // S06 §5.1 vector through the import-layer check (§5.6).
    NvList m;
    m.addString("type", "mirror");
    m.addUint64("guid", 0x8000000000000002ULL);
    m.addNvListArray("children", {fileLeaf(0, 0x1111111111111111ULL, "x"), fileLeaf(1, 0x2222222222222222ULL, "y")});
    NvList root;
    root.addString("type", "root");
    root.addUint64("guid", 0xF000000000000001ULL);
    root.addNvListArray("children", {m});
    pool::Uberblock ub;
    ub.guidSum = 0xa333333333333336ULL;
    CHECK(pool::checkGuidSum(root, ub).ok());
    ub.guidSum += 1;
    CHECK_EQ(pool::checkGuidSum(root, ub).error().code, int(UZFS_ECORRUPT));
}

TEST(pool_rev2_rings_and_extreme_rewind) {
    const uint64_t poolGuid = 0x70, leafGuid = 0x71;
    auto dev = makeRam("pooltest-ring-0");
    NvList tree = fileLeaf(0, leafGuid, "/x");
    tree.addUint64("ashift", 12);
    writeLabels(*dev, labelConfig("ring", poolGuid, 4, leafGuid, leafGuid, 1, tree));
    writeUberblock(*dev, 1, 5, 12, {5, poolGuid + leafGuid, 1});
    writeUberblock(*dev, 2, 7, 12, {7, poolGuid + leafGuid, 1});
    // Label 2's nvlist area is destroyed: its ring is still read (S06 §5.3),
    // with the slot size of the configuration in use.
    std::vector<uint8_t> junk(vdev::kLabelNvSize, 0xee);
    CHECK(dev->write(vdev::labelOffset(2, vdev::alignedDeviceSize(dev->info().size)) + vdev::kLabelNvOffset, junk).ok());
    auto pools = pool::findPools(pool::readLabels({"ram:pooltest-ring-0"}));
    CHECK_EQ(pools.size(), size_t(1));
    auto pr = pool::PoolReader::open(pools.at(0));
    CHECK(pr.ok() && pr.value()->uberblock().txg == 7 && pr.value()->uberblock().label == 2);

    // Labels newer than every uberblock: only an extreme rewind (explicit
    // bound) may fall back to them (S06 §5.5 step 5).
    writeLabels(*dev, labelConfig("ring", poolGuid, 30, leafGuid, leafGuid, 1, tree));
    pools = pool::findPools(pool::readLabels({"ram:pooltest-ring-0"}));
    CHECK_EQ(pool::PoolReader::open(pools.at(0)).error().code, int(UZFS_ECORRUPT));
    auto rewound = pool::PoolReader::open(pools.at(0), {true, 6});
    CHECK(rewound.ok() && rewound.value()->uberblock().txg == 5 && rewound.value()->nextTxg() == 8);
    (void)registry().destroyRamDisk("pooltest-ring-0");
}

TEST(pool_rev2_raidz_replacing_child_sources) {
    // raidz1 of three children; child 1 is a replacing vertex (S21 §2.1).
    // P lands on child 0 (offset 0), which is then absent; the replacing
    // vertex's first child holds a stale column: only its second child
    // supplies the block.
    std::vector<std::string> names = {"pooltest-rp-0", "pooltest-rp-1a", "pooltest-rp-1b", "pooltest-rp-2"};
    for (const auto& n : names) makeRam(n);
    auto leaf = [](uint64_t id, uint64_t guid, const std::string& name) { return fileLeaf(id, guid, "ram:" + name); };
    NvList rep;
    rep.addString("type", "replacing");
    rep.addUint64("id", 1);
    rep.addUint64("guid", 0x81);
    rep.addNvListArray("children", {leaf(0, 0x82, names[1]), leaf(1, 0x83, names[2])});
    NvList rz;
    rz.addString("type", "raidz");
    rz.addUint64("id", 0);
    rz.addUint64("guid", 0x80);
    rz.addUint64("nparity", 1);
    rz.addUint64("ashift", 9);
    rz.addNvListArray("children", {leaf(0, 0x84, names[0]), rep, leaf(2, 0x85, names[3])});
    const uint64_t guids[] = {0x84, 0x82, 0x83, 0x85};
    for (size_t i = 0; i < names.size(); ++i)
        writeLabels(*registry().findRamDisk(names[i]), labelConfig("rp", 0x1, 4, 0x80, guids[i], 1, rz));

    auto full = vdev::VdevTreeBuilder::build(rz, registryOpener());
    CHECK(full.ok());
    if (!full) return;
    const auto data = randomBytes(1024, 77);
    format::Dva dva;
    dva.asize = full.value()->allocatedSize(1024);
    CHECK(full.value()->writeDva(dva, data).ok());
    // Stale column on the replacing vertex's first child.
    std::vector<uint8_t> stale(512, 0x5a);
    CHECK(registry().findRamDisk(names[1])->write(vdev::kDataAreaStart, stale).ok());

    NvList degraded = rz;
    degraded.addNvListArray("children", {leaf(0, 0x84, "pooltest-absent"), rep, leaf(2, 0x85, names[3])});
    auto d = vdev::VdevTreeBuilder::build(degraded, registryOpener());
    CHECK(d.ok());
    if (d) {
        int good = -1;
        CHECK(sweepFinds(*d.value(), dva, data, &good));
        CHECK(good > 0);
    }
    full = Result<std::unique_ptr<vdev::Vdev>>(makeError(UZFS_EINVAL, "released"));
    d = Result<std::unique_ptr<vdev::Vdev>>(makeError(UZFS_EINVAL, "released"));
    for (const auto& n : names) (void)registry().destroyRamDisk(n);
}
