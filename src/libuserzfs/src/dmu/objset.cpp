// objset.cpp — object sets, dnodes and block trees, read side (S09, S10).
//
// Byte order: nothing is swapped in place.  Every integer is loaded with the
// byte order of the block that holds it (the dnode block, the object-set
// root, or an indirect block), as the format records it (S07 §4.9).  The
// bonus area is kept as stored; DnodeInfo::order tells its consumers how to
// read it (S10 §4.7 bonus rule applies there).
#include "objset.h"

#include "../format/objtype.h"

#include <algorithm>
#include <cstring>

namespace userzfs::dmu {
namespace {

using codec::load16;
using codec::load64;
using format::BlockPointer;

constexpr size_t kCoreSize = 64;                      // S10 §2.1
constexpr size_t kBp = format::kBlockPointerSize;     // 128
constexpr unsigned kBpShift = 7;                      // log2(128)

// S09 §2.1 offsets of the object-set root.
constexpr size_t kRootMetaDnode = 0, kRootZil = 512, kRootZilSize = 192, kRootType = 704, kRootFlags = 712;
constexpr size_t kRootUserUsed = 1024, kRootGroupUsed = 1536, kRootProjectUsed = 2048;

Error corrupt(const std::string& why) { return makeError(UZFS_ECORRUPT, why); }

// out = x << s; false when the result would not fit in 64 bits (s may be ≥ 64).
bool shiftFits(uint64_t x, unsigned s, uint64_t& out) {
    if (x == 0 || s == 0) { out = x; return true; }
    if (s >= 64 || (x >> (64 - s)) != 0) return false;
    out = x << s;
    return true;
}

uint64_t shiftRight(uint64_t x, unsigned s) { return s >= 64 ? 0 : x >> s; }

} // namespace

// --- dnode decoding (S10 §2) ----------------------------------------------

Result<DnodeInfo> decodeDnode(std::span<const uint8_t> raw, ByteOrder order, uint64_t object) {
    if (raw.size() < kDnodeSlotSize || raw.size() % kDnodeSlotSize != 0)
        return makeError(UZFS_EINVAL, "decodeDnode: size must be a non-zero multiple of 512");
    DnodeInfo d;
    d.object = object;
    d.order = order;
    d.type = raw[0];
    if (d.type == 0) return d;   // free slot (S10 §4.7: treated as all zero)

    const std::string where = "dnode " + std::to_string(object) + ": ";
    d.indirectShift = raw[1];
    d.levels = raw[2];
    d.nblkptr = raw[3];
    d.bonusType = raw[4];
    d.checksum = raw[5];
    d.compression = raw[6];
    d.flags = raw[7];
    d.dataBlockSize = uint32_t(load16(raw.data() + 8, order)) * 512;
    d.bonusLength = load16(raw.data() + 10, order);
    d.extraSlots = raw[12];
    d.maxBlockId = load64(raw.data() + 16, order);
    d.used = load64(raw.data() + 24, order);

    // Invariants of an allocated dnode (S10 §5).
    const size_t size = kDnodeSlotSize * d.slots();
    if (size > raw.size()) return corrupt(where + "extends past the bytes given (extra slots " + std::to_string(d.extraSlots) + ")");
    if (!format::isValidObjectType(d.type)) return corrupt(where + "invalid type " + std::to_string(d.type));
    if (!format::isValidObjectType(d.bonusType)) return corrupt(where + "invalid bonus type " + std::to_string(d.bonusType));
    if (d.nblkptr < 1 || d.nblkptr > 3) return corrupt(where + "nblkptr " + std::to_string(d.nblkptr) + " out of range");
    // S10 §3.1 rev. 2: shifts 10 … 17 occur over all writers; others are corrupt.
    if (d.indirectShift < kMinIndirectShift || d.indirectShift > kMaxIndirectShift)
        return corrupt(where + "indirect block shift " + std::to_string(d.indirectShift) + " outside 10..17 (S10 §3.1)");
    if (d.levels < 1 || d.levels > maxLevelsForShift(d.indirectShift))
        return corrupt(where + "levels " + std::to_string(d.levels) + " out of range");
    if (d.dataBlockSize == 0) return corrupt(where + "data block size 0");

    // Tail layout (S10 §4.1).
    const size_t bonusOff = kCoreSize + kBp * d.nblkptr;
    const size_t bonusEnd = d.hasSpill() ? size - kBp : size;
    if (bonusOff > bonusEnd) return corrupt(where + "spill pointer overlaps the block pointers");
    if (d.bonusLength > bonusEnd - bonusOff) return corrupt(where + "bonus length " + std::to_string(d.bonusLength) + " too large");

    d.blkptr.reserve(d.nblkptr);
    for (unsigned i = 0; i < d.nblkptr; ++i) {
        std::span<const uint8_t, kBp> bpRaw(raw.data() + kCoreSize + kBp * i, kBp);
        auto bp = format::decodeBlockPointer(bpRaw, order);
        if (!bp) return makeError(bp.error().code, where + "blkptr[" + std::to_string(i) + "]: " + bp.error().message);
        d.blkptr.push_back(*bp);
    }
    d.bonus.assign(raw.begin() + bonusOff, raw.begin() + bonusOff + d.bonusLength);
    if (d.hasSpill()) {
        std::span<const uint8_t, kBp> bpRaw(raw.data() + size - kBp, kBp);
        auto bp = format::decodeBlockPointer(bpRaw, order);
        if (!bp) return makeError(bp.error().code, where + "spill: " + bp.error().message);
        d.spill = *bp;
    }
    return d;
}

Result<std::vector<int>> dnodeSlotMap(std::span<const uint8_t> block) {
    const size_t slots = block.size() / kDnodeSlotSize;
    std::vector<int> map(slots, 0);
    for (size_t i = 0; i < slots;) {
        const uint8_t* slot = block.data() + i * kDnodeSlotSize;
        if (slot[0] == 0) {   // free (S09 §4.5 step 3)
            ++i;
            continue;
        }
        const size_t extra = slot[12];
        if (i + extra >= slots) return corrupt("dnode in slot " + std::to_string(i) + " crosses the dnode block's end");
        map[i] = int(extra + 1);
        for (size_t k = 1; k <= extra; ++k) map[i + k] = -1;
        i += extra + 1;
    }
    return map;
}

Result<void> encodeDnode(const DnodeInfo& d, std::span<uint8_t> out, ByteOrder order) {
    const size_t size = kDnodeSlotSize * d.slots();
    if (out.size() < size) return makeError(UZFS_EINVAL, "encodeDnode: buffer smaller than the dnode");
    std::memset(out.data(), 0, size);
    if (!d.allocated()) return {};   // S10 §5: a free slot is all zero

    const std::string where = "encodeDnode " + std::to_string(d.object) + ": ";
    if (d.nblkptr < 1 || d.nblkptr > 3 || d.blkptr.size() != d.nblkptr) return makeError(UZFS_EINVAL, where + "bad nblkptr");
    if (d.dataBlockSize == 0 || d.dataBlockSize % 512 || d.dataBlockSize / 512 > 0xFFFF)
        return makeError(UZFS_EINVAL, where + "bad data block size");
    const size_t bonusOff = kCoreSize + kBp * d.nblkptr;
    const size_t bonusEnd = d.hasSpill() ? size - kBp : size;
    if (bonusOff > bonusEnd || d.bonus.size() > bonusEnd - bonusOff || d.bonusLength != d.bonus.size())
        return makeError(UZFS_EINVAL, where + "bonus does not fit");
    if (d.hasSpill() != d.spill.has_value()) return makeError(UZFS_EINVAL, where + "spill flag and pointer disagree");

    uint8_t* p = out.data();
    p[0] = d.type;                 // S10 §2.1
    p[1] = d.indirectShift;
    p[2] = d.levels;
    p[3] = d.nblkptr;
    p[4] = d.bonusType;
    p[5] = d.checksum;
    p[6] = d.compression;
    p[7] = d.flags;
    codec::store16(p + 8, uint16_t(d.dataBlockSize / 512), order);
    codec::store16(p + 10, d.bonusLength, order);
    p[12] = d.extraSlots;
    codec::store64(p + 16, d.maxBlockId, order);
    codec::store64(p + 24, d.used, order);
    for (unsigned i = 0; i < d.nblkptr; ++i) {   // S10 §2.2 tail
        auto raw = format::encodeBlockPointer(d.blkptr[i], order);
        if (!raw) return makeError(raw.error().code, where + "blkptr[" + std::to_string(i) + "]: " + raw.error().message);
        std::memcpy(p + kCoreSize + kBp * i, raw->data(), kBp);
    }
    if (!d.bonus.empty()) std::memcpy(p + bonusOff, d.bonus.data(), d.bonus.size());
    if (d.spill) {
        auto raw = format::encodeBlockPointer(*d.spill, order);
        if (!raw) return makeError(raw.error().code, where + "spill: " + raw.error().message);
        std::memcpy(p + size - kBp, raw->data(), kBp);
    }
    return {};
}

// --- block trees (S10 §4.3, §4.4) ------------------------------------------

Result<BlockData> Dnode::indirect(int level, uint64_t id, const BlockPointer& bp) {
    CachedIndirect& c = m_indirect[size_t(level)];
    if (c.valid && c.id == id) return c.data;
    auto data = m_os->reader().read(bp, m_os->m_hints);
    if (!data) return data.error();
    if (data->size() != (uint64_t(1) << m_info.indirectShift))
        return corrupt("object " + std::to_string(m_info.object) + ": indirect block size differs from the indirect shift");
    c = {true, id, *data};
    return *data;
}

Result<BlockData> Dnode::block(int level, uint64_t blockId) {
    const DnodeInfo& d = m_info;
    const uint64_t size = level == 0 ? d.dataBlockSize : (uint64_t(1) << d.indirectShift);
    auto located = blockPointer(level, blockId);
    if (!located) return located.error();
    const BlockPointer& bp = *located;
    if (bp.isHole()) return m_os->zeroBlock(size, d.order);
    if (level > 0) return indirect(level, blockId, bp);
    auto data = m_os->reader().read(bp, m_os->m_hints);
    if (!data) return data.error();
    if (data->size() != size)
        return corrupt("object " + std::to_string(d.object) + ": data block lsize differs from the data block size");
    return data;
}

Result<BlockPointer> Dnode::blockPointer(int level, uint64_t blockId) {
    const DnodeInfo& d = m_info;
    if (!d.allocated()) return makeError(UZFS_ENOENT, "object " + std::to_string(d.object) + " is free");
    if (level < 0 || level >= d.levels) return makeError(UZFS_EINVAL, "block level out of range");

    const unsigned e = d.indirectShift - kBpShift;   // log2(block pointers per indirect block)
    const auto zeros = [] { return Result<BlockPointer>(format::holeBlockPointer()); };
    const std::string where = "object " + std::to_string(d.object) + ": ";

    // Blocks wholly beyond max block id read as zeros (S10 §4.3).
    uint64_t firstL0;
    if (!shiftFits(blockId, unsigned(level) * e, firstL0) || firstL0 > d.maxBlockId) return zeros();

    // The dnode's block pointer that roots the path (S10 §4.3 step 4).
    const uint64_t top = shiftRight(blockId, unsigned(d.levels - 1 - level) * e);
    if (top >= d.blkptr.size()) return zeros();
    BlockPointer bp = d.blkptr[size_t(top)];

    // Descend: at each indirect level l take entry (b_(l-1) mod 2^e).
    for (int l = d.levels - 1; l > level; --l) {
        if (bp.isHole()) return zeros();   // S10 §4.4: covers every block below it
        if (bp.level != l) return corrupt(where + "block pointer level " + std::to_string(bp.level) + " where " + std::to_string(l) + " expected");
        if (bp.type != d.type) return corrupt(where + "block pointer type differs from the object's type");
        auto ind = indirect(l, shiftRight(blockId, unsigned(l - level) * e), bp);
        if (!ind) return ind.error();
        const uint64_t entry = shiftRight(blockId, unsigned(l - 1 - level) * e) & ((uint64_t(1) << e) - 1);
        std::span<const uint8_t, kBp> raw(ind->data() + entry * kBp, kBp);
        auto child = format::decodeBlockPointer(raw, ind->order);   // container = the indirect block
        if (!child) return makeError(child.error().code, where + child.error().message);
        bp = *child;
    }

    if (bp.isHole()) return zeros();
    if (bp.level != level) return corrupt(where + "block pointer level " + std::to_string(bp.level) + " where " + std::to_string(level) + " expected");
    if (bp.type != d.type) return corrupt(where + "block pointer type differs from the object's type");
    return bp;
}

Result<void> Dnode::read(uint64_t offset, std::span<uint8_t> out) {
    const DnodeInfo& d = m_info;
    if (!d.allocated()) return makeError(UZFS_ENOENT, "object " + std::to_string(d.object) + " is free");
    const uint64_t D = d.dataBlockSize;
    const bool pow2 = (D & (D - 1)) == 0;
    if (!pow2 && d.maxBlockId != 0) return corrupt("object " + std::to_string(d.object) + ": non-power-of-two block size with several blocks");
    // End of the last block that may hold data (saturating).
    const uint64_t blocks = d.maxBlockId + 1;   // 0 only when max block id is 2^64 − 1
    const uint64_t end = (blocks == 0 || blocks > ~uint64_t(0) / D) ? ~uint64_t(0) : blocks * D;
    if (offset > end || out.size() > end - offset) return makeError(UZFS_EINVAL, "read past the end of the object's last block");

    uint64_t pos = offset;
    size_t done = 0;
    while (done < out.size()) {
        const uint64_t blockId = pos / D, inBlock = pos % D;
        const size_t n = size_t(std::min<uint64_t>(D - inBlock, out.size() - done));
        auto blk = block(0, blockId);
        if (!blk) return blk.error();
        std::memcpy(out.data() + done, blk->data() + inBlock, n);
        done += n;
        pos += n;
    }
    // Predictive prefetch of what follows a sequential read (cache/prefetch.h).
    if (!out.empty() && m_os->reader().cache()) {
        const uint64_t first = offset / D, last = (offset + out.size() - 1) / D;
        m_os->reader().noteRead(reinterpret_cast<uintptr_t>(m_os), d.object, first, last - first + 1, D, d.maxBlockId,
                                format::objectTypeInfo(d.type).metadata, m_os->m_hints,
                                [this](uint64_t id) { return blockPointer(0, id); });
    }
    return {};
}

Result<std::vector<uint8_t>> Dnode::read(uint64_t offset, uint64_t length) {
    std::vector<uint8_t> out;
    try {
        out.resize(size_t(length));
    } catch (const std::bad_alloc&) {
        return makeError(UZFS_ENOMEM, "read too large");
    }
    auto r = read(offset, std::span<uint8_t>(out));
    if (!r) return r.error();
    return out;
}

// --- object sets (S09) ------------------------------------------------------

BlockData ObjectSet::zeroBlock(uint64_t size, ByteOrder order) {
    auto& z = m_zeros[size];
    if (!z) z = std::make_shared<const std::vector<uint8_t>>(size_t(size), 0);
    return BlockData{z, order};
}

Result<std::unique_ptr<ObjectSet>> ObjectSet::open(BlockReader& reader, const format::BlockPointer& rootBp) {
    std::unique_ptr<ObjectSet> os(new ObjectSet(reader));
    if (rootBp.isHole()) return os;   // S09 §4.1: an empty object set, all fields zero

    if (rootBp.embedded) return corrupt("object-set root is embedded");
    if (rootBp.type != format::objtype::kObjset || rootBp.level != 0)
        return corrupt("object-set root has type " + std::to_string(rootBp.type) + " level " + std::to_string(rootBp.level));
    if (rootBp.lsize != 1024 && rootBp.lsize != 2048 && rootBp.lsize != 4096)
        return corrupt("object-set root lsize " + std::to_string(rootBp.lsize) + " is not a size class (S09 §4.1)");

    auto root = reader.read(rootBp);
    if (!root) return root.error();
    if (root->size() != rootBp.lsize) return corrupt("object-set root has the wrong size");
    const uint8_t* p = root->data();
    const ByteOrder order = root->order;
    os->m_order = order;
    os->m_rootSize = rootBp.lsize;

    os->m_type = load64(p + kRootType, order);
    os->m_flags = load64(p + kRootFlags, order);
    if (os->m_type == kObjsetTypeNone || os->m_type > kObjsetTypeOther)
        return corrupt("object-set type " + std::to_string(os->m_type) + " is invalid (S09 §3.2)");
    std::memcpy(os->m_zilHeader.data(), p + kRootZil, kRootZilSize);

    auto meta = decodeDnode(std::span<const uint8_t>(p + kRootMetaDnode, kDnodeSlotSize), order, 0);
    if (!meta) return makeError(meta.error().code, "meta-dnode: " + meta.error().message);
    // S09 §4.1 rev. 2: a non-hole root always has an allocated type-10
    // meta-dnode (nblkptr and levels ≥ 1 are checked by decodeDnode).  A free
    // one is corruption, not an empty set.  (Flags 0 are valid, §3.3.)
    if (!meta->allocated()) return corrupt("meta-dnode is free in a non-hole object-set root (S09 §4.1)");
    if (meta->type != format::objtype::kDnode)
        return corrupt("meta-dnode has type " + std::to_string(meta->type) + ", not DMU dnode");
    os->m_meta.m_info = std::move(*meta);

    // Accounting dnodes (S09 §2.1); bytes beyond the root's lsize are zero.
    const struct { size_t offset; uint64_t object; } acct[3] = {
        {kRootUserUsed, kUserUsedObject}, {kRootGroupUsed, kGroupUsedObject}, {kRootProjectUsed, kProjectUsedObject}};
    for (int i = 0; i < 3; ++i) {
        os->m_accounting[i].object = acct[i].object;
        if (acct[i].offset + kDnodeSlotSize > rootBp.lsize) continue;
        auto a = decodeDnode(std::span<const uint8_t>(p + acct[i].offset, kDnodeSlotSize), order, acct[i].object);
        if (!a) return a.error();
        os->m_accounting[i] = std::move(*a);
    }
    return os;
}

bool ObjectSet::empty() const {
    const DnodeInfo& m = m_meta.info();
    if (!m.allocated()) return true;
    return std::all_of(m.blkptr.begin(), m.blkptr.end(), [](const BlockPointer& bp) { return bp.isHole(); });
}

uint64_t ObjectSet::maxObject() const {
    const DnodeInfo& m = m_meta.info();
    if (!m.allocated()) return 0;
    const uint64_t perBlock = slotsPerBlock();
    if (m.maxBlockId >= (kMaxObjectNumber + 1) / std::max<uint64_t>(perBlock, 1)) return kMaxObjectNumber;
    return (m.maxBlockId + 1) * perBlock - 1;
}

Result<BlockData> ObjectSet::dnodeBlock(uint64_t blockId) {
    if (m_haveDnodeBlock && m_dnodeBlockId == blockId) return m_dnodeBlock;
    auto blk = m_meta.block(0, blockId);
    if (!blk) return blk.error();
    m_haveDnodeBlock = true;
    m_dnodeBlockId = blockId;
    m_dnodeBlock = *blk;
    return *blk;
}

Result<Dnode> ObjectSet::dnode(uint64_t object) {
    if (object == 0) return Dnode(*this, m_meta.info());   // S09 §3.4: object 0 is the meta-dnode
    if (object >= kProjectUsedObject) {
        const DnodeInfo& a = m_accounting[size_t(kUserUsedObject - object)];
        if (!a.allocated()) return makeError(UZFS_ENOENT, "accounting object not present");
        return Dnode(*this, a);
    }
    if (object > kMaxObjectNumber || empty() || object > maxObject())
        return makeError(UZFS_ENOENT, "object " + std::to_string(object) + " does not exist");

    // S09 §4.4: block b = N / E, slot s = N mod E.
    const uint64_t perBlock = slotsPerBlock();
    if (perBlock == 0) return corrupt("meta-dnode data block size below one slot");
    const uint64_t b = object / perBlock;
    const size_t s = size_t(object % perBlock);
    auto blk = dnodeBlock(b);
    if (!blk) return blk.error();
    auto map = dnodeSlotMap(std::span<const uint8_t>(blk->data(), blk->size()));
    if (!map) return map.error();
    if ((*map)[s] <= 0) return makeError(UZFS_ENOENT, "object " + std::to_string(object) + " is free");
    auto info = decodeDnode(std::span<const uint8_t>(blk->data() + s * kDnodeSlotSize, size_t((*map)[s]) * kDnodeSlotSize),
                            blk->order, object);
    if (!info) return info.error();
    return Dnode(*this, std::move(*info));
}

Result<void> ObjectSet::forEachObject(const std::function<bool(const DnodeInfo&)>& fn) {
    if (empty()) return {};
    const uint64_t perBlock = slotsPerBlock();
    if (perBlock == 0) return corrupt("meta-dnode data block size below one slot");
    const uint64_t lastBlock = m_meta.info().maxBlockId;
    for (uint64_t b = 0; b <= lastBlock; ++b) {
        auto blk = dnodeBlock(b);
        if (!blk) return blk.error();
        auto map = dnodeSlotMap(std::span<const uint8_t>(blk->data(), blk->size()));
        if (!map) return map.error();
        for (size_t s = 0; s < map->size(); ++s) {
            if ((*map)[s] <= 0) continue;
            const uint64_t object = b * perBlock + s;
            if (object == 0) continue;   // slot 0 of the array is never an object (S09 §3.4)
            auto info = decodeDnode(
                std::span<const uint8_t>(blk->data() + s * kDnodeSlotSize, size_t((*map)[s]) * kDnodeSlotSize),
                blk->order, object);
            if (!info) return info.error();
            if (!fn(*info)) return {};
        }
        if (b == ~uint64_t(0)) break;
    }
    return {};
}

} // namespace userzfs::dmu
