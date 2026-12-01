// zap_fat_edit.cpp — changing a fat ZAP (spec S11 §3.3 - §3.7, §5.3, §5.7.1, §5.8).
#include "zap_fat_edit.h"
#include "zap_core.h"

#include <algorithm>
#include <bit>
#include <cstring>

namespace userzfs::zap {

namespace {

Error corrupt(const std::string& what) { return makeError(UZFS_ECORRUPT, "ZAP: " + what); }

int log2Of(uint64_t v) {
    int s = 0;
    while ((uint64_t(1) << s) < v) ++s;
    return s;
}

} // namespace

FatEditor::FatEditor(write::ObjectWriter& os, uint64_t object, uint32_t blockSize)
    : m_os(os), m_object(object), m_blockSize(blockSize), m_blockShift(log2Of(blockSize)), m_order(os.order()) {}

Result<FatEditor> FatEditor::open(write::ObjectWriter& os, uint64_t object, uint32_t blockSize) {
    // The reader's opener checks the header (S11 §3.3, §3.4, §4.4, §4.5, §6).
    write::ObjectWriter* w = &os;
    const ByteOrder order = os.order();
    BlockFetcher fetch = [w, object, blockSize, order](uint64_t id) -> Result<dmu::BlockData> {
        auto bytes = std::make_shared<std::vector<uint8_t>>(blockSize);
        if (auto r = w->read(object, id * blockSize, *bytes); !r) return r.error();
        dmu::BlockData d;
        d.bytes = std::move(bytes);
        d.order = order;
        return d;
    };
    auto core = ZapCore::open(std::move(fetch), blockSize);
    if (!core) return core.error();
    if ((*core)->micro()) return makeError(UZFS_EINVAL, "ZAP: not a fat ZAP");
    if ((*core)->flags() & kZapFlagBinaryKeys) return makeError(UZFS_EINVAL, "ZAP has binary keys");
    const FatHeader& h = (*core)->header();
    // S11 §3.4.3: a table copy left in progress is not continued here.
    if (h.nextTableBlock != 0) return makeError(UZFS_ENOTSUP, "ZAP: pointer-table copy in progress");

    FatEditor e(os, object, blockSize);
    e.m_salt = (*core)->salt();
    e.m_normFlags = (*core)->normFlags();
    e.m_flags = (*core)->flags();
    e.m_hdr.tableBlock = h.tableBlock;
    e.m_hdr.tableBlocks = h.tableBlocks;
    e.m_hdr.tableShift = h.tableShift;
    e.m_hdr.freeBlock = h.freeBlock;
    e.m_hdr.leafCount = h.leafCount;
    e.m_hdr.entryCount = h.entryCount;
    e.m_initialFreeBlock = h.freeBlock;
    return e;
}

FatEditor FatEditor::createEmpty(write::ObjectWriter& os, uint64_t object, uint32_t blockSize, uint64_t salt,
                                 uint64_t normFlags, uint64_t zapFlags) {
    // S11 §5.7.1: header with an embedded table whose every entry is 1, and
    // leaf 1 with prefix 0, prefix length 0.
    FatEditor e(os, object, blockSize);
    e.m_fresh = true;
    e.m_initialFreeBlock = 0;
    e.m_salt = salt;
    e.m_normFlags = normFlags;
    e.m_flags = zapFlags;
    e.m_hdr.tableShift = uint64_t(e.m_blockShift - 4);
    e.m_hdr.freeBlock = 2;
    e.m_hdr.leafCount = 1;
    std::vector<uint8_t>& h = e.newBlock(0);   // reserved space stays zero
    for (uint64_t j = 0; j < (uint64_t(1) << e.m_hdr.tableShift); ++j)
        codec::store64(h.data() + blockSize / 2 + 8 * j, 1, e.m_order);
    LeafEditor(e.newBlock(1), e.m_order).format(0, 0, normFlags != 0 ? kLeafFlagCdSorted : 0);
    e.m_checkedLeaves.insert(1);
    return e;
}

// ---------------------------------------------------------------------------
// Blocks and the pointer table

std::vector<uint8_t>& FatEditor::newBlock(uint64_t id) {
    std::vector<uint8_t>& b = m_blocks[id];
    b.assign(m_blockSize, 0);
    m_dirty.insert(id);
    return b;
}

Result<std::vector<uint8_t>*> FatEditor::block(uint64_t id) {
    auto it = m_blocks.find(id);
    if (it != m_blocks.end()) return &it->second;
    if (m_fresh || id >= m_initialFreeBlock) return corrupt("block " + std::to_string(id) + " is not in use");
    std::vector<uint8_t>& b = m_blocks[id];
    b.resize(m_blockSize);
    if (auto r = m_os.read(m_object, id * m_blockSize, b); !r) {
        m_blocks.erase(id);
        return r.error();
    }
    return &b;
}

uint64_t FatEditor::allocBlock() {
    // New blocks go at "free block" (S11 §3.3); holes below it are not reused.
    const uint64_t id = m_hdr.freeBlock++;
    newBlock(id);
    return id;
}

Result<uint64_t> FatEditor::tableEntry(uint64_t j) {
    if (m_hdr.tableBlocks == 0) {   // S11 §3.4.1
        auto b0 = block(0);
        if (!b0) return b0.error();
        return codec::load64((*b0)->data() + m_blockSize / 2 + 8 * j, m_order);
    }
    const uint64_t perBlock = m_blockSize / 8;   // S11 §3.4.2
    auto b = block(m_hdr.tableBlock + j / perBlock);
    if (!b) return b.error();
    return codec::load64((*b)->data() + 8 * (j % perBlock), m_order);
}

Result<void> FatEditor::setTableEntry(uint64_t j, uint64_t leafBlock) {
    uint64_t id = 0, offset = 0;
    if (m_hdr.tableBlocks == 0) {
        offset = m_blockSize / 2 + 8 * j;
    } else {
        const uint64_t perBlock = m_blockSize / 8;
        id = m_hdr.tableBlock + j / perBlock;
        offset = 8 * (j % perBlock);
    }
    auto b = block(id);
    if (!b) return b.error();
    codec::store64((*b)->data() + offset, leafBlock, m_order);
    m_dirty.insert(id);
    return {};
}

Result<void> FatEditor::doubleTable() {
    // S11 §3.4.2, §3.4.3, §5.8: entries 2j and 2j+1 of the new table are old
    // entry j; the first external table is one block (t = bs - 3), each later
    // one twice the blocks.  The copy is made in one step, so no copy in
    // progress is ever written.
    const uint64_t t = m_hdr.tableShift;
    if (t >= uint64_t(zapHashBits(false, m_flags) - 2)) return makeError(UZFS_ENOSPC, "ZAP: pointer table at its largest");
    std::vector<uint64_t> old(uint64_t(1) << t);
    for (uint64_t j = 0; j < old.size(); ++j) {
        auto e = tableEntry(j);
        if (!e) return e.error();
        old[j] = *e;
    }
    const uint64_t blocks = m_hdr.tableBlocks == 0 ? 1 : 2 * m_hdr.tableBlocks;
    const uint64_t first = m_hdr.freeBlock;
    for (uint64_t i = 0; i < blocks; ++i) allocBlock();
    if (m_hdr.tableBlocks != 0) {
        // The old table's blocks are freed (holes below "free block", S11 §5.8);
        // the embedded table is left in place and ignored (S11 §3.4.1).
        for (uint64_t i = 0; i < m_hdr.tableBlocks; ++i) {
            m_blocks.erase(m_hdr.tableBlock + i);
            m_dirty.erase(m_hdr.tableBlock + i);
        }
        if (m_hdr.tableBlock < m_initialFreeBlock) m_freed.push_back({m_hdr.tableBlock, m_hdr.tableBlocks});
    }
    m_hdr.tableBlock = first;
    m_hdr.tableBlocks = blocks;
    m_hdr.tableShift = t + 1;
    for (uint64_t j = 0; j < old.size(); ++j) {
        if (auto r = setTableEntry(2 * j, old[j]); !r) return r;
        if (auto r = setTableEntry(2 * j + 1, old[j]); !r) return r;
    }
    return {};
}

// ---------------------------------------------------------------------------
// Leaves

Result<LeafEditor> FatEditor::leaf(uint64_t id) {
    auto b = block(id);
    if (!b) return b.error();
    LeafEditor l(**b, m_order);
    if (m_checkedLeaves.insert(id).second) {
        if (auto r = l.validate(1); !r) return r.error();
    }
    return l;
}

Result<uint64_t> FatEditor::leafFor(uint64_t hash) {
    // S11 §5.1.6, §5.4.2 steps 3 and 4.
    const uint64_t t = m_hdr.tableShift;
    auto L = tableEntry(t == 0 ? 0 : hash >> (64 - t));
    if (!L) return L.error();
    if (*L == 0 || *L >= m_hdr.freeBlock) return corrupt("pointer table entry out of range");
    auto l = leaf(*L);
    if (!l) return l.error();
    const unsigned p = l->prefixLen();
    if (p > t || (p != 0 && (hash >> (64 - p)) != l->prefix())) return corrupt("leaf prefix does not match the hash");
    return *L;
}

Result<void> FatEditor::splitLeaf(uint64_t id) {
    // S11 §5.8: entries with hash bit 63 - p set move to a new leaf with
    // prefix 2v + 1; the old leaf becomes 2v; both get length p + 1; the
    // upper half of the old pointer range goes to the new leaf.
    auto l = leaf(id);
    if (!l) return l.error();
    const uint64_t v = l->prefix();
    const unsigned p = l->prefixLen();
    if (p == m_hdr.tableShift) {
        if (auto r = doubleTable(); !r) return r;
    }
    const uint64_t t = m_hdr.tableShift;
    const std::vector<LeafRecord> records = l->records();
    const uint8_t flags = l->flags();

    const uint64_t newId = allocBlock();
    ++m_hdr.leafCount;
    m_checkedLeaves.insert(newId);
    auto oldBlock = block(id);
    if (!oldBlock) return oldBlock.error();
    LeafEditor low(**oldBlock, m_order), high(m_blocks[newId], m_order);
    low.format(2 * v, p + 1, flags);
    high.format(2 * v + 1, p + 1, flags);
    for (const LeafRecord& r : records) ((r.hash >> (63 - p)) & 1 ? high : low).insert(r);
    m_dirty.insert(id);

    const uint64_t lo = v << (t - p), hi = (v + 1) << (t - p);
    for (uint64_t j = lo + (hi - lo) / 2; j < hi; ++j)
        if (auto r = setTableEntry(j, newId); !r) return r;
    return {};
}

// ---------------------------------------------------------------------------
// Entries

Result<uint64_t> FatEditor::hashOf(std::string_view name) const {
    auto raw = zapHashChecked(name, m_salt, m_normFlags);   // S11 §5.1.2
    if (!raw) return raw.error();
    return zapTruncateHash(*raw, zapHashBits(false, m_flags));
}

Result<LeafRecord> FatEditor::makeRecord(std::string_view name, uint64_t hash, uint32_t cd, uint8_t intSize,
                                         std::span<const uint64_t> values) const {
    LeafRecord r;
    r.hash = hash;
    r.cd = cd;
    r.intSize = intSize;
    // S11 §3.7: the key as given plus one NUL; values big-endian.
    r.key.assign(name.begin(), name.end());
    r.key.push_back(0);
    r.keyLength = uint16_t(r.key.size());
    r.valueLength = uint16_t(values.size());
    r.value.reserve(values.size() * intSize);
    for (uint64_t v : values)
        for (int i = intSize - 1; i >= 0; --i) r.value.push_back(uint8_t(v >> (8 * i)));
    if (r.chunksNeeded() > LeafEditor::chunkCount(m_blockSize))
        return makeError(UZFS_EINVAL, "ZAP: entry does not fit a leaf of this block size");
    return r;
}

Result<void> FatEditor::insert(const LeafRecord& r) {
    const unsigned maxPrefix = unsigned(zapHashBits(false, m_flags) - 2);   // S11 §5.8
    for (;;) {
        auto id = leafFor(r.hash);
        if (!id) return id.error();
        auto l = leaf(*id);
        if (!l) return l.error();
        if (l->fits(r)) {
            l->insert(r);
            m_dirty.insert(*id);
            ++m_hdr.entryCount;
            return {};
        }
        // A split separates entries only below the hash bits they all share;
        // if that is at or beyond the deepest prefix, the leaf stays full.
        uint64_t differ = 0;
        for (const LeafRecord& o : l->records()) differ |= o.hash ^ r.hash;
        const unsigned shared = differ == 0 ? 64u : unsigned(std::countl_zero(differ));
        if (shared >= maxPrefix || l->prefixLen() >= maxPrefix)
            return makeError(UZFS_ENOSPC, "ZAP: too many entries with the same hash for one leaf");
        if (auto s = splitLeaf(*id); !s) return s;
    }
}

Result<void> FatEditor::put(std::string_view name, uint8_t intSize, std::span<const uint64_t> values) {
    auto H = hashOf(name);
    if (!H) return H.error();
    auto r = makeRecord(name, *H, 0, intSize, values);
    if (!r) return r.error();
    auto id = leafFor(*H);
    if (!id) return id.error();
    auto l = leaf(*id);
    if (!l) return l.error();
    // Every entry with hash H is in this leaf (S11 §5.8).
    if (const uint16_t c = l->find(*H, r->key); c != kChainEnd) {
        r->cd = l->record(c).cd;   // a replaced entry keeps its cd
        l->erase(c);
        m_dirty.insert(*id);
        --m_hdr.entryCount;
    } else {
        // S11 §5.3: the lowest cd not used with this hash.
        std::vector<uint32_t> used = l->cdsWithHash(*H);
        std::sort(used.begin(), used.end());
        uint64_t cd = 0;
        for (uint32_t u : used)
            if (u == cd) ++cd;
        const uint64_t maxCd = (m_flags & kZapFlagHash64) ? 65534 : 0xFFFFFFFEULL;
        if (cd > maxCd) return makeError(UZFS_ENOSPC, "ZAP: no collision differentiator left");
        r->cd = uint32_t(cd);
    }
    return insert(*r);
}

Result<void> FatEditor::putWithCd(std::string_view name, uint32_t cd, uint8_t intSize, std::span<const uint64_t> values) {
    auto H = hashOf(name);
    if (!H) return H.error();
    auto r = makeRecord(name, *H, cd, intSize, values);
    if (!r) return r.error();
    return insert(*r);
}

Result<void> FatEditor::erase(std::string_view name) {
    auto H = hashOf(name);
    if (!H) return H.error();
    auto id = leafFor(*H);
    if (!id) return id.error();
    auto l = leaf(*id);
    if (!l) return l.error();
    std::vector<uint8_t> key(name.begin(), name.end());
    key.push_back(0);
    const uint16_t c = l->find(*H, key);
    if (c == kChainEnd) return makeError(UZFS_ENOENT, "ZAP: no such name");
    // Empty leaves are kept; merging siblings (S11 §5.8) is optional.
    l->erase(c);
    m_dirty.insert(*id);
    --m_hdr.entryCount;
    return {};
}

Result<void> FatEditor::flush() {
    auto b0 = block(0);
    if (!b0) return b0.error();
    uint8_t* h = (*b0)->data();
    // S11 §3.3; no table copy is ever left in progress.
    codec::store64(h + fathdr::blockType, kBlockTypeHeader, m_order);
    codec::store64(h + fathdr::magic, kFatMagic, m_order);
    codec::store64(h + fathdr::tableBlock, m_hdr.tableBlock, m_order);
    codec::store64(h + fathdr::tableBlocks, m_hdr.tableBlocks, m_order);
    codec::store64(h + fathdr::tableShift, m_hdr.tableShift, m_order);
    codec::store64(h + fathdr::nextTableBlock, 0, m_order);
    codec::store64(h + fathdr::blocksCopied, 0, m_order);
    codec::store64(h + fathdr::freeBlock, m_hdr.freeBlock, m_order);
    codec::store64(h + fathdr::leafCount, m_hdr.leafCount, m_order);
    codec::store64(h + fathdr::entryCount, m_hdr.entryCount, m_order);
    codec::store64(h + fathdr::salt, m_salt, m_order);
    codec::store64(h + fathdr::normFlags, m_normFlags, m_order);
    codec::store64(h + fathdr::flags, m_flags, m_order);
    m_dirty.insert(0);
    for (uint64_t id : m_dirty)
        if (auto r = m_os.write(m_object, id * m_blockSize, m_blocks.at(id)); !r) return r;
    for (auto [first, count] : m_freed)
        if (auto r = m_os.freeRange(m_object, first * m_blockSize, count * m_blockSize); !r) return r;
    m_dirty.clear();
    m_freed.clear();
    return {};
}

} // namespace userzfs::zap
