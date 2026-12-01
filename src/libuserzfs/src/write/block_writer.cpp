// block_writer.cpp — writing one block (S07, S02, S04, S16).
//
// Order of work for one block:
//   zero detection (holes, S07 §4.6, S10 §4.4) → compression when it saves
//   at least one allocation unit (S04 §3) → checksum over the psize stored
//   bytes (S02) → allocation of the copies (space manager) → one writeDva per
//   copy on its top-level vdev → the block pointer with birth txg and fill
//   count (S07 §4.4, §4.5; S16 §5.4).
#include "object_writer.h"

#include "../cache/arc.h"
#include "../codec/compress.h"
#include "../format/objtype.h"

#include <algorithm>
#include <cstring>

namespace userzfs::write {
namespace {

using format::BlockPointer;
using format::Dva;

constexpr uint64_t kSector = 512;

uint64_t roundUp(uint64_t v, uint64_t unit) { return (v + unit - 1) / unit * unit; }

bool allZero(std::span<const uint8_t> b) {
    // Word-at-a-time scan; blocks are multiples of 512 bytes.
    size_t i = 0;
    for (; i + 8 <= b.size(); i += 8)
        if (codec::loadRaw<uint64_t>(b.data() + i) != 0) return false;
    for (; i < b.size(); ++i)
        if (b[i]) return false;
    return true;
}

bool isMetadata(uint8_t type, uint8_t level) { return level > 0 || format::objectTypeInfo(type).metadata; }

// Fill of one block pointer stored in a block of byte order `o` (S07 §4.5):
// 0 for a hole, 1 for an embedded pointer, else its fill word.
uint64_t entryFill(const uint8_t* e, ByteOrder o) {
    const uint64_t prop = codec::load64(e + 48, o);
    if ((prop >> 39) & 1) return 1;
    if (codec::load64(e, o) == 0 && codec::load64(e + 8, o) == 0) return 0;
    return codec::load64(e + 88, o);
}

// The fill count of a block from its own contents (S07 §4.5).
Result<uint64_t> fillOf(std::span<const uint8_t> logical, uint8_t type, uint8_t level, ByteOrder o) {
    if (level > 0) {   // sum over the non-hole entries
        uint64_t sum = 0;
        for (size_t off = 0; off + format::kBlockPointerSize <= logical.size(); off += format::kBlockPointerSize)
            sum += entryFill(logical.data() + off, o);
        return sum;
    }
    if (type == format::objtype::kDnode) {   // allocated dnodes, a large dnode once
        auto map = dmu::dnodeSlotMap(logical);
        if (!map) return makeError(UZFS_EINVAL, "dnode block to write: " + map.error().message);
        return uint64_t(std::count_if(map->begin(), map->end(), [](int s) { return s > 0; }));
    }
    if (type == format::objtype::kObjset) {   // sum of the meta-dnode's block pointers (S09 §5)
        if (logical.size() < dmu::kDnodeSlotSize || logical[0] == 0) return uint64_t(0);
        const unsigned n = std::min<unsigned>(logical[3], 3);
        uint64_t sum = 0;
        for (unsigned i = 0; i < n; ++i) sum += entryFill(logical.data() + 64 + 128 * i, o);
        return sum;
    }
    return uint64_t(1);
}

} // namespace

struct BlockWriter::Prepared {
    bool hole = false;
    std::span<const uint8_t> logical;
    std::vector<uint8_t> compressed;   // psize bytes when compression is used
    uint64_t lsize = 0, psize = 0;
    uint8_t compression = 2, checksum = 7;
    Cksum cksum;
    uint64_t fill = 0;
    std::span<const uint8_t> physical() const {
        return compressed.empty() ? logical : std::span<const uint8_t>(compressed);
    }
};

vdev::Vdev* BlockWriter::topLevel(uint32_t id) const {
    if (m_root.kind() == vdev::VdevKind::Root) {
        const auto& c = m_root.children();
        return id < c.size() ? c[id].get() : nullptr;
    }
    return id == m_root.id() ? &m_root : nullptr;   // a lone top-level vdev given as the tree
}

uint32_t BlockWriter::largestAshift() const {
    if (m_root.kind() != vdev::VdevKind::Root) return m_root.ashift();
    uint32_t a = 9;
    for (const auto& c : m_root.children())
        if (c && c->isConcrete()) a = std::max(a, c->ashift());
    return a;
}

Result<BlockWriter::Prepared> BlockWriter::prepare(std::span<const uint8_t> logical, const Params& p) const {
    Prepared prep;
    prep.logical = logical;
    prep.lsize = logical.size();
    if (prep.lsize < kSector || prep.lsize % kSector || prep.lsize > format::kMaxBlockSize)
        return makeError(UZFS_EINVAL, "block size " + std::to_string(prep.lsize) + " is not a valid lsize (S07 §2.4)");
    if (!format::isValidObjectType(p.type) || p.level >= 32)
        return makeError(UZFS_EINVAL, "invalid type or level for a block");
    const bool metadata = isMetadata(p.type, p.level);

    // Compression algorithm (S04 §2): only values stored in block pointers.
    uint8_t comp = p.compression;
    const codec::CompressInfo* ci = codec::compressInfo(comp);
    if (!ci || !ci->storedInBlockPointer)
        return makeError(UZFS_EINVAL, "compression " + std::to_string(comp) + " is not a stored algorithm (S04 §2)");
    if (!ci->canCompress) comp = uint8_t(codec::CompressAlgo::Off);   // stored uncompressed: always valid

    // Zero detection.  An all-zero block becomes a hole (S07 §4.6, version 1:
    // no hole birth) when it is an indirect block (S10 §4.4), data, a dnode
    // block (no allocated dnodes: a hole on the path means "not allocated",
    // S09 §4.4), or compression is on (S04 value 4, "empty").  Other level-0
    // metadata with compression off is stored as written.
    if (allZero(logical) &&
        (p.level > 0 || !metadata || p.type == format::objtype::kDnode || comp != uint8_t(codec::CompressAlgo::Off))) {
        prep.hole = true;
        return prep;
    }

    // Checksum algorithm (S02 §3): inherit/on mean fletcher4; metadata only
    // with metadata-capable algorithms; embedded kinds never protect a block
    // through its pointer; salted ones need the pool salt, not held here.
    uint8_t ck = p.checksum;
    if (ck == uint8_t(codec::ChecksumAlgo::Inherit) || ck == uint8_t(codec::ChecksumAlgo::On))
        ck = uint8_t(codec::ChecksumAlgo::Fletcher4);
    const codec::ChecksumInfo* ki = codec::checksumInfo(ck);
    if (!ki || !ki->storedInBlockPointer || ki->embedded)
        return makeError(UZFS_EINVAL, "checksum " + std::to_string(ck) + " cannot protect a block (S02 §3)");
    if (metadata && !ki->metadataCapable) {
        ck = uint8_t(codec::ChecksumAlgo::Fletcher4);
        ki = codec::checksumInfo(ck);
    }
    if (ki->salted) return makeError(UZFS_ENOTSUP, "salted checksums need the pool's checksum salt (S02 §3)");
    prep.checksum = ck;

    // Compression (S04 §3): kept only when the stream, rounded up to the
    // allocation unit, is smaller than lsize.  The unit is the largest sector
    // among the top-level vdevs, since the space manager picks the vdev.
    prep.compression = uint8_t(codec::CompressAlgo::Off);
    prep.psize = prep.lsize;
    const uint64_t unit = uint64_t(1) << largestAshift();
    if (comp != uint8_t(codec::CompressAlgo::Off) && prep.lsize > unit) {
        std::vector<uint8_t> dst(prep.lsize - unit);
        auto n = codec::compress(comp, logical, dst, p.compressionLevel);
        if (n && *n > 0) {
            const uint64_t psize = roundUp(*n, kSector);
            std::fill(dst.begin() + std::ptrdiff_t(*n), dst.begin() + std::ptrdiff_t(psize), 0);   // S04 §3 padding
            dst.resize(psize);
            prep.compressed = std::move(dst);
            prep.psize = psize;
            prep.compression = comp;
        }
    }

    // Checksum over exactly the psize stored bytes, in the block's order (S02 §5).
    if (ck == uint8_t(codec::ChecksumAlgo::Off) || ck == uint8_t(codec::ChecksumAlgo::NoParity)) {
        prep.cksum = Cksum{};   // S02 §3: all zero, never verified
    } else {
        auto sum = codec::computeChecksum(codec::ChecksumAlgo(ck), prep.physical(), p.order);
        if (!sum) return sum.error();
        prep.cksum = *sum;
    }

    auto fill = fillOf(logical, p.type, p.level, p.order);
    if (!fill) return fill.error();
    prep.fill = *fill;
    return prep;
}

Result<void> BlockWriter::writeCopies(const std::array<Dva, 3>& dvas, const Prepared& prep) {
    const std::span<const uint8_t> phys = prep.physical();
    std::vector<uint8_t> padded;
    for (const Dva& dva : dvas) {
        if (dva.asize == 0) continue;
        vdev::Vdev* tl = topLevel(dva.vdev);
        if (!tl) return makeError(UZFS_EIO, "allocated DVA names vdev " + std::to_string(dva.vdev) + ", which does not exist");
        // writeDva takes psize rounded up to the vdev's sector (as readDva).
        const uint64_t size = roundUp(prep.psize, uint64_t(1) << tl->ashift());
        Result<void> r;
        if (size == phys.size()) {
            r = tl->writeDva(dva, phys);   // no copy
        } else {
            padded.assign(size_t(size), 0);
            std::memcpy(padded.data(), phys.data(), std::min<size_t>(phys.size(), padded.size()));
            r = tl->writeDva(dva, padded);
        }
        if (!r) return r;
    }
    return {};
}

Result<BlockPointer> BlockWriter::write(std::span<const uint8_t> logical, const Params& p, uint64_t txg) {
    auto prep = prepare(logical, p);
    if (!prep) return prep.error();
    if (prep->hole) return format::holeBlockPointer();
    if (p.copies < 1 || p.copies > 3) return makeError(UZFS_EINVAL, "copies must be 1 to 3");

    auto dvas = m_space.allocate(prep->psize, p.copies, txg);
    if (!dvas) return dvas.error();
    if ((*dvas)[0].asize == 0) return makeError(UZFS_EIO, "space manager returned no DVA");
    if (auto w = writeCopies(*dvas, *prep); !w) {
        for (const Dva& d : *dvas)
            if (d.asize) m_space.free(d, txg, true);   // never referenced: give it back now
        return w.error();
    }

    BlockPointer bp;
    bp.dva = *dvas;
    bp.lsize = prep->lsize;
    bp.psize = prep->psize;
    bp.compression = prep->compression;
    bp.checksum = prep->checksum;
    bp.type = p.type;
    bp.level = p.level;
    bp.contentOrder = p.order;
    bp.logicalBirth = txg;      // S16 §5.4: new block, physical birth = logical
    bp.physicalBirth = 0;
    bp.fill = prep->fill;
    bp.cksum = prep->cksum;
    noteBorn(prep->checksum, prep->compression, prep->lsize);
    auto done = format::finishBlockPointer(bp, p.order);
    if (done && m_cache) m_cache->written(*done, logical, prep->physical(), p.primaryCache);   // writes populate the ARC
    return done;
}

Result<BlockWriter::Rewrite> BlockWriter::rewrite(const BlockPointer& old, std::span<const uint8_t> logical,
                                                  const Params& p, uint64_t txg, bool allowInPlace) {
    auto prep = prepare(logical, p);
    if (!prep) return prep.error();
    if (prep->hole) return Rewrite{format::holeBlockPointer(), false};

    // S16 §5.6 rule 2: allocated in this txg (no committed uberblock can
    // reference it), same physical size, same number of DVAs.
    const bool oldNormal = !old.embedded && !old.isHole() && !old.isGang() && !old.dedup &&
                           old.crypt == format::CryptVariant::None;
    const uint64_t allocBirth = old.rewrite ? old.effectivePhysicalBirth() : old.logicalBirth;   // S07 §4.4
    if (allowInPlace && oldNormal && allocBirth == txg && old.psize == prep->psize && old.copies() == p.copies) {
        if (auto w = writeCopies(old.dva, *prep); !w) return w.error();
        BlockPointer bp = old;   // DVAs and births kept
        bp.lsize = prep->lsize;
        bp.compression = prep->compression;
        bp.checksum = prep->checksum;
        bp.type = p.type;
        bp.level = p.level;
        bp.contentOrder = p.order;
        bp.fill = prep->fill;
        bp.cksum = prep->cksum;
        auto done = format::finishBlockPointer(bp, p.order);
        if (!done) return done.error();
        noteBorn(prep->checksum, prep->compression, prep->lsize);
        if (m_cache) {   // same DVA, new contents: the old buffer must go
            m_cache->freed(old);
            m_cache->written(*done, logical, prep->physical(), p.primaryCache);
        }
        return Rewrite{*done, true};
    }
    auto bp = write(logical, p, txg);
    if (!bp) return bp.error();
    return Rewrite{*bp, false};
}

void BlockWriter::free(const BlockPointer& bp, uint64_t txg) {
    if (bp.embedded || bp.isHole()) return;   // nothing allocated (S16 §5.5.1)
    if (bp.isGang() || bp.dedup) {
        // Members of a gang block are found only by reading its header, and a
        // dedup block needs its table entry (S16 §5.9.4: free_bpobj).
        ++m_unfreed;
        return;
    }
    if (m_cache) m_cache->freed(bp);
    // S16 §5.5.2 / §5.6: a block allocated in the freeing txg is free at once.
    const uint64_t allocBirth = bp.rewrite ? bp.effectivePhysicalBirth() : bp.logicalBirth;
    for (int d = 0; d < bp.dvaSlots(); ++d)
        if (bp.dva[size_t(d)].asize) m_space.free(bp.dva[size_t(d)], txg, allocBirth == txg);
}

uint64_t BlockWriter::chargedSize(const BlockPointer& bp) const {
    if (bp.embedded || bp.isHole()) return 0;
    uint64_t sum = 0;
    for (int d = 0; d < bp.dvaSlots(); ++d) {
        const Dva& dva = bp.dva[size_t(d)];
        if (dva.asize == 0) continue;
        // S16 §5.9.1: dsize = (asize / 512) × r(v), r(v) = ⌊2^17 / (A_v(2^17) / 512)⌋.
        const vdev::Vdev* v = topLevel(dva.vdev);
        const uint64_t a = v ? v->allocatedSize(uint64_t(1) << 17) : 0;
        if (a < kSector) {
            sum += dva.asize;
            continue;
        }
        const uint64_t ratio = (uint64_t(1) << 17) / (a / kSector);
        sum += dva.asize / kSector * ratio;
    }
    return sum;
}

} // namespace userzfs::write
