// deadlist.cpp — S16 §3, §5.8 (bpobjs) and S19 §3.1, §5.1–5.4 (deadlists).

#include "deadlist.h"

#include "../codec/byteorder.h"
#include "../format/objtype.h"
#include "../zap/zap.h"
#include "../zap/zap_writer.h"
#include "dsl_records.h"

#include <cstdlib>
#include <cstring>
#include <limits>

namespace userzfs::dsl {

using codec::load64;
using codec::store64;

namespace {

constexpr uint8_t kTypeBpobj = 5;          // S16 §3.1
constexpr uint8_t kTypeBpobjHeader = 6;
constexpr uint8_t kTypeSubobjList = 53;    // S16 §3.3
constexpr size_t kEntry = format::kBlockPointerSize;

Result<zap::Zap> zapOver(write::ObjectWriter& os, uint64_t obj) {
    auto info = os.info(obj);
    if (!info) return info.error();
    uint32_t bs = info->dataBlockSize;
    ByteOrder order = os.order();
    zap::BlockFetcher fetch = [&os, obj, bs, order](uint64_t blockId) -> Result<dmu::BlockData> {
        auto buf = std::make_shared<std::vector<uint8_t>>(bs);
        auto r = os.read(obj, blockId * bs, *buf);
        if (!r) return r.error();
        dmu::BlockData d;
        d.bytes = buf;
        d.order = order;
        return d;
    };
    zap::ZapOpenOptions opts;
    opts.maxMicroBlock = zap::kMosMicroMaxBlock;
    return zap::Zap::open(std::move(fetch), bs, opts);
}

} // namespace

SpaceTotals blockSpace(const format::BlockPointer& bp, const write::BlockWriter& writer) {
    SpaceTotals s;
    if (bp.isHole()) return s;
    s.used = int64_t(writer.chargedSize(bp));
    if (bp.embedded) {
        s.comp = 0;
        bool meta = bp.level > 0 || format::objectTypeInfo(bp.type).metadata;
        s.uncomp = meta ? 0 : int64_t(bp.lsize);
        return s;
    }
    s.comp = int64_t(bp.psize);
    bool meta = bp.level > 0 || format::objectTypeInfo(bp.type).metadata;
    s.uncomp = meta ? s.comp : int64_t(bp.lsize);
    return s;
}

// ---------------------------------------------------------------------------
// bpobj

Result<uint64_t> Bpobj::create(write::ObjectWriter& mos, uint32_t blockSize) {
    auto obj = mos.createObject(kTypeBpobj, blockSize, kTypeBpobjHeader, kHeaderV2);
    if (!obj) return obj.error();
    if (auto r = mos.setBonus(*obj, std::vector<uint8_t>(kHeaderV2, 0)); !r) return r.error();
    return *obj;
}

Result<Bpobj::Header> Bpobj::header() {
    auto b = m_mos.bonus(m_obj);
    if (!b) return b.error();
    if (b->size() < 16) return makeError(UZFS_ECORRUPT, "bpobj header too short");
    const ByteOrder o = m_mos.order();
    Header h;
    h.entries = load64(b->data(), o);
    h.totals.used = int64_t(load64(b->data() + 8, o));
    if (b->size() >= 32) {
        h.totals.comp = int64_t(load64(b->data() + 16, o));
        h.totals.uncomp = int64_t(load64(b->data() + 24, o));
    }
    if (b->size() >= 48) {
        h.subList = load64(b->data() + 32, o);
        h.subCount = load64(b->data() + 40, o);
    }
    if (b->size() >= 56) h.freed = load64(b->data() + 48, o);
    return h;
}

Result<void> Bpobj::putHeader(const Header& h) {
    auto b = m_mos.bonus(m_obj);
    if (!b) return b.error();
    std::vector<uint8_t> v(*b);
    const ByteOrder o = m_mos.order();
    if (v.size() >= 16) {
        store64(v.data(), h.entries, o);
        store64(v.data() + 8, uint64_t(h.totals.used), o);
    }
    if (v.size() >= 32) {
        store64(v.data() + 16, uint64_t(h.totals.comp), o);
        store64(v.data() + 24, uint64_t(h.totals.uncomp), o);
    }
    if (v.size() >= 48) {
        store64(v.data() + 32, h.subList, o);
        store64(v.data() + 40, h.subCount, o);
    } else if (h.subCount) {
        return makeError(UZFS_ECORRUPT, "bpobj without a v2 header cannot hold sub-bpobjs");
    }
    if (v.size() >= 56) store64(v.data() + 48, h.freed, o);
    return m_mos.setBonus(m_obj, v);
}

Result<void> Bpobj::append(const format::BlockPointer& bp, const SpaceTotals& sizes) {
    auto h = header();
    if (!h) return h.error();
    const ByteOrder o = m_mos.order();
    auto enc = format::encodeBlockPointer(bp, o);
    if (!enc) return enc.error();
    std::array<uint8_t, kEntry> e = *enc;
    // Stored form (S16 §3.2): fill word 0; checksum kept only for dedup blocks;
    // embedded pointers keep only words 6 and 10.
    if (bp.embedded) {
        std::array<uint8_t, kEntry> keep{};
        std::memcpy(keep.data() + 48, e.data() + 48, 8);
        std::memcpy(keep.data() + 80, e.data() + 80, 8);
        e = keep;
    } else {
        std::memset(e.data() + 88, 0, 8);
        if (!bp.dedup) std::memset(e.data() + 96, 0, 32);
    }
    if (auto r = m_mos.write(m_obj, h->entries * kEntry, e); !r) return r;
    h->entries += 1;
    h->totals += sizes;
    return putHeader(*h);
}

Result<std::vector<format::BlockPointer>> Bpobj::entries() {
    auto h = header();
    if (!h) return h.error();
    std::vector<format::BlockPointer> out;
    if (h->entries == 0) return out;
    std::vector<uint8_t> raw(h->entries * kEntry);
    if (auto r = m_mos.read(m_obj, 0, raw); !r) return r.error();
    for (uint64_t i = 0; i < h->entries; ++i) {
        auto bp = format::decodeBlockPointer(std::span<const uint8_t, kEntry>(raw.data() + i * kEntry, kEntry), m_mos.order());
        if (!bp) return bp.error();
        out.push_back(*bp);
    }
    return out;
}

Result<std::vector<uint64_t>> Bpobj::subObjects() {
    auto h = header();
    if (!h) return h.error();
    std::vector<uint64_t> out;
    if (h->subCount == 0) return out;
    std::vector<uint8_t> raw(h->subCount * 8);
    if (auto r = m_mos.read(h->subList, 0, raw); !r) return r.error();
    for (uint64_t i = 0; i < h->subCount; ++i) out.push_back(load64(raw.data() + 8 * i, m_mos.order()));
    return out;
}

Result<void> Bpobj::merge(uint64_t sub) {
    if (isShared(sub)) {   // S16 5.8.2: merging the shared empty bpobj only drops a reference
        m_shared->delta -= 1;
        return {};
    }
    Bpobj s(m_mos, sub, m_shared);
    auto sh = s.header();
    if (!sh) return sh.error();
    if (sh->entries == 0 && sh->subCount == 0) return s.destroy();
    auto h = header();
    if (!h) return h.error();
    if (!h->subList) {
        auto list = m_mos.createObject(kTypeSubobjList, kBlockSize, 0, 0);
        if (!list) return list.error();
        h->subList = *list;
    }
    std::array<uint8_t, 8> v{};
    store64(v.data(), sub, m_mos.order());
    if (auto r = m_mos.write(h->subList, h->subCount * 8, v); !r) return r;
    h->subCount += 1;
    h->totals += sh->totals;
    return putHeader(*h);
}

Result<SpaceTotals> Bpobj::processAll(const std::function<Result<void>(const format::BlockPointer&)>& fn) {
    auto h = header();
    if (!h) return h.error();
    SpaceTotals removed = h->totals;
    auto own = entries();
    if (!own) return own.error();
    for (auto it = own->rbegin(); it != own->rend(); ++it)
        if (auto r = fn(*it); !r) return r.error();
    auto subs = subObjects();
    if (!subs) return subs.error();
    for (auto it = subs->rbegin(); it != subs->rend(); ++it) {
        Bpobj s(m_mos, *it);
        if (auto r = s.processAll(fn); !r) return r.error();
        if (auto r = s.destroy(); !r) return r.error();
    }
    if (h->subList)
        if (auto r = m_mos.destroyObject(h->subList); !r) return r.error();
    if (auto info = m_mos.info(m_obj); info && info->logicalSize())
        if (auto r = m_mos.freeRange(m_obj, 0, info->logicalSize()); !r) return r.error();
    Header empty;
    if (auto r = putHeader(empty); !r) return r.error();
    return removed;
}

Result<void> Bpobj::destroy() {
    auto subs = subObjects();
    if (!subs) return subs.error();
    for (uint64_t s : *subs)
        if (auto r = Bpobj(m_mos, s, m_shared).destroy(); !r) return r;
    auto h = header();
    if (!h) return h.error();
    if (h->subList)
        if (auto r = m_mos.destroyObject(h->subList); !r) return r;
    return m_mos.destroyObject(m_obj);
}

// ---------------------------------------------------------------------------
// deadlist

Result<uint64_t> Deadlist::create(write::ObjectWriter& mos) {
    auto obj = mos.createObject(kTypeDeadlist, 512, kTypeDeadlistHeader, kHeaderSize);
    if (!obj) return obj.error();
    if (auto r = zap::ZapWriter::createAt(mos, *obj, kTypeDeadlist); !r) return r.error();
    if (auto r = mos.setBonus(*obj, std::vector<uint8_t>(kHeaderSize, 0)); !r) return r.error();
    return *obj;
}

Result<SpaceTotals> Deadlist::header() {
    auto b = m_mos.bonus(m_obj);
    if (!b) return b.error();
    if (b->size() < 24) return makeError(UZFS_ECORRUPT, "deadlist header too short");
    const ByteOrder o = m_mos.order();
    SpaceTotals t;
    t.used = int64_t(load64(b->data(), o));
    t.comp = int64_t(load64(b->data() + 8, o));
    t.uncomp = int64_t(load64(b->data() + 16, o));
    return t;
}

Result<void> Deadlist::putHeader(const SpaceTotals& t) {
    auto b = m_mos.bonus(m_obj);
    if (!b) return b.error();
    std::vector<uint8_t> v(*b);
    const ByteOrder o = m_mos.order();
    store64(v.data(), uint64_t(t.used), o);
    store64(v.data() + 8, uint64_t(t.comp), o);
    store64(v.data() + 16, uint64_t(t.uncomp), o);
    return m_mos.setBonus(m_obj, v);
}

Result<std::map<uint64_t, uint64_t>> Deadlist::keys() {
    auto z = zapOver(m_mos, m_obj);
    if (!z) return z.error();
    std::map<uint64_t, uint64_t> out;
    std::string bad;
    auto r = z->forEach([&](const zap::ZapEntry& e) {
        char* end = nullptr;
        uint64_t k = std::strtoull(e.name.c_str(), &end, 16);
        if (e.name.empty() || (end && *end)) bad = e.name;
        out[k] = e.values.empty() ? 0 : e.values[0];
        return true;
    });
    if (!r) return r.error();
    if (!bad.empty()) return makeError(UZFS_ECORRUPT, "deadlist key '" + bad + "' is not hexadecimal");
    return out;
}

Result<void> Deadlist::insert(const format::BlockPointer& bp, const SpaceTotals& sizes) {
    auto k = keys();
    if (!k) return k.error();
    const uint64_t a = allocBirth(bp);
    auto it = k->lower_bound(a);   // first key >= a
    if (it == k->begin()) return makeError(UZFS_ECORRUPT, "deadlist has no key below the block's birth");
    --it;
    uint64_t target = it->second;
    if (isShared(target)) {
        // S19 §5.4 op 1: never append to the shared object; give the entry its own.
        auto own = Bpobj::create(m_mos);
        if (!own) return own.error();
        if (auto r = zap::ZapWriter(m_mos, m_obj).setUint64(hexKey(it->first), *own); !r) return r;
        m_shared->delta -= 1;
        target = *own;
    }
    if (auto r = Bpobj(m_mos, target).append(bp, sizes); !r) return r;
    auto h = header();
    if (!h) return h.error();
    *h += sizes;
    return putHeader(*h);
}

Result<void> Deadlist::addKey(uint64_t key) {
    auto bp = Bpobj::create(m_mos);
    if (!bp) return bp.error();
    return zap::ZapWriter(m_mos, m_obj).setUint64(hexKey(key), *bp);
}

Result<void> Deadlist::removeKey(uint64_t key) {
    auto k = keys();
    if (!k) return k.error();
    auto it = k->find(key);
    if (it == k->end()) return makeError(UZFS_ENOENT, "deadlist has no key " + hexKey(key));
    if (it == k->begin()) return makeError(UZFS_ECORRUPT, "deadlist key " + hexKey(key) + " has no key below it");
    auto below = std::prev(it);
    if (auto r = mergeIntoEntry(below->first, below->second, it->second); !r) return r;
    return zap::ZapWriter(m_mos, m_obj).remove(hexKey(key));
}

Result<void> Deadlist::mergeIntoEntry(uint64_t key, uint64_t entryBpobj, uint64_t b) {
    if (isShared(entryBpobj) && !isShared(b)) {
        // The entry takes B by reference; the shared object loses a reference.
        if (auto r = zap::ZapWriter(m_mos, m_obj).setUint64(hexKey(key), b); !r) return r;
        m_shared->delta -= 1;
        return {};
    }
    return Bpobj(m_mos, entryBpobj, m_shared).merge(b);
}

Result<SpaceTotals> Deadlist::moveToBpobj(uint64_t from, uint64_t target) {
    auto k = keys();
    if (!k) return k.error();
    SpaceTotals moved;
    Bpobj p(m_mos, target, m_shared);
    for (auto it = k->lower_bound(from); it != k->end(); ++it) {
        auto bh = Bpobj(m_mos, it->second).header();
        if (!bh) return bh.error();
        moved += bh->totals;
        if (auto r = p.merge(it->second); !r) return r.error();
        if (auto r = zap::ZapWriter(m_mos, m_obj).remove(hexKey(it->first)); !r) return r.error();
    }
    auto h = header();
    if (!h) return h.error();
    *h -= moved;
    if (auto r = putHeader(*h); !r) return r.error();
    return moved;
}

Result<void> Deadlist::mergeFrom(uint64_t other) {
    Deadlist m(m_mos, other);
    auto mk = m.keys();
    if (!mk) return mk.error();
    auto k = keys();
    if (!k) return k.error();
    auto h = header();
    if (!h) return h.error();
    for (const auto& [key, bpobj] : *mk) {
        auto bh = Bpobj(m_mos, bpobj).header();
        if (!bh) return bh.error();
        *h += bh->totals;
        auto it = k->upper_bound(key);   // first key > key
        if (it == k->begin()) return makeError(UZFS_ECORRUPT, "deadlist has no key at or below " + hexKey(key));
        --it;
        if (auto r = mergeIntoEntry(it->first, it->second, bpobj); !r) return r;
        if (isShared(it->second) && !isShared(bpobj)) it->second = bpobj;   // the entry now references B
        if (auto r = zap::ZapWriter(m_mos, other).remove(hexKey(key)); !r) return r;
    }
    if (auto r = putHeader(*h); !r) return r;
    return m.putHeader(SpaceTotals{});
}

Result<void> Deadlist::destroy() {
    auto k = keys();
    if (!k) return k.error();
    for (const auto& [key, bpobj] : *k) {
        if (isShared(bpobj)) { m_shared->delta -= 1; continue; }
        if (auto r = Bpobj(m_mos, bpobj, m_shared).destroy(); !r) return r;
    }
    return m_mos.destroyObject(m_obj);
}

Result<uint64_t> Deadlist::cloneUpTo(uint64_t m) {
    auto k = keys();
    if (!k) return k.error();
    auto obj = create(m_mos);
    if (!obj) return obj.error();
    Deadlist n(m_mos, *obj);
    for (const auto& [key, bpobj] : *k)
        if (key < m)
            if (auto r = n.addKey(key); !r) return r.error();
    return *obj;
}

Result<SpaceTotals> Deadlist::space(uint64_t lo, uint64_t hi) {
    auto k = keys();
    if (!k) return k.error();
    SpaceTotals t;
    for (const auto& [key, bpobj] : *k) {
        if (key < lo || key >= hi) continue;
        auto bh = Bpobj(m_mos, bpobj).header();
        if (!bh) return bh.error();
        t += bh->totals;
    }
    return t;
}

} // namespace userzfs::dsl
