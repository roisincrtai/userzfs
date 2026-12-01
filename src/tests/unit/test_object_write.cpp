// test_object_write.cpp — milestone M3 write path; see doc/design/m3-write.md.
//
// Block pointer encoding, the block writer and writable object sets, over
// in-memory doubles of the vdev tree and the space manager.  Everything the
// writer produces is read back through the M1 read path (BlockReader,
// dmu::ObjectSet) and walked independently to check that every allocated
// block is referenced exactly once and every freed one is gone.

#include "golden.h"
#include "test.h"

#include "codec/checksum.h"
#include "codec/compress.h"
#include "dmu/block_reader.h"
#include "dmu/objset.h"
#include "format/blkptr.h"
#include "format/objtype.h"
#include "space/space_manager.h"
#include "vdev/vdev.h"
#include "write/object_writer.h"

#include <algorithm>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <vector>

using namespace userzfs;
using codec::ByteOrder;
using format::BlockPointer;
using format::Dva;

namespace {

constexpr ByteOrder LE = ByteOrder::Little;
constexpr ByteOrder BE = ByteOrder::Big;
constexpr ByteOrder HOST = codec::hostByteOrder();

template <class T>
T ok(Result<T> r, int line) {
    if (!r) uzt::fail(__FILE__, line, r.error().message);
    return std::move(*r);
}
inline void ok(Result<void> r, int line) {
    if (!r) uzt::fail(__FILE__, line, r.error().message);
}
#define OK(expr) ok((expr), __LINE__)

uint64_t roundUp(uint64_t v, uint64_t u) { return (v + u - 1) / u * u; }

std::vector<uint8_t> pattern(size_t n, uint32_t seed) {
    std::vector<uint8_t> v(n);
    uint32_t x = seed * 2654435761u + 1;
    for (size_t i = 0; i < n; ++i) {
        x = x * 1103515245u + 12345u;
        v[i] = uint8_t(x >> 16);
    }
    return v;
}

std::vector<uint8_t> compressible(size_t n, uint32_t seed) {
    std::vector<uint8_t> v(n);
    for (size_t i = 0; i < n; ++i) v[i] = uint8_t((i / 64 + seed) & 0x7);
    return v;
}

// --- doubles --------------------------------------------------------------------

using Key = std::pair<uint32_t, uint64_t>;   // (vdev, byte offset)

// A top-level vdev that keeps each DVA's bytes.
class MemTop : public vdev::Vdev {
public:
    MemTop(uint32_t id, uint32_t ashift, uint64_t asize) {
        m_kind = vdev::VdevKind::File;
        m_id = id;
        m_guid = 1000 + id;
        m_ashift = ashift;
        m_asize = asize;
    }
    std::map<uint64_t, std::vector<uint8_t>> blocks;
    uint64_t writes = 0;
    std::string badWrite;

    Result<void> readDva(const Dva& dva, std::span<uint8_t> out, int variant) override {
        if (variant > 0) return makeError(UZFS_ENOENT, "no more variants");
        std::fill(out.begin(), out.end(), 0);
        auto it = blocks.find(dva.offset);
        if (it != blocks.end()) std::memcpy(out.data(), it->second.data(), std::min(out.size(), it->second.size()));
        return {};
    }
    Result<void> writeDva(const Dva& dva, std::span<const uint8_t> data) override {
        ++writes;
        if (data.size() % (uint64_t(1) << m_ashift) != 0) badWrite = "write not rounded to the sector";
        if (data.size() > dva.asize) badWrite = "write larger than the allocation";
        blocks[dva.offset].assign(data.begin(), data.end());
        return {};
    }
};

class MemRoot : public vdev::Vdev {
public:
    MemRoot(int count, uint32_t ashift) {
        m_kind = vdev::VdevKind::Root;
        for (int i = 0; i < count; ++i) m_children.push_back(std::make_unique<MemTop>(uint32_t(i), ashift, uint64_t(1) << 36));
    }
    MemTop& top(uint32_t i) { return static_cast<MemTop&>(*m_children[i]); }
    void add(std::unique_ptr<vdev::Vdev> child) { m_children.push_back(std::move(child)); }
    Result<void> readDva(const Dva&, std::span<uint8_t>, int) override { return makeError(UZFS_ENOENT, "root"); }
};

struct MemSource : dmu::DvaSource {
    MemRoot& root;
    explicit MemSource(MemRoot& r) : root(r) {}
    dmu::TopLevelInfo topLevel(uint32_t v) override {
        dmu::TopLevelInfo t;
        if (v >= root.children().size()) return t;
        t.exists = true;
        t.sizeKnown = true;
        t.ashift = root.children()[v]->ashift();
        t.asize = root.children()[v]->asize();
        return t;
    }
    Result<void> readDva(const Dva& dva, std::span<uint8_t> out, int variant) override {
        return root.top(dva.vdev).readDva(dva, out, variant);
    }
};

// Bump allocator that remembers every live allocation and checks frees.
class MemSpace : public space::SpaceManager {
public:
    explicit MemSpace(MemRoot& r) : root(r), next(r.children().size(), 0) {}
    MemRoot& root;
    std::vector<uint64_t> next;
    struct Live {
        uint64_t asize, txg;
        bool operator==(const Live& o) const { return asize == o.asize && txg == o.txg; }
    };
    std::map<Key, Live> live;
    struct Freed { Dva dva; uint64_t txg, birth; bool immediate; };
    std::vector<Freed> freed;
    std::vector<std::string> errors;
    size_t rr = 0;

    uint64_t metaslabShift(uint32_t) const override { return 0; }
    uint64_t metaslabArray(uint32_t) const override { return 0; }
    Result<std::array<Dva, 3>> allocate(uint64_t psize, int copies, uint64_t txg) override {
        std::array<Dva, 3> out{};
        const size_t n = root.children().size();
        for (int c = 0; c < copies; ++c) {
            const uint32_t v = uint32_t((rr + size_t(c)) % n);
            const uint64_t asize = root.children()[v]->allocatedSize(psize);
            out[size_t(c)] = Dva{v, next[v], asize, false};
            live[{v, next[v]}] = {asize, txg};
            next[v] += asize;
        }
        rr = (rr + 1) % n;
        return out;
    }
    void free(const Dva& dva, uint64_t txg, bool immediate) override {
        auto it = live.find({dva.vdev, dva.offset});
        if (it == live.end() || it->second.asize != dva.asize) {
            errors.push_back("free of a block that is not allocated: " + std::to_string(dva.vdev) + ":" + std::to_string(dva.offset));
            return;
        }
        freed.push_back({dva, txg, it->second.txg, immediate});
        live.erase(it);
    }
    Result<bool> syncTxg(uint64_t, write::ObjectWriter&) override { return false; }
    void txgDone(uint64_t) override {}
    bool hasDeferred() const override { return false; }
    space::SpaceStats stats() const override { return {}; }
    uint64_t metaslabCount(uint32_t) const override { return 0; }
    uint64_t slopSpace() const override { return 0; }
    uint64_t deflatedSize(const Dva& dva) const override { return dva.asize; }
    uint64_t refusedFrees() const override { return errors.size(); }
    std::string lastRefusal() const override { return errors.empty() ? std::string() : errors.back(); }
};

struct Pool {
    MemRoot root;
    MemSource source{root};
    MemSpace space{root};
    dmu::BlockReader reader{source};
    write::BlockWriter writer{root, space};
    explicit Pool(int vdevs = 1, uint32_t ashift = 9) : root(vdevs, ashift) {}
};

// --- an independent walk over everything a root references ----------------------

struct Walk {
    std::map<Key, uint64_t> dvas;    // every referenced DVA → asize
    std::map<uint64_t, uint64_t> usedByObject;
    uint64_t charged = 0, compressed = 0, uncompressed = 0;
    std::vector<std::string> errors;
};

void walkBp(Pool& p, const BlockPointer& bp, Walk& w, uint64_t object, ByteOrder);

void walkDnode(Pool& p, const dmu::DnodeInfo& d, Walk& w) {
    for (const auto& bp : d.blkptr) walkBp(p, bp, w, d.object, d.order);
    if (d.spill) walkBp(p, *d.spill, w, d.object, d.order);
}

void walkBp(Pool& p, const BlockPointer& bp, Walk& w, uint64_t object, ByteOrder) {
    if (bp.isHole()) return;
    if (bp.embedded) {   // S16 §5.9.1: no DVA, U = C = 0, X = lsize for data
        const bool meta = bp.level > 0 || format::objectTypeInfo(bp.type).metadata;
        if (!meta) w.uncompressed += bp.lsize;
        if (auto blk = p.reader.read(bp); !blk) w.errors.push_back("embedded read: " + blk.error().message);
        return;
    }
    for (int d = 0; d < 3; ++d) {
        if (bp.dva[size_t(d)].asize == 0) continue;
        const Key k{bp.dva[size_t(d)].vdev, bp.dva[size_t(d)].offset};
        if (w.dvas.count(k)) w.errors.push_back("DVA referenced twice");
        w.dvas[k] = bp.dva[size_t(d)].asize;
    }
    const bool meta = bp.level > 0 || format::objectTypeInfo(bp.type).metadata;
    w.charged += bp.totalAsize();
    w.compressed += bp.psize;
    w.uncompressed += meta ? bp.psize : bp.lsize;
    if (bp.type != format::objtype::kObjset) w.usedByObject[object] += bp.totalAsize();
    auto blk = p.reader.read(bp);
    if (!blk) {
        w.errors.push_back("read: " + blk.error().message);
        return;
    }
    if (bp.level > 0) {
        for (size_t off = 0; off < blk->size(); off += 128) {
            auto c = format::decodeBlockPointer(std::span<const uint8_t, 128>(blk->data() + off, 128), blk->order);
            if (!c) { w.errors.push_back(c.error().message); continue; }
            // S07 §5, holes with birth included.
            if (c->logicalBirth > bp.logicalBirth) w.errors.push_back("child born after its parent");
            walkBp(p, *c, w, object, blk->order);
        }
    } else if (bp.type == format::objtype::kObjset) {
        auto meta = dmu::decodeDnode(std::span<const uint8_t>(blk->data(), 512), blk->order, 0);
        if (!meta) { w.errors.push_back(meta.error().message); return; }
        walkDnode(p, *meta, w);
        if (meta->usedBytes() != w.usedByObject[0]) w.errors.push_back("meta-dnode used differs from its blocks");
        // User/group/project-used dnodes of V2/V3 roots (S09 §2.1).
        for (size_t off = 1024; off + 512 <= blk->size() && off < 2560; off += 512) {
            auto a = dmu::decodeDnode(std::span<const uint8_t>(blk->data() + off, 512), blk->order, 0);
            if (!a) { w.errors.push_back(a.error().message); continue; }
            if (!a->allocated()) continue;
            a->object = ~uint64_t(0) - (off - 1024) / 512;
            walkDnode(p, *a, w);
            if (a->usedBytes() != w.usedByObject[a->object]) w.errors.push_back("accounting dnode used differs");
        }
    } else if (bp.type == format::objtype::kDnode) {
        auto map = dmu::dnodeSlotMap(std::span<const uint8_t>(blk->data(), blk->size()));
        if (!map) { w.errors.push_back(map.error().message); return; }
        for (size_t s = 0; s < map->size(); ++s) {
            if ((*map)[s] <= 0) continue;
            auto d = dmu::decodeDnode(std::span<const uint8_t>(blk->data() + s * 512, size_t((*map)[s]) * 512), blk->order, 0);
            if (!d) { w.errors.push_back(d.error().message); continue; }
            d->object = (uint64_t(1) << 40) + w.usedByObject.size();   // a unique key per dnode
            walkDnode(p, *d, w);
            if (d->usedBytes() != w.usedByObject[d->object])
                w.errors.push_back("dnode used " + std::to_string(d->usedBytes()) + " != blocks " +
                                   std::to_string(w.usedByObject[d->object]));
        }
    }
}

// Walks `root` and checks: every block reads and verifies, the referenced
// DVAs are exactly the space manager's live allocations, dnode `used` fields
// match their blocks.
Walk checkPool(Pool& p, const BlockPointer& root, int line) {
    Walk w;
    walkBp(p, root, w, 0, HOST);
    for (const auto& e : w.errors) uzt::fail(__FILE__, line, "walk: " + e);
    for (const auto& e : p.space.errors) uzt::fail(__FILE__, line, "space: " + e);
    std::map<Key, uint64_t> live;
    for (const auto& [k, l] : p.space.live) live[k] = l.asize;
    if (live != w.dvas)
        uzt::fail(__FILE__, line, "allocated " + std::to_string(live.size()) + " blocks, referenced " +
                                      std::to_string(w.dvas.size()));
    for (size_t i = 0; i < p.root.children().size(); ++i)
        if (!p.root.top(uint32_t(i)).badWrite.empty()) uzt::fail(__FILE__, line, p.root.top(uint32_t(i)).badWrite);
    return w;
}

// Every free of txg `txg` was immediate exactly when the block was born in it.
void checkFreeTiming(Pool& p, int line) {
    for (const auto& f : p.space.freed)
        if (f.immediate != (f.birth == f.txg))
            uzt::fail(__FILE__, line, "free in txg " + std::to_string(f.txg) + " of a block born in " +
                                          std::to_string(f.birth) + (f.immediate ? " was immediate" : " was deferred"));
}

std::vector<uint8_t> readAll(dmu::ObjectSet& os, uint64_t object, uint64_t offset, uint64_t length) {
    auto dn = os.dnode(object);
    if (!dn) {
        uzt::fail(__FILE__, __LINE__, dn.error().message);
        return {};
    }
    auto r = dn->read(offset, length);
    if (!r) {
        uzt::fail(__FILE__, __LINE__, r.error().message);
        return {};
    }
    return *r;
}

} // namespace

// =============================================================================
// Block pointer encoding (S07 §2)
// =============================================================================

TEST(write_blkptr_encode_roundtrip) {
    // Normal pointers with every field in use, both container orders.
    BlockPointer bp;
    bp.dva[0] = Dva{0, 0x2A000, 4096, false};          // S07 §4.11 example 2
    bp.dva[1] = Dva{3, 0x123456789000ULL, 0x200000, false};
    bp.dva[2] = Dva{0xFFFFFF, 512, 512, true};
    bp.lsize = 131072;
    bp.psize = 4096;
    bp.compression = 15;
    bp.checksum = 7;
    bp.type = 19;
    bp.level = 0;
    bp.contentOrder = LE;
    bp.logicalBirth = 1000;
    bp.physicalBirth = 900;
    bp.fill = 1;
    bp.dedup = true;
    bp.rewrite = true;
    bp.cksum = codec::Cksum{{1, 2, 3, 0xFFFFFFFFFFFFFFFFULL}};
    for (ByteOrder c : {LE, BE}) {
        auto raw = OK(format::encodeBlockPointer(bp, c));
        auto back = OK(format::decodeBlockPointer(std::span<const uint8_t, 128>(raw), c));
        CHECK_EQ(back.words[6], uint64_t(0xC013070F000700FFULL));   // example 1 plus the D bit
        CHECK_EQ(back.words[0], uint64_t(8));
        CHECK_EQ(back.words[1], uint64_t(0x150));
        for (int d = 0; d < 3; ++d) {
            CHECK_EQ(back.dva[size_t(d)].vdev, bp.dva[size_t(d)].vdev);
            CHECK_EQ(back.dva[size_t(d)].offset, bp.dva[size_t(d)].offset);
            CHECK_EQ(back.dva[size_t(d)].asize, bp.dva[size_t(d)].asize);
            CHECK_EQ(back.dva[size_t(d)].gang, bp.dva[size_t(d)].gang);
        }
        CHECK_EQ(back.lsize, bp.lsize);
        CHECK_EQ(back.psize, bp.psize);
        CHECK_EQ(int(back.compression), 15);
        CHECK_EQ(int(back.checksum), 7);
        CHECK_EQ(int(back.type), 19);
        CHECK(back.dedup && back.rewrite && back.contentOrder == LE);
        CHECK_EQ(back.logicalBirth, uint64_t(1000));
        CHECK_EQ(back.physicalBirth, uint64_t(900));
        CHECK(back.cksum == bp.cksum);
        // Re-encoding the decoded pointer gives the same bytes.
        CHECK(OK(format::encodeBlockPointer(back, c)) == raw);
    }
    // Physical birth equal to the logical birth is stored as 0 (S07 §5).
    bp.physicalBirth = bp.logicalBirth;
    CHECK_EQ(OK(format::encodeBlockPointerWords(bp))[9], uint64_t(0));

    // Big-endian contents, indirect level, sha256.
    BlockPointer ind = bp;
    ind.dva[1] = ind.dva[2] = Dva{};
    ind.level = 3;
    ind.type = 10;
    ind.checksum = 8;
    ind.compression = 2;
    ind.psize = ind.lsize = 16384;
    ind.contentOrder = BE;
    ind.dedup = ind.rewrite = false;
    ind.fill = 12345;
    auto back = OK(format::finishBlockPointer(ind, BE));
    CHECK_EQ(int(back.level), 3);
    CHECK(back.contentOrder == BE);
    CHECK_EQ(back.fill, uint64_t(12345));
    CHECK_EQ(back.copies(), 1);
    CHECK_EQ(back.words[6] >> 63, uint64_t(0));

    // Holes: all zero, and with birth (S07 §4.11 example 4).
    auto zero = OK(format::encodeBlockPointerWords(format::holeBlockPointer()));
    CHECK(zero == (std::array<uint64_t, 16>{}));
    BlockPointer hb;
    hb.lsize = 131072;
    hb.type = 19;
    hb.logicalBirth = 0x5A1;
    hb.contentOrder = LE;   // B is not written for holes
    auto hw = OK(format::encodeBlockPointerWords(hb));
    CHECK_EQ(hw[6], uint64_t(0x00130000000000FFULL));
    CHECK_EQ(hw[10], uint64_t(0x5A1));
    auto hback = OK(format::finishBlockPointer(hb, BE));
    CHECK(hback.isHole());
    CHECK_EQ(hback.describe(), std::string("HOLE [L0 ZFS plain file] size=20000L birth=1441L"));

    // Embedded (S07 §4.11 example 3): decode → encode gives the same words.
    std::array<uint64_t, 16> ew{};
    ew[0] = 0x6C65687F12000000ULL;
    ew[1] = 0xE2FF0001000A6F6CULL;
    ew[2] = 0x50;
    ew[6] = 0x8013008F2A0001FFULL;
    ew[10] = 100;
    std::array<uint8_t, 128> eraw{};
    for (int i = 0; i < 16; ++i) codec::store64(eraw.data() + 8 * i, ew[size_t(i)], BE);
    auto ebp = OK(format::decodeBlockPointer(std::span<const uint8_t, 128>(eraw), BE));
    CHECK(OK(format::encodeBlockPointerWords(ebp)) == ew);
    CHECK(OK(format::encodeBlockPointer(ebp, BE)) == eraw);

    // Refusals.
    BlockPointer bad = bp;
    bad.lsize = 1000;   // not a multiple of 512
    CHECK_EQ(format::encodeBlockPointerWords(bad).error().code, UZFS_EINVAL);
    bad = bp;
    bad.dva[0].asize = 0;
    bad.dva[0].offset = 512;   // not a hole, no asize (check 6)
    CHECK_EQ(format::encodeBlockPointerWords(bad).error().code, UZFS_EINVAL);
    bad = bp;
    bad.type = 60;
    CHECK_EQ(format::encodeBlockPointerWords(bad).error().code, UZFS_EINVAL);
    bad = bp;
    bad.encrypted = true;
    CHECK_EQ(format::encodeBlockPointerWords(bad).error().code, UZFS_ENOTSUP);
}

// =============================================================================
// BlockWriter
// =============================================================================

TEST(write_block_writer_roundtrip) {
    Pool p(2, 12);
    write::BlockWriter::Params dp;
    dp.type = 23;   // zvol object: data
    dp.order = HOST;

    // Incompressible data, one copy: stored as is, verifies through the reader.
    auto data = pattern(16384, 1);
    BlockPointer a = OK(p.writer.write(data, dp, 10));
    CHECK(!a.isHole());
    CHECK_EQ(a.lsize, uint64_t(16384));
    CHECK_EQ(a.psize, uint64_t(16384));
    CHECK_EQ(int(a.compression), 2);
    CHECK_EQ(int(a.checksum), 7);
    CHECK_EQ(a.logicalBirth, uint64_t(10));
    CHECK_EQ(a.physicalBirth, uint64_t(0));
    CHECK_EQ(a.fill, uint64_t(1));
    CHECK(a.cksum == OK(codec::computeChecksum(codec::ChecksumAlgo::Fletcher4, data, HOST)));
    CHECK(*OK(p.reader.read(a)).bytes == data);
    CHECK_EQ(p.writer.chargedSize(a), uint64_t(16384));

    // lz4 and gzip: compressed only when it saves an allocation unit (S04 §3).
    for (uint8_t algo : {uint8_t(15), uint8_t(6), uint8_t(3)}) {
        write::BlockWriter::Params cp = dp;
        cp.compression = algo;
        auto text = compressible(65536, algo);
        BlockPointer c = OK(p.writer.write(text, cp, 11));
        CHECK_EQ(int(c.compression), int(algo));
        CHECK(c.psize < c.lsize);
        CHECK_EQ(c.psize % 512, uint64_t(0));
        CHECK_EQ(c.dva[0].asize, roundUp(c.psize, 4096));
        CHECK(*OK(p.reader.read(c)).bytes == text);
        BlockPointer u = OK(p.writer.write(data, cp, 11));   // does not compress
        CHECK_EQ(int(u.compression), 2);
        CHECK_EQ(u.psize, u.lsize);
    }
    // A block no larger than the allocation unit is never compressed.
    write::BlockWriter::Params small = dp;
    small.compression = 15;
    CHECK_EQ(int(OK(p.writer.write(compressible(4096, 1), small, 11)).compression), 2);

    // Zeros: a data block becomes a hole; level-0 metadata with compression
    // off is stored; an indirect block becomes a hole; a dnode block too.
    std::vector<uint8_t> z(8192, 0);
    CHECK(OK(p.writer.write(z, dp, 12)).isHole());
    write::BlockWriter::Params mp = dp;
    mp.type = 2;   // object array (metadata)
    BlockPointer m = OK(p.writer.write(z, mp, 12));
    CHECK(!m.isHole());
    CHECK(*OK(p.reader.read(m)).bytes == z);
    mp.compression = 6;   // with compression on: "empty" → hole (S04 value 4)
    CHECK(OK(p.writer.write(z, mp, 12)).isHole());
    write::BlockWriter::Params ip = dp;
    ip.level = 1;
    CHECK(OK(p.writer.write(std::vector<uint8_t>(16384, 0), ip, 12)).isHole());
    write::BlockWriter::Params np = dp;
    np.type = 10;
    CHECK(OK(p.writer.write(std::vector<uint8_t>(16384, 0), np, 12)).isHole());

    // Metadata never uses a checksum that is not metadata-capable (S02 §3).
    write::BlockWriter::Params f2 = dp;
    f2.checksum = 6;
    CHECK_EQ(int(OK(p.writer.write(data, f2, 12)).checksum), 6);
    f2.type = 2;
    CHECK_EQ(int(OK(p.writer.write(data, f2, 12)).checksum), 7);
    // sha256 for data, and big-endian contents.
    write::BlockWriter::Params sp = dp;
    sp.checksum = 8;
    sp.order = BE;
    BlockPointer s = OK(p.writer.write(data, sp, 12));
    CHECK(s.contentOrder == BE);
    CHECK(*OK(p.reader.read(s)).bytes == data);

    // Fill counts from the contents (S07 §4.5): indirect = sum over entries.
    std::vector<uint8_t> ind(4096, 0);
    for (int i = 0; i < 3; ++i) {
        BlockPointer child = a;
        child.fill = uint64_t(i + 5);
        auto raw = OK(format::encodeBlockPointer(child, HOST));
        std::memcpy(ind.data() + 128 * (i * 7), raw.data(), 128);
    }
    write::BlockWriter::Params lp = dp;
    lp.level = 1;
    CHECK_EQ(OK(p.writer.write(ind, lp, 13)).fill, uint64_t(5 + 6 + 7));

    // Two copies on two vdevs; both verify.
    write::BlockWriter::Params two = dp;
    two.copies = 2;
    BlockPointer d2 = OK(p.writer.write(data, two, 14));
    CHECK_EQ(d2.copies(), 2);
    CHECK(d2.dva[0].vdev != d2.dva[1].vdev);
    CHECK(p.root.top(d2.dva[1].vdev).blocks.at(d2.dva[1].offset) == data);
    CHECK_EQ(p.writer.chargedSize(d2), uint64_t(2 * 16384));

    // Frees: immediate for a block born in the freeing txg, else deferred.
    p.writer.free(d2, 14);
    p.writer.free(a, 15);
    p.writer.free(format::holeBlockPointer(), 15);   // nothing
    CHECK_EQ(p.space.freed.size(), size_t(3));
    CHECK(p.space.freed[0].immediate && p.space.freed[1].immediate);
    CHECK(!p.space.freed[2].immediate);
    CHECK(p.space.errors.empty());

    // In-place rewrite (S16 §5.6 rule 2): same psize and copies, born in txg.
    BlockPointer r0 = OK(p.writer.write(data, dp, 20));
    auto data2 = pattern(16384, 2);
    auto rw = OK(p.writer.rewrite(r0, data2, dp, 20, true));
    CHECK(rw.inPlace);
    CHECK_EQ(rw.bp.dva[0].offset, r0.dva[0].offset);
    CHECK_EQ(rw.bp.logicalBirth, uint64_t(20));
    CHECK(*OK(p.reader.read(rw.bp)).bytes == data2);
    // Not in place: another txg, or not allowed, or a different size.
    CHECK(!OK(p.writer.rewrite(rw.bp, data, dp, 21, true)).inPlace);
    CHECK(!OK(p.writer.rewrite(rw.bp, data, dp, 20, false)).inPlace);
    write::BlockWriter::Params cz = dp;
    cz.compression = 15;
    CHECK(!OK(p.writer.rewrite(rw.bp, compressible(16384, 3), cz, 20, true)).inPlace);
    // Rewriting with zeros gives a hole.
    auto rz = OK(p.writer.rewrite(rw.bp, std::vector<uint8_t>(16384, 0), dp, 20, true));
    CHECK(rz.bp.isHole() && !rz.inPlace);

    // Invalid requests.
    write::BlockWriter::Params bad = dp;
    bad.compression = 1;   // "on" is a property value, not stored (S04 §2)
    CHECK(!p.writer.write(data, bad, 30).ok());
    bad = dp;
    bad.checksum = 3;      // embedded kind
    CHECK(!p.writer.write(data, bad, 30).ok());
    CHECK(!p.writer.write(std::vector<uint8_t>(1000, 1), dp, 30).ok());
}

TEST(write_block_writer_raidz_charged_size) {
    // S16 §5.9.1: dsize = asize/512 × ⌊2^17 / (A(2^17)/512)⌋.  A vdev whose
    // 128 KiB block takes 1.5× its size (raidz-like) charges 2/3 of asize.
    struct Wide : MemTop {
        using MemTop::MemTop;
        uint64_t allocatedSize(uint64_t psize) const override { return roundUp(psize, 512) * 3 / 2; }
    };
    MemRoot root(0, 9);
    root.add(std::make_unique<Wide>(0, 9, uint64_t(1) << 30));
    MemSpace space(root);
    write::BlockWriter w(root, space);
    BlockPointer bp;
    bp.dva[0] = Dva{0, 0, 196608, false};   // a 128 KiB block on that vdev
    bp.lsize = bp.psize = 131072;
    CHECK_EQ(w.chargedSize(OK(format::finishBlockPointer(bp, HOST))), uint64_t(384 * 341));
}

// =============================================================================
// Writable object sets
// =============================================================================

TEST(write_objset_create_sync_reopen) {
    Pool p;
    auto os = OK(write::WritableObjectSet::create(dmu::kObjsetTypeZvol, p.reader));
    CHECK(os->dirty());
    CHECK_EQ(os->type(), dmu::kObjsetTypeZvol);

    // Object 1: 4 KiB blocks, indirect shift 12 (32 pointers per indirect
    // block): 1 level holds 3 blocks, 2 levels 96, 3 levels 3072, 4 levels 98304.
    OK(os->createObjectAt(1, 23, 4096, 0, 0, 12));
    std::map<uint64_t, std::vector<uint8_t>> expect;   // offset → bytes
    auto put = [&](uint64_t off, std::vector<uint8_t> bytes) {
        OK(os->write(1, off, bytes));
        expect[off] = std::move(bytes);
    };
    put(0, pattern(3 * 4096, 1));            // level 1 (one level)
    CHECK_EQ(int(OK(os->info(1)).levels), 1);
    put(50 * 4096 + 100, pattern(10000, 2)); // two levels (one indirect level)
    CHECK_EQ(int(OK(os->info(1)).levels), 2);
    put(2000 * 4096, pattern(4096, 3));      // three levels
    CHECK_EQ(int(OK(os->info(1)).levels), 3);
    put(5000ULL * 4096 + 7, pattern(20000, 4));   // four levels: three indirect levels
    CHECK_EQ(int(OK(os->info(1)).levels), 4);
    // Reads see the dirty state.
    std::vector<uint8_t> got(10000);
    OK(os->read(1, 50 * 4096 + 100, got));
    CHECK(got == expect[50 * 4096 + 100]);

    // Object 2: a metadata object with a bonus, one block of 512 bytes.
    OK(os->createObjectAt(2, 24, 512, 0xC3, 100));
    OK(os->write(2, 0, pattern(300, 9)));
    std::vector<uint8_t> bonus(100);
    for (int i = 0; i < 100; ++i) bonus[size_t(i)] = uint8_t(i + 1);
    OK(os->setBonus(2, bonus));

    const BlockPointer root = OK(os->sync(100, p.writer));
    CHECK(!os->dirty());
    CHECK(!root.isHole());
    CHECK_EQ(int(root.type), 11);
    CHECK_EQ(root.lsize, uint64_t(2048));   // S09 §4.2: V2 without project_quota
    CHECK_EQ(root.fill, uint64_t(2));       // two allocated objects (S09 §5)
    CHECK_EQ(root.logicalBirth, uint64_t(100));
    Walk w = checkPool(p, root, __LINE__);

    // Accounting of the first sync = everything referenced (S16 §5.9).
    auto acct = os->takeAccounting();
    CHECK_EQ(acct.used, int64_t(w.charged));
    CHECK_EQ(acct.compressed, int64_t(w.compressed));
    CHECK_EQ(acct.uncompressed, int64_t(w.uncompressed));
    CHECK_EQ(os->takeAccounting().used, int64_t(0));

    // Reopen through the M1 read path.
    auto ro = OK(dmu::ObjectSet::open(p.reader, root));
    CHECK_EQ(ro->type(), dmu::kObjsetTypeZvol);
    CHECK_EQ(ro->flags(), uint64_t(0));
    CHECK_EQ(int(ro->metaDnode().levels), 6);   // S09 §2.2 for datasets
    auto d1 = OK(ro->dnode(1));
    CHECK_EQ(int(d1.info().levels), 4);
    CHECK_EQ(d1.info().maxBlockId, (5000ULL * 4096 + 7 + 20000 - 1) / 4096);
    CHECK_EQ(int(d1.info().indirectShift), 12);
    CHECK(d1.info().flags & dmu::DnodeInfo::kFlagUsedBytes);
    for (const auto& [off, bytes] : expect) CHECK(readAll(*ro, 1, off, bytes.size()) == bytes);
    CHECK(readAll(*ro, 1, 10 * 4096, 4096) == std::vector<uint8_t>(4096, 0));   // never written
    CHECK(readAll(*ro, 1, 3000 * 4096, 8192) == std::vector<uint8_t>(8192, 0)); // hole at level 1
    auto d2 = OK(ro->dnode(2));
    CHECK(d2.info().bonus == bonus);
    CHECK_EQ(int(d2.info().bonusType), 0xC3);
    CHECK_EQ(int(d2.info().nblkptr), 2);   // 100 bonus bytes leave room for 2 pointers (S10 §2.2)
    auto b2 = readAll(*ro, 2, 0, 512);
    CHECK(std::equal(b2.begin(), b2.begin() + 300, pattern(300, 9).begin()));
    CHECK(!ro->dnode(3).ok());
    CHECK_EQ(p.reader.stats().checksumErrors, uint64_t(0));

    // A sync with nothing dirty writes nothing.
    const size_t live = p.space.live.size();
    CHECK(OK(os->sync(101, p.writer)).cksum == root.cksum);
    CHECK_EQ(p.space.live.size(), live);
}

TEST(write_objset_overwrite_free_and_reopen) {
    Pool p(1, 12);
    auto os = OK(write::WritableObjectSet::create(dmu::kObjsetTypeZvol, p.reader));
    OK(os->createObjectAt(1, 23, 8192, 0, 0, 12));   // 32 pointers per indirect block
    const uint64_t blocks = 300;                     // two levels of indirection
    std::vector<uint8_t> image(blocks * 8192);
    for (uint64_t b = 0; b < blocks; ++b) {
        auto bytes = pattern(8192, uint32_t(b));
        std::memcpy(image.data() + b * 8192, bytes.data(), 8192);
    }
    OK(os->write(1, 0, image));
    BlockPointer root = OK(os->sync(10, p.writer));
    const Walk w1 = checkPool(p, root, __LINE__);
    (void)os->takeAccounting();

    // Next txg: overwrite blocks, punch holes (partial and whole blocks, a
    // whole indirect span), zero a block by writing zeros.
    auto over = pattern(8192 * 2 + 100, 77);
    OK(os->write(1, 5 * 8192 - 50, over));
    std::memcpy(image.data() + 5 * 8192 - 50, over.data(), over.size());
    OK(os->freeRange(1, 20 * 8192 + 1000, 3 * 8192));           // partial head and tail
    std::fill(image.begin() + 20 * 8192 + 1000, image.begin() + 23 * 8192 + 1000, 0);
    OK(os->freeRange(1, 64 * 8192, 64 * 8192));                // two whole level-1 spans
    std::fill(image.begin() + 64 * 8192, image.begin() + 128 * 8192, 0);
    OK(os->write(1, 200 * 8192, std::vector<uint8_t>(8192, 0)));   // all-zero data → hole
    std::fill(image.begin() + 200 * 8192, image.begin() + 201 * 8192, 0);
    OK(os->freeRange(1, 290 * 8192, ~uint64_t(0)));            // to the end
    std::fill(image.begin() + 290 * 8192, image.end(), 0);
    // Free, then write again into the freed range.
    auto again = pattern(4096, 5);
    OK(os->write(1, 70 * 8192 + 4096, again));
    std::memcpy(image.data() + 70 * 8192 + 4096, again.data(), again.size());

    std::vector<uint8_t> view(image.size());
    OK(os->read(1, 0, view));
    CHECK(view == image);

    const size_t freesBefore = p.space.freed.size();
    root = OK(os->sync(11, p.writer));
    const Walk w2 = checkPool(p, root, __LINE__);   // old blocks gone, no double frees
    checkFreeTiming(p, __LINE__);
    CHECK(p.space.freed.size() > freesBefore + 64);
    for (size_t i = freesBefore; i < p.space.freed.size(); ++i) CHECK(!p.space.freed[i].immediate);   // born in txg 10

    auto acct = os->takeAccounting();
    CHECK_EQ(acct.used, int64_t(w2.charged) - int64_t(w1.charged));
    CHECK_EQ(acct.compressed, int64_t(w2.compressed) - int64_t(w1.compressed));
    CHECK_EQ(acct.uncompressed, int64_t(w2.uncompressed) - int64_t(w1.uncompressed));

    auto ro = OK(dmu::ObjectSet::open(p.reader, root));
    CHECK(readAll(*ro, 1, 0, image.size()) == image);
    // Reopen for writing on the new root and keep going.
    auto os2 = OK(write::WritableObjectSet::open(root, p.reader));
    std::vector<uint8_t> v2(image.size());
    OK(os2->read(1, 0, v2));
    CHECK(v2 == image);
    OK(os2->write(1, 100 * 8192, pattern(8192, 1000)));
    std::memcpy(image.data() + 100 * 8192, pattern(8192, 1000).data(), 8192);
    root = OK(os2->sync(12, p.writer));
    checkPool(p, root, __LINE__);
    checkFreeTiming(p, __LINE__);
    auto ro2 = OK(dmu::ObjectSet::open(p.reader, root));
    CHECK(readAll(*ro2, 1, 0, image.size()) == image);

    // Destroying the object frees every block it had.
    OK(os2->destroyObject(1));
    CHECK(!os2->info(1).ok());
    root = OK(os2->sync(13, p.writer));
    checkPool(p, root, __LINE__);
    auto ro3 = OK(dmu::ObjectSet::open(p.reader, root));
    CHECK(!ro3->dnode(1).ok());
    CHECK(ro3->empty());
    CHECK_EQ(root.fill, uint64_t(0));
}

TEST(write_objset_sync_passes) {
    Pool p;
    auto os = OK(write::WritableObjectSet::create(dmu::kObjsetTypeMeta, p.reader));
    OK(os->createObjectAt(1, 2, 4096, 0, 0, 14));
    OK(os->write(1, 0, pattern(4096 * 40, 1)));
    BlockPointer r1 = OK(os->sync(4, p.writer));    // pass 1
    CHECK_EQ(os->syncPass(), uint64_t(1));
    checkPool(p, r1, __LINE__);
    (void)os->takeAccounting();

    // Pass 2 of the same txg: a block changes again at the same size; it and
    // its ancestors are rewritten in place (S16 §5.6 rule 2).
    const auto liveBefore = p.space.live;
    OK(os->write(1, 7 * 4096 + 10, pattern(100, 2)));
    BlockPointer r2 = OK(os->sync(4, p.writer));
    CHECK_EQ(os->syncPass(), uint64_t(2));
    CHECK_EQ(r2.dva[0].offset, r1.dva[0].offset);   // root rewritten in place
    CHECK(r2.cksum != r1.cksum);
    CHECK(p.space.live == liveBefore);               // nothing allocated or freed
    auto acct = os->takeAccounting();
    CHECK_EQ(acct.used, int64_t(0));
    checkPool(p, r2, __LINE__);

    // Pass 3: a block that was a hole becomes data (new allocation), a block
    // born in pass 1 is punched (freed at once: born in this txg).
    const size_t frees = p.space.freed.size();
    OK(os->write(1, 60 * 4096, pattern(4096, 3)));
    OK(os->freeRange(1, 3 * 4096, 4096));
    BlockPointer r3 = OK(os->sync(4, p.writer));
    checkPool(p, r3, __LINE__);
    checkFreeTiming(p, __LINE__);
    CHECK(p.space.freed.size() > frees);
    CHECK(p.space.freed.back().immediate);

    // The next txg starts at pass 1 again: no in-place rewrite of txg-4 blocks.
    OK(os->write(1, 0, pattern(10, 4)));
    BlockPointer r4 = OK(os->sync(5, p.writer));
    CHECK_EQ(os->syncPass(), uint64_t(1));
    CHECK(r4.dva[0].offset != r3.dva[0].offset);
    checkPool(p, r4, __LINE__);
    checkFreeTiming(p, __LINE__);

    auto ro = OK(dmu::ObjectSet::open(p.reader, r4));
    auto expect = pattern(4096 * 40, 1);
    std::memcpy(expect.data() + 7 * 4096 + 10, pattern(100, 2).data(), 100);
    std::fill(expect.begin() + 3 * 4096, expect.begin() + 4 * 4096, 0);
    std::memcpy(expect.data(), pattern(10, 4).data(), 10);
    CHECK(readAll(*ro, 1, 0, expect.size()) == expect);
    CHECK(readAll(*ro, 1, 60 * 4096, 4096) == pattern(4096, 3));
    CHECK(!os->sync(3, p.writer).ok());   // txgs never go backwards
}

TEST(write_objset_many_objects_mos) {
    Pool p;
    auto os = OK(write::WritableObjectSet::create(dmu::kObjsetTypeMeta, p.reader));
    // MOS meta-dnode starts with one level (S09 §2.2) and grows: 3 dnode
    // blocks of 32 slots fit in one level, 200 objects need two.
    std::vector<uint64_t> ids;
    for (int i = 0; i < 200; ++i) {
        uint64_t n = OK(os->createObject(uint8_t(i % 2 ? 2 : 0xC4), 512, 0, uint16_t(i % 3 == 0 ? 8 : 0)));
        ids.push_back(n);
        OK(os->write(n, 0, pattern(512, uint32_t(n))));
        if (i % 3 == 0) {
            std::vector<uint8_t> b(8, uint8_t(n));
            OK(os->setBonus(n, b));
        }
    }
    CHECK_EQ(ids.front(), uint64_t(1));   // object 0 is never allocated
    CHECK_EQ(ids.back(), uint64_t(200));
    CHECK(!os->createObjectAt(5, 2, 512, 0, 0).ok());   // exists
    BlockPointer root = OK(os->sync(4, p.writer));
    CHECK_EQ(root.fill, uint64_t(200));
    checkPool(p, root, __LINE__);
    auto ro = OK(dmu::ObjectSet::open(p.reader, root));
    CHECK_EQ(int(ro->metaDnode().levels), 2);
    size_t count = 0;
    OK(ro->forEachObject([&](const dmu::DnodeInfo& d) {
        ++count;
        CHECK(readAll(*ro, d.object, 0, 512) == pattern(512, uint32_t(d.object)));
        if (d.bonusLength) CHECK(d.bonus == std::vector<uint8_t>(8, uint8_t(d.object)));
        return true;
    }));
    CHECK_EQ(count, size_t(200));

    // Destroy some; their numbers are reused only after the sync.
    for (uint64_t n : {3, 4, 150}) OK(os->destroyObject(n));
    CHECK_EQ(OK(os->createObject(2, 512, 0, 0)), uint64_t(201));
    root = OK(os->sync(5, p.writer));
    checkPool(p, root, __LINE__);
    checkFreeTiming(p, __LINE__);
    CHECK_EQ(root.fill, uint64_t(198));
    CHECK_EQ(OK(os->createObject(2, 512, 0, 0)), uint64_t(3));
    CHECK_EQ(OK(os->createObject(2, 512, 0, 0)), uint64_t(4));
    root = OK(os->sync(6, p.writer));
    checkPool(p, root, __LINE__);
    auto ro2 = OK(dmu::ObjectSet::open(p.reader, root));
    CHECK(!ro2->dnode(150).ok());
    CHECK(ro2->dnode(3).ok());
    CHECK(readAll(*ro2, 3, 0, 512) == std::vector<uint8_t>(512, 0));

    // Reopened writable set allocates past the existing objects.
    auto os2 = OK(write::WritableObjectSet::open(root, p.reader));
    CHECK_EQ(OK(os2->createObject(2, 512, 0, 0)), uint64_t(150));
    CHECK_EQ(OK(os2->info(8)).type, uint8_t(2));
    CHECK(OK(os2->bonus(8)).empty());
    CHECK(OK(os2->bonus(1)) == std::vector<uint8_t>(8, 1));
}

TEST(write_objset_block_size_and_errors) {
    Pool p;
    auto os = OK(write::WritableObjectSet::create(dmu::kObjsetTypeZfs, p.reader));
    OK(os->createObjectAt(1, 0xC4, 512, 0, 0));
    OK(os->write(1, 0, pattern(512, 1)));
    OK(os->write(1, 512, pattern(10, 1)));   // power-of-two block size: the object grows
    // Grow the single block (S10 §4.5) to a non-power-of-two size.
    OK(os->createObjectAt(2, 0xC4, 512, 0, 0));
    OK(os->write(2, 0, pattern(512, 2)));
    OK(os->setBlockSize(2, 1536));
    CHECK(!os->write(2, 1536, pattern(10, 1)).ok());   // one block only (S10 §4.2)
    OK(os->write(2, 1000, pattern(536, 3)));
    BlockPointer root = OK(os->sync(7, p.writer));
    checkPool(p, root, __LINE__);
    auto ro = OK(dmu::ObjectSet::open(p.reader, root));
    auto got = readAll(*ro, 2, 0, 1536);
    CHECK(std::equal(got.begin(), got.begin() + 512, pattern(512, 2).begin()));
    CHECK(std::equal(got.begin() + 1000, got.end(), pattern(536, 3).begin()));
    CHECK_EQ(OK(ro->dnode(2)).info().dataBlockSize, uint32_t(1536));
    CHECK(!os->setBlockSize(1, 4096).ok());   // object 1 has two blocks now

    // Argument checks.
    CHECK(!os->createObjectAt(3, 0xC4, 1000, 0, 0).ok());        // not a multiple of 512
    CHECK(!os->createObjectAt(3, 0xC4, 512, 0, 0, 9).ok());      // shift below 12
    CHECK(!os->createObjectAt(3, 10, 512, 0, 0).ok());           // DMU dnode
    CHECK(!os->createObjectAt(3, 0xC4, 512, 0, 400).ok());       // large dnode needed
    CHECK(!os->createObjectAt(0, 0xC4, 512, 0, 0).ok());
    CHECK(!os->read(9, 0, std::span<uint8_t>()).ok());
    std::vector<uint8_t> big(2048);
    CHECK(!os->read(2, 0, big).ok());                            // past the last block
    CHECK(!os->setBonus(1, std::vector<uint8_t>(65)).ok());      // 3 pointers: 64 bytes
    CHECK(!write::WritableObjectSet::open(format::holeBlockPointer(), p.reader).ok());
    CHECK(!write::WritableObjectSet::create(0, p.reader).ok());
    // Root size class: grows, never shrinks.
    CHECK(!os->setRootSize(1024).ok());
    OK(os->setRootSize(4096));
    CHECK(os->dirty());
    root = OK(os->sync(8, p.writer));
    CHECK_EQ(root.lsize, uint64_t(4096));
    checkPool(p, root, __LINE__);
}

TEST(write_objset_policy_compression_copies) {
    Pool p(2, 9);
    auto os = OK(write::WritableObjectSet::create(dmu::kObjsetTypeZvol, p.reader));
    write::WritableObjectSet::Policy pol;
    pol.dataCompression = 15;
    pol.metadataCompression = 6;   // gzip-2
    pol.metadataCopies = 2;
    os->setPolicy(pol);
    OK(os->createObjectAt(1, 23, 16384, 0, 0, 17));
    std::vector<uint8_t> img;
    for (int b = 0; b < 8; ++b) {
        auto c = compressible(16384, uint32_t(b));
        img.insert(img.end(), c.begin(), c.end());
    }
    OK(os->write(1, 0, img));
    OK(os->write(1, 4ULL << 20, pattern(16384, 9)));   // forces an indirect level
    BlockPointer root = OK(os->sync(9, p.writer));
    CHECK_EQ(root.copies(), 2);
    CHECK_EQ(int(root.compression), 6);
    Walk w = checkPool(p, root, __LINE__);
    CHECK(w.compressed < w.uncompressed);
    auto ro = OK(dmu::ObjectSet::open(p.reader, root));
    CHECK(readAll(*ro, 1, 0, img.size()) == img);
    CHECK(readAll(*ro, 1, 4ULL << 20, 16384) == pattern(16384, 9));
    auto acct = os->takeAccounting();
    CHECK_EQ(acct.used, int64_t(w.charged));
    CHECK_EQ(acct.uncompressed, int64_t(w.uncompressed));

    // A kill handler sees every killed block instead of the space manager.
    std::vector<BlockPointer> killed;
    os->setKillHandler([&](const BlockPointer& bp, uint64_t txg) {
        CHECK_EQ(txg, uint64_t(10));
        killed.push_back(bp);
    });
    const size_t frees = p.space.freed.size();
    OK(os->write(1, 0, pattern(16384, 4)));
    OK(os->sync(10, p.writer));
    CHECK(!killed.empty());
    CHECK_EQ(p.space.freed.size(), frees);
}

TEST(write_objset_grow_levels_over_synced_tree) {
    Pool p;
    auto os = OK(write::WritableObjectSet::create(dmu::kObjsetTypeZvol, p.reader));
    OK(os->createObjectAt(1, 23, 4096, 0, 0, 12));   // 32 pointers per indirect block
    OK(os->createObjectAt(2, 23, 4096, 0, 0, 12));
    auto a = pattern(2 * 4096, 1);
    OK(os->write(1, 0, a));
    OK(os->write(2, 0, a));
    BlockPointer root = OK(os->sync(4, p.writer));
    checkPool(p, root, __LINE__);

    // One level → three: the synced top pointers move under two new
    // indirect blocks (S10 §4.5) and keep their births.
    auto b = pattern(4096, 2);
    OK(os->write(1, 100 * 4096, b));
    CHECK_EQ(int(OK(os->info(1)).levels), 3);
    std::vector<uint8_t> got(2 * 4096);
    OK(os->read(1, 0, got));   // read through the pending indirect blocks
    CHECK(got == a);
    // Object 2 grows too and is then destroyed in the same txg: its old
    // blocks, reachable only through pending indirect blocks, are freed.
    OK(os->write(2, 50 * 4096, b));
    OK(os->destroyObject(2));
    root = OK(os->sync(5, p.writer));
    checkPool(p, root, __LINE__);
    checkFreeTiming(p, __LINE__);
    auto ro = OK(dmu::ObjectSet::open(p.reader, root));
    auto d1 = OK(ro->dnode(1));
    CHECK_EQ(int(d1.info().levels), 3);
    CHECK(OK(d1.read(0, a.size())) == a);
    CHECK(OK(d1.read(100 * 4096, 4096)) == b);
    CHECK(!ro->dnode(2).ok());
    // The level-0 pointers of txg 4 survived the move unchanged.
    auto l1 = OK(d1.block(1, 0));
    auto first = OK(format::decodeBlockPointer(std::span<const uint8_t, 128>(l1.data(), 128), l1.order));
    CHECK_EQ(first.logicalBirth, uint64_t(4));

    // Growth again, in a set reopened from disk, in two sync passes.
    auto os2 = OK(write::WritableObjectSet::open(root, p.reader));
    OK(os2->write(1, 5000 * 4096, b));
    root = OK(os2->sync(6, p.writer));
    OK(os2->write(1, 5001 * 4096, b));
    root = OK(os2->sync(6, p.writer));
    checkPool(p, root, __LINE__);
    checkFreeTiming(p, __LINE__);
    auto ro2 = OK(dmu::ObjectSet::open(p.reader, root));
    auto d = OK(ro2->dnode(1));
    CHECK_EQ(int(d.info().levels), 4);
    CHECK(OK(d.read(0, a.size())) == a);
    CHECK(OK(d.read(100 * 4096, 4096)) == b);
    CHECK(OK(d.read(5000 * 4096, 8192)) == [&] { auto v = b; v.insert(v.end(), b.begin(), b.end()); return v; }());
}

// =============================================================================
// Pools written by stock software: hole_birth, embedded_data, V3 roots
// (S03 §10.3, §10.4.1, §10.4.2, §10.4.13)
// =============================================================================

namespace {

constexpr uint8_t kZvolType = 23;

// Block pointer `entry` of the level-`level` block `id` of an object, as stored.
BlockPointer entryOf(dmu::ObjectSet& os, uint64_t object, int level, uint64_t id, size_t entry) {
    auto d = os.dnode(object);
    if (!d) {
        uzt::fail(__FILE__, __LINE__, d.error().message);
        return {};
    }
    auto blk = d->block(level, id);
    if (!blk) {
        uzt::fail(__FILE__, __LINE__, blk.error().message);
        return {};
    }
    auto bp = format::decodeBlockPointer(std::span<const uint8_t, 128>(blk->data() + entry * 128, 128), blk->order);
    if (!bp) uzt::fail(__FILE__, __LINE__, bp.error().message);
    return *bp;
}

std::array<uint8_t, 128> rawEntry(dmu::ObjectSet& os, uint64_t object, int level, uint64_t id, size_t entry) {
    std::array<uint8_t, 128> r{};
    auto d = os.dnode(object);
    if (!d) return r;
    auto blk = d->block(level, id);
    if (!blk) return r;
    std::memcpy(r.data(), blk->data() + entry * 128, 128);
    return r;
}

// A hole with birth: lsize, type, level and birth set, nothing else (S07 §4.6).
void checkBirthHole(const BlockPointer& bp, uint64_t birth, uint8_t level, uint64_t lsize, uint8_t type, int line) {
    if (!bp.isHole()) return uzt::fail(__FILE__, line, "not a hole: " + bp.describe());
    if (bp.logicalBirth != birth)
        return uzt::fail(__FILE__, line, "hole birth " + std::to_string(bp.logicalBirth) + ", expected " + std::to_string(birth));
    if (birth == 0) {
        for (uint64_t word : bp.words)
            if (word) return uzt::fail(__FILE__, line, "birth-0 hole is not all zero");
        return;
    }
    if (bp.level != level || bp.lsize != lsize || bp.type != type)
        return uzt::fail(__FILE__, line, "hole fields: " + bp.describe());
    for (int i = 0; i < 16; ++i)
        if (i != 6 && i != 10 && bp.words[size_t(i)] != 0) return uzt::fail(__FILE__, line, "hole word " + std::to_string(i) + " not 0");
    if (bp.words[6] >> 63) uzt::fail(__FILE__, line, "hole with birth has B = 1");
}

write::WritableObjectSet::Policy holeBirthPolicy() {
    write::WritableObjectSet::Policy pol;
    pol.metadataCompression = 3;   // lzjb
    pol.holeBirth = true;
    return pol;
}

// An embedded block pointer (S07 §2.6, §4.7) for `contents`, compressed with lz4.
BlockPointer makeEmbedded(std::span<const uint8_t> contents, uint8_t type, uint64_t birth, int line) {
    std::vector<uint8_t> payload(format::kEmbeddedPayloadMax);
    auto n = codec::compress(15, contents, payload);
    if (!n || *n == 0 || *n > format::kEmbeddedPayloadMax) {
        uzt::fail(__FILE__, line, "contents do not compress to an embedded payload");
        return {};
    }
    BlockPointer bp;
    bp.embedded = true;
    bp.embeddedType = format::kEmbeddedData;
    bp.lsize = contents.size();
    bp.psize = *n;
    bp.compression = 15;
    bp.type = type;
    bp.level = 0;
    bp.contentOrder = HOST;
    bp.logicalBirth = birth;
    static constexpr int kWords[14] = {0, 1, 2, 3, 4, 5, 7, 8, 9, 11, 12, 13, 14, 15};
    for (size_t i = 0; i < *n; ++i) bp.words[size_t(kWords[i / 8])] |= uint64_t(payload[i]) << (8 * (i % 8));
    return ok(format::finishBlockPointer(bp, HOST), line);
}

std::vector<uint8_t> smallContents(size_t n, uint8_t tag) {
    std::vector<uint8_t> v(n, 0);
    const char* text = "embedded block contents ";
    for (size_t i = 0; text[i]; ++i) v[i] = uint8_t(text[i]);
    v[30] = tag;
    return v;
}

dmu::DnodeInfo plainDnode(uint64_t object, uint8_t type, uint32_t dataBlockSize, uint8_t shift, uint8_t levels) {
    dmu::DnodeInfo d;
    d.object = object;
    d.type = type;
    d.indirectShift = shift;
    d.levels = levels;
    d.nblkptr = 3;
    d.dataBlockSize = dataBlockSize;
    d.flags = dmu::DnodeInfo::kFlagUsedBytes;
    d.blkptr.assign(3, format::holeBlockPointer());
    d.order = HOST;
    return d;
}

// An object set as stock software would leave it: one dnode block holding
// `objects` (numbers < 32), a V3 root (S09 §2.1) with user/group/project-used
// dnodes that each own a block, and the given flags.
struct ForeignSet {
    BlockPointer root;
    std::vector<uint8_t> rootBytes;
};
ForeignSet buildForeignSet(Pool& p, uint64_t txg, const std::vector<dmu::DnodeInfo>& objects, uint64_t type,
                           uint64_t flags, int line) {
    write::BlockWriter::Params bp;
    bp.order = HOST;
    std::vector<uint8_t> dnodes(16384, 0);
    for (const auto& d : objects)
        ok(dmu::encodeDnode(d, std::span<uint8_t>(dnodes.data() + d.object * 512, 512 * d.slots()), HOST), line);
    bp.type = format::objtype::kDnode;
    const BlockPointer dnodeBlock = ok(p.writer.write(dnodes, bp, txg), line);

    dmu::DnodeInfo meta = plainDnode(0, format::objtype::kDnode, 16384, 17, 1);
    meta.blkptr[0] = dnodeBlock;
    meta.used = dnodeBlock.totalAsize();
    std::vector<uint8_t> root(4096, 0);
    ok(dmu::encodeDnode(meta, std::span<uint8_t>(root.data(), 512), HOST), line);
    codec::store64(root.data() + 704, type, HOST);
    codec::store64(root.data() + 712, flags, HOST);
    for (int i = 0; i < 3; ++i) {   // objects −1, −2, −3: type 39 (S09 §3.4), one block each
        bp.type = 39;
        const BlockPointer acct = ok(p.writer.write(pattern(512, 900 + uint32_t(i)), bp, txg), line);
        dmu::DnodeInfo a = plainDnode(0, 39, 512, 17, 1);
        a.blkptr[0] = acct;
        a.used = acct.totalAsize();
        ok(dmu::encodeDnode(a, std::span<uint8_t>(root.data() + 1024 + 512 * i, 512), HOST), line);
    }
    for (size_t i = 720; i < 784; ++i) root[i] = uint8_t(i);   // something in the MAC fields
    std::memset(root.data() + 512, 0x5A, 192);                // and in the intent-log header
    bp.type = format::objtype::kObjset;
    return {ok(p.writer.write(root, bp, txg), line), root};
}

} // namespace

TEST(write_objset_hole_birth_frees_zeros_truncation) {
    Pool p(1, 9);
    auto os = OK(write::WritableObjectSet::create(dmu::kObjsetTypeZvol, p.reader));
    os->setPolicy(holeBirthPolicy());
    // 8 KiB data blocks, 4 KiB indirect blocks (32 pointers): 100 blocks need
    // three levels (S10 §4.3: 3 × 32 = 96 < 100).
    OK(os->createObjectAt(1, kZvolType, 8192, 0, 0, 12));
    OK(os->createObjectAt(2, kZvolType, 8192, 0, 0, 12));
    std::vector<uint8_t> image(100 * 8192);
    for (uint64_t b = 0; b < 100; ++b) std::memcpy(image.data() + b * 8192, pattern(8192, uint32_t(b)).data(), 8192);
    OK(os->write(1, 0, image));
    OK(os->write(2, 0, pattern(8192, 1)));
    OK(os->write(2, 20 * 8192, pattern(8192, 2)));
    BlockPointer root = OK(os->sync(10, p.writer));
    const Walk w1 = checkPool(p, root, __LINE__);
    (void)os->takeAccounting();

    // txg 11.
    OK(os->write(1, 5 * 8192, std::vector<uint8_t>(8192, 0)));   // zeros over data: stored as nothing
    std::fill(image.begin() + 5 * 8192, image.begin() + 6 * 8192, 0);
    OK(os->freeRange(1, 7 * 8192, 8192));                         // one block
    std::fill(image.begin() + 7 * 8192, image.begin() + 8 * 8192, 0);
    OK(os->freeRange(1, 9 * 8192 + 100, 200));                    // inside a block: no hole
    std::fill(image.begin() + 9 * 8192 + 100, image.begin() + 9 * 8192 + 300, 0);
    OK(os->freeRange(1, 32 * 8192, 32 * 8192));                   // the whole level-1 block 1
    std::fill(image.begin() + 32 * 8192, image.begin() + 64 * 8192, 0);
    OK(os->freeRange(1, 90 * 8192, ~uint64_t(0)));                // truncation
    std::fill(image.begin() + 90 * 8192, image.end(), 0);
    // Object 2: never-written blocks stay birth-0 holes, written ones get births.
    OK(os->write(2, 5 * 8192, std::vector<uint8_t>(8192, 0)));
    OK(os->freeRange(2, 10 * 8192, 8192));
    OK(os->write(2, 0, std::vector<uint8_t>(8192, 0)));
    root = OK(os->sync(11, p.writer));
    const Walk w2 = checkPool(p, root, __LINE__);
    checkFreeTiming(p, __LINE__);
    auto acct = os->takeAccounting();
    CHECK_EQ(acct.used, int64_t(w2.charged) - int64_t(w1.charged));
    CHECK_EQ(acct.uncompressed, int64_t(w2.uncompressed) - int64_t(w1.uncompressed));

    auto ro = OK(dmu::ObjectSet::open(p.reader, root));
    CHECK(readAll(*ro, 1, 0, image.size()) == image);
    CHECK_EQ(int(OK(ro->dnode(1)).info().levels), 3);
    checkBirthHole(entryOf(*ro, 1, 1, 0, 5), 11, 0, 8192, kZvolType, __LINE__);   // zeros
    checkBirthHole(entryOf(*ro, 1, 1, 0, 7), 11, 0, 8192, kZvolType, __LINE__);   // freed
    CHECK(!entryOf(*ro, 1, 1, 0, 9).isHole());
    checkBirthHole(entryOf(*ro, 1, 2, 0, 1), 11, 1, 4096, kZvolType, __LINE__);   // level-1 span
    for (size_t e = 26; e < 32; ++e) checkBirthHole(entryOf(*ro, 1, 1, 2, e), 11, 0, 8192, kZvolType, __LINE__);
    checkBirthHole(entryOf(*ro, 1, 2, 0, 3), 11, 1, 4096, kZvolType, __LINE__);   // truncated span
    checkBirthHole(entryOf(*ro, 1, 2, 0, 4), 0, 1, 4096, kZvolType, __LINE__);    // never written
    CHECK(entryOf(*ro, 1, 1, 0, 6).logicalBirth == 10);                          // untouched
    checkBirthHole(entryOf(*ro, 2, 1, 0, 0), 11, 0, 8192, kZvolType, __LINE__);
    checkBirthHole(entryOf(*ro, 2, 1, 0, 5), 0, 0, 8192, kZvolType, __LINE__);
    checkBirthHole(entryOf(*ro, 2, 1, 0, 10), 0, 0, 8192, kZvolType, __LINE__);
    CHECK_EQ(entryOf(*ro, 2, 1, 0, 20).logicalBirth, uint64_t(10));

    // txg 12: data under the hole of level-1 block 1 (birth 11): every other
    // child of the rebuilt indirect block inherits birth 11 (rule 3).
    auto os2 = OK(write::WritableObjectSet::open(root, p.reader));
    os2->setPolicy(holeBirthPolicy());
    OK(os2->write(1, 40 * 8192, pattern(8192, 40)));
    std::memcpy(image.data() + 40 * 8192, pattern(8192, 40).data(), 8192);
    // Freeing a hole with birth again keeps it unchanged.
    OK(os2->freeRange(1, 5 * 8192, 8192));
    root = OK(os2->sync(12, p.writer));
    checkPool(p, root, __LINE__);
    auto ro2 = OK(dmu::ObjectSet::open(p.reader, root));
    CHECK(readAll(*ro2, 1, 0, image.size()) == image);
    for (size_t e : {0, 7, 9, 31}) checkBirthHole(entryOf(*ro2, 1, 1, 1, e), 11, 0, 8192, kZvolType, __LINE__);
    CHECK_EQ(entryOf(*ro2, 1, 1, 1, 8).logicalBirth, uint64_t(12));
    checkBirthHole(entryOf(*ro2, 1, 1, 0, 5), 11, 0, 8192, kZvolType, __LINE__);

    // Without the feature: plain holes.
    Pool q(1, 9);
    auto plain = OK(write::WritableObjectSet::create(dmu::kObjsetTypeZvol, q.reader));
    OK(plain->createObjectAt(1, kZvolType, 8192, 0, 0, 12));
    OK(plain->write(1, 0, pattern(8192 * 4, 3)));
    OK(plain->sync(10, q.writer));
    OK(plain->freeRange(1, 8192, 8192));
    OK(plain->write(1, 2 * 8192, std::vector<uint8_t>(8192, 0)));
    BlockPointer pr = OK(plain->sync(11, q.writer));
    checkPool(q, pr, __LINE__);
    auto pro = OK(dmu::ObjectSet::open(q.reader, pr));
    checkBirthHole(entryOf(*pro, 1, 1, 0, 1), 0, 0, 8192, kZvolType, __LINE__);
    checkBirthHole(entryOf(*pro, 1, 1, 0, 2), 0, 0, 8192, kZvolType, __LINE__);
}

TEST(write_objset_hole_birth_inherited_and_levels) {
    Pool p(1, 9);
    auto os = OK(write::WritableObjectSet::create(dmu::kObjsetTypeZvol, p.reader));
    os->setPolicy(holeBirthPolicy());
    OK(os->createObjectAt(1, kZvolType, 8192, 0, 0, 12));   // inherited births two levels down
    OK(os->createObjectAt(2, kZvolType, 8192, 0, 0, 12));   // rule 3 undone exactly
    OK(os->createObjectAt(3, kZvolType, 8192, 0, 0, 12));   // levels grown over hole-birth tops
    OK(os->write(1, 0, pattern(8192 * 100, 1)));
    OK(os->write(2, 0, pattern(8192 * 100, 2)));
    OK(os->write(3, 0, pattern(8192 * 3, 3)));
    BlockPointer root = OK(os->sync(10, p.writer));
    checkPool(p, root, __LINE__);

    // txg 11: everything freed.  Whole spans become single holes with birth
    // (rule 2, second form), at the top of the tree too.
    for (uint64_t n : {1, 2, 3}) OK(os->freeRange(n, 0, ~uint64_t(0)));
    const size_t liveBefore = p.space.live.size();
    root = OK(os->sync(11, p.writer));
    checkPool(p, root, __LINE__);
    CHECK(p.space.live.size() < liveBefore);
    {
        auto ro = OK(dmu::ObjectSet::open(p.reader, root));
        auto d1 = OK(ro->dnode(1)).info();
        CHECK_EQ(int(d1.levels), 3);
        checkBirthHole(d1.blkptr[0], 11, 2, 4096, kZvolType, __LINE__);
        checkBirthHole(d1.blkptr[1], 0, 2, 4096, kZvolType, __LINE__);
        auto d3 = OK(ro->dnode(3)).info();
        CHECK_EQ(int(d3.levels), 1);
        for (int i = 0; i < 3; ++i) checkBirthHole(d3.blkptr[size_t(i)], 11, 0, 8192, kZvolType, __LINE__);
        CHECK(readAll(*ro, 1, 0, 8192 * 100) == std::vector<uint8_t>(8192 * 100, 0));
    }

    // txg 12.
    OK(os->write(1, 40 * 8192, pattern(8192, 40)));            // under a level-2 hole of birth 11
    OK(os->write(2, 40 * 8192, std::vector<uint8_t>(8192, 0)));   // zeros and a free under a hole:
    OK(os->freeRange(2, 50 * 8192, 8192));                     // nothing changes
    OK(os->write(3, 100 * 8192, pattern(8192, 100)));          // one level → three
    root = OK(os->sync(12, p.writer));
    checkPool(p, root, __LINE__);
    auto ro = OK(dmu::ObjectSet::open(p.reader, root));
    // Object 1: level 2 built from the hole: level-1 children of birth 11;
    // level-1 block 1 built from such a child: level-0 children of birth 11.
    auto d1 = OK(ro->dnode(1)).info();
    CHECK_EQ(d1.blkptr[0].logicalBirth, uint64_t(12));
    for (size_t e : {0, 2, 31}) checkBirthHole(entryOf(*ro, 1, 2, 0, e), 11, 1, 4096, kZvolType, __LINE__);
    CHECK_EQ(entryOf(*ro, 1, 2, 0, 1).logicalBirth, uint64_t(12));
    for (size_t e : {0, 7, 9, 31}) checkBirthHole(entryOf(*ro, 1, 1, 1, e), 11, 0, 8192, kZvolType, __LINE__);
    CHECK_EQ(entryOf(*ro, 1, 1, 1, 8).logicalBirth, uint64_t(12));
    CHECK(readAll(*ro, 1, 40 * 8192, 8192) == pattern(8192, 40));
    CHECK(readAll(*ro, 1, 0, 8192) == std::vector<uint8_t>(8192, 0));
    // Object 2: still the one hole of birth 11.
    checkBirthHole(OK(ro->dnode(2)).info().blkptr[0], 11, 2, 4096, kZvolType, __LINE__);
    // Object 3: the old tops (holes of birth 11) are entries 0–2 of the new
    // level-1 block 0; the rest of the grown range was never written.
    auto d3 = OK(ro->dnode(3)).info();
    CHECK_EQ(int(d3.levels), 3);
    for (size_t e = 0; e < 3; ++e) checkBirthHole(entryOf(*ro, 3, 1, 0, e), 11, 0, 8192, kZvolType, __LINE__);
    for (size_t e : {3, 31}) checkBirthHole(entryOf(*ro, 3, 1, 0, e), 0, 0, 8192, kZvolType, __LINE__);
    CHECK(readAll(*ro, 3, 100 * 8192, 8192) == pattern(8192, 100));

    // Destroying an object leaves no birth holes behind in its dnode; the
    // dnode block itself is not emptied, so it stays a block.
    OK(os->destroyObject(1));
    root = OK(os->sync(13, p.writer));
    checkPool(p, root, __LINE__);
    checkFreeTiming(p, __LINE__);
}

TEST(write_objset_hole_birth_dnode_block_and_passes) {
    Pool p(1, 9);
    auto os = OK(write::WritableObjectSet::create(dmu::kObjsetTypeMeta, p.reader));
    os->setPolicy(holeBirthPolicy());
    // Objects 1 and 40: two dnode blocks; destroying 40 empties block 1.
    OK(os->createObjectAt(1, 2, 4096, 0, 0, 14));
    OK(os->createObjectAt(40, 2, 4096, 0, 0, 14));
    OK(os->write(1, 0, pattern(4096 * 4, 1)));
    BlockPointer root = OK(os->sync(5, p.writer));
    checkPool(p, root, __LINE__);
    OK(os->destroyObject(40));
    // A block born in pass 1 of txg 6, zeroed in pass 2: a hole of birth 6.
    OK(os->write(1, 6 * 4096, pattern(4096, 6)));
    root = OK(os->sync(6, p.writer));
    OK(os->write(1, 6 * 4096, std::vector<uint8_t>(4096, 0)));
    root = OK(os->sync(6, p.writer));
    checkPool(p, root, __LINE__);
    checkFreeTiming(p, __LINE__);
    auto ro = OK(dmu::ObjectSet::open(p.reader, root));
    const auto& meta = ro->metaDnode();
    CHECK_EQ(int(meta.levels), 1);
    checkBirthHole(meta.blkptr[1], 6, 0, 16384, format::objtype::kDnode, __LINE__);   // emptied dnode block
    checkBirthHole(entryOf(*ro, 1, 1, 0, 6), 6, 0, 4096, 2, __LINE__);
    CHECK(!ro->dnode(40).ok());
    CHECK_EQ(root.fill, uint64_t(1));
}

TEST(write_objset_embedded_blocks_from_stock_pools) {
    Pool p(1, 9);
    const uint64_t t0 = 3;
    // Object 1: three 512-byte blocks: embedded, normal, embedded.
    const auto c0 = smallContents(512, 0), c2 = smallContents(512, 2), c1 = pattern(512, 77);
    const BlockPointer e0 = makeEmbedded(c0, kZvolType, t0, __LINE__);
    const BlockPointer e2 = makeEmbedded(c2, kZvolType, t0, __LINE__);
    write::BlockWriter::Params dp;
    dp.type = kZvolType;
    dp.order = HOST;
    const BlockPointer n1 = OK(p.writer.write(c1, dp, t0));
    dmu::DnodeInfo o1 = plainDnode(1, kZvolType, 512, 12, 1);
    o1.blkptr = {e0, n1, e2};
    o1.maxBlockId = 2;
    o1.used = n1.totalAsize();
    // Object 2: two levels; level-1 block with embedded entries 0–4 and a
    // normal entry 5.
    std::vector<uint8_t> l1(4096, 0);
    std::vector<std::vector<uint8_t>> c2s;
    for (int i = 0; i < 5; ++i) {
        c2s.push_back(smallContents(512, uint8_t(10 + i)));
        auto raw = OK(format::encodeBlockPointer(makeEmbedded(c2s.back(), kZvolType, t0, __LINE__), HOST));
        std::memcpy(l1.data() + 128 * size_t(i), raw.data(), 128);
    }
    const BlockPointer n5 = OK(p.writer.write(pattern(512, 5), dp, t0));
    {
        auto raw = OK(format::encodeBlockPointer(n5, HOST));
        std::memcpy(l1.data() + 5 * 128, raw.data(), 128);
    }
    write::BlockWriter::Params ip = dp;
    ip.level = 1;
    const BlockPointer l1bp = OK(p.writer.write(l1, ip, t0));
    CHECK_EQ(l1bp.fill, uint64_t(6));   // embedded entries count 1 (S07 §4.5)
    dmu::DnodeInfo o2 = plainDnode(2, kZvolType, 512, 12, 2);
    o2.blkptr[0] = l1bp;
    o2.maxBlockId = 5;
    o2.used = l1bp.totalAsize() + n5.totalAsize();
    const ForeignSet fs = buildForeignSet(p, t0, {o1, o2}, dmu::kObjsetTypeZfs, 0, __LINE__);
    const Walk w0 = checkPool(p, fs.root, __LINE__);

    auto os = OK(write::WritableObjectSet::open(fs.root, p.reader));
    os->setPolicy(holeBirthPolicy());
    std::vector<BlockPointer> killed;
    os->setKillHandler([&](const BlockPointer& bp, uint64_t txg) {
        killed.push_back(bp);
        p.writer.free(bp, txg);
    });
    // Reads see the embedded payloads.
    std::vector<uint8_t> got(1536);
    OK(os->read(1, 0, got));
    std::vector<uint8_t> expect1 = c0;
    expect1.insert(expect1.end(), c1.begin(), c1.end());
    expect1.insert(expect1.end(), c2.begin(), c2.end());
    CHECK(got == expect1);

    // txg 5: partial overwrite of embedded block 0 (read, merged, written as
    // a normal block); free of embedded block 2; data block 5 of object 2.
    OK(os->write(1, 10, pattern(20, 9)));
    std::memcpy(expect1.data() + 10, pattern(20, 9).data(), 20);
    OK(os->freeRange(1, 1024, 512));
    std::fill(expect1.begin() + 1024, expect1.end(), 0);
    OK(os->write(2, 5 * 512, pattern(512, 55)));
    const size_t freedBefore = p.space.freed.size();
    BlockPointer root = OK(os->sync(5, p.writer));
    const Walk w1 = checkPool(p, root, __LINE__);
    auto acct = os->takeAccounting();
    CHECK_EQ(acct.used, int64_t(w1.charged) - int64_t(w0.charged));
    CHECK_EQ(acct.compressed, int64_t(w1.compressed) - int64_t(w0.compressed));
    CHECK_EQ(acct.uncompressed, int64_t(w1.uncompressed) - int64_t(w0.uncompressed));
    size_t embeddedKills = 0;
    for (const auto& bp : killed) {
        if (!bp.embedded) continue;
        ++embeddedKills;
        CHECK(bp.raw == e0.raw || bp.raw == e2.raw);
    }
    CHECK_EQ(embeddedKills, size_t(2));
    // Only normal blocks were freed: the embedded ones have nothing to free.
    for (size_t i = freedBefore; i < p.space.freed.size(); ++i) CHECK(p.space.freed[i].dva.asize != 0);

    auto ro = OK(dmu::ObjectSet::open(p.reader, root));
    CHECK(readAll(*ro, 1, 0, 1536) == expect1);
    auto d1 = OK(ro->dnode(1)).info();
    CHECK(!d1.blkptr[0].embedded && !d1.blkptr[0].isHole());
    CHECK_EQ(d1.blkptr[0].logicalBirth, uint64_t(5));
    CHECK(d1.blkptr[1].raw == n1.raw);
    checkBirthHole(d1.blkptr[2], 5, 0, 512, kZvolType, __LINE__);
    // Object 2: the rewritten level-1 block keeps entries 0–4 bit for bit.
    for (size_t e = 0; e < 5; ++e) {
        const auto now = rawEntry(*ro, 2, 1, 0, e);
        CHECK(std::equal(now.begin(), now.end(), l1.begin() + std::ptrdiff_t(128 * e)));
    }
    for (int i = 0; i < 5; ++i) CHECK(readAll(*ro, 2, uint64_t(i) * 512, 512) == c2s[size_t(i)]);
    CHECK(readAll(*ro, 2, 5 * 512, 512) == pattern(512, 55));
    CHECK_EQ(OK(ro->dnode(2)).info().blkptr[0].fill, uint64_t(6));

    // BlockWriter::free of an embedded pointer is a no-op.
    const size_t freedNow = p.space.freed.size();
    p.writer.free(e0, 6);
    CHECK_EQ(p.space.freed.size(), freedNow);
    CHECK(p.space.errors.empty());
    CHECK_EQ(p.writer.chargedSize(e0), uint64_t(0));

    // txg 6: zeros over one embedded block of object 2, destroy object 2:
    // every remaining embedded entry reaches the kill handler.
    killed.clear();
    OK(os->write(2, 512, std::vector<uint8_t>(512, 0)));
    root = OK(os->sync(6, p.writer));
    checkPool(p, root, __LINE__);
    CHECK_EQ(size_t(std::count_if(killed.begin(), killed.end(), [](const BlockPointer& b) { return b.embedded; })),
             size_t(1));
    auto ro6 = OK(dmu::ObjectSet::open(p.reader, root));
    checkBirthHole(entryOf(*ro6, 2, 1, 0, 1), 6, 0, 512, kZvolType, __LINE__);
    (void)os->takeAccounting();
    const Walk w6 = checkPool(p, root, __LINE__);
    killed.clear();
    OK(os->destroyObject(2));
    root = OK(os->sync(7, p.writer));
    const Walk w7 = checkPool(p, root, __LINE__);
    CHECK_EQ(size_t(std::count_if(killed.begin(), killed.end(), [](const BlockPointer& b) { return b.embedded; })),
             size_t(4));
    acct = os->takeAccounting();
    CHECK_EQ(acct.used, int64_t(w7.charged) - int64_t(w6.charged));
    CHECK_EQ(acct.uncompressed, int64_t(w7.uncompressed) - int64_t(w6.uncompressed));
    checkFreeTiming(p, __LINE__);
}

TEST(write_objset_v3_root_accounting_and_large_dnodes) {
    Pool p(1, 9);
    write::BlockWriter::Params dp;
    dp.order = HOST;
    dp.type = 19;
    // Object 4: a two-slot dnode (large_dnode, S10 §2.4) with a 600-byte
    // bonus; object 6: an ordinary one in the same dnode block.
    dmu::DnodeInfo big = plainDnode(4, 19, 512, 17, 1);
    big.nblkptr = 1;
    big.blkptr.assign(1, OK(p.writer.write(pattern(512, 4), dp, 3)));
    big.used = big.blkptr[0].totalAsize();
    big.extraSlots = 1;
    big.bonusType = 44;
    big.bonusLength = 600;
    big.bonus = pattern(600, 44);
    dmu::DnodeInfo small = plainDnode(6, 19, 512, 17, 1);
    small.blkptr[0] = OK(p.writer.write(pattern(512, 6), dp, 3));
    small.used = small.blkptr[0].totalAsize();
    const ForeignSet fs = buildForeignSet(p, 3, {big, small}, dmu::kObjsetTypeZfs, 0, __LINE__);
    checkPool(p, fs.root, __LINE__);
    CHECK_EQ(fs.root.lsize, uint64_t(4096));

    auto os = OK(write::WritableObjectSet::open(fs.root, p.reader));
    os->setPolicy(holeBirthPolicy());
    CHECK_EQ(os->rootFlags(), uint64_t(0));
    CHECK(!os->setRootSize(2048).ok());   // never shrunk (S09 §4.2)
    OK(os->setRootSize(4096));
    CHECK(!os->dirty());
    CHECK(!os->createObjectAt(5, 19, 512, 0, 0).ok());   // interior slot of object 4
    OK(os->write(6, 0, pattern(512, 60)));
    BlockPointer root = OK(os->sync(4, p.writer));
    checkPool(p, root, __LINE__);
    auto rootAfter = OK(p.reader.read(root));
    CHECK_EQ(rootAfter.size(), size_t(4096));
    // Everything after the meta-dnode is as it was: intent-log header, type,
    // flags, MACs and the three accounting dnodes (S03 §10.4.13).
    CHECK(std::equal(rootAfter.data() + 512, rootAfter.data() + 4096, fs.rootBytes.begin() + 512));
    auto ro = OK(dmu::ObjectSet::open(p.reader, root));
    auto b = OK(ro->dnode(4)).info();
    CHECK_EQ(int(b.extraSlots), 1);
    CHECK(b.bonus == pattern(600, 44));
    CHECK(!ro->dnode(5).ok());
    CHECK(readAll(*ro, 6, 0, 512) == pattern(512, 60));

    // A write to the large dnode itself re-encodes it whole.
    OK(os->write(4, 0, pattern(512, 41)));
    root = OK(os->sync(5, p.writer));
    checkPool(p, root, __LINE__);
    auto ro2 = OK(dmu::ObjectSet::open(p.reader, root));
    auto b2 = OK(ro2->dnode(4)).info();
    CHECK_EQ(int(b2.extraSlots), 1);
    CHECK_EQ(int(b2.bonusType), 44);
    CHECK(b2.bonus == pattern(600, 44));
    CHECK(readAll(*ro2, 4, 0, 512) == pattern(512, 41));
    auto rootAfter2 = OK(p.reader.read(root));
    CHECK(std::equal(rootAfter2.data() + 512, rootAfter2.data() + 4096, fs.rootBytes.begin() + 512));

    // Flags "accounting complete": reads work, object changes are refused.
    Pool q(1, 9);
    dmu::DnodeInfo f = plainDnode(1, 19, 512, 17, 1);
    dp.type = 19;
    f.blkptr[0] = OK(q.writer.write(pattern(512, 1), dp, 3));
    f.used = f.blkptr[0].totalAsize();
    const ForeignSet full = buildForeignSet(q, 3, {f}, dmu::kObjsetTypeZfs, 7, __LINE__);
    auto fos = OK(write::WritableObjectSet::open(full.root, q.reader));
    CHECK_EQ(fos->rootFlags(), uint64_t(7));
    std::vector<uint8_t> r(512);
    OK(fos->read(1, 0, r));
    CHECK(r == pattern(512, 1));
    CHECK_EQ(fos->write(1, 0, pattern(10, 2)).error().code, UZFS_ENOTSUP);
    CHECK(!fos->freeRange(1, 0, 512).ok());
    CHECK(!fos->createObject(19, 512, 0, 0).ok());
    CHECK(!fos->destroyObject(1).ok());
    CHECK(!fos->setBonus(1, std::vector<uint8_t>(4)).ok());
    CHECK(!fos->dirty());
    CHECK(OK(fos->sync(4, q.writer)).raw == full.root.raw);
}
