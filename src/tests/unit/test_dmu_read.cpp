// test_dmu_read.cpp — milestone M1 read path; see doc/design/m1-read.md.
//
// Block pointers, dnodes, the verified block reader and object sets.  The
// synthetic structures are encoded here, independently of the decoders, from
// the tables and worked examples of S07, S09 and S10.  The golden-pool test at
// the end is the M1 acceptance check for this layer: every MOS block verifies.

#include "golden.h"
#include "test.h"

#include "codec/checksum.h"
#include "codec/compress.h"
#include "dmu/block_reader.h"
#include "dmu/objset.h"
#include "format/blkptr.h"
#include "format/objtype.h"
#include "pool/pool_reader.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <vector>

using namespace userzfs;
using codec::ByteOrder;
using codec::store16;
using codec::store64;
using format::BlockPointer;

namespace {

using Words = std::array<uint64_t, 16>;
constexpr ByteOrder LE = ByteOrder::Little;
constexpr ByteOrder BE = ByteOrder::Big;

// --- encoders written from S07 §2 -------------------------------------------

uint64_t dvaWord0(uint64_t vdev, uint64_t asizeBytes) { return (asizeBytes / 512) | (vdev << 32); }
uint64_t dvaWord1(uint64_t offsetBytes, bool gang = false) { return (offsetBytes / 512) | (gang ? 1ULL << 63 : 0); }

struct Props {
    uint64_t lsize = 512, psize = 512;
    uint8_t compression = 2, checksum = 7, type = 19, level = 0;
    ByteOrder order = LE;
    bool crypt = false, dedup = false;
};

uint64_t propWord(const Props& p) {
    return (p.lsize / 512 - 1) | ((p.psize / 512 - 1) << 16) | (uint64_t(p.compression) << 32) |
           (uint64_t(p.checksum) << 40) | (uint64_t(p.type) << 48) | (uint64_t(p.level) << 56) |
           (uint64_t(p.crypt) << 61) | (uint64_t(p.dedup) << 62) | (uint64_t(p.order == LE) << 63);
}

void storeWords(const Words& w, uint8_t* dst, ByteOrder container) {
    for (int i = 0; i < 16; ++i) store64(dst + 8 * i, w[i], container);
}

Result<BlockPointer> decode(const Words& w, ByteOrder container) {
    std::array<uint8_t, 128> raw{};
    storeWords(w, raw.data(), container);
    return format::decodeBlockPointer(std::span<const uint8_t, 128>(raw), container);
}

BlockPointer decodeOk(const Words& w, ByteOrder container) {
    auto r = decode(w, container);
    if (!r) uzt::fail(__FILE__, __LINE__, "decode: " + r.error().message);
    return *r;
}

std::string str(const std::vector<uint8_t>& v) { return std::string(v.begin(), v.end()); }

// S07 §4.11 example 3: "hello\n" in a 512-byte block, lz4, embedded.
// Word 1 is packed from the example's byte stream (bytes 8–15 =
// 6C 6F 0A 00 01 00 FF E2) = 0xE2FF0001000A6F6C, as corrected in S07 rev. 2
// (Q8).
Words helloEmbedded() {
    Words w{};
    w[0] = 0x6C65687F12000000ULL;
    w[1] = 0xE2FF0001000A6F6CULL;
    w[2] = 0x0000000000000050ULL;
    w[6] = 0x8013008F2A0001FFULL;
    w[10] = 100;
    return w;
}

std::vector<uint8_t> helloBlock() {
    std::vector<uint8_t> b(512, 0);
    std::memcpy(b.data(), "hello\n", 6);
    return b;
}

// --- an in-memory DVA source --------------------------------------------------

struct MemSource : dmu::DvaSource {
    struct Vd {
        uint32_t ashift = 9;
        uint64_t asize = uint64_t(1) << 40;
        bool hole = false;
        uint32_t nparity = 0;   // raidz parity (S07 §4.10 gang rule for check 9)
        // offset -> the bytes each variant produces; an empty vector means EIO.
        std::map<uint64_t, std::vector<std::vector<uint8_t>>> data;
    };
    std::map<uint32_t, Vd> vdevs;
    std::vector<size_t> readSizes;
    uint64_t next = 0;

    MemSource() { vdevs[0]; }

    dmu::TopLevelInfo topLevel(uint32_t v) override {
        dmu::TopLevelInfo t;
        auto it = vdevs.find(v);
        if (it == vdevs.end()) return t;
        t.exists = true;
        t.hole = it->second.hole;
        t.sizeKnown = true;
        t.ashift = it->second.ashift;
        t.asize = it->second.asize;
        t.nparity = it->second.nparity;
        return t;
    }

    Result<void> readDva(const format::Dva& dva, std::span<uint8_t> out, int variant) override {
        readSizes.push_back(out.size());
        auto& vd = vdevs.at(dva.vdev);
        auto it = vd.data.find(dva.offset);
        if (it == vd.data.end()) {   // never written: zeros, one way only
            if (variant > 0) return makeError(UZFS_ENOENT, "no more variants");
            std::fill(out.begin(), out.end(), 0);
            return {};
        }
        if (size_t(variant) >= it->second.size()) return makeError(UZFS_ENOENT, "no more variants");
        const auto& v = it->second[size_t(variant)];
        if (v.empty()) return makeError(UZFS_EIO, "device missing");
        std::fill(out.begin(), out.end(), 0);
        std::memcpy(out.data(), v.data(), std::min(out.size(), v.size()));
        return {};
    }

    // Stores `bytes` (one variant) at a fresh offset of vdev 0.
    uint64_t place(std::vector<uint8_t> bytes) {
        uint64_t off = next;
        next += (bytes.size() + 4095) / 4096 * 4096;
        vdevs[0].data[off] = {std::move(bytes)};
        return off;
    }
};

codec::Cksum fletcher4(const std::vector<uint8_t>& d, ByteOrder o) {
    auto r = codec::computeChecksum(codec::ChecksumAlgo::Fletcher4, d, o);
    if (!r) uzt::fail(__FILE__, __LINE__, r.error().message);
    return *r;
}

// Writes one block (optionally lz4-compressed) and returns its block pointer words.
Words writeBlock(MemSource& m, const std::vector<uint8_t>& logical, uint8_t type, uint8_t level, ByteOrder order,
                 bool lz4 = false, uint64_t fill = 1) {
    std::vector<uint8_t> phys = logical;
    uint8_t comp = 2;
    if (lz4) {
        std::vector<uint8_t> dst(logical.size());
        auto n = codec::compress(15, logical, dst);
        if (n && *n > 0 && (*n + 511) / 512 * 512 < logical.size()) {
            dst.resize((*n + 511) / 512 * 512, 0);
            phys = std::move(dst);
            comp = 15;
        }
    }
    Props p;
    p.lsize = logical.size();
    p.psize = phys.size();
    p.compression = comp;
    p.type = type;
    p.level = level;
    p.order = order;
    auto ck = fletcher4(phys, order);
    Words w{};
    uint64_t off = m.place(phys);
    w[0] = dvaWord0(0, (phys.size() + 511) / 512 * 512);
    w[1] = dvaWord1(off);
    w[6] = propWord(p);
    w[10] = 7;
    w[11] = fill;
    for (int i = 0; i < 4; ++i) w[12 + i] = ck.w[i];
    return w;
}

// Builds a block tree (S10 §4.3) bottom-up from level-0 blocks.  Every block
// of the tree uses `order`; returns the dnode's nblkptr block pointers.
std::vector<Words> buildTree(MemSource& m, uint8_t type, unsigned shift, unsigned levels, unsigned nblkptr,
                             const std::map<uint64_t, std::vector<uint8_t>>& leaves, ByteOrder order, bool lz4 = false) {
    const unsigned e = shift - 7;
    std::map<uint64_t, Words> current;
    for (const auto& [id, data] : leaves) current[id] = writeBlock(m, data, type, 0, order, lz4);
    for (unsigned l = 1; l < levels; ++l) {
        std::map<uint64_t, std::vector<uint8_t>> parents;
        for (const auto& [id, w] : current) {
            auto& blk = parents[id >> e];
            if (blk.empty()) blk.assign(size_t(1) << shift, 0);
            storeWords(w, blk.data() + (id & ((1ULL << e) - 1)) * 128, order);
        }
        current.clear();
        for (const auto& [id, data] : parents) current[id] = writeBlock(m, data, type, uint8_t(l), order, true);
    }
    std::vector<Words> top(nblkptr, Words{});
    for (const auto& [id, w] : current) {
        if (id >= nblkptr) uzt::fail(__FILE__, __LINE__, "tree too small for its leaves");
        top[id] = w;
    }
    return top;
}

// A dnode from S10 §2 fields.
struct DnodeSpec {
    uint8_t type = 0, shift = 17, levels = 1, bonusType = 0, checksum = 0, compression = 0, flags = 0, extra = 0;
    uint16_t blockSectors = 1;
    uint64_t maxBlockId = 0, used = 0;
    std::vector<Words> bps{Words{}};
    std::vector<uint8_t> bonus;
    bool spill = false;
    Words spillBp{};
};

void writeDnode(uint8_t* dst, const DnodeSpec& d, ByteOrder o) {
    const size_t size = 512 * (1 + d.extra);
    std::memset(dst, 0, size);
    dst[0] = d.type;
    dst[1] = d.shift;
    dst[2] = d.levels;
    dst[3] = uint8_t(d.bps.size());
    dst[4] = d.bonusType;
    dst[5] = d.checksum;
    dst[6] = d.compression;
    dst[7] = uint8_t(d.flags | (d.spill ? 4 : 0));
    store16(dst + 8, d.blockSectors, o);
    store16(dst + 10, uint16_t(d.bonus.size()), o);
    dst[12] = d.extra;
    store64(dst + 16, d.maxBlockId, o);
    store64(dst + 24, d.used, o);
    for (size_t i = 0; i < d.bps.size(); ++i) storeWords(d.bps[i], dst + 64 + 128 * i, o);
    if (!d.bonus.empty()) std::memcpy(dst + 64 + 128 * d.bps.size(), d.bonus.data(), d.bonus.size());
    if (d.spill) storeWords(d.spillBp, dst + size - 128, o);
}

std::vector<uint8_t> pattern(size_t n, uint32_t seed) {
    std::vector<uint8_t> v(n);
    for (size_t i = 0; i < n; ++i) v[i] = uint8_t((i * 7 + seed * 13 + (i >> 9)) & 0xff);
    return v;
}

template <class T>
T ok(Result<T> r, int line) {
    if (!r) uzt::fail(__FILE__, line, r.error().message);
    return std::move(*r);
}
inline void ok(Result<void> r, int line) {
    if (!r) uzt::fail(__FILE__, line, r.error().message);
}
#define OK(expr) ok((expr), __LINE__)

} // namespace

// =============================================================================
// Block pointers (S07)
// =============================================================================

TEST(dmu_blkptr_normal_spec_examples) {
    // S07 §4.11 examples 1 and 2: property word and DVA.
    Words w{};
    w[0] = 0x0000000000000008ULL;
    w[1] = 0x0000000000000150ULL;
    w[6] = 0x8013070F000700FFULL;
    w[10] = 100;
    w[11] = 1;
    w[12] = 0x11;
    w[13] = 0x22;
    w[14] = 0x33;
    w[15] = 0x44;
    for (ByteOrder container : {LE, BE}) {
        BlockPointer bp = decodeOk(w, container);
        CHECK_EQ(bp.lsize, uint64_t(131072));
        CHECK_EQ(bp.psize, uint64_t(4096));
        CHECK_EQ(int(bp.compression), 15);
        CHECK_EQ(int(bp.checksum), 7);
        CHECK_EQ(int(bp.type), 19);
        CHECK_EQ(int(bp.level), 0);
        CHECK(bp.contentOrder == LE);
        CHECK(!bp.embedded && !bp.encrypted && !bp.dedup && !bp.isHole() && !bp.isGang());
        CHECK_EQ(bp.dva[0].vdev, uint32_t(0));
        CHECK_EQ(bp.dva[0].offset, uint64_t(0x2A000));
        CHECK_EQ(bp.dva[0].asize, uint64_t(4096));
        CHECK_EQ(bp.copies(), 1);
        CHECK_EQ(bp.logicalBirth, uint64_t(100));
        CHECK_EQ(bp.effectivePhysicalBirth(), uint64_t(100));
        CHECK_EQ(bp.cksum.w[3], uint64_t(0x44));
        CHECK_EQ(bp.describe(),
                 std::string("DVA[0]=<0:2a000:1000> [L0 ZFS plain file] fletcher4 lz4 unencrypted LE contiguous unique "
                             "single size=20000L/1000P birth=100L/100P fill=1 cksum=11:22:33:44"));
    }
    // The container order matters for the words, not the B bit: stored in a
    // little-endian container, word 6 is FF 00 07 00 0F 07 13 80 at offset 48.
    std::array<uint8_t, 128> raw{};
    storeWords(w, raw.data(), LE);
    const uint8_t expect[8] = {0xFF, 0x00, 0x07, 0x00, 0x0F, 0x07, 0x13, 0x80};
    CHECK(std::memcmp(raw.data() + 48, expect, 8) == 0);
}

TEST(dmu_blkptr_gang_dedup_copies_rewrite) {
    Props p;
    p.dedup = true;
    p.order = BE;
    Words w{};
    w[0] = dvaWord0(0, 4096);
    w[1] = 0x8000000000000150ULL;   // S07 example 2, gang form
    w[2] = dvaWord0(1, 4096);
    w[3] = dvaWord1(0x10000, true);
    w[6] = propWord(p);
    w[7] = 1ULL << 63;
    w[9] = 90;
    w[10] = 100;
    BlockPointer bp = decodeOk(w, BE);
    CHECK(bp.isGang());
    CHECK(bp.dva[0].gang && bp.dva[1].gang);
    CHECK_EQ(bp.dva[0].offset, uint64_t(0x2A000));
    CHECK_EQ(bp.dva[1].vdev, uint32_t(1));
    CHECK_EQ(bp.copies(), 2);
    CHECK_EQ(bp.totalAsize(), uint64_t(8192));
    CHECK(bp.dedup && bp.rewrite);
    CHECK(bp.contentOrder == BE);
    CHECK_EQ(bp.effectivePhysicalBirth(), uint64_t(90));
    const std::string d = bp.describe();
    CHECK(d.find("BE gang dedup double") != std::string::npos);
    CHECK(d.find("birth=100L/90P") != std::string::npos);
}

TEST(dmu_blkptr_holes) {
    // All-zero hole.
    BlockPointer z = decodeOk(Words{}, LE);
    CHECK(z.isHole());
    CHECK_EQ(z.copies(), 0);
    CHECK_EQ(z.lsize, uint64_t(512));   // S07 §4.6: decodes as 512 when the field is 0
    // S07 §4.11 example 4: hole with birth.
    Words w{};
    w[6] = 0x00130000000000FFULL;
    w[10] = 0x5A1;
    for (ByteOrder c : {LE, BE}) {
        BlockPointer bp = decodeOk(w, c);
        CHECK(bp.isHole() && !bp.isGang());
        CHECK_EQ(bp.lsize, uint64_t(131072));
        CHECK_EQ(bp.logicalBirth, uint64_t(1441));
        CHECK_EQ(bp.describe(), std::string("HOLE [L0 ZFS plain file] size=20000L birth=1441L"));
    }
}

TEST(dmu_blkptr_embedded_spec_example) {
    for (ByteOrder c : {LE, BE}) {
        BlockPointer bp = decodeOk(helloEmbedded(), c);
        CHECK(bp.embedded && !bp.isHole());
        CHECK_EQ(int(bp.embeddedType), 0);
        CHECK_EQ(bp.lsize, uint64_t(512));
        CHECK_EQ(bp.psize, uint64_t(22));
        CHECK_EQ(int(bp.compression), 15);
        CHECK_EQ(bp.copies(), 0);
        CHECK_EQ(bp.describe(), std::string("EMBEDDED [L0 ZFS plain file] et=0 lz4 size=200L/16P birth=100L"));
        auto payload = OK(format::embeddedPayload(bp));   // also answers S07 Q3 for our lz4 decoder
        CHECK(payload == helloBlock());
    }
    // Uncompressed payload (compression off, psize = lsize = 6).
    Words w{};
    w[0] = 0x00000A6F6C6C6568ULL;   // "hello\n": first byte in the low bits
    w[6] = (uint64_t(5)) | (uint64_t(5) << 25) | (uint64_t(2) << 32) | (1ULL << 39) | (uint64_t(19) << 48) | (1ULL << 63);
    auto payload = OK(format::embeddedPayload(decodeOk(w, BE)));
    CHECK_EQ(str(payload), std::string("hello\n"));
    // Redacted: no payload, reading is an error.
    Words r{};
    r[6] = (uint64_t(511)) | (1ULL << 39) | (uint64_t(2) << 40) | (uint64_t(19) << 48);
    auto rb = decodeOk(r, LE);
    CHECK(!format::embeddedPayload(rb).ok());
}

TEST(dmu_blkptr_crypt_variants) {
    // S07 §4.11 example 6.
    Props p;
    p.crypt = true;
    p.type = 19;   // ZFS plain file: an encrypted type
    Words w{};
    w[0] = dvaWord0(0, 512);
    w[1] = dvaWord1(0x1000);
    w[4] = 0x0807060504030201ULL;
    w[5] = 0x1112131415161718ULL;
    w[6] = propWord(p);
    w[11] = 0xDDCCBBAA00000001ULL;
    w[14] = 0x0102030405060708ULL;
    BlockPointer bp = decodeOk(w, LE);
    CHECK(bp.crypt == format::CryptVariant::Encrypted);
    CHECK(bp.encrypted);
    CHECK_EQ(bp.dvaSlots(), 2);
    CHECK(bp.dva[2].empty());   // words 4–5 are salt and IV, not a DVA
    CHECK_EQ(bp.fill, uint64_t(1));
    const uint8_t salt[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    CHECK(std::memcmp(bp.salt.data(), salt, 8) == 0);
    const uint8_t iv2[4] = {0xAA, 0xBB, 0xCC, 0xDD};
    CHECK(std::memcmp(bp.iv.data() + 8, iv2, 4) == 0);
    CHECK_EQ(int(bp.iv[0]), 0x18);
    CHECK_EQ(int(bp.mac[0]), 0x08);
    CHECK(bp.describe().find("salt=0102030405060708") != std::string::npos);

    p.type = 1;   // object directory: not an encrypted type -> authenticated
    w[6] = propWord(p);
    CHECK(decodeOk(w, LE).crypt == format::CryptVariant::Authenticated);
    p.level = 1;
    w[6] = propWord(p);
    CHECK(decodeOk(w, LE).crypt == format::CryptVariant::IndirectMac);
}

TEST(dmu_blkptr_validity_checks) {
    auto base = [] {
        Words w{};
        w[0] = dvaWord0(0, 512);
        w[1] = dvaWord1(0);
        return w;
    };
    auto rejects = [&](Props p) {
        Words w = base();
        w[6] = propWord(p);
        auto r = decode(w, LE);
        return !r.ok() && r.error().code == UZFS_ECORRUPT;
    };
    Props p;
    CHECK(!rejects(p));
    p.type = 60;   // 54 … 127 invalid
    CHECK(rejects(p));
    p.type = 0x9A;   // new style, class 26
    CHECK(rejects(p));
    p.type = 0xC4;
    CHECK(!rejects(p));
    p = Props{};
    p.compression = 17;
    CHECK(rejects(p));
    p = Props{};
    p.checksum = 15;
    CHECK(rejects(p));
    p = Props{};
    p.lsize = 32ULL << 20;   // representable, above 16 MiB
    CHECK(rejects(p));
    p = Props{};
    p.psize = 32ULL << 20;
    CHECK(rejects(p));
    // DVA[0] with asize 0 but a non-zero offset: not a hole, not valid.
    Words w{};
    w[1] = dvaWord1(0x2000);
    w[6] = propWord(Props{});
    CHECK(!decode(w, LE).ok());
    // Embedded: etype 3 and a 113-byte payload are invalid.
    Words e = helloEmbedded();
    e[6] |= uint64_t(3) << 40;
    CHECK(!decode(e, LE).ok());
    e = helloEmbedded();
    e[6] = (e[6] & ~(uint64_t(0x7F) << 25)) | (uint64_t(112) << 25);
    CHECK(!decode(e, LE).ok());
}

TEST(dmu_objtype_table) {
    auto t = format::objectTypeInfo(0xC4);   // S10 §4.9 example 4
    CHECK(t.valid && t.metadata && !t.encrypted);
    CHECK(t.byteswap == format::ByteswapClass::Zap);
    CHECK_EQ(std::string(t.name), std::string("zap"));
    CHECK(!format::objectTypeInfo(0x9A).valid);
    CHECK(!format::objectTypeInfo(54).valid);
    CHECK(format::objectTypeInfo(53).valid);
    CHECK(format::objectTypeInfo(10).byteswap == format::ByteswapClass::Dnode);
    CHECK(format::objectTypeInfo(19).encrypted && !format::objectTypeInfo(19).metadata);
    CHECK_EQ(format::objectTypeName(16), std::string("DSL dataset"));
}

// =============================================================================
// Dnodes (S10)
// =============================================================================

TEST(dmu_dnode_core_spec_example) {
    // S10 §4.9 example 1.
    Props p;
    p.lsize = p.psize = 131072;
    p.level = 1;
    Words bp0{};
    bp0[0] = dvaWord0(0, 131072);
    bp0[1] = dvaWord1(0x40000);
    bp0[6] = propWord(p);
    DnodeSpec d;
    d.type = 19;
    d.shift = 17;
    d.levels = 2;
    d.bonusType = 44;
    d.flags = 0x0B;
    d.blockSectors = 256;
    d.maxBlockId = 9;
    d.used = 0x151000;
    d.bps = {bp0};
    d.bonus = pattern(168, 3);
    for (ByteOrder o : {LE, BE}) {
        std::vector<uint8_t> raw(512);
        writeDnode(raw.data(), d, o);
        if (o == LE) {
            const uint8_t head[32] = {0x13, 0x11, 0x02, 0x01, 0x2C, 0x00, 0x00, 0x0B, 0x00, 0x01, 0xA8,
                                      0x00, 0x00, 0x00, 0x00, 0x00, 0x09, 0x00, 0x00, 0x00, 0x00, 0x00,
                                      0x00, 0x00, 0x00, 0x10, 0x15, 0x00, 0x00, 0x00, 0x00, 0x00};
            CHECK(std::memcmp(raw.data(), head, 32) == 0);   // our encoder matches the spec bytes
        }
        auto info = OK(dmu::decodeDnode(raw, o, 77));
        CHECK_EQ(info.object, uint64_t(77));
        CHECK_EQ(int(info.type), 19);
        CHECK_EQ(int(info.indirectShift), 17);
        CHECK_EQ(int(info.levels), 2);
        CHECK_EQ(int(info.nblkptr), 1);
        CHECK_EQ(int(info.bonusType), 44);
        CHECK_EQ(int(info.flags), 0x0B);
        CHECK_EQ(info.dataBlockSize, uint32_t(131072));
        CHECK_EQ(int(info.bonusLength), 168);
        CHECK_EQ(int(info.extraSlots), 0);
        CHECK_EQ(info.maxBlockId, uint64_t(9));
        CHECK_EQ(info.usedBytes(), uint64_t(0x151000));
        CHECK_EQ(info.blkptr.size(), size_t(1));
        CHECK_EQ(info.blkptr[0].dva[0].offset, uint64_t(0x40000));
        CHECK_EQ(int(info.blkptr[0].level), 1);
        CHECK(info.bonus == d.bonus);
        CHECK(!info.spill.has_value());
        CHECK(info.order == o);
        CHECK_EQ(info.logicalSize(), uint64_t(10 * 131072));
    }
    // Used in sectors when flag bit 0 is clear (S10 §4.8).
    d.flags = 0;
    d.used = 3;
    std::vector<uint8_t> raw(512);
    writeDnode(raw.data(), d, LE);
    CHECK_EQ(OK(dmu::decodeDnode(raw, LE, 1)).usedBytes(), uint64_t(1536));
}

TEST(dmu_dnode_large_and_spill) {
    // S10 §4.9 example 3: 1 KiB dnode, nblkptr 1, spill at 896, max bonus 704.
    Props sp;
    sp.type = 44;
    Words spill{};
    spill[0] = dvaWord0(0, 512);
    spill[1] = dvaWord1(0x9000);
    spill[6] = propWord(sp);
    DnodeSpec d;
    d.type = 19;
    d.bonusType = 44;
    d.extra = 1;
    d.blockSectors = 1;
    d.bonus = pattern(704, 9);
    d.spill = true;
    d.spillBp = spill;
    for (ByteOrder o : {LE, BE}) {
        std::vector<uint8_t> raw(1024);
        writeDnode(raw.data(), d, o);
        auto info = OK(dmu::decodeDnode(raw, o, 5));
        CHECK_EQ(int(info.extraSlots), 1);
        CHECK_EQ(info.slots(), uint32_t(2));
        CHECK(info.hasSpill() && info.spill.has_value());
        CHECK_EQ(info.spill->dva[0].offset, uint64_t(0x9000));
        CHECK_EQ(int(info.spill->type), 44);
        CHECK(info.bonus == d.bonus);
        // Only one slot given: the dnode does not fit.
        CHECK(!dmu::decodeDnode(std::span<const uint8_t>(raw.data(), 512), o, 5).ok());
    }
    // One bonus byte too many overlaps the spill pointer.
    d.bonus = pattern(705, 9);
    std::vector<uint8_t> raw(1024);
    writeDnode(raw.data(), d, LE);
    CHECK(!dmu::decodeDnode(raw, LE, 5).ok());
    // 512-byte dnode with nblkptr 3 cannot hold a spill pointer.
    DnodeSpec t;
    t.type = 19;
    t.bps = {Words{}, Words{}, Words{}};
    t.spill = true;
    std::vector<uint8_t> small(512);
    writeDnode(small.data(), t, LE);
    CHECK(!dmu::decodeDnode(small, LE, 1).ok());
    // Free slot.
    std::vector<uint8_t> zero(512, 0);
    CHECK(!OK(dmu::decodeDnode(zero, LE, 3)).allocated());
    // Out-of-range fields.
    DnodeSpec bad;
    bad.type = 19;
    bad.levels = 0;
    writeDnode(small.data(), bad, LE);
    CHECK(!dmu::decodeDnode(small, LE, 1).ok());
}

TEST(dmu_dnode_slot_map_spec_example) {
    // S09 §4.6 example 2.
    std::vector<uint8_t> blk(32 * 512, 0);
    blk[1 * 512] = 19;
    blk[1 * 512 + 12] = 1;
    blk[2 * 512] = 0x55;   // interior bytes have no meaning on their own
    blk[3 * 512] = 20;
    auto map = OK(dmu::dnodeSlotMap(blk));
    CHECK_EQ(map[0], 0);
    CHECK_EQ(map[1], 2);
    CHECK_EQ(map[2], -1);
    CHECK_EQ(map[3], 1);
    CHECK_EQ(map[4], 0);
    // A dnode crossing the block end is corrupt.
    blk[31 * 512] = 19;
    blk[31 * 512 + 12] = 1;
    CHECK(!dmu::dnodeSlotMap(blk).ok());
}

// =============================================================================
// Verified block reads (S07 §4.2–4.8)
// =============================================================================

TEST(dmu_reader_normal_and_compressed) {
    MemSource m;
    auto data = pattern(4096, 1);
    BlockPointer bp = decodeOk(writeBlock(m, data, 19, 0, LE), LE);
    dmu::BlockReader reader(m);
    auto got = OK(reader.read(bp));
    CHECK(*got.bytes == data);
    CHECK(got.order == LE);
    CHECK_EQ(reader.stats().blocks, uint64_t(1));
    CHECK_EQ(reader.stats().checksumErrors, uint64_t(0));

    // lz4: psize < lsize, decompressed on the way.
    std::vector<uint8_t> zeros(8192, 0);
    std::memcpy(zeros.data() + 100, "abc", 3);
    Words w = writeBlock(m, zeros, 19, 0, BE, true);
    BlockPointer cbp = decodeOk(w, LE);
    CHECK_EQ(int(cbp.compression), 15);
    CHECK(cbp.psize < cbp.lsize);
    auto cgot = OK(reader.read(cbp));
    CHECK(*cgot.bytes == zeros);
    CHECK(cgot.order == BE);

    // Reads are rounded up to the vdev's sector size (S07 §4.2).
    m.vdevs[0].ashift = 12;
    m.readSizes.clear();
    BlockPointer small = decodeOk(writeBlock(m, pattern(512, 2), 19, 0, LE), LE);
    OK(reader.read(small));
    CHECK_EQ(m.readSizes.size(), size_t(1));
    CHECK_EQ(m.readSizes[0], size_t(4096));
}

TEST(dmu_reader_variants_copies_and_errors) {
    MemSource m;
    auto data = pattern(1024, 5);
    auto bad = data;
    bad[17] ^= 1;
    Words w = writeBlock(m, data, 19, 0, LE);
    const uint64_t off = w[1] * 512;

    // Variant 0 corrupt, variant 1 good.
    m.vdevs[0].data[off] = {bad, data};
    dmu::BlockReader r1(m);
    CHECK(*OK(r1.read(decodeOk(w, LE))).bytes == data);
    CHECK_EQ(r1.stats().checksumErrors, uint64_t(1));
    CHECK_EQ(r1.stats().repairsNeeded, uint64_t(1));

    // A variant that needs a missing device (EIO) is skipped, not counted.
    m.vdevs[0].data[off] = {{}, data};
    dmu::BlockReader r2(m);
    CHECK(*OK(r2.read(decodeOk(w, LE))).bytes == data);
    CHECK_EQ(r2.stats().checksumErrors, uint64_t(0));

    // Every variant of DVA[0] corrupt, DVA[1] good.
    m.vdevs[1];
    m.vdevs[0].data[off] = {bad, bad};
    m.vdevs[1].data[off] = {data};
    Words w2 = w;
    w2[2] = dvaWord0(1, 1024);
    w2[3] = dvaWord1(off);
    dmu::BlockReader r3(m);
    CHECK(*OK(r3.read(decodeOk(w2, LE))).bytes == data);
    CHECK_EQ(r3.stats().checksumErrors, uint64_t(2));

    // No copy verifies.
    m.vdevs[1].data[off] = {bad};
    dmu::BlockReader r4(m);
    auto e = r4.read(decodeOk(w2, LE));
    CHECK(!e.ok() && e.error().code == UZFS_ECKSUM);

    // DVA naming a vdev that does not exist, or a hole vdev: invalid (S07 §4.10 check 9).
    Words w3 = w;
    w3[0] = dvaWord0(7, 1024);
    auto e3 = r4.read(decodeOk(w3, LE));
    CHECK(!e3.ok() && e3.error().code == UZFS_ECKSUM);
    m.vdevs[1].hole = true;
    auto e4 = r4.read(decodeOk(w2, LE));
    CHECK(!e4.ok() && e4.error().code == UZFS_ECKSUM);
    // Beyond the vdev's allocatable size.
    m.vdevs[0].asize = off;
    auto e5 = r4.read(decodeOk(w, LE));
    CHECK(!e5.ok() && e5.error().code == UZFS_ECKSUM);
}

TEST(dmu_reader_embedded_hole_encrypted) {
    MemSource m;
    dmu::BlockReader reader(m);
    auto e = OK(reader.read(decodeOk(helloEmbedded(), LE)));
    CHECK(*e.bytes == helloBlock());
    CHECK_EQ(reader.stats().embedded, uint64_t(1));

    Words h{};
    h[6] = 0x00130000000000FFULL;
    auto hole = OK(reader.read(decodeOk(h, LE)));
    CHECK_EQ(hole.size(), size_t(131072));
    CHECK(std::all_of(hole.bytes->begin(), hole.bytes->end(), [](uint8_t b) { return b == 0; }));
    CHECK(m.readSizes.empty());   // neither needed I/O

    Props p;
    p.crypt = true;
    Words c{};
    c[0] = dvaWord0(0, 512);
    c[6] = propWord(p);
    auto enc = reader.read(decodeOk(c, LE));
    CHECK(!enc.ok() && enc.error().code == UZFS_ENOTSUP);
}

namespace {

// A gang leader whose header (size `headerSize`) lists `parts` as members.
Words writeGang(MemSource& m, const std::vector<std::vector<uint8_t>>& parts, size_t headerSize, ByteOrder order) {
    std::vector<uint8_t> all;
    for (const auto& p : parts) all.insert(all.end(), p.begin(), p.end());
    std::vector<uint8_t> header(headerSize, 0);
    for (size_t i = 0; i < parts.size(); ++i) {
        Words mw = writeBlock(m, parts[i], 0, 0, order);   // members: type 0, level 0, compression off
        storeWords(mw, header.data() + 128 * i, order);
    }
    const uint64_t headerOff = m.next;
    m.next += 8192;
    const uint64_t birth = 42;
    auto wr = codec::embeddedChecksumWrite(codec::EmbeddedKind::GangHeader, header,
                                           codec::gangVerifier(0, headerOff, birth), order);
    if (!wr) uzt::fail(__FILE__, __LINE__, wr.error().message);
    m.vdevs[0].data[headerOff] = {header};
    Props p;
    p.lsize = p.psize = all.size();
    p.order = order;
    auto ck = fletcher4(all, order);
    Words w{};
    w[0] = dvaWord0(0, 8192);
    w[1] = dvaWord1(headerOff, true);
    w[6] = propWord(p);
    w[10] = birth;
    w[11] = 1;
    for (int i = 0; i < 4; ++i) w[12 + i] = ck.w[i];
    return w;
}

} // namespace

TEST(dmu_reader_gang_blocks) {
    for (ByteOrder o : {LE, BE}) {
        // Classic 512-byte header, ashift 9.
        MemSource m;
        std::vector<std::vector<uint8_t>> parts = {pattern(1024, 1), pattern(512, 2), pattern(1536, 3)};
        std::vector<uint8_t> all;
        for (const auto& p : parts) all.insert(all.end(), p.begin(), p.end());
        Words w = writeGang(m, parts, 512, o);
        dmu::BlockReader r(m);
        auto got = OK(r.read(decodeOk(w, LE)));
        CHECK(*got.bytes == all);
        CHECK_EQ(r.stats().gangBlocks, uint64_t(1));
        CHECK_EQ(r.stats().checksumErrors, uint64_t(0));

        // Classic header on an ashift-12 vdev: verified after the 4 KiB attempt fails.
        MemSource m2;
        m2.vdevs[0].ashift = 12;
        Words w2 = writeGang(m2, parts, 512, o);
        dmu::BlockReader r2(m2);
        CHECK(*OK(r2.read(decodeOk(w2, BE))).bytes == all);

        // Dynamic 4 KiB header (31 slots), the last slot used.
        MemSource m3;
        m3.vdevs[0].ashift = 12;
        std::vector<std::vector<uint8_t>> many(31, pattern(512, 7));
        for (size_t i = 0; i < many.size(); ++i) many[i][0] = uint8_t(i);
        std::vector<uint8_t> allMany;
        for (const auto& p : many) allMany.insert(allMany.end(), p.begin(), p.end());
        Words w3 = writeGang(m3, many, 4096, o);
        dmu::BlockReader r3(m3);
        CHECK(*OK(r3.read(decodeOk(w3, LE))).bytes == allMany);

        // A corrupt header copy fails the embedded checksum.
        const uint64_t headerOff = (w[1] & ~(1ULL << 63)) * 512;
        m.vdevs[0].data[headerOff][0][3] ^= 0x40;
        dmu::BlockReader r4(m);
        auto e = r4.read(decodeOk(w, LE));
        CHECK(!e.ok() && e.error().code == UZFS_ECKSUM);
    }
}

// =============================================================================
// Object sets and block trees (S09, S10)
// =============================================================================

namespace {

// Writes a V1 object-set root (S09 §2.1) holding `meta`, returns the root bp.
BlockPointer writeRoot(MemSource& m, const DnodeSpec& meta, uint64_t osType, ByteOrder order, size_t lsize = 1024) {
    std::vector<uint8_t> root(lsize, 0);
    writeDnode(root.data(), meta, order);
    store64(root.data() + 704, osType, order);
    store64(root.data() + 712, 0, order);
    Words w = writeBlock(m, root, 11, 0, order, true);
    return decodeOk(w, LE);   // as if held by a little-endian uberblock
}

struct SmallSet {
    MemSource m;
    BlockPointer root;
    std::vector<uint8_t> obj1, obj33Block0, obj33Block40;
};

// Two dnode blocks reached through a level-1 indirect block of the meta-dnode.
// Dnode block 0 and the root use `first`; dnode block 1 and object 33's tree
// use the other byte order.
void buildSmallSet(SmallSet& s, ByteOrder first) {
    const ByteOrder second = codec::otherByteOrder(first);
    MemSource& m = s.m;

    // Dnode block 0.
    std::vector<uint8_t> blk0(16384, 0);
    s.obj1 = pattern(1024, 11);
    DnodeSpec o1;
    o1.type = 2;
    o1.blockSectors = 2;
    o1.bps = {writeBlock(m, s.obj1, 2, 0, first, true)};
    writeDnode(blk0.data() + 1 * 512, o1, first);
    Props sp;
    sp.type = 44;
    sp.order = first;
    DnodeSpec o2;   // 1 KiB dnode with SA bonus and a spill pointer; data embedded
    o2.type = 19;
    o2.bonusType = 44;
    o2.extra = 1;
    o2.bps = {helloEmbedded()};
    o2.bonus = pattern(100, 4);
    o2.spill = true;
    o2.spillBp = writeBlock(m, pattern(512, 12), 44, 0, first);
    writeDnode(blk0.data() + 2 * 512, o2, first);
    DnodeSpec o5;   // allocated, never written
    o5.type = 2;
    writeDnode(blk0.data() + 5 * 512, o5, first);

    // Dnode block 1: object 33, three levels with indirect shift 12 (e = 5).
    std::vector<uint8_t> blk1(16384, 0);
    s.obj33Block0 = pattern(512, 20);
    s.obj33Block40 = pattern(512, 21);
    DnodeSpec o33;
    o33.type = 26;
    o33.shift = 12;
    o33.levels = 3;
    o33.maxBlockId = 40;
    o33.bps = buildTree(m, 26, 12, 3, 1, {{0, s.obj33Block0}, {40, s.obj33Block40}}, second);
    writeDnode(blk1.data() + 1 * 512, o33, second);

    // Meta-dnode: levels 2, indirect shift 12, 32 slots per dnode block.
    DnodeSpec meta;
    meta.type = 10;
    meta.shift = 12;
    meta.levels = 2;
    meta.blockSectors = 32;
    meta.maxBlockId = 1;
    std::vector<uint8_t> ind(4096, 0);
    storeWords(writeBlock(m, blk0, 10, 0, first, true, 3), ind.data(), first);
    storeWords(writeBlock(m, blk1, 10, 0, second, true, 1), ind.data() + 128, first);
    meta.bps = {writeBlock(m, ind, 10, 1, first, true, 4), Words{}, Words{}};
    s.root = writeRoot(m, meta, dmu::kObjsetTypeMeta, first);
}

} // namespace

TEST(dmu_objset_small_set_both_orders) {
    for (ByteOrder first : {LE, BE}) {
        SmallSet s;
        buildSmallSet(s, first);
        dmu::BlockReader reader(s.m);
        auto os = OK(dmu::ObjectSet::open(reader, s.root));
        CHECK_EQ(os->type(), dmu::kObjsetTypeMeta);
        CHECK_EQ(os->rootSize(), uint64_t(1024));
        CHECK(os->order() == first);
        CHECK_EQ(int(os->metaDnode().levels), 2);
        CHECK_EQ(os->maxObject(), uint64_t(63));

        std::vector<uint64_t> seen;
        OK(os->forEachObject([&](const dmu::DnodeInfo& d) {
            seen.push_back(d.object);
            return true;
        }));
        CHECK(seen == (std::vector<uint64_t>{1, 2, 5, 33}));

        auto d1 = OK(os->dnode(1));
        CHECK_EQ(int(d1.info().type), 2);
        CHECK(OK(d1.read(0, 1024)) == s.obj1);
        CHECK(OK(d1.read(1000, 24)) == std::vector<uint8_t>(s.obj1.begin() + 1000, s.obj1.end()));
        auto past = d1.read(1000, 25);
        CHECK(!past.ok() && past.error().code == UZFS_EINVAL);

        auto d2 = OK(os->dnode(2));
        CHECK_EQ(int(d2.info().extraSlots), 1);
        CHECK_EQ(d2.info().bonus.size(), size_t(100));
        CHECK(d2.info().spill.has_value());
        CHECK(OK(d2.read(0, 512)) == helloBlock());
        CHECK(*OK(reader.read(*d2.info().spill)).bytes == pattern(512, 12));

        auto d3 = os->dnode(3);   // interior slot of object 2
        CHECK(!d3.ok() && d3.error().code == UZFS_ENOENT);
        auto d4 = os->dnode(4);
        CHECK(!d4.ok() && d4.error().code == UZFS_ENOENT);
        CHECK(!os->dnode(64).ok());
        CHECK(!os->dnode(dmu::kUserUsedObject).ok());
        CHECK_EQ(OK(os->dnode(0)).info().type, uint8_t(10));

        auto d5 = OK(os->dnode(5));
        CHECK(OK(d5.read(0, 512)) == std::vector<uint8_t>(512, 0));

        auto d33 = OK(os->dnode(33));
        CHECK(d33.info().order == codec::otherByteOrder(first));
        auto all = OK(d33.read(0, 41 * 512));
        CHECK(std::equal(s.obj33Block0.begin(), s.obj33Block0.end(), all.begin()));
        CHECK(std::all_of(all.begin() + 512, all.begin() + 40 * 512, [](uint8_t b) { return b == 0; }));
        CHECK(std::equal(s.obj33Block40.begin(), s.obj33Block40.end(), all.begin() + 40 * 512));
        // Indirect blocks are reachable too: level-1 block 1 holds block 40 at entry 8.
        auto l1 = OK(d33.block(1, 1));
        CHECK_EQ(l1.size(), size_t(4096));
        auto entry = OK(format::decodeBlockPointer(std::span<const uint8_t, 128>(l1.data() + 8 * 128, 128), l1.order));
        CHECK(!entry.isHole());
        CHECK(OK(d33.block(1, 0)).size() == 4096);
        // Beyond max block id: zeros without I/O.
        CHECK(*OK(d33.block(0, 41)).bytes == std::vector<uint8_t>(512, 0));

        CHECK_EQ(reader.stats().checksumErrors, uint64_t(0));
    }
}

TEST(dmu_objset_spec_worked_paths) {
    // S09 §4.6 example 1 (object 1000 under a 6-level meta-dnode) and S10 §4.9
    // example 2 (byte 0x123456789 of a 3-level object with 128 KiB blocks).
    MemSource m;
    std::vector<uint8_t> data(131072);
    for (size_t i = 0; i < data.size(); ++i) data[i] = uint8_t(i * 31 + 5);
    DnodeSpec file;
    file.type = 19;
    file.shift = 17;
    file.levels = 3;
    file.blockSectors = 256;
    file.maxBlockId = 37282;
    file.bps = buildTree(m, 19, 17, 3, 1, {{37282, data}}, LE, true);

    std::vector<uint8_t> blk31(16384, 0);
    writeDnode(blk31.data() + 8 * 512, file, LE);
    DnodeSpec meta;
    meta.type = 10;
    meta.shift = 17;
    meta.levels = 6;
    meta.blockSectors = 32;
    meta.maxBlockId = 31;
    meta.bps = buildTree(m, 10, 17, 6, 3, {{31, blk31}}, LE, true);
    BlockPointer root = writeRoot(m, meta, dmu::kObjsetTypeZfs, LE, 4096);

    dmu::BlockReader reader(m);
    auto os = OK(dmu::ObjectSet::open(reader, root));
    CHECK_EQ(os->type(), dmu::kObjsetTypeZfs);
    CHECK_EQ(os->rootSize(), uint64_t(4096));
    std::vector<uint64_t> seen;
    OK(os->forEachObject([&](const dmu::DnodeInfo& d) {
        seen.push_back(d.object);
        return true;
    }));
    CHECK(seen == std::vector<uint64_t>{1000});
    auto f = OK(os->dnode(1000));
    auto bytes = OK(f.read(0x123456789ULL, 16));
    CHECK(std::equal(bytes.begin(), bytes.end(), data.begin() + 0x16789));
    CHECK(OK(f.read(0x123456789ULL - 0x16789, 131072)) == data);
    CHECK(OK(f.read(0, 4096)) == std::vector<uint8_t>(4096, 0));   // hole at level 1
    CHECK_EQ(reader.stats().checksumErrors, uint64_t(0));
    // The empty object set (hole root, S09 §4.1).
    auto empty = OK(dmu::ObjectSet::open(reader, decodeOk(Words{}, LE)));
    CHECK(empty->empty());
    CHECK(!empty->dnode(1).ok());
}

TEST(dmu_objset_rejects_bad_roots) {
    MemSource m;
    DnodeSpec meta;
    meta.type = 10;
    meta.shift = 17;
    meta.blockSectors = 32;
    dmu::BlockReader reader(m);
    auto badType = dmu::ObjectSet::open(reader, writeRoot(m, meta, 9, LE));
    CHECK(!badType.ok() && badType.error().code == UZFS_ECORRUPT);
    // Wrong size class.
    std::vector<uint8_t> root(1536, 0);
    auto r = dmu::ObjectSet::open(reader, decodeOk(writeBlock(m, root, 11, 0, LE), LE));
    CHECK(!r.ok() && r.error().code == UZFS_ECORRUPT);
    // Root block pointer of another type.
    auto t = dmu::ObjectSet::open(reader, decodeOk(writeBlock(m, std::vector<uint8_t>(1024, 0), 10, 0, LE), LE));
    CHECK(!t.ok());
}

// =============================================================================
// Golden pools: M1 acceptance for this layer
// =============================================================================

TEST(dmu_golden_mos_every_block_verifies) {
    auto names = uzt::goldenPools();
    CHECK(!names.empty());
    for (const auto& name : names) {
        const auto& g = uzt::loadGolden(name);
        auto pools = pool::findPools(pool::readLabels(g.devices));
        CHECK_EQ(pools.size(), size_t(1));
        if (pools.empty()) continue;
        auto pr = pool::PoolReader::open(pools[0]);
        if (!pr) {
            uzt::fail(__FILE__, __LINE__, name + ": PoolReader::open: " + pr.error().message);
            continue;
        }
        dmu::BlockReader reader(**pr);
        auto mos = dmu::ObjectSet::open(reader, (*pr)->uberblock().rootBp);
        if (!mos) {
            uzt::fail(__FILE__, __LINE__, name + ": MOS: " + mos.error().message);
            continue;
        }
        CHECK_EQ((*mos)->type(), dmu::kObjsetTypeMeta);   // S09 §5

        std::vector<uint64_t> objects;
        auto it = (*mos)->forEachObject([&](const dmu::DnodeInfo& d) {
            objects.push_back(d.object);
            return true;
        });
        if (!it) uzt::fail(__FILE__, __LINE__, name + ": forEachObject: " + it.error().message);
        CHECK(objects.size() > 3);

        std::vector<uint8_t> buf(1 << 20);
        for (uint64_t obj : objects) {
            auto dn = (*mos)->dnode(obj);
            if (!dn) {
                uzt::fail(__FILE__, __LINE__, name + ": object " + std::to_string(obj) + ": " + dn.error().message);
                continue;
            }
            const uint64_t size = dn->info().logicalSize();
            for (uint64_t off = 0; off < size; off += buf.size()) {
                const size_t n = size_t(std::min<uint64_t>(buf.size(), size - off));
                auto r = dn->read(off, std::span<uint8_t>(buf.data(), n));
                if (!r) {
                    uzt::fail(__FILE__, __LINE__, name + ": object " + std::to_string(obj) + " @" + std::to_string(off) +
                                                      ": " + r.error().message);
                    break;
                }
            }
            for (int level = 1; level < dn->info().levels; ++level) OK(dn->block(level, 0));
            if (dn->info().spill) OK(reader.read(*dn->info().spill));
        }
        const auto& st = reader.stats();
        std::printf("      %s: %zu MOS objects, %llu blocks (%llu bytes, %llu embedded, %llu gang) verified\n",
                    name.c_str(), objects.size(), (unsigned long long)st.blocks, (unsigned long long)st.bytes,
                    (unsigned long long)st.embedded, (unsigned long long)st.gangBlocks);
        // Every block verified on the first copy and variant it was read from.
        CHECK_EQ(reader.stats().checksumErrors, uint64_t(0));
        CHECK_EQ(reader.stats().repairsNeeded, uint64_t(0));
        CHECK(reader.stats().blocks > objects.size() / 32);
    }
}

// =============================================================================
// Revision-2 answers (S07 §4.10, S09 §4.1, S10 §3.1)
// =============================================================================

TEST(dmu_rev2_hole_checks) {
    // S07 §4.10: checks 1–3 apply to holes; a hole failing one is corrupt.
    Words w{};
    w[6] = uint64_t(60) << 48;   // type 60: invalid
    CHECK_EQ(decode(w, LE).error().code, UZFS_ECORRUPT);
    w[6] = uint64_t(17) << 32;   // compression 17: invalid
    CHECK_EQ(decode(w, LE).error().code, UZFS_ECORRUPT);
    w[6] = 0xFFFF;               // lsize 32 MiB: above 16 MiB
    CHECK_EQ(decode(w, LE).error().code, UZFS_ECORRUPT);
    w[6] = (uint64_t(0xC4) << 48) | 0xFF;   // a valid hole with birth fields
    w[10] = 9;
    CHECK(decodeOk(w, LE).isHole());
}

TEST(dmu_rev2_gang_check9_raidz) {
    // Check 9 for a gang DVA uses the allocated size of a 512-byte block:
    // 2^ashift on a leaf, (p + 1) × 2^ashift on raidz (S07 §4.10 rev. 2).
    MemSource m;
    std::vector<std::vector<uint8_t>> parts = {pattern(1024, 1), pattern(512, 2)};
    Words w = writeGang(m, parts, 512, LE);
    const uint64_t headerOff = (w[1] & ~(1ULL << 63)) * 512;
    m.vdevs[0].asize = headerOff + 512;
    dmu::BlockReader r1(m);
    CHECK(r1.read(decodeOk(w, LE)).ok());
    m.vdevs[0].nparity = 2;   // three sectors no longer fit
    dmu::BlockReader r2(m);
    auto e = r2.read(decodeOk(w, LE));
    CHECK(!e.ok() && e.error().code == UZFS_ECKSUM);
    m.vdevs[0].asize = headerOff + 3 * 512;
    dmu::BlockReader r3(m);
    CHECK(r3.read(decodeOk(w, LE)).ok());
}

TEST(dmu_rev2_check9_scope) {
    // DVA[0] names a vdev that does not exist, DVA[1] is good.
    MemSource m;
    m.vdevs[1];
    auto data = pattern(1024, 3);
    Words w = writeBlock(m, data, 19, 0, LE);
    const uint64_t off = w[1] * 512;
    m.vdevs[1].data[off] = {data};
    w[2] = dvaWord0(1, 1024);
    w[3] = dvaWord1(off);
    w[0] = dvaWord0(7, 1024);
    // Trusted configuration: the whole block pointer is invalid.
    dmu::BlockReader trusted(m);
    auto e = trusted.read(decodeOk(w, LE));
    CHECK(!e.ok() && e.error().code == UZFS_ECKSUM);
    // Untrusted (label) configuration: the failing DVA is skipped.
    dmu::BlockReader untrusted(m);
    untrusted.setConfigTrust(dmu::ConfigTrust::Untrusted);
    CHECK(*OK(untrusted.read(decodeOk(w, LE))).bytes == data);
    // ... and with no DVA left the block is unreadable.
    Words w2 = w;
    w2[2] = dvaWord0(8, 1024);
    auto e2 = untrusted.read(decodeOk(w2, LE));
    CHECK(!e2.ok() && e2.error().code == UZFS_ECKSUM);
}

TEST(dmu_rev2_objset_meta_dnode_rules) {
    MemSource m;
    dmu::BlockReader reader(m);
    // A non-hole root with a free meta-dnode is corrupt (S09 §4.1 rev. 2).
    DnodeSpec freeMeta;   // type 0
    auto bad = dmu::ObjectSet::open(reader, writeRoot(m, freeMeta, dmu::kObjsetTypeZvol, LE));
    CHECK(!bad.ok() && bad.error().code == UZFS_ECORRUPT);
    // Type 10 with every block pointer a hole: a valid, empty set; flags 0
    // with a non-zero type is valid (S09 §3.3).
    DnodeSpec meta;
    meta.type = 10;
    meta.shift = 17;
    meta.levels = 6;
    meta.blockSectors = 32;
    meta.bps = {Words{}, Words{}, Words{}};
    auto os = OK(dmu::ObjectSet::open(reader, writeRoot(m, meta, dmu::kObjsetTypeZfs, LE, 2048)));
    CHECK(os->empty());
    CHECK_EQ(os->flags(), uint64_t(0));
    CHECK(!os->dnode(1).ok());
    size_t n = 0;
    OK(os->forEachObject([&](const dmu::DnodeInfo&) { ++n; return true; }));
    CHECK_EQ(n, size_t(0));
}

TEST(dmu_rev2_indirect_shifts) {
    // S10 §3.1 rev. 2: shifts 10 … 17 are accepted, levels up to
    // ceil(55 / (shift − 7)) + 1 (S10 §4.5).
    CHECK_EQ(dmu::maxLevelsForShift(10), 20u);
    CHECK_EQ(dmu::maxLevelsForShift(11), 15u);
    CHECK_EQ(dmu::maxLevelsForShift(12), 12u);
    CHECK_EQ(dmu::maxLevelsForShift(17), 7u);
    auto dn = [](uint8_t shift, uint8_t levels) {
        DnodeSpec d;
        d.type = 26;
        d.shift = shift;
        d.levels = levels;
        std::vector<uint8_t> raw(512);
        writeDnode(raw.data(), d, LE);
        return dmu::decodeDnode(raw, LE, 5);
    };
    CHECK(dn(10, 20).ok());
    CHECK(dn(11, 3).ok());
    CHECK_EQ(dn(9, 1).error().code, UZFS_ECORRUPT);
    CHECK_EQ(dn(18, 1).error().code, UZFS_ECORRUPT);
    CHECK_EQ(dn(10, 21).error().code, UZFS_ECORRUPT);
    CHECK_EQ(dn(12, 13).error().code, UZFS_ECORRUPT);

    // A shift-10 object (8 pointers per indirect block) reads through 3 levels.
    MemSource m;
    auto leaf = pattern(512, 30);
    DnodeSpec o;
    o.type = 26;
    o.shift = 10;
    o.levels = 3;
    o.maxBlockId = 70;
    o.bps = buildTree(m, 26, 10, 3, 2, {{70, leaf}}, LE);
    std::vector<uint8_t> blk(16384, 0);
    writeDnode(blk.data() + 512, o, LE);
    DnodeSpec meta;
    meta.type = 10;
    meta.blockSectors = 32;
    meta.bps = {writeBlock(m, blk, 10, 0, LE, false, 1)};
    dmu::BlockReader reader(m);
    auto os = OK(dmu::ObjectSet::open(reader, writeRoot(m, meta, dmu::kObjsetTypeOther, LE)));
    auto d = OK(os->dnode(1));
    CHECK(OK(d.read(70 * 512, 512)) == leaf);
    CHECK(OK(d.read(0, 512)) == std::vector<uint8_t>(512, 0));
}
