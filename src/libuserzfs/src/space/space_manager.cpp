// space_manager.cpp — metaslabs, allocation, v1 space maps and deferred
// frees (specs S13, S14, S16 §5.5).
//
// State per metaslab (all ranges are DVA offsets of the top-level vdev):
//   free          allocatable now (excludes allocated and deferred space)
//   allocated     the allocated set the space map will describe once the
//                 pending entries are written (S14 §4.3)
//   pendingAlloc  allocations not yet written to the space map
//   pendingFree   frees not yet written to the space map
// pendingAlloc ∩ pendingFree = ∅ always: an allocation of a range whose free
// is still pending cancels that free, and vice versa, so the order "all
// allocations of a pass, then all frees" (S14 §4.5) replays correctly.
// Deferred frees (S16 §5.5.2) are kept per txg outside every metaslab set
// and return to `free` in txgDone(txg + 2).
//
// Allocation policy (our own, doc/design/space.md): a rotor over the normal
// top-level vdevs, copies of one block on different vdevs when possible;
// within a vdev the last used metaslab first, then the next ones; first fit
// from a per-metaslab cursor.
#include "space_manager.h"

#include "../codec/byteorder.h"
#include "../vdev/raidz.h"
#include "../write/object_writer.h"

#include <algorithm>
#include <cstring>
#include <map>
#include <mutex>
#include <set>

namespace userzfs::space {

// ---------------------------------------------------------------------------
// Metaslab shift (S13 §4.1)

namespace {
uint64_t highBit(uint64_t x) {   // hb(x) = ⌊log2 x⌋ + 1, 0 for 0
    uint64_t n = 0;
    while (x) {
        ++n;
        x >>= 1;
    }
    return n;
}
} // namespace

uint64_t chooseMetaslabShift(uint64_t A) {
    const uint64_t c = A >> 29;
    uint64_t s;
    if (c < 16) s = highBit(A / 16) - 1;
    else if (c > 200) s = highBit(A / 200);
    else s = 29;
    if (s < 24) {
        s = 24;
    } else if (s > 34) {
        s = 34;
        if ((A >> 34) > 131072) s = highBit(A / 131072);
    }
    return s;
}

// ---------------------------------------------------------------------------
// Space map entries (S14 §2.3, §4.1)

namespace smap {

uint64_t oneWord(uint64_t offset, uint64_t run, bool isFree) {
    return (offset << 16) | (uint64_t(isFree) << 15) | ((run - 1) & 0x7fff);
}

uint64_t debugWord(uint64_t action, uint64_t syncPass, uint64_t txg) {
    return (uint64_t(2) << 62) | ((action & 3) << 60) | (std::min<uint64_t>(syncPass, 1023) << 50) |
           (txg & ((uint64_t(1) << 50) - 1));
}

Result<std::vector<Entry>> decode(std::span<const uint8_t> data, ByteOrder order, uint64_t blockSize) {
    if (data.size() % 8) return makeError(UZFS_ECORRUPT, "space map length is not a multiple of 8");
    const uint64_t words = data.size() / 8;
    const uint64_t wordsPerBlock = blockSize >= 8 ? blockSize / 8 : 0;
    std::vector<Entry> out;
    uint64_t txg = 0, pass = 0;
    for (uint64_t k = 0; k < words; ++k) {
        const uint64_t w = codec::load64(data.data() + 8 * k, order);
        if ((w >> 63) == 0) {                                  // one-word entry
            Entry e;
            e.offset = (w >> 16) & kMaxOneWordOffset;
            e.isFree = (w >> 15) & 1;
            e.run = (w & 0x7fff) + 1;
            e.txg = txg;
            e.syncPass = pass;
            out.push_back(e);
        } else if ((w >> 62) == 2) {                           // debug entry
            const uint64_t t = w & ((uint64_t(1) << 50) - 1);
            if (t != 0) {
                txg = t;
                pass = (w >> 50) & 0x3ff;
            }
        } else {                                               // two-word entry
            if (k + 1 >= words) return makeError(UZFS_ECORRUPT, "space map: two-word entry cut off by length");
            if (wordsPerBlock && (k + 1) % wordsPerBlock == 0)
                return makeError(UZFS_ECORRUPT, "space map: two-word entry across a block boundary");
            const uint64_t w2 = codec::load64(data.data() + 8 * (k + 1), order);
            Entry e;
            e.twoWord = true;
            e.run = ((w >> 24) & ((uint64_t(1) << 36) - 1)) + 1;
            e.vdev = uint32_t(w & 0xffffff);
            e.isFree = (w2 >> 63) & 1;
            e.offset = w2 & ~(uint64_t(1) << 63);
            e.txg = txg;
            e.syncPass = pass;
            out.push_back(e);
            ++k;
        }
    }
    return out;
}

} // namespace smap

namespace {

// ---------------------------------------------------------------------------
// Range sets: disjoint, non-adjacent [start, end) intervals.

class RangeSet {
public:
    bool empty() const { return m_r.empty(); }
    uint64_t bytes() const { return m_bytes; }
    const std::map<uint64_t, uint64_t>& ranges() const { return m_r; }
    void clear() {
        m_r.clear();
        m_bytes = 0;
    }

    void add(uint64_t s, uint64_t e) {
        if (s >= e) return;
        auto it = m_r.upper_bound(s);
        if (it != m_r.begin()) {
            auto prev = std::prev(it);
            if (prev->second >= s) {   // overlaps or touches the previous range
                s = prev->first;
                e = std::max(e, prev->second);
                m_bytes -= prev->second - prev->first;
                it = m_r.erase(prev);
            }
        }
        while (it != m_r.end() && it->first <= e) {
            e = std::max(e, it->second);
            m_bytes -= it->second - it->first;
            it = m_r.erase(it);
        }
        m_r.emplace(s, e);
        m_bytes += e - s;
    }

    void remove(uint64_t s, uint64_t e) {
        if (s >= e) return;
        auto it = m_r.upper_bound(s);
        if (it != m_r.begin()) --it;
        while (it != m_r.end() && it->first < e) {
            const uint64_t rs = it->first, re = it->second;
            if (re <= s) {
                ++it;
                continue;
            }
            m_bytes -= re - rs;
            it = m_r.erase(it);
            if (rs < s) {
                m_r.emplace(rs, s);
                m_bytes += s - rs;
            }
            if (re > e) {
                m_r.emplace(e, re);
                m_bytes += re - e;
                break;
            }
        }
    }

    bool contains(uint64_t s, uint64_t e) const {
        auto it = m_r.upper_bound(s);
        if (it == m_r.begin()) return false;
        --it;
        return it->first <= s && it->second >= e;
    }

    bool intersects(uint64_t s, uint64_t e) const {
        auto it = m_r.lower_bound(e);
        if (it == m_r.begin()) return false;
        --it;
        return it->second > s;
    }

    // The part of [s, e) inside the set.
    RangeSet intersection(uint64_t s, uint64_t e) const {
        RangeSet out;
        auto it = m_r.upper_bound(s);
        if (it != m_r.begin()) --it;
        for (; it != m_r.end() && it->first < e; ++it) out.add(std::max(s, it->first), std::min(e, it->second));
        return out;
    }

    // First fit of `len` bytes aligned to `align`, searching from `cursor`
    // to the end, then from the start.  Returns UINT64_MAX when nothing fits.
    uint64_t firstFit(uint64_t len, uint64_t align, uint64_t cursor) const {
        auto fit = [&](std::map<uint64_t, uint64_t>::const_iterator it, std::map<uint64_t, uint64_t>::const_iterator end,
                       uint64_t from) -> uint64_t {
            for (; it != end; ++it) {
                uint64_t s = std::max(it->first, from);
                s = (s + align - 1) / align * align;
                if (s < it->second && it->second - s >= len) return s;
            }
            return UINT64_MAX;
        };
        auto start = m_r.upper_bound(cursor);
        if (start != m_r.begin() && std::prev(start)->second > cursor) --start;
        if (uint64_t s = fit(start, m_r.end(), cursor); s != UINT64_MAX) return s;
        return fit(m_r.begin(), m_r.end(), 0);
    }

private:
    std::map<uint64_t, uint64_t> m_r;
    uint64_t m_bytes = 0;
};

// ---------------------------------------------------------------------------
// Manager

struct Metaslab {
    uint64_t start = 0, size = 0;   // S13 §2.3 (no dRAID here: start = m·M, size = M)
    RangeSet free, allocated, pendingAlloc, pendingFree;
    uint64_t cursor = 0;
    uint64_t smObject = 0;          // space map object (S14), 0 = none yet
    uint64_t smLength = 0;          // header `length` (S14 §2.2)
    int64_t smAlloc = 0;            // header `alloc`
};

struct TopLevel {
    vdev::Vdev* vdev = nullptr;
    uint32_t id = 0;
    uint64_t shift = 0;             // metaslab_shift
    uint64_t arrayObject = 0;       // metaslab_array
    uint64_t ratio = 512;           // S13 §4.6 deflate ratio
    std::vector<Metaslab> ms;
    size_t activeMs = 0;
};

struct DeferredRange {
    size_t top;
    uint64_t start, end;
};

// Object properties (S13 §2.2, S14 §2.1, §2.5 for a pool without log_spacemap).
constexpr uint8_t kTypeObjectArray = 2;
constexpr uint8_t kTypeSpaceMap = 8;
constexpr uint8_t kBonusSpaceMapHeader = 7;
constexpr uint32_t kArrayBlockSize = 512;
constexpr uint32_t kSpaceMapBlockSize = 16384;
constexpr uint8_t kSpaceMapIndirectShift = 14;

class Manager final : public SpaceManager {
public:
    // ---- construction ----
    static Result<std::unique_ptr<Manager>> fromRoot(vdev::Vdev& root, const std::vector<uint64_t>* shifts) {
        if (root.kind() != vdev::VdevKind::Root) return makeError(UZFS_EINVAL, "space manager needs the root vdev");
        auto m = std::make_unique<Manager>();
        for (size_t i = 0; i < root.children().size(); ++i) {
            vdev::Vdev& v = *root.children()[i];
            if (!v.isConcrete()) continue;             // holes and missing vdevs have no metaslabs (S13 §2.1)
            if (v.isLog()) return makeError(UZFS_ENOTSUP, "log vdevs are not supported by the space manager yet");
            TopLevel t;
            t.vdev = &v;
            t.id = uint32_t(v.id());
            t.shift = shifts ? (i < shifts->size() ? (*shifts)[i] : 0) : chooseMetaslabShift(v.asize());
            if (t.shift < v.ashift() || t.shift >= 63)
                return makeError(UZFS_ECORRUPT, "top-level vdev " + std::to_string(i) + ": metaslab_shift " +
                                                    std::to_string(t.shift));
            const uint64_t M = uint64_t(1) << t.shift;
            const uint64_t N = v.asize() >> t.shift;   // S13 §2.3: no partial metaslab
            if (N == 0) return makeError(UZFS_EINVAL, "top-level vdev " + std::to_string(i) + " holds no metaslab");
            t.ratio = 131072 / (v.allocatedSize(131072) / 512);
            t.ms.resize(N);
            for (uint64_t k = 0; k < N; ++k) {
                t.ms[k].start = k * M;
                t.ms[k].size = M;
                t.ms[k].cursor = k * M;
                t.ms[k].free.add(k * M, (k + 1) * M);
            }
            m->m_index[t.id] = m->m_tops.size();
            m->m_tops.push_back(std::move(t));
        }
        if (m->m_tops.empty()) return makeError(UZFS_EINVAL, "no top-level vdev can hold blocks");
        return m;
    }

    Result<void> loadMaps(write::ObjectWriter& mos, const std::vector<uint64_t>& arrays, uint64_t lastTxg);

    // ---- SpaceManager ----
    uint64_t metaslabShift(uint32_t id) const override {
        const TopLevel* t = find(id);
        return t ? t->shift : 0;
    }
    uint64_t metaslabArray(uint32_t id) const override {
        std::lock_guard<std::mutex> lock(m_mutex);
        const TopLevel* t = find(id);
        return t ? t->arrayObject : 0;
    }
    uint64_t metaslabCount(uint32_t id) const override {
        const TopLevel* t = find(id);
        return t ? t->ms.size() : 0;
    }

    Result<std::array<format::Dva, 3>> allocate(uint64_t psize, int copies, uint64_t txg) override;
    void free(const format::Dva& dva, uint64_t txg, bool immediate) override;
    Result<bool> syncTxg(uint64_t txg, write::ObjectWriter& mos) override;

    void txgDone(uint64_t txg) override {
        std::lock_guard<std::mutex> lock(m_mutex);
        // Frees of txg f become allocatable from f + 3 (S16 §5.5.2): once
        // txg t has committed, the next txg is t + 1, so f ≤ t − 2 is released.
        while (!m_deferred.empty() && m_deferred.begin()->first + 2 <= txg) {
            for (const auto& d : m_deferred.begin()->second) {
                TopLevel& t = m_tops[d.top];
                Metaslab& ms = t.ms[d.start >> t.shift];
                // Only what is still unallocated returns (defensive; nothing
                // can have allocated a deferred range).
                RangeSet back;
                back.add(d.start, d.end);
                for (const auto& [s, e] : ms.allocated.intersection(d.start, d.end).ranges()) back.remove(s, e);
                for (const auto& [s, e] : back.ranges()) ms.free.add(s, e);
                m_deferredBytes -= d.end - d.start;
            }
            m_deferred.erase(m_deferred.begin());
        }
    }

    bool hasDeferred() const override {
        std::lock_guard<std::mutex> lock(m_mutex);
        return !m_deferred.empty();
    }

    SpaceStats stats() const override {
        std::lock_guard<std::mutex> lock(m_mutex);
        SpaceStats st;
        for (const auto& t : m_tops) {
            st.size += uint64_t(t.ms.size()) << t.shift;
            for (const auto& ms : t.ms) st.allocated += ms.allocated.bytes();
        }
        st.deferred = m_deferredBytes;
        return st;
    }

    uint64_t normalClassSpace() const override {
        uint64_t dn = 0;
        for (const auto& t : m_tops) dn += ((uint64_t(t.ms.size()) << t.shift) / 512) * t.ratio;
        return dn;
    }

    uint64_t slopSpace() const override {
        // S13 §4.9 with E = 0: D_n in deflated bytes.
        uint64_t dn = 0;
        for (const auto& t : m_tops) dn += ((uint64_t(t.ms.size()) << t.shift) / 512) * t.ratio;
        const uint64_t s1 = std::min<uint64_t>(dn / 32, uint64_t(1) << 37);
        return std::max<uint64_t>(s1, std::min<uint64_t>(dn / 2, uint64_t(1) << 27));
    }

    uint64_t deflatedSize(const format::Dva& dva) const override {
        const TopLevel* t = find(dva.vdev);
        const uint64_t ratio = t ? t->ratio : 512;
        return (dva.asize / 512) * ratio;
    }

    uint64_t refusedFrees() const override {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_refused;
    }
    std::string lastRefusal() const override {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_lastRefusal;
    }

private:
    const TopLevel* find(uint32_t id) const {
        auto it = m_index.find(id);
        return it == m_index.end() ? nullptr : &m_tops[it->second];
    }

    // Records [s, e) of metaslab `ms` as allocated / freed in the pending sets.
    static void recordAlloc(Metaslab& ms, uint64_t s, uint64_t e) {
        const RangeSet cancelled = ms.pendingFree.intersection(s, e);
        RangeSet rest;
        rest.add(s, e);
        for (const auto& [a, b] : cancelled.ranges()) {
            ms.pendingFree.remove(a, b);
            rest.remove(a, b);
        }
        for (const auto& [a, b] : rest.ranges()) ms.pendingAlloc.add(a, b);
        ms.allocated.add(s, e);
        ms.free.remove(s, e);
    }
    static void recordFree(Metaslab& ms, uint64_t s, uint64_t e) {
        const RangeSet cancelled = ms.pendingAlloc.intersection(s, e);
        RangeSet rest;
        rest.add(s, e);
        for (const auto& [a, b] : cancelled.ranges()) {
            ms.pendingAlloc.remove(a, b);
            rest.remove(a, b);
        }
        for (const auto& [a, b] : rest.ranges()) ms.pendingFree.add(a, b);
        ms.allocated.remove(s, e);
    }

    // First fit of `asize` in top-level `t`, avoiding metaslabs in `avoid`
    // when another metaslab fits.  Returns the offset or UINT64_MAX.
    uint64_t allocateIn(TopLevel& t, uint64_t asize, const std::set<size_t>& avoid) {
        const uint64_t align = uint64_t(1) << t.vdev->ashift();
        const size_t N = t.ms.size();
        for (int round = 0; round < 2; ++round) {
            for (size_t i = 0; i < N; ++i) {
                const size_t k = (t.activeMs + i) % N;
                if (round == 0 && avoid.count(k)) continue;
                if (round == 1 && !avoid.count(k)) continue;
                Metaslab& ms = t.ms[k];
                if (ms.free.bytes() < asize) continue;
                const uint64_t off = ms.free.firstFit(asize, align, ms.cursor);
                if (off == UINT64_MAX) continue;
                recordAlloc(ms, off, off + asize);
                ms.cursor = off + asize;
                t.activeMs = k;
                return off;
            }
        }
        return UINT64_MAX;
    }

    void refuse(std::string why) {
        ++m_refused;
        m_lastRefusal = std::move(why);
    }

    mutable std::mutex m_mutex;
    std::vector<TopLevel> m_tops;
    std::map<uint32_t, size_t> m_index;   // vdev id -> m_tops index
    size_t m_rotor = 0;
    std::map<uint64_t, std::vector<DeferredRange>> m_deferred;   // freeing txg -> ranges
    uint64_t m_deferredBytes = 0;
    uint64_t m_syncTxg = 0, m_syncPass = 0;
    uint64_t m_refused = 0;
    std::string m_lastRefusal;
};

Result<std::array<format::Dva, 3>> Manager::allocate(uint64_t psize, int copies, uint64_t) {
    if (copies < 1 || copies > 3) return makeError(UZFS_EINVAL, "copies must be 1–3");
    if (psize == 0) return makeError(UZFS_EINVAL, "empty block");
    std::lock_guard<std::mutex> lock(m_mutex);
    std::array<format::Dva, 3> out{};
    std::set<size_t> usedTops;
    std::map<size_t, std::set<size_t>> usedMs;
    const size_t n = m_tops.size();

    auto rollback = [&](int done) {
        for (int c = 0; c < done; ++c) {
            TopLevel& t = m_tops[m_index[out[c].vdev]];
            Metaslab& ms = t.ms[out[c].offset >> t.shift];
            recordFree(ms, out[c].offset, out[c].offset + out[c].asize);
            ms.free.add(out[c].offset, out[c].offset + out[c].asize);   // never on disk: reusable at once
        }
    };

    for (int c = 0; c < copies; ++c) {
        bool placed = false;
        // First the vdevs this block does not use yet, then (for extra
        // copies on a pool with fewer vdevs) the used ones, in another metaslab.
        for (int round = 0; round < 2 && !placed; ++round) {
            for (size_t i = 0; i < n && !placed; ++i) {
                const size_t ti = (m_rotor + i) % n;
                if ((round == 0) == bool(usedTops.count(ti))) continue;
                TopLevel& t = m_tops[ti];
                const uint64_t asize = t.vdev->allocatedSize(psize);
                if (asize > (uint64_t(1) << t.shift) || asize > (uint64_t(0xffffff) << 9)) continue;
                const uint64_t off = allocateIn(t, asize, usedMs[ti]);
                if (off == UINT64_MAX) continue;
                out[c].vdev = t.id;
                out[c].offset = off;
                out[c].asize = asize;
                out[c].gang = false;
                usedTops.insert(ti);
                usedMs[ti].insert(size_t(off >> t.shift));
                placed = true;
                if (c == 0) m_rotor = (ti + 1) % n;
            }
        }
        if (!placed) {
            rollback(c);
            return makeError(UZFS_ENOSPC, "no space for a block of " + std::to_string(psize) + " bytes");
        }
    }
    return out;
}

void Manager::free(const format::Dva& dva, uint64_t txg, bool immediate) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto it = m_index.find(dva.vdev);
    if (it == m_index.end()) return refuse("free on vdev " + std::to_string(dva.vdev) + " without metaslabs");
    TopLevel& t = m_tops[it->second];
    // S13 §4.5 item 2: a gang DVA owns only its header's allocation.
    const uint64_t len = dva.gang ? t.vdev->allocatedSize(512) : dva.asize;
    const uint64_t k = dva.offset >> t.shift;
    if (len == 0 || k >= t.ms.size()) return refuse("free outside the metaslabs of vdev " + std::to_string(dva.vdev));
    Metaslab& ms = t.ms[k];
    const uint64_t s = dva.offset, e = dva.offset + len;
    if (e > ms.start + ms.size) return refuse("free across a metaslab boundary");
    if (!ms.allocated.contains(s, e))
        return refuse("free of unallocated space " + std::to_string(dva.vdev) + ":" + std::to_string(s) + "+" +
                      std::to_string(len));
    recordFree(ms, s, e);
    if (immediate) {
        ms.free.add(s, e);   // S16 §5.6 rule 2: born in this txg, never committed
    } else {
        m_deferred[txg].push_back({it->second, s, e});
        m_deferredBytes += len;
    }
}

Result<bool> Manager::syncTxg(uint64_t txg, write::ObjectWriter& mos) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (txg != m_syncTxg) {
        m_syncTxg = txg;
        m_syncPass = 0;
    }
    const uint64_t pass = ++m_syncPass;
    const ByteOrder order = mos.order();
    bool dirty = false;

    for (auto& t : m_tops) {
        // S13 §5: the metaslab array exists from the first txg the vdev is synced.
        if (t.arrayObject == 0) {
            auto obj = mos.createObject(kTypeObjectArray, kArrayBlockSize, 0, 0);
            if (!obj) return obj.error();
            t.arrayObject = *obj;
            std::vector<uint8_t> zeros(t.ms.size() * 8, 0);
            if (auto r = mos.write(t.arrayObject, 0, zeros); !r) return r.error();
            dirty = true;
        }
        const uint64_t unit = t.vdev->ashift();
        for (size_t k = 0; k < t.ms.size(); ++k) {
            Metaslab& ms = t.ms[k];
            if (ms.pendingAlloc.empty() && ms.pendingFree.empty()) continue;
            // S13 §2.2: the space map is created with its first entries and
            // named in the array in the same txg.
            if (ms.smObject == 0) {
                auto obj = mos.createObject(kTypeSpaceMap, kSpaceMapBlockSize, kBonusSpaceMapHeader,
                                            uint16_t(smap::kShortHeaderSize), kSpaceMapIndirectShift);
                if (!obj) return obj.error();
                ms.smObject = *obj;
                uint8_t entry[8];
                codec::store64(entry, ms.smObject, order);
                if (auto r = mos.write(t.arrayObject, 8 * k, entry); !r) return r.error();
            }
            // S14 §4.5: per pass, the allocation group, then the free group;
            // each a debug entry and one-word entries in offset order.
            std::vector<uint64_t> words;
            int64_t net = 0;
            auto group = [&](const RangeSet& set, bool isFree) {
                if (set.empty()) return;
                words.push_back(smap::debugWord(isFree ? 1 : 0, pass, txg));
                for (const auto& [s, e] : set.ranges()) {
                    uint64_t off = (s - ms.start) >> unit, run = (e - s) >> unit;
                    net += (isFree ? -1 : 1) * int64_t(e - s);
                    while (run > 0) {
                        const uint64_t piece = std::min(run, smap::kMaxOneWordRun);
                        words.push_back(smap::oneWord(off, piece, isFree));
                        off += piece;
                        run -= piece;
                    }
                }
            };
            group(ms.pendingAlloc, false);
            group(ms.pendingFree, true);
            std::vector<uint8_t> bytes(words.size() * 8);
            for (size_t i = 0; i < words.size(); ++i) codec::store64(bytes.data() + 8 * i, words[i], order);
            if (auto r = mos.write(ms.smObject, ms.smLength, bytes); !r) return r.error();
            ms.smLength += bytes.size();
            ms.smAlloc += net;
            // S14 §2.2, §4.4: header object, length, alloc, in the same txg.
            uint8_t header[smap::kShortHeaderSize];
            codec::store64(header, ms.smObject, order);
            codec::store64(header + 8, ms.smLength, order);
            codec::store64(header + 16, uint64_t(ms.smAlloc), order);
            if (auto r = mos.setBonus(ms.smObject, header); !r) return r.error();
            ms.pendingAlloc.clear();
            ms.pendingFree.clear();
            dirty = true;
        }
    }
    return dirty;
}

Result<void> Manager::loadMaps(write::ObjectWriter& mos, const std::vector<uint64_t>& arrays, uint64_t lastTxg) {
    struct RecentFree {
        size_t top;
        uint64_t start, end, txg;
    };
    std::vector<RecentFree> recent;
    uint64_t maxTxg = 0;
    std::set<uint64_t> seenObjects;

    for (size_t ti = 0; ti < m_tops.size(); ++ti) {
        TopLevel& t = m_tops[ti];
        const uint64_t array = t.id < arrays.size() ? arrays[t.id] : 0;
        if (array == 0) continue;   // never synced: all free, array created on first sync
        t.arrayObject = array;
        auto ainfo = mos.info(array);
        if (!ainfo) return ainfo.error();
        if (ainfo->type != kTypeObjectArray) return makeError(UZFS_ECORRUPT, "metaslab array has the wrong type");
        // S13 §2.2: entries past the object's end read as 0.
        const uint64_t have = std::min<uint64_t>(t.ms.size() * 8, ainfo->allocated() ? ainfo->logicalSize() : 0);
        std::vector<uint8_t> raw(t.ms.size() * 8, 0);
        if (have) {
            if (auto r = mos.read(array, 0, std::span<uint8_t>(raw.data(), size_t(have / 8 * 8))); !r) return r.error();
        }
        const uint64_t unit = t.vdev->ashift();
        for (size_t k = 0; k < t.ms.size(); ++k) {
            const uint64_t obj = codec::load64(raw.data() + 8 * k, ainfo->order);
            if (obj == 0) continue;
            if (!seenObjects.insert(obj).second) return makeError(UZFS_ECORRUPT, "space map object shared by two metaslabs");
            Metaslab& ms = t.ms[k];
            ms.smObject = obj;
            auto info = mos.info(obj);
            if (!info) return info.error();
            if (info->type != kTypeSpaceMap) return makeError(UZFS_ECORRUPT, "space map object has the wrong type");
            auto bonus = mos.bonus(obj);
            if (!bonus) return bonus.error();
            if (bonus->size() < smap::kShortHeaderSize) return makeError(UZFS_ECORRUPT, "space map header too short");
            const uint64_t length = codec::load64(bonus->data() + 8, info->order);
            const int64_t alloc = int64_t(codec::load64(bonus->data() + 16, info->order));
            if (length % 8) return makeError(UZFS_ECORRUPT, "space map length not a multiple of 8");
            std::vector<uint8_t> data(length);
            if (length)
                if (auto r = mos.read(obj, 0, data); !r) return r.error();
            // Data blocks carry their own byte order (S14 §2.1); the object
            // set writes them in its own order, so `info->order` is used.
            auto entries = smap::decode(data, info->order, info->dataBlockSize);
            if (!entries) return entries.error();

            // S14 §4.3 replay with the consistency rules of §4.2, §4.3.
            RangeSet allocated;
            int64_t net = 0;
            for (const auto& e : *entries) {
                maxTxg = std::max(maxTxg, e.txg);
                if (e.offset > (UINT64_MAX >> unit) || e.run > (UINT64_MAX >> unit))
                    return makeError(UZFS_ECORRUPT, "space map entry out of range");
                const uint64_t s = ms.start + (e.offset << unit), len = e.run << unit;
                if (s < ms.start || len > ms.size || s - ms.start > ms.size - len)
                    return makeError(UZFS_ECORRUPT, "space map entry outside its metaslab");
                if (e.isFree) {
                    if (!allocated.contains(s, s + len))
                        return makeError(UZFS_ECORRUPT, "space map frees unallocated space");
                    allocated.remove(s, s + len);
                    net -= int64_t(len);
                    recent.push_back({ti, s, s + len, e.txg});
                } else {
                    if (allocated.intersects(s, s + len))
                        return makeError(UZFS_ECORRUPT, "space map allocates allocated space");
                    allocated.add(s, s + len);
                    net += int64_t(len);
                }
            }
            if (net != alloc || uint64_t(net) != allocated.bytes())   // S14 §4.4: must be exact
                return makeError(UZFS_ECORRUPT, "space map alloc field does not match its entries");
            ms.smLength = length;
            ms.smAlloc = alloc;
            ms.allocated = allocated;
            ms.free.clear();
            ms.free.add(ms.start, ms.start + ms.size);
            for (const auto& [s, e] : allocated.ranges()) ms.free.remove(s, e);
        }
    }

    // S16 §5.5.2, Q4: frees of the previous writer's last two txgs stay deferred.
    const uint64_t last = lastTxg ? lastTxg : maxTxg;
    for (const auto& f : recent) {
        if (f.txg == 0 || f.txg + 2 <= last || f.txg > last) continue;
        TopLevel& t = m_tops[f.top];
        Metaslab& ms = t.ms[f.start >> t.shift];
        const RangeSet stillFree = ms.free.intersection(f.start, f.end);
        for (const auto& [s, e] : stillFree.ranges()) {
            ms.free.remove(s, e);
            m_deferred[f.txg].push_back({f.top, s, e});
            m_deferredBytes += e - s;
        }
    }
    return {};
}

} // namespace

Result<std::unique_ptr<SpaceManager>> SpaceManager::forNewPool(vdev::Vdev& root) {
    auto m = Manager::fromRoot(root, nullptr);
    if (!m) return m.error();
    return std::unique_ptr<SpaceManager>(std::move(m.value()));
}

Result<std::unique_ptr<SpaceManager>> SpaceManager::load(vdev::Vdev& root, write::ObjectWriter& mos,
                                                         const std::vector<uint64_t>& metaslabArrays,
                                                         const std::vector<uint64_t>& metaslabShift) {
    return load(root, mos, metaslabArrays, metaslabShift, 0);
}

Result<std::unique_ptr<SpaceManager>> SpaceManager::load(vdev::Vdev& root, write::ObjectWriter& mos,
                                                         const std::vector<uint64_t>& metaslabArrays,
                                                         const std::vector<uint64_t>& metaslabShift,
                                                         uint64_t lastSyncedTxg) {
    auto m = Manager::fromRoot(root, &metaslabShift);
    if (!m) return m.error();
    if (auto r = (*m)->loadMaps(mos, metaslabArrays, lastSyncedTxg); !r) return r.error();
    return std::unique_ptr<SpaceManager>(std::move(m.value()));
}

} // namespace userzfs::space
