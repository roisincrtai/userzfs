// object_writer.cpp — writable object sets: dirty state and copy-on-write
// sync (specs S09, S10, S16, S07).
//
// Model.  Every object (the meta-dnode, object 0, included) is its dnode as
// last synced plus three kinds of open-txg state:
//   - dirty level-0 blocks: the full new contents of a data block;
//   - freed block ids: an interval set of level-0 blocks punched to holes
//     (dirty blocks take precedence over it);
//   - grown levels: when a write needs more levels (S10 §4.5) the old top
//     block pointers become entries of a new indirect block that exists only
//     in memory until sync ("pending indirect blocks").
// Reads look at that state first, then at the synced tree.
//
// Sync, bottom-up (objects.md "Dirty data and copy-on-write"): for each dirty
// object, walk its tree from the dnode's block pointers down to the changed
// level-0 blocks, write the changed blocks and rewrite each indirect block on
// the way back up; then write the dnodes into the dnode array (the meta-
// dnode's data) and sync the meta-dnode the same way; then the root.  Every
// block replaced or punched is killed (freed through the BlockWriter, or the
// installed kill handler); accounting counts born minus killed (S16 §5.9).
//
// Pools written by stock software (S03 §10):
//   - hole_birth (Policy::holeBirth): a hole that replaces a block pointer with
//     non-zero logical birth carries the sync txg (rule 1); an indirect block
//     built from a hole with birth b gets child holes of birth b (rule 3); a
//     hole that stays a hole is kept as it was (its birth unchanged).
//   - embedded_data: embedded pointers are read through the block reader,
//     kept bit for bit in rewritten indirect blocks and dnodes, and killed
//     with no space freed (U = C = 0, S16 §5.9.1); new blocks are never
//     embedded.
//   - object-set roots of every size class keep everything beyond the
//     meta-dnode as read; sets whose flags say accounting is complete refuse
//     object changes unless the owner turned accounting on (setAccounting).
//
// Filesystems (S33–S37):
//   - large dnodes: an object of S slots takes S free slots of one dnode
//     block; its interior slots stay reserved until the free is synced.
//   - spill blocks (S10 §2.2): written at sync as a level-0 block of type 44.
//   - user/group/project accounting (S37 §4.3): each ordinary dnode written
//     contributes (its new state − its state at the end of the previous txg)
//     to the used objects 2^64−1/−2/−3, applied before the root is written.
#include "object_writer.h"

#include "../codec/compress.h"
#include "../format/objtype.h"
#include "../zap/zap.h"
#include "../zap/zap_writer.h"

#include <atomic>
#include <cstdio>

#include <algorithm>
#include <cstring>
#include <map>
#include <set>
#include <tuple>

namespace userzfs::write {
namespace {

using dmu::DnodeInfo;
using format::BlockPointer;
using Buffer = std::vector<uint8_t>;

constexpr size_t kBp = format::kBlockPointerSize;
constexpr uint64_t kAll = ~uint64_t(0);
constexpr size_t kSlot = dmu::kDnodeSlotSize;
constexpr uint32_t kMetaBlockSize = 16384;          // S09 §2.2 / §3.1
constexpr uint8_t kMetaIndirectShift = 17;
constexpr uint8_t kMetaLevelsDataset = 6, kMetaLevelsMos = 1;
constexpr size_t kRootType = 704;                    // S09 §2.1
constexpr size_t kRootFlags = 712;
constexpr uint64_t kAccountingFlags = 7;             // S09 §3.3 bits 0–2
constexpr uint64_t kDefaultRootSize = 2048;          // S09 §4.2: version 5000 without project_quota
constexpr uint32_t kMaxDataBlock = 128 * 1024;       // S10 §3.1 without large_blocks
constexpr unsigned kCreateMinShift = 12;             // S10 §3.1: what current writers create
constexpr size_t kCacheLimit = 2048;

uint64_t shlSat(uint64_t x, unsigned s) {
    if (x == 0 || s == 0) return x;
    if (s >= 64 || (x >> (64 - s)) != 0) return kAll;
    return x << s;
}
uint64_t shr(uint64_t x, unsigned s) { return s >= 64 ? 0 : x >> s; }
bool isPow2(uint64_t v) { return v && (v & (v - 1)) == 0; }

Error corrupt(const std::string& why) { return makeError(UZFS_ECORRUPT, why); }

// Closed intervals [first, last] of level-0 block ids, kept disjoint.
class IntervalSet {
public:
    void add(uint64_t lo, uint64_t hi) {
        auto it = m_set.upper_bound(lo);
        if (it != m_set.begin()) {
            auto p = std::prev(it);
            if (p->second >= lo || (p->second != kAll && p->second + 1 == lo)) {
                lo = p->first;
                hi = std::max(hi, p->second);
                it = m_set.erase(p);
            }
        }
        while (it != m_set.end() && (it->first <= hi || (hi != kAll && it->first == hi + 1))) {
            hi = std::max(hi, it->second);
            it = m_set.erase(it);
        }
        m_set[lo] = hi;
    }
    bool contains(uint64_t x) const { return covers(x, x); }
    bool intersects(uint64_t lo, uint64_t hi) const {
        auto it = m_set.upper_bound(hi);
        if (it == m_set.begin()) return false;
        return std::prev(it)->second >= lo;
    }
    bool covers(uint64_t lo, uint64_t hi) const {
        auto it = m_set.upper_bound(lo);
        if (it == m_set.begin()) return false;
        return std::prev(it)->second >= hi;
    }
    void clear() { m_set.clear(); }

private:
    std::map<uint64_t, uint64_t> m_set;
};

// What one dnode state adds to the accounting totals (S37 §4.2).
struct Contrib {
    bool charged = false;
    uint64_t space = 0, count = 0;
    uint64_t user = 0, group = 0, project = 0;
};

constexpr uint32_t kSaMagic = 0x002F505A;   // S34 §3.4
constexpr uint8_t kBonusZnode = 17, kBonusSa = 44;
constexpr uint8_t kFlagSpaceCharged = 0x02, kFlagCountCharged = 0x08;   // S37 §3.2
constexpr uint8_t kTypeUsed = 39;           // S37 §2.1
constexpr uint8_t kTypeSaBlock = 44;        // spill blocks (S34 §5.2)

bool isAccountingObject(uint64_t n) {
    return n == dmu::kUserUsedObject || n == dmu::kGroupUsedObject || n == dmu::kProjectUsedObject;
}
size_t accountingRootOffset(uint64_t n) {   // S09 §2.1
    return n == dmu::kUserUsedObject ? 1024 : n == dmu::kGroupUsedObject ? 1536 : 2048;
}

// S37 §4.1: identities from the bonus at fixed offsets.
Contrib contribOf(const DnodeInfo& d, ByteOrder order) {
    Contrib c;
    if (!d.allocated() || (d.bonusType != kBonusZnode && d.bonusType != kBonusSa)) return c;
    c.charged = true;
    if (d.flags & kFlagSpaceCharged) c.space = 512 + d.usedBytes();
    if (d.flags & kFlagCountCharged) c.count = 1;
    const auto& b = d.bonus;
    if (d.bonusType == kBonusZnode) {
        if (b.size() >= 144) {
            c.user = codec::load64(b.data() + 128, order);
            c.group = codec::load64(b.data() + 136, order);
        }
        return c;
    }
    if (b.size() < 8) return c;
    ByteOrder o = order;
    uint32_t magic = codec::load32(b.data(), o);
    if (magic != kSaMagic) {
        o = codec::otherByteOrder(order);
        magic = codec::load32(b.data(), o);
        if (magic != kSaMagic) return c;   // magic 0: an object being created (user 0, group 0)
    }
    const size_t H = size_t(codec::load16(b.data() + 4, o) >> 10) * 8;
    if (b.size() >= H + 56) {
        c.user = codec::load64(b.data() + H + 24, o);
        c.group = codec::load64(b.data() + H + 32, o);
        const uint64_t flags = codec::load64(b.data() + H + 48, o);
        if (((flags >> 47) & 1) && b.size() >= H + 136) c.project = codec::load64(b.data() + H + 128, o);
    }
    return c;
}

struct Obj {
    DnodeInfo d;                   // type 0: free
    bool interior = false;         // an interior slot of a large dnode on disk (S09 §4.5)
    bool destroyed = false;        // destroyed in the open txg; the slot is reused only after sync
    std::map<uint64_t, Buffer> dirty;
    IntervalSet freed;
    std::map<std::pair<unsigned, uint64_t>, Buffer> pending;   // (level, id) → grown indirect block
    bool spillDirty = false;       // newSpill replaces the spill block at sync (empty: removed)
    Buffer newSpill;
    Contrib synced;                // contribution of the state at the end of the previous txg (S37 §4.3)
    uint8_t reservedBy = 0;        // interior slot of a large dnode created or freed in the open txg
};

// Bytes of one block as reads see them.
struct View {
    const uint8_t* data = nullptr;
    size_t size = 0;
    ByteOrder order = codec::hostByteOrder();
    bool zero = false;
    dmu::BlockData keep;   // owns `data` when it comes from the reader
};

class ObjectSetWriter final : public WritableObjectSet {
public:
    explicit ObjectSetWriter(dmu::BlockReader& reader) : m_reader(reader) {}

    Result<void> initNew(uint64_t type);
    Result<void> initOpen(const BlockPointer& rootBp);

    // ObjectWriter
    Result<uint64_t> createObject(uint8_t type, uint32_t dataBlockSize, uint8_t bonusType, uint16_t bonusLength,
                                  uint8_t indirectShift) override;
    Result<void> createObjectAt(uint64_t object, uint8_t type, uint32_t dataBlockSize, uint8_t bonusType,
                                uint16_t bonusLength, uint8_t indirectShift) override;
    Result<void> destroyObject(uint64_t object) override;
    Result<void> read(uint64_t object, uint64_t offset, std::span<uint8_t> out) override;
    Result<void> write(uint64_t object, uint64_t offset, std::span<const uint8_t> data) override;
    Result<void> freeRange(uint64_t object, uint64_t offset, uint64_t length) override;
    Result<std::vector<uint8_t>> bonus(uint64_t object) override;
    Result<void> setBonus(uint64_t object, std::span<const uint8_t> bonus) override;
    Result<dmu::DnodeInfo> info(uint64_t object) override;
    ByteOrder order() const override { return m_order; }
    Result<void> setBlockSize(uint64_t object, uint32_t dataBlockSize) override;
    Result<void> setObjectType(uint64_t object, uint8_t type) override;
    Result<uint64_t> createObjectSpec(const ObjectSpec& spec, uint64_t maxObject) override;
    Result<std::vector<uint8_t>> spill(uint64_t object) override;
    Result<void> setSpill(uint64_t object, std::span<const uint8_t> data) override;
    Result<void> setBonusType(uint64_t object, uint8_t bonusType) override;

    // WritableObjectSet
    bool dirty() const override { return m_rootDirty || !m_dirtyObjects.empty(); }
    Result<BlockPointer> sync(uint64_t txg, BlockWriter& writer) override;
    Accounting takeAccounting() override { return std::exchange(m_acct, Accounting{}); }
    void setPolicy(const Policy& policy) override { m_policy = policy; }
    const Policy& policy() const override { return m_policy; }
    Result<void> setRootSize(uint64_t lsize) override;
    uint64_t rootFlags() const override { return codec::load64(m_root.data() + kRootFlags, m_order); }
    void setRootFlags(uint64_t flags) override {
        if (flags == rootFlags()) return;
        codec::store64(m_root.data() + kRootFlags, flags, m_order);
        m_rootDirty = true;
    }
    void setAccounting(const AccountingMode& mode) override { m_acctMode = mode; }
    AccountingMode accounting() const override { return m_acctMode; }
    bool takeLargeDnodeWritten() override { return std::exchange(m_largeDnode, false); }
    std::vector<uint8_t> intentLogHeader() const override {
        return std::vector<uint8_t>(m_root.begin() + 512, m_root.begin() + 704);
    }
    void setIntentLogHeader(std::span<const uint8_t> header) override {
        if (header.size() != 192 || std::equal(header.begin(), header.end(), m_root.begin() + 512)) return;
        std::copy(header.begin(), header.end(), m_root.begin() + 512);
        m_rootDirty = true;
    }
    Result<void> createObjectSpecAt(uint64_t object, const ObjectSpec& spec) override { return createAt(object, spec); }
    uint64_t instanceId() const override { return m_instance; }
    void setKillHandler(KillHandler handler) override { m_kill = std::move(handler); }
    uint64_t type() const override { return m_type; }
    BlockPointer rootBp() const override { return m_rootBp; }
    uint64_t syncPass() const override { return m_pass; }

private:
    // --- objects ---
    Result<Obj*> object(uint64_t n);
    Result<Obj*> allocatedObject(uint64_t n);
    Result<void> checkMutable() const;
    Result<bool> slotFreeOnDisk(uint64_t n, uint64_t& cachedBlock, std::vector<int>& cachedMap);
    void markDirty(uint64_t n) { m_dirtyObjects.insert(n); }
    uint32_t slotsPerDnodeBlock() const { return m_meta.d.dataBlockSize / uint32_t(kSlot); }

    // --- reading the current state ---
    Result<dmu::BlockData> cachedRead(uint64_t obj, unsigned level, uint64_t id, const BlockPointer& bp,
                                      const DnodeInfo& d);
    Result<BlockPointer> lookup(Obj& o, unsigned level, uint64_t id);
    Result<View> blockView(Obj& o, uint64_t id);
    View zeros(size_t size);

    // --- changing it ---
    Result<Buffer*> dirtyBuffer(Obj& o, uint64_t id, bool wholeBlock);
    Result<void> writeData(Obj& o, uint64_t offset, std::span<const uint8_t> data);
    Result<void> zeroInBlock(Obj& o, uint64_t id, uint64_t from, uint64_t length);
    Result<void> growLevels(Obj& o, uint64_t maxBlockId);

    // --- sync ---
    bool changed(const Obj& o, unsigned level, uint64_t id) const;
    Result<void> syncTree(Obj& o);
    Result<BlockPointer> syncNode(Obj& o, unsigned level, uint64_t id, const BlockPointer& old);
    Result<BlockPointer> writeNode(Obj* o, const Buffer& contents, BlockWriter::Params p, const BlockPointer& old);
    BlockWriter::Params paramsFor(const DnodeInfo& d, unsigned level, const BlockPointer& old) const;
    Result<void> killSubtree(Obj& o, const BlockPointer& bp, unsigned level);
    void kill(Obj* o, const BlockPointer& bp);
    BlockPointer replacementHole(const BlockPointer& old, uint64_t fallbackLsize) const;
    void born(Obj* o, const BlockPointer& bp);
    Result<BlockPointer> syncAll(uint64_t txg);
    Result<void> createAt(uint64_t n, const ObjectSpec& spec);
    Result<void> syncSpill(Obj& o);
    Result<void> applyAccounting(const std::map<std::pair<int, uint64_t>, std::pair<int64_t, int64_t>>& deltas);

    dmu::BlockReader& m_reader;
    ByteOrder m_order = codec::hostByteOrder();
    uint64_t m_type = 0;
    Buffer m_root;                      // root block contents (size class bytes)
    Obj m_meta;                         // object 0
    std::map<uint64_t, Obj> m_objects;  // loaded ordinary objects
    std::set<uint64_t> m_dirtyObjects;
    bool m_rootDirty = false;
    bool m_failed = false;
    BlockPointer m_rootBp;
    Policy m_policy;
    KillHandler m_kill;
    uint64_t m_txg = 0, m_pass = 0;
    uint64_t m_allocHint = 1;
    std::map<uint64_t, uint64_t> m_slotHints;   // slots -> first number worth trying
    Accounting m_acct;
    BlockWriter* m_writer = nullptr;    // during sync
    std::map<std::tuple<uint64_t, unsigned, uint64_t>, dmu::BlockData> m_cache;   // synced blocks
    std::map<size_t, std::shared_ptr<const Buffer>> m_zeros;
    AccountingMode m_acctMode;
    bool m_largeDnode = false;
    inline static std::atomic<uint64_t> s_instances{1};
    uint64_t m_instance = s_instances++;
};

// --- setup ------------------------------------------------------------------

DnodeInfo newMetaDnode(uint64_t osType, ByteOrder order) {
    DnodeInfo m;   // S09 §2.2
    m.object = 0;
    m.type = format::objtype::kDnode;
    m.indirectShift = kMetaIndirectShift;
    m.levels = osType == dmu::kObjsetTypeMeta ? kMetaLevelsMos : kMetaLevelsDataset;
    m.nblkptr = 3;
    m.dataBlockSize = kMetaBlockSize;
    m.flags = DnodeInfo::kFlagUsedBytes;   // S10 §4.8: bytes at version ≥ 3
    m.blkptr.assign(3, format::holeBlockPointer());
    m.order = order;
    return m;
}

Result<void> ObjectSetWriter::initNew(uint64_t type) {
    if (type < dmu::kObjsetTypeMeta || type > dmu::kObjsetTypeOther)
        return makeError(UZFS_EINVAL, "object-set type " + std::to_string(type) + " cannot be stored (S09 §3.2)");
    m_type = type;
    m_root.assign(kDefaultRootSize, 0);
    codec::store64(m_root.data() + kRootType, type, m_order);   // flags 0 (S09 §3.3)
    m_meta.d = newMetaDnode(type, m_order);
    m_rootBp = format::holeBlockPointer();
    m_rootDirty = true;   // a new set is written by its first sync
    return {};
}

Result<void> ObjectSetWriter::initOpen(const BlockPointer& rootBp) {
    if (rootBp.isHole())
        return makeError(UZFS_EINVAL, "a hole root is an empty object set without a type (S09 §4.1); use create()");
    if (rootBp.embedded || rootBp.type != format::objtype::kObjset || rootBp.level != 0)
        return corrupt("object-set root is not a level-0 DMU objset block");
    if (rootBp.lsize != 1024 && rootBp.lsize != 2048 && rootBp.lsize != 4096)
        return corrupt("object-set root lsize " + std::to_string(rootBp.lsize) + " is not a size class (S09 §4.1)");
    if (rootBp.crypt != format::CryptVariant::None)
        return makeError(UZFS_ENOTSUP, "writing encrypted object sets is not supported yet (M13)");
    auto root = m_reader.read(rootBp);
    if (!root) return root.error();
    if (root->order != m_order)
        return makeError(UZFS_ENOTSUP, "object set written in the other byte order: not writable yet");
    if (root->size() != rootBp.lsize) return corrupt("object-set root has the wrong size");
    m_root.assign(root->data(), root->data() + root->size());
    m_type = codec::load64(m_root.data() + kRootType, m_order);
    if (m_type < dmu::kObjsetTypeMeta || m_type > dmu::kObjsetTypeOther)
        return corrupt("object-set type " + std::to_string(m_type) + " is invalid (S09 §3.2)");
    auto meta = dmu::decodeDnode(std::span<const uint8_t>(m_root.data(), kSlot), m_order, 0);
    if (!meta) return makeError(meta.error().code, "meta-dnode: " + meta.error().message);
    if (!meta->allocated()) return corrupt("meta-dnode is free in a non-hole object-set root (S09 §4.1)");
    if (meta->type != format::objtype::kDnode || meta->dataBlockSize % kSlot || meta->dataBlockSize < kSlot)
        return corrupt("meta-dnode has an unusable type or block size");
    if (!(meta->flags & DnodeInfo::kFlagUsedBytes)) {   // S10 §4.8
        meta->used *= 512;
        meta->flags |= DnodeInfo::kFlagUsedBytes;
    }
    m_meta.d = std::move(*meta);
    m_rootBp = rootBp;
    return {};
}

Result<void> ObjectSetWriter::setRootSize(uint64_t lsize) {
    if (lsize != 1024 && lsize != 2048 && lsize != 4096)
        return makeError(UZFS_EINVAL, "root size must be 1024, 2048 or 4096 (S09 §2.1)");
    if (lsize < m_root.size()) return makeError(UZFS_EINVAL, "a root is never shrunk (S09 §4.2)");
    if (lsize > m_root.size()) {
        m_root.resize(size_t(lsize), 0);   // larger classes extend with zeros (S09 §4.1)
        m_rootDirty = true;
    }
    return {};
}

// --- objects ----------------------------------------------------------------

Result<Obj*> ObjectSetWriter::object(uint64_t n) {
    if (n == 0) return &m_meta;
    if (isAccountingObject(n)) {   // dnodes in the root (S09 §2.1)
        auto it = m_objects.find(n);
        if (it != m_objects.end()) return &it->second;
        Obj o;
        o.d.object = n;
        o.d.order = m_order;
        const size_t off = accountingRootOffset(n);
        if (off + kSlot <= m_root.size()) {
            auto info = dmu::decodeDnode(std::span<const uint8_t>(m_root.data() + off, kSlot), m_order, n);
            if (!info) return info.error();
            if (info->allocated()) {
                if (!(info->flags & DnodeInfo::kFlagUsedBytes)) {
                    info->used *= 512;
                    info->flags |= DnodeInfo::kFlagUsedBytes;
                }
                o.d = std::move(*info);
            }
        }
        return &m_objects.emplace(n, std::move(o)).first->second;
    }
    if (n > dmu::kMaxObjectNumber)
        return makeError(UZFS_ENOENT, "object " + std::to_string(n) + " is not an ordinary object (S09 §3.4)");
    auto it = m_objects.find(n);
    if (it != m_objects.end()) return &it->second;

    Obj o;
    o.d.object = n;
    o.d.order = m_order;
    // S09 §4.4: block b = N / E, slot s = N mod E of the dnode array.
    const uint64_t perBlock = slotsPerDnodeBlock();
    const uint64_t b = n / perBlock;
    const size_t s = size_t(n % perBlock);
    if (b <= m_meta.d.maxBlockId) {
        auto view = blockView(m_meta, b);
        if (!view) return view.error();
        if (!view->zero) {
            auto map = dmu::dnodeSlotMap(std::span<const uint8_t>(view->data, view->size));
            if (!map) return map.error();
            if ((*map)[s] < 0) {
                o.interior = true;
            } else if ((*map)[s] > 0) {
                auto info = dmu::decodeDnode(
                    std::span<const uint8_t>(view->data + s * kSlot, size_t((*map)[s]) * kSlot), view->order, n);
                if (!info) return info.error();
                // A foreign-order dnode re-encodes in our order losslessly
                // except its bonus, whose layout depends on the bonus type.
                if (view->order != m_order && info->bonusLength > 0)
                    return makeError(UZFS_ENOTSUP, "object " + std::to_string(n) +
                                                       ": dnode with a bonus in the other byte order is not writable yet");
                if (!(info->flags & DnodeInfo::kFlagUsedBytes)) {   // S10 §4.8
                    info->used *= 512;
                    info->flags |= DnodeInfo::kFlagUsedBytes;
                }
                info->order = m_order;
                o.d = std::move(*info);
                o.synced = contribOf(o.d, m_order);
            }
        }
    }
    return &m_objects.emplace(n, std::move(o)).first->second;
}

Result<Obj*> ObjectSetWriter::allocatedObject(uint64_t n) {
    if (m_failed) return makeError(UZFS_EIO, "an earlier sync failed; the object set is unusable");
    if (n == 0) return makeError(UZFS_EINVAL, "object 0 is the meta-dnode (S09 §3.4)");
    auto o = object(n);
    if (!o) return o.error();
    if (!(*o)->d.allocated() || (*o)->destroyed)
        return makeError(UZFS_ENOENT, "object " + std::to_string(n) + " does not exist");
    return *o;
}

// S03 §10.4.13: a filesystem whose flags say "complete" must be kept
// complete by any writer that modifies it (S37).  This writer does not update
// the user/group/project-used objects, so it changes no object of such a set.
Result<void> ObjectSetWriter::checkMutable() const {
    if (m_failed) return makeError(UZFS_EIO, "an earlier sync failed; the object set is unusable");
    if ((rootFlags() & kAccountingFlags) && !m_acctMode.space)
        return makeError(UZFS_ENOTSUP, "object set has complete user/group/project accounting (S09 §3.3 flags " +
                                           std::to_string(rootFlags()) + "); keeping it complete (S37) is not supported");
    return {};
}

// Whether slot `n` is free in the synced dnode array (S09 §4.5).
Result<bool> ObjectSetWriter::slotFreeOnDisk(uint64_t n, uint64_t& cachedBlock, std::vector<int>& cachedMap) {
    const uint64_t perBlock = slotsPerDnodeBlock();
    const uint64_t b = n / perBlock;
    if (b > m_meta.d.maxBlockId) return true;
    if (cachedMap.empty() || cachedBlock != b) {
        auto view = blockView(m_meta, b);
        if (!view) return view.error();
        if (view->zero) {
            cachedMap.assign(perBlock, 0);
        } else {
            auto map = dmu::dnodeSlotMap(std::span<const uint8_t>(view->data, view->size));
            if (!map) return map.error();
            cachedMap = std::move(*map);
        }
        cachedBlock = b;
    }
    return cachedMap[size_t(n % perBlock)] == 0;
}

Result<uint64_t> ObjectSetWriter::createObject(uint8_t type, uint32_t dataBlockSize, uint8_t bonusType,
                                               uint16_t bonusLength, uint8_t indirectShift) {
    ObjectSpec spec;
    spec.type = type;
    spec.dataBlockSize = dataBlockSize;
    spec.bonusType = bonusType;
    spec.bonusLength = bonusLength;
    spec.indirectShift = indirectShift;
    return createObjectSpec(spec, dmu::kMaxObjectNumber);
}

Result<uint64_t> ObjectSetWriter::createObjectSpec(const ObjectSpec& spec, uint64_t maxObject) {
    if (auto m = checkMutable(); !m) return m.error();
    const uint64_t S = spec.slots;
    const uint64_t perBlock = slotsPerDnodeBlock();
    if (S < 1 || S > perBlock) return makeError(UZFS_EINVAL, "dnode slot count out of range (S10 §2.4)");
    maxObject = std::min(maxObject, dmu::kMaxObjectNumber);
    uint64_t cachedBlock = 0;
    std::vector<int> cachedMap;
    auto slotFree = [&](uint64_t n) -> Result<bool> {
        auto it = m_objects.find(n);
        if (it != m_objects.end())
            return !it->second.d.allocated() && !it->second.interior && !it->second.destroyed && !it->second.reservedBy;
        return slotFreeOnDisk(n, cachedBlock, cachedMap);
    };
    uint64_t& hint = S == 1 ? m_allocHint : m_slotHints[S];
    if (hint == 0) hint = m_allocHint;
    for (uint64_t n = std::max<uint64_t>(hint, 1); n + S - 1 <= maxObject; ++n) {
        // S33 §5.6.1: the S slots lie within one dnode block (S09 §4.4).
        if (n % perBlock + S > perBlock) {
            n = (n / perBlock + 1) * perBlock - 1;
            continue;
        }
        bool free = true;
        for (uint64_t k = 0; k < S && free; ++k) {
            auto f = slotFree(n + k);
            if (!f) return f.error();
            if (!*f) {
                free = false;
                if (k > 0) n += k - 1;   // the next candidate starts after the busy slot
            }
        }
        if (!free) continue;
        if (auto r = createAt(n, spec); !r) return r.error();
        hint = n + S;
        return n;
    }
    return makeError(UZFS_ENOSPC, "no free object number (S09 §3.1: at most 2^48 − 1)");
}

Result<void> ObjectSetWriter::createObjectAt(uint64_t n, uint8_t type, uint32_t dataBlockSize, uint8_t bonusType,
                                             uint16_t bonusLength, uint8_t indirectShift) {
    ObjectSpec spec;
    spec.type = type;
    spec.dataBlockSize = dataBlockSize;
    spec.bonusType = bonusType;
    spec.bonusLength = bonusLength;
    spec.indirectShift = indirectShift;
    return createAt(n, spec);
}

Result<void> ObjectSetWriter::createAt(uint64_t n, const ObjectSpec& spec) {
    if (auto m = checkMutable(); !m) return m;
    const bool acctObj = isAccountingObject(n);
    if (n == 0 || (n > dmu::kMaxObjectNumber && !acctObj)) return makeError(UZFS_EINVAL, "object number out of range (S09 §3.4)");
    const uint8_t type = spec.type, bonusType = spec.bonusType;
    if (type == 0 || !format::isValidObjectType(type) || type == format::objtype::kDnode ||
        type == format::objtype::kObjset)
        return makeError(UZFS_EINVAL, "invalid object type " + std::to_string(type) + " for an object (S10 §3.6)");
    if (acctObj && (type != kTypeUsed || spec.slots != 1))
        return makeError(UZFS_EINVAL, "accounting objects are single-slot objects of type 39 (S37 §2.1)");
    if (!format::isValidObjectType(bonusType)) return makeError(UZFS_EINVAL, "invalid bonus type");
    if (spec.dataBlockSize < 512 || spec.dataBlockSize % 512 || spec.dataBlockSize > kMaxDataBlock)
        return makeError(UZFS_EINVAL, "data block size must be a multiple of 512 up to 128 KiB (S10 §3.1)");
    if (spec.indirectShift < kCreateMinShift || spec.indirectShift > dmu::kMaxIndirectShift)
        return makeError(UZFS_EINVAL, "indirect block shift must be 12 to 17 (S10 §3.1)");
    const size_t S = spec.slots;
    const uint64_t perBlock = slotsPerDnodeBlock();
    if (S < 1 || S > perBlock || (!acctObj && n % perBlock + S > perBlock))
        return makeError(UZFS_EINVAL, "a dnode's slots must lie within one dnode block (S09 §4.4)");
    const size_t z = kSlot * S;
    // nblkptr: S18 §6.7 rule min(3, 1 + ⌊(Z − 192 − bonus) / 128⌋) unless given.
    if (spec.bonusLength > z - 64 - 128) return makeError(UZFS_EINVAL, "bonus too large for the dnode (S10 §2.2)");
    uint8_t nblkptr = spec.nblkptr ? spec.nblkptr : uint8_t(std::min<size_t>(3, (z - 64 - spec.bonusLength) / 128));
    if (nblkptr < 1 || nblkptr > 3 || 64 + 128 * size_t(nblkptr) + spec.bonusLength > z)
        return makeError(UZFS_EINVAL, "bonus and block pointers do not fit the dnode (S10 §2.2)");

    auto o = object(n);
    if (!o) return o.error();
    Obj& obj = **o;
    if (obj.d.allocated() || obj.interior || obj.reservedBy) return makeError(UZFS_EEXIST, "object " + std::to_string(n) + " exists");
    if (obj.destroyed) return makeError(UZFS_EBUSY, "object " + std::to_string(n) + " was destroyed in this txg");
    for (size_t k = 1; k < S; ++k) {
        auto in = object(n + k);
        if (!in) return in.error();
        if ((*in)->d.allocated() || (*in)->interior || (*in)->destroyed || (*in)->reservedBy)
            return makeError(UZFS_EEXIST, "slot " + std::to_string(n + k) + " is in use");
    }
    for (size_t k = 1; k < S; ++k) {
        Obj& in = m_objects.at(n + k);
        in.interior = true;
        in.reservedBy = 1;
    }

    DnodeInfo& d = obj.d;   // S10 §2.1
    d = DnodeInfo{};
    d.object = n;
    d.type = type;
    d.indirectShift = spec.indirectShift;
    d.levels = 1;
    d.nblkptr = nblkptr;
    d.bonusType = bonusType;
    d.flags = DnodeInfo::kFlagUsedBytes;
    d.dataBlockSize = spec.dataBlockSize;
    d.bonusLength = spec.bonusLength;
    d.extraSlots = uint8_t(S - 1);
    d.blkptr.assign(nblkptr, format::holeBlockPointer());
    d.bonus.assign(spec.bonusLength, 0);
    d.order = m_order;
    obj.dirty.clear();
    obj.freed.clear();
    obj.pending.clear();
    obj.spillDirty = false;
    obj.newSpill.clear();
    markDirty(n);
    return {};
}

Result<void> ObjectSetWriter::destroyObject(uint64_t n) {
    if (auto m = checkMutable(); !m) return m;
    auto o = allocatedObject(n);
    if (!o) return o.error();
    Obj& obj = **o;
    obj.dirty.clear();
    obj.freed.add(0, kAll);   // sync frees every block; pending grown blocks hold the old tops
    obj.destroyed = true;
    obj.spillDirty = false;
    obj.newSpill.clear();
    markDirty(n);
    return {};
}

// --- reading the current state ------------------------------------------------

View ObjectSetWriter::zeros(size_t size) {
    auto& z = m_zeros[size];
    if (!z) z = std::make_shared<const Buffer>(size, 0);
    View v;
    v.data = z->data();
    v.size = size;
    v.zero = true;
    v.keep.bytes = z;
    return v;
}

Result<dmu::BlockData> ObjectSetWriter::cachedRead(uint64_t obj, unsigned level, uint64_t id, const BlockPointer& bp,
                                                   const DnodeInfo& d) {
    const auto key = std::make_tuple(obj, level, id);
    if (auto it = m_cache.find(key); it != m_cache.end()) return it->second;
    const std::string where = "object " + std::to_string(obj) + ": ";
    // Consistency checks of S07 §4.10 / S10 §5.
    if (bp.level != level) return corrupt(where + "block pointer level " + std::to_string(bp.level) + " where " + std::to_string(level) + " expected");
    if (bp.type != d.type) return corrupt(where + "block pointer type differs from the object's type");
    auto data = m_reader.read(bp, m_policy.cache);
    if (!data) return data.error();
    const uint64_t expect = level == 0 ? d.dataBlockSize : (uint64_t(1) << d.indirectShift);
    if (data->size() != expect) return corrupt(where + "block size differs from the dnode's");
    // With the ARC in front of the reader, data blocks are its business
    // (limits, policies, statistics); only indirect blocks stay here.
    if (level == 0 && m_reader.cache()) return *data;
    if (m_cache.size() >= kCacheLimit) m_cache.clear();
    m_cache.emplace(key, *data);
    return *data;
}

// The block pointer of block (level, id) in the current tree (S10 §4.3),
// looking through pending grown indirect blocks.
Result<BlockPointer> ObjectSetWriter::lookup(Obj& o, unsigned level, uint64_t id) {
    const DnodeInfo& d = o.d;
    const unsigned e = d.indirectShift - 7;
    const unsigned L = d.levels;
    const uint64_t top = shr(id, (L - 1 - level) * e);
    if (top >= d.blkptr.size()) return format::holeBlockPointer();
    BlockPointer bp = d.blkptr[size_t(top)];
    for (unsigned l = L - 1; l > level; --l) {
        const uint64_t idAtL = shr(id, (l - level) * e);
        const uint8_t* data;
        ByteOrder order = m_order;
        dmu::BlockData keep;
        if (auto p = o.pending.find({l, idAtL}); p != o.pending.end()) {
            data = p->second.data();
        } else {
            if (bp.isHole()) return format::holeBlockPointer();   // S10 §4.4
            auto blk = cachedRead(d.object, l, idAtL, bp, d);
            if (!blk) return blk.error();
            keep = *blk;
            data = keep.data();
            order = keep.order;
        }
        const uint64_t entry = shr(id, (l - 1 - level) * e) & ((uint64_t(1) << e) - 1);
        auto child = format::decodeBlockPointer(std::span<const uint8_t, kBp>(data + entry * kBp, kBp), order);
        if (!child) return makeError(child.error().code, "object " + std::to_string(d.object) + ": " + child.error().message);
        bp = *child;
    }
    return bp;
}

Result<View> ObjectSetWriter::blockView(Obj& o, uint64_t id) {
    const size_t size = o.d.dataBlockSize;
    if (auto it = o.dirty.find(id); it != o.dirty.end()) {
        View v;
        v.data = it->second.data();
        v.size = it->second.size();
        return v;
    }
    if (o.freed.contains(id) || id > o.d.maxBlockId) return zeros(size);
    auto bp = lookup(o, 0, id);
    if (!bp) return bp.error();
    if (bp->isHole()) return zeros(size);
    auto blk = cachedRead(o.d.object, 0, id, *bp, o.d);
    if (!blk) return blk.error();
    View v;
    v.keep = *blk;
    v.data = v.keep.data();
    v.size = v.keep.size();
    v.order = v.keep.order;
    return v;
}

Result<void> ObjectSetWriter::read(uint64_t n, uint64_t offset, std::span<uint8_t> out) {
    auto o = allocatedObject(n);
    if (!o) return o.error();
    Obj& obj = **o;
    const uint64_t D = obj.d.dataBlockSize;
    const uint64_t blocks = obj.d.maxBlockId + 1;
    const uint64_t end = (blocks == 0 || blocks > kAll / D) ? kAll : blocks * D;
    if (offset > end || out.size() > end - offset) return makeError(UZFS_EINVAL, "read past the end of the object's last block");
    size_t done = 0;
    while (done < out.size()) {
        const uint64_t pos = offset + done;
        const uint64_t id = pos / D, in = pos % D;
        const size_t len = size_t(std::min<uint64_t>(D - in, out.size() - done));
        auto v = blockView(obj, id);
        if (!v) return v.error();
        std::memcpy(out.data() + done, v->data + in, len);
        done += len;
    }
    // Predictive prefetch of what follows a sequential read (cache/prefetch.h).
    if (!out.empty() && m_reader.cache()) {
        const uint64_t first = offset / D, last = (offset + out.size() - 1) / D;
        m_reader.noteRead(reinterpret_cast<uintptr_t>(this), n, first, last - first + 1, D, obj.d.maxBlockId,
                          format::objectTypeInfo(obj.d.type).metadata, m_policy.cache, [this, n](uint64_t id) -> Result<BlockPointer> {
                              auto o = allocatedObject(n);
                              if (!o) return o.error();
                              if ((*o)->dirty.count(id) || (*o)->freed.contains(id) || id > (*o)->d.maxBlockId)
                                  return format::holeBlockPointer();   // served from memory or zeros
                              return lookup(**o, 0, id);
                          });
    }
    return {};
}

// --- changing it --------------------------------------------------------------

Result<Buffer*> ObjectSetWriter::dirtyBuffer(Obj& o, uint64_t id, bool wholeBlock) {
    if (auto it = o.dirty.find(id); it != o.dirty.end()) return &it->second;
    Buffer b(o.d.dataBlockSize, 0);
    if (!wholeBlock) {
        auto v = blockView(o, id);
        if (!v) return v.error();
        if (!v->zero) {
            // Contents in the other byte order can be merged only when the
            // type's integers have no order (byteswap class uint8, S10 §3.2).
            if (v->order != m_order && format::objectTypeInfo(o.d.type).byteswap != format::ByteswapClass::Uint8)
                return makeError(UZFS_ENOTSUP, "object " + std::to_string(o.d.object) +
                                                   ": partial write to a block in the other byte order");
            std::memcpy(b.data(), v->data, std::min(b.size(), v->size));
        }
    }
    return &o.dirty.emplace(id, std::move(b)).first->second;
}

// Adds levels until max block id fits (S10 §4.5): the old top block pointers
// become entries 0 … n−1 of a new indirect block, held pending until sync.
Result<void> ObjectSetWriter::growLevels(Obj& o, uint64_t maxBlockId) {
    DnodeInfo& d = o.d;
    const unsigned e = d.indirectShift - 7;
    unsigned levels = d.levels;
    while (shr(maxBlockId, (levels - 1) * e) >= d.nblkptr) ++levels;
    if (levels > dmu::maxLevelsForShift(d.indirectShift))
        return makeError(UZFS_EINVAL, "object " + std::to_string(d.object) + ": offset beyond the largest tree (S10 §4.5)");
    while (d.levels < levels) {
        // Old tops that are holes with a birth are kept too: a birth-0 hole
        // in their place would lose the frees they record (S03 §10.4.1).
        const bool any = o.pending.count({unsigned(d.levels) - 1, 0}) != 0 ||
                         std::any_of(d.blkptr.begin(), d.blkptr.end(),
                                     [](const BlockPointer& bp) { return !bp.isHole() || bp.logicalBirth != 0; });
        if (any) {
            Buffer ind(size_t(1) << d.indirectShift, 0);
            for (size_t i = 0; i < d.blkptr.size(); ++i) {
                auto raw = format::encodeBlockPointer(d.blkptr[i], m_order);
                if (!raw) return raw.error();
                std::memcpy(ind.data() + i * kBp, raw->data(), kBp);
            }
            o.pending[{unsigned(d.levels), 0}] = std::move(ind);
        }
        d.blkptr.assign(d.nblkptr, format::holeBlockPointer());
        ++d.levels;
    }
    d.maxBlockId = std::max(d.maxBlockId, maxBlockId);
    return {};
}

Result<void> ObjectSetWriter::writeData(Obj& o, uint64_t offset, std::span<const uint8_t> data) {
    if (data.empty()) return {};
    const uint64_t D = o.d.dataBlockSize;
    if (data.size() > kAll - offset) return makeError(UZFS_EINVAL, "write past 2^64 bytes");
    const uint64_t end = offset + data.size();
    if (!isPow2(D) && end > D)
        return makeError(UZFS_EINVAL, "object with a non-power-of-two block size holds one block (S10 §4.2)");
    const uint64_t first = offset / D, last = (end - 1) / D;
    if (auto g = growLevels(o, std::max(o.d.maxBlockId, last)); !g) return g;
    for (uint64_t id = first; id <= last; ++id) {
        const uint64_t bs = id * D;
        const uint64_t lo = std::max(offset, bs), hi = std::min(end, bs + D);
        auto buf = dirtyBuffer(o, id, lo == bs && hi == bs + D);
        if (!buf) return buf.error();
        std::memcpy((*buf)->data() + (lo - bs), data.data() + (lo - offset), size_t(hi - lo));
    }
    markDirty(o.d.object);
    return {};
}

Result<void> ObjectSetWriter::write(uint64_t n, uint64_t offset, std::span<const uint8_t> data) {
    if (auto m = checkMutable(); !m) return m;
    auto o = allocatedObject(n);
    if (!o) return o.error();
    return writeData(**o, offset, data);
}

Result<void> ObjectSetWriter::zeroInBlock(Obj& o, uint64_t id, uint64_t from, uint64_t length) {
    if (!o.dirty.count(id)) {
        auto v = blockView(o, id);
        if (!v) return v.error();
        if (v->zero) return {};   // already reads as zeros
    }
    auto buf = dirtyBuffer(o, id, false);
    if (!buf) return buf.error();
    std::memset((*buf)->data() + from, 0, size_t(length));
    return {};
}

Result<void> ObjectSetWriter::freeRange(uint64_t n, uint64_t offset, uint64_t length) {
    if (auto m = checkMutable(); !m) return m;
    auto o = allocatedObject(n);
    if (!o) return o.error();
    Obj& obj = **o;
    if (length == 0) return {};
    const uint64_t D = obj.d.dataBlockSize;
    // Nothing exists past the last block that may hold data (S10 §4.3).
    const uint64_t blocks = obj.d.maxBlockId + 1;
    const uint64_t objEnd = (blocks == 0 || blocks > kAll / D) ? kAll : blocks * D;
    if (offset >= objEnd) return {};
    uint64_t end = std::min(objEnd, length > kAll - offset ? kAll : offset + length);   // kAll: to the end
    // A range reaching the end covers everything after it as well (holes
    // anyway), so that the spans it ends in can be punched whole: a
    // truncation then leaves single holes rather than indirect blocks of
    // holes (S03 §10.4.1 rule 2).
    if (end == objEnd) end = kAll;

    // Partial head block: zero its bytes in the range.
    if (offset % D) {
        const uint64_t id = offset / D, bs = id * D;
        const uint64_t stop = std::min(end, bs + D);
        if (auto z = zeroInBlock(obj, id, offset - bs, stop - offset); !z) return z;
        offset = stop;
    }
    // Partial tail block (offset is now aligned).
    if (offset < end && end != kAll && end % D) {
        const uint64_t id = end / D;
        if (auto z = zeroInBlock(obj, id, 0, end % D); !z) return z;
        end = id * D;
    }
    // Whole blocks [offset / D, end / D): punched at sync (S10 §4.4).
    if (offset < end) {
        const uint64_t first = offset / D, last = end == kAll ? kAll : end / D - 1;
        obj.dirty.erase(obj.dirty.lower_bound(first), last == kAll ? obj.dirty.end() : obj.dirty.upper_bound(last));
        obj.freed.add(first, last);
    }
    markDirty(n);
    return {};
}

Result<std::vector<uint8_t>> ObjectSetWriter::bonus(uint64_t n) {
    auto o = allocatedObject(n);
    if (!o) return o.error();
    return (*o)->d.bonus;
}

Result<void> ObjectSetWriter::setBonus(uint64_t n, std::span<const uint8_t> bonus) {
    if (auto m = checkMutable(); !m) return m;
    auto o = allocatedObject(n);
    if (!o) return o.error();
    DnodeInfo& d = (*o)->d;
    // S10 §2.2: max bonus = Z − (64 + 128 n), minus 128 with a spill pointer.
    const size_t z = kSlot * d.slots();
    const size_t max = z - 64 - 128 * d.nblkptr - (d.hasSpill() ? 128 : 0);
    if (bonus.size() > max) return makeError(UZFS_EINVAL, "bonus of " + std::to_string(bonus.size()) + " bytes does not fit (max " + std::to_string(max) + ")");
    d.bonus.assign(bonus.begin(), bonus.end());
    d.bonusLength = uint16_t(bonus.size());
    markDirty(n);
    return {};
}

Result<dmu::DnodeInfo> ObjectSetWriter::info(uint64_t n) {
    auto o = allocatedObject(n);
    if (!o) return o.error();
    return (*o)->d;
}

Result<void> ObjectSetWriter::setObjectType(uint64_t n, uint8_t type) {
    if (auto m = checkMutable(); !m) return m;
    auto o = allocatedObject(n);
    if (!o) return o.error();
    if (!format::isValidObjectType(type)) return makeError(UZFS_EINVAL, "invalid object type " + std::to_string(type));
    (*o)->d.type = type;
    markDirty(n);
    return {};
}

Result<void> ObjectSetWriter::setBonusType(uint64_t n, uint8_t bonusType) {
    if (auto m = checkMutable(); !m) return m;
    auto o = allocatedObject(n);
    if (!o) return o.error();
    if (!format::isValidObjectType(bonusType)) return makeError(UZFS_EINVAL, "invalid bonus type");
    (*o)->d.bonusType = bonusType;
    markDirty(n);
    return {};
}

Result<void> ObjectSetWriter::setBlockSize(uint64_t n, uint32_t size) {
    if (auto m = checkMutable(); !m) return m;
    auto o = allocatedObject(n);
    if (!o) return o.error();
    Obj& obj = **o;
    if (size < 512 || size % 512 || size > kMaxDataBlock)
        return makeError(UZFS_EINVAL, "data block size must be a multiple of 512 up to 128 KiB (S10 §3.1)");
    if (obj.d.maxBlockId != 0) return makeError(UZFS_EINVAL, "block size changes only while max block id is 0 (S10 §4.5)");
    if (size == obj.d.dataBlockSize) return {};
    auto v = blockView(obj, 0);
    if (!v) return v.error();
    Buffer b(size, 0);
    if (!v->zero) std::memcpy(b.data(), v->data, std::min<size_t>(size, v->size));
    obj.d.dataBlockSize = size;
    obj.dirty[0] = std::move(b);   // replaces block 0 at sync
    markDirty(n);
    return {};
}

Result<std::vector<uint8_t>> ObjectSetWriter::spill(uint64_t n) {
    auto o = allocatedObject(n);
    if (!o) return o.error();
    Obj& obj = **o;
    if (obj.spillDirty) return obj.newSpill;
    if (!obj.d.spill || obj.d.spill->isHole()) return std::vector<uint8_t>{};
    auto blk = m_reader.read(*obj.d.spill);
    if (!blk) return blk.error();
    return std::vector<uint8_t>(blk->data(), blk->data() + blk->size());
}

Result<void> ObjectSetWriter::setSpill(uint64_t n, std::span<const uint8_t> data) {
    if (auto m = checkMutable(); !m) return m;
    auto o = allocatedObject(n);
    if (!o) return o.error();
    Obj& obj = **o;
    if (!data.empty() && (data.size() % 512 || data.size() > kMaxDataBlock))
        return makeError(UZFS_EINVAL, "spill block size must be a multiple of 512 up to 128 KiB (S34 §4.1)");
    DnodeInfo& d = obj.d;
    const size_t z = kSlot * d.slots();
    if (!data.empty() && 64 + 128 * size_t(d.nblkptr) + 128 > z)
        return makeError(UZFS_EINVAL, "the dnode leaves no room for a spill pointer (S10 §2.2)");
    obj.spillDirty = true;
    obj.newSpill.assign(data.begin(), data.end());
    if (data.empty()) d.flags &= uint8_t(~DnodeInfo::kFlagSpill);
    else d.flags |= DnodeInfo::kFlagSpill;
    markDirty(n);
    return {};
}

// The spill block (S10 §2.2): written as a level-0 block of type 44 whose
// pointer goes into the last 128 bytes of the dnode.
Result<void> ObjectSetWriter::syncSpill(Obj& o) {
    if (!o.spillDirty) return {};
    DnodeInfo& d = o.d;
    const BlockPointer old = d.spill ? *d.spill : format::holeBlockPointer();
    if (o.newSpill.empty()) {
        kill(&o, old);
        d.spill.reset();
        d.flags &= uint8_t(~DnodeInfo::kFlagSpill);
    } else {
        DnodeInfo as = d;
        as.type = kTypeSaBlock;
        as.checksum = 0;
        as.compression = 0;
        auto bp = writeNode(&o, o.newSpill, paramsFor(as, 0, old), old);
        if (!bp) return bp.error();
        if (bp->isHole()) return makeError(UZFS_EIO, "object " + std::to_string(d.object) + ": spill block written as a hole");
        d.spill = *bp;
        d.flags |= DnodeInfo::kFlagSpill;
    }
    o.spillDirty = false;
    o.newSpill.clear();
    return {};
}

// --- sync ---------------------------------------------------------------------

BlockWriter::Params ObjectSetWriter::paramsFor(const DnodeInfo& d, unsigned level, const BlockPointer& old) const {
    BlockWriter::Params p;
    p.type = d.type;
    p.level = uint8_t(level);
    p.order = m_order;
    p.primaryCache = m_policy.cache.primary;
    const bool metadata = level > 0 || format::objectTypeInfo(d.type).metadata;
    // Per-object overrides (S10 §2.1, 0 = inherit) when this writer can use them.
    p.checksum = m_policy.checksum;
    if (const codec::ChecksumInfo* ci = codec::checksumInfo(d.checksum);
        d.checksum >= 2 && ci && ci->storedInBlockPointer && !ci->embedded && !ci->salted && ci->implemented)
        p.checksum = d.checksum;
    p.compression = metadata ? m_policy.metadataCompression : m_policy.dataCompression;
    if (!metadata) p.compressionLevel = m_policy.dataCompressionLevel;
    if (const codec::CompressInfo* ki = codec::compressInfo(d.compression);
        level == 0 && d.compression >= 2 && ki && ki->storedInBlockPointer && ki->canCompress) {
        p.compression = d.compression;
        p.compressionLevel = 0;
    }
    // S16 §5.6 rule 4: from pass 8 on, blocks of this txg are rewritten
    // uncompressed so that sizes settle.
    if (m_pass >= 8 && !old.isHole() && old.logicalBirth == m_txg) p.compression = uint8_t(codec::CompressAlgo::Off);
    p.copies = metadata ? m_policy.metadataCopies : m_policy.dataCopies;
    if (metadata && m_policy.redundantMetadata >= 0) {
        // S20 §6.15 redundant_metadata: one extra DVA for the metadata blocks
        // the value names.  Types 10 (dnode), 20 (directory contents) and
        // 44-47 (system attributes) are left out by "some".
        const bool metaType = format::objectTypeInfo(d.type).metadata;
        bool extra = false;
        switch (m_policy.redundantMetadata) {
        case 0: extra = true; break;
        case 1: extra = level >= 2 || metaType; break;
        case 2: extra = metaType && d.type != 10 && d.type != 20 && !(d.type >= 44 && d.type <= 47); break;
        default: extra = false; break;
        }
        p.copies = std::min(3, m_policy.dataCopies + (extra ? 1 : 0));
    }
    return p;
}

void ObjectSetWriter::kill(Obj* o, const BlockPointer& bp) {
    if (bp.isHole()) return;
    const bool metadata = bp.level > 0 || format::objectTypeInfo(bp.type).metadata;
    if (bp.embedded) {
        // S16 §5.9.1: no DVA, U = C = 0; X = lsize for data, 0 for metadata.
        // Nothing is freed (S03 §10.4.2), but the kill handler still hears of
        // it: embedded blocks go to deadlists like any other (S19).
        if (!metadata) m_acct.uncompressed -= int64_t(bp.lsize);
    } else {
        const uint64_t u = m_writer->chargedSize(bp);
        m_acct.used -= int64_t(u);   // S16 §5.9.1
        m_acct.compressed -= int64_t(bp.psize);
        m_acct.uncompressed -= int64_t(metadata ? bp.psize : bp.lsize);
        if (o) o->d.used = o->d.used >= u ? o->d.used - u : 0;
    }
    if (m_kill)
        m_kill(bp, m_txg);
    else
        m_writer->free(bp, m_txg);
}

void ObjectSetWriter::born(Obj* o, const BlockPointer& bp) {
    if (bp.isHole()) return;
    if (bp.embedded) {   // never written by this writer; counted as S16 §5.9.1 says
        if (!(bp.level > 0 || format::objectTypeInfo(bp.type).metadata)) m_acct.uncompressed += int64_t(bp.lsize);
        return;
    }
    const uint64_t u = m_writer->chargedSize(bp);
    const bool metadata = bp.level > 0 || format::objectTypeInfo(bp.type).metadata;
    m_acct.used += int64_t(u);
    m_acct.compressed += int64_t(bp.psize);
    m_acct.uncompressed += int64_t(metadata ? bp.psize : bp.lsize);
    if (o) o->d.used += u;   // S10 §4.8: every block at every level
}

// The hole that takes the place of `old` in txg m_txg.
//   - old is a hole: it stays as it was, birth included (the range was a
//     hole before and is one now; S07 §4.6, "never written" or the txg it
//     was freed in, or the birth inherited by rule 3).
//   - hole_birth active and old's logical birth non-zero (S03 §10.4.1 rule 1,
//     S07 §4.6): lsize, type and level of old, logical birth = m_txg, every
//     other field 0.
//   - otherwise: the all-zero hole.
BlockPointer ObjectSetWriter::replacementHole(const BlockPointer& old, uint64_t fallbackLsize) const {
    if (old.isHole()) return old;
    if (!m_policy.holeBirth || old.logicalBirth == 0) return format::holeBlockPointer();
    BlockPointer h = format::holeBlockPointer();
    // An embedded pointer's lsize is in bytes (S07 §2.6); a hole's is in
    // sectors.  Readers never depend on a hole's lsize (S07 §4.6).
    const bool lsizeOk = old.lsize >= 512 && old.lsize % 512 == 0 && old.lsize <= format::kMaxBlockSize;
    h.lsize = lsizeOk ? old.lsize : fallbackLsize;
    h.type = old.type;
    h.level = old.level;
    h.logicalBirth = m_txg;
    auto done = format::finishBlockPointer(h, m_order);
    return done ? *done : format::holeBlockPointer();
}

Result<BlockPointer> ObjectSetWriter::writeNode(Obj* o, const Buffer& contents, BlockWriter::Params p,
                                                const BlockPointer& old) {
    // In-place rewrites only from pass 2 on, as the reference writer (S16 §5.6 rule 2).
    auto r = m_writer->rewrite(old, contents, p, m_txg, m_pass >= 2);
    if (!r) return r.error();
    if (!r->inPlace) {
        kill(o, old);
        born(o, r->bp);
    }
    // Contents stored as nothing (all zeros, S07 §4.6): rule 1 for the hole.
    if (r->bp.isHole()) return replacementHole(old, contents.size());
    return r->bp;
}

bool ObjectSetWriter::changed(const Obj& o, unsigned level, uint64_t id) const {
    if (level == 0) return o.dirty.count(id) || o.freed.contains(id);
    const unsigned e = o.d.indirectShift - 7;
    const uint64_t lo = shlSat(id, level * e);
    const uint64_t next = shlSat(id + 1, level * e);
    const uint64_t hi = next == kAll ? kAll : next - 1;
    if (o.pending.count({level, id})) return true;
    auto it = o.dirty.lower_bound(lo);
    if (it != o.dirty.end() && it->first <= hi) return true;
    return o.freed.intersects(lo, hi);
}

Result<void> ObjectSetWriter::killSubtree(Obj& o, const BlockPointer& bp, unsigned level) {
    if (bp.isHole()) return {};   // embedded pointers (level 0) are killed below
    if (bp.level != level) return corrupt("object " + std::to_string(o.d.object) + ": block pointer level mismatch while freeing");
    if (level > 0) {
        auto blk = m_reader.read(bp);
        if (!blk) return blk.error();
        for (size_t off = 0; off + kBp <= blk->size(); off += kBp) {
            auto child = format::decodeBlockPointer(std::span<const uint8_t, kBp>(blk->data() + off, kBp), blk->order);
            if (!child) return child.error();
            if (auto k = killSubtree(o, *child, level - 1); !k) return k;
        }
    }
    kill(&o, bp);
    return {};
}

// The new block pointer of the subtree rooted at (level, id), whose old
// block pointer is `old`.
Result<BlockPointer> ObjectSetWriter::syncNode(Obj& o, unsigned level, uint64_t id, const BlockPointer& old) {
    if (level == 0) {
        if (auto it = o.dirty.find(id); it != o.dirty.end()) return writeNode(&o, it->second, paramsFor(o.d, 0, old), old);
        if (o.freed.contains(id)) {   // punched: the block is killed, a hole takes its place
            kill(&o, old);
            return replacementHole(old, o.d.dataBlockSize);
        }
        return old;
    }
    if (!changed(o, level, id)) return old;

    const unsigned e = o.d.indirectShift - 7;
    const uint64_t lo = shlSat(id, level * e);
    const uint64_t next = shlSat(id + 1, level * e);
    const uint64_t hi = next == kAll ? kAll : next - 1;
    auto pend = o.pending.find({level, id});
    auto firstDirty = o.dirty.lower_bound(lo);
    const bool dirtyInside = firstDirty != o.dirty.end() && firstDirty->first <= hi;
    if (pend == o.pending.end() && !dirtyInside && o.freed.covers(lo, hi)) {
        // The whole span is punched (S10 §4.4: a hole covers all below it;
        // S03 §10.4.1 rule 2, second form: the hole carries the txg).
        if (auto k = killSubtree(o, old, level); !k) return k.error();
        return replacementHole(old, uint64_t(1) << o.d.indirectShift);
    }

    // The indirect block's current entries, in our byte order.
    Buffer contents;
    if (pend != o.pending.end()) {
        contents = pend->second;
    } else if (old.isHole()) {
        contents.assign(size_t(1) << o.d.indirectShift, 0);
        if (old.logicalBirth != 0) {
            // S03 §10.4.1 rule 3: every child of a hole with birth b is a
            // hole of birth b (lsize of the child level, the hole's type).
            BlockPointer h = format::holeBlockPointer();
            h.lsize = level == 1 ? o.d.dataBlockSize : (uint64_t(1) << o.d.indirectShift);
            h.type = old.type;
            h.level = uint8_t(level - 1);
            h.logicalBirth = old.logicalBirth;
            auto raw = format::encodeBlockPointer(h, m_order);
            if (!raw) return raw.error();
            for (size_t off = 0; off + kBp <= contents.size(); off += kBp) std::memcpy(contents.data() + off, raw->data(), kBp);
        }
    } else {
        auto blk = cachedRead(o.d.object, level, id, old, o.d);
        if (!blk) return blk.error();
        contents.assign(blk->data(), blk->data() + blk->size());
        if (blk->order != m_order) {   // indirect blocks are arrays of 64-bit words (S10 §4.7)
            for (size_t off = 0; off + 8 <= contents.size(); off += 8)
                codec::store64(contents.data() + off, codec::load64(blk->data() + off, blk->order), m_order);
        }
    }

    const uint64_t perBlock = uint64_t(1) << e;
    for (uint64_t c = 0; c < perBlock; ++c) {
        const uint64_t childId = (id << e) | c;
        if (!changed(o, level - 1, childId)) continue;
        uint8_t* entry = contents.data() + c * kBp;
        auto child = format::decodeBlockPointer(std::span<const uint8_t, kBp>(entry, kBp), m_order);
        if (!child) return makeError(child.error().code, "object " + std::to_string(o.d.object) + ": " + child.error().message);
        auto updated = syncNode(o, level - 1, childId, *child);
        if (!updated) return updated.error();
        auto raw = format::encodeBlockPointer(*updated, m_order);
        if (!raw) return raw.error();
        std::memcpy(entry, raw->data(), kBp);
    }
    // Built from a hole and still holes only, none newer than that hole: the
    // range did not change, so the old hole stays (rule 3 is undone exactly).
    if (pend == o.pending.end() && old.isHole()) {
        bool holes = true;
        for (size_t off = 0; holes && off + kBp <= contents.size(); off += kBp) {
            auto c = format::decodeBlockPointer(std::span<const uint8_t, kBp>(contents.data() + off, kBp), m_order);
            if (!c) return c.error();
            holes = c->isHole() && c->logicalBirth <= old.logicalBirth;
        }
        if (holes) return old;
    }
    // An indirect block of holes only is itself a hole (S10 §4.4); the block
    // writer turns all-zero indirect blocks into holes.  Holes with births
    // make it non-zero, and it is stored (S10 §4.4, S03 §10.4.1 rule 2).
    return writeNode(&o, contents, paramsFor(o.d, level, old), old);
}

Result<void> ObjectSetWriter::syncTree(Obj& o) {
    DnodeInfo& d = o.d;
    std::vector<BlockPointer> tops(d.blkptr.size());
    for (size_t i = 0; i < d.blkptr.size(); ++i) {
        auto bp = syncNode(o, unsigned(d.levels) - 1, i, d.blkptr[i]);
        if (!bp) return bp.error();
        tops[i] = *bp;
    }
    d.blkptr = std::move(tops);
    o.dirty.clear();
    o.freed.clear();
    o.pending.clear();
    return {};
}

Result<BlockPointer> ObjectSetWriter::syncAll(uint64_t txg) {
    (void)txg;
    const bool acct = m_acctMode.space;
    if (acct) {   // S37 §3.3: the root holds the used dnodes (S09 §4.2)
        const size_t want = m_acctMode.project ? 4096 : 2048;
        if (m_root.size() < want) {
            m_root.resize(want, 0);
            m_rootDirty = true;
        }
    }
    // (kind 0 user / 1 group / 2 project, id) -> (space Δ, count Δ)
    std::map<std::pair<int, uint64_t>, std::pair<int64_t, int64_t>> deltas;
    auto addContrib = [&](const Contrib& c, int64_t sign) {
        if (!c.charged) return;
        auto add = [&](int kind, uint64_t id) {
            auto& e = deltas[{kind, id}];
            e.first += sign * int64_t(c.space);
            e.second += sign * int64_t(c.count);
        };
        add(0, c.user);
        add(1, c.group);
        if (m_acctMode.project) add(2, c.project);
    };

    // 1. Ordinary objects: their trees, then their dnodes into the dnode array.
    const std::set<uint64_t> objects = std::move(m_dirtyObjects);
    m_dirtyObjects.clear();
    std::set<uint64_t> acctObjects;
    uint64_t lowestDestroyed = kAll;
    for (uint64_t n : objects) {
        if (n == 0) continue;
        if (isAccountingObject(n)) {
            acctObjects.insert(n);
            continue;
        }
        Obj& o = m_objects.at(n);
        const uint32_t slots = o.d.allocated() ? o.d.slots() : 1;
        if (o.d.allocated()) {
            if (auto r = syncTree(o); !r) return r.error();
            if (!o.destroyed)
                if (auto r = syncSpill(o); !r) return r.error();
        }
        if (o.destroyed) {
            if (o.d.spill) kill(&o, *o.d.spill);
            o.d = DnodeInfo{};   // S10 §5: a freed dnode is zeroed over all its slots
            o.d.object = n;
            o.d.order = m_order;
            o.destroyed = false;
            lowestDestroyed = std::min(lowestDestroyed, n);
            // The interior slots become free with this sync (S33 §5.6.1).
            for (uint64_t k = 1; k < slots; ++k)
                if (auto it = m_objects.find(n + k); it != m_objects.end()) {
                    it->second.interior = false;
                    it->second.reservedBy = 0;
                }
        } else if (slots > 1) {
            m_largeDnode = true;   // S18 §6.8 large_dnode
            for (uint64_t k = 1; k < slots; ++k)
                if (auto it = m_objects.find(n + k); it != m_objects.end()) it->second.reservedBy = 0;
        }
        if (acct) {   // S37 §3.2, §4.3
            if (o.d.allocated()) o.d.flags |= uint8_t(kFlagSpaceCharged | (m_acctMode.objects ? kFlagCountCharged : 0));
            Contrib now = contribOf(o.d, m_order);
            addContrib(o.synced, -1);
            addContrib(now, +1);
            o.synced = now;
        } else {
            o.synced = contribOf(o.d, m_order);
        }
        Buffer bytes(kSlot * slots, 0);
        if (auto r = dmu::encodeDnode(o.d, bytes, m_order); !r) return r.error();
        if (auto r = writeData(m_meta, n * kSlot, bytes); !r) return r.error();
    }
    if (lowestDestroyed < m_allocHint) m_allocHint = lowestDestroyed;
    for (auto& [k, h] : m_slotHints)
        if (lowestDestroyed < h) h = lowestDestroyed;

    // 1b. Accounting deltas into the used objects, then their trees and
    //     dnodes (in the root, not the dnode array).
    if (acct)
        if (auto r = applyAccounting(deltas); !r) return r.error();
    for (uint64_t n : m_dirtyObjects)
        if (isAccountingObject(n)) acctObjects.insert(n);
    for (uint64_t n : acctObjects) {
        Obj& o = m_objects.at(n);
        if (o.d.allocated())
            if (auto r = syncTree(o); !r) return r.error();
        if (o.destroyed) {
            o.d = DnodeInfo{};
            o.d.object = n;
            o.d.order = m_order;
            o.destroyed = false;
        }
        const size_t off = accountingRootOffset(n);
        if (off + kSlot > m_root.size()) {
            if (o.d.allocated()) return makeError(UZFS_EINVAL, "accounting object does not fit the object-set root (S09 §4.2)");
            continue;
        }
        if (auto r = dmu::encodeDnode(o.d, std::span<uint8_t>(m_root.data() + off, kSlot), m_order); !r) return r.error();
        m_rootDirty = true;
    }
    m_dirtyObjects.clear();   // writeData marked object 0

    // 2. The meta-dnode's tree (dnode blocks, S09 §2.2).
    if (auto r = syncTree(m_meta); !r) return r.error();

    // 3. The root: meta-dnode at offset 0, the rest of the root kept (S09 §2.1).
    if (auto r = dmu::encodeDnode(m_meta.d, std::span<uint8_t>(m_root.data(), kSlot), m_order); !r) return r.error();
    BlockWriter::Params p;
    p.type = format::objtype::kObjset;
    p.level = 0;
    p.order = m_order;
    p.checksum = m_policy.checksum;
    p.compression = m_policy.metadataCompression;
    if (m_pass >= 8 && m_rootBp.logicalBirth == m_txg) p.compression = uint8_t(codec::CompressAlgo::Off);
    p.copies = m_policy.metadataCopies;
    auto root = writeNode(nullptr, m_root, p, m_rootBp);
    if (!root) return root.error();
    if (root->isHole()) return makeError(UZFS_EIO, "object-set root written as a hole");
    m_rootBp = *root;
    m_rootDirty = false;
    return m_rootBp;
}

// S37 §2.2, §2.3, §4.3 step 3: hex(id) and obj-hex(id) entries; an entry
// reaching 0 is removed; user-used and group-used are created together.
Result<void> ObjectSetWriter::applyAccounting(
    const std::map<std::pair<int, uint64_t>, std::pair<int64_t, int64_t>>& deltas) {
    bool any = false;
    for (const auto& [k, d] : deltas)
        if (d.first || d.second) any = true;
    if (!any) return {};
    auto ensure = [&](uint64_t n) -> Result<void> {
        auto o = object(n);
        if (!o) return o.error();
        if ((*o)->d.allocated()) return {};
        if (auto r = createObjectAt(n, kTypeUsed, zap::ZapWriter::kNewMicroBlock, 0, 0, 17); !r) return r;
        return zap::ZapWriter::createAt(*this, n, kTypeUsed);
    };
    if (auto r = ensure(dmu::kUserUsedObject); !r) return r;
    if (auto r = ensure(dmu::kGroupUsedObject); !r) return r;
    if (m_acctMode.project)
        if (auto r = ensure(dmu::kProjectUsedObject); !r) return r;
    auto hex = [](uint64_t v) {
        char b[24];
        std::snprintf(b, sizeof b, "%llx", static_cast<unsigned long long>(v));
        return std::string(b);
    };
    auto adjust = [&](uint64_t obj, const std::string& key, int64_t delta) -> Result<void> {
        if (delta == 0) return {};
        auto info = this->info(obj);
        if (!info) return info.error();
        const uint32_t bs = info->dataBlockSize;
        zap::BlockFetcher fetch = [this, obj, bs](uint64_t id) -> Result<dmu::BlockData> {
            auto buf = std::make_shared<std::vector<uint8_t>>(bs);
            if (auto r = read(obj, id * bs, *buf); !r) return r.error();
            dmu::BlockData d;
            d.bytes = buf;
            d.order = m_order;
            return d;
        };
        auto z = zap::Zap::open(std::move(fetch), bs);
        if (!z) return z.error();
        uint64_t cur = 0;
        bool present = false;
        if (auto v = z->lookupUint64(key)) {
            cur = *v;
            present = true;
        } else if (v.error().code != UZFS_ENOENT) {
            return v.error();
        }
        const uint64_t next = cur + uint64_t(delta);   // modulo 2^64 (S37 §5.2 caveat)
        zap::ZapWriter w(*this, obj);
        if (next == 0) return present ? w.remove(key) : Result<void>{};
        return w.setUint64(key, next);
    };
    for (const auto& [k, d] : deltas) {
        const uint64_t obj = k.first == 0 ? dmu::kUserUsedObject : k.first == 1 ? dmu::kGroupUsedObject : dmu::kProjectUsedObject;
        if (auto r = adjust(obj, hex(k.second), d.first); !r) return r;
        if (auto r = adjust(obj, "obj-" + hex(k.second), d.second); !r) return r;
    }
    return {};
}

Result<BlockPointer> ObjectSetWriter::sync(uint64_t txg, BlockWriter& writer) {
    if (m_failed) return makeError(UZFS_EIO, "an earlier sync failed; the object set is unusable");
    if (txg == 0 || txg < m_txg) return makeError(UZFS_EINVAL, "sync txg must not go backwards");
    if (txg != m_txg) {
        m_txg = txg;
        m_pass = 0;
    }
    ++m_pass;
    if (!dirty()) return m_rootBp;
    m_writer = &writer;
    auto r = syncAll(txg);
    m_writer = nullptr;
    m_cache.clear();   // every cached block may have been replaced
    if (!r) m_failed = true;   // partial CoW state: the caller abandons the txg
    return r;
}

} // namespace

Result<std::unique_ptr<WritableObjectSet>> WritableObjectSet::create(uint64_t type, dmu::BlockReader& reader) {
    auto os = std::make_unique<ObjectSetWriter>(reader);
    if (auto r = os->initNew(type); !r) return r.error();
    return std::unique_ptr<WritableObjectSet>(std::move(os));
}

Result<std::unique_ptr<WritableObjectSet>> WritableObjectSet::open(const format::BlockPointer& rootBp,
                                                                   dmu::BlockReader& reader) {
    auto os = std::make_unique<ObjectSetWriter>(reader);
    if (auto r = os->initOpen(rootBp); !r) return r.error();
    return std::unique_ptr<WritableObjectSet>(std::move(os));
}

} // namespace userzfs::write
