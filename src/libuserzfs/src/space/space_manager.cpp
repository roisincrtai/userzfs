// space_manager.cpp — metaslabs, allocation, space maps, log space map
// replay and deferred frees (specs S13, S14, S15, S16 §5.5).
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
// Log space maps (S15): load() replays them into `allocated`; the changes not
// yet in the metaslab's own map are kept in the net form of S15 §4.3 as
//   flushAlloc    UA_m: allocated by applicable log entries, not in the map
//   flushFree     UF_m: freed by applicable log entries, still in the map
// leaveLogScheme() writes them as the flush groups (S15 §4.2) and empties
// them.  `pendingAlloc`/`pendingFree` are relative to the state after the
// flush, so changes made in memory before the flush stay valid.
//
// Allocation policy (our own, doc/design/space.md): a rotor over the normal
// top-level vdevs, copies of one block on different vdevs when possible;
// within a vdev the last used metaslab first, then the next ones; first fit
// from a per-metaslab cursor.
#include "space_manager.h"

#include "../codec/byteorder.h"
#include "../vdev/raidz.h"
#include "../write/object_writer.h"
#include "../zap/zap.h"
#include "../zap/zap_writer.h"

#include <algorithm>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <utility>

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

std::array<uint64_t, 2> twoWord(uint64_t offset, uint64_t run, uint32_t vdev, bool isFree) {
    const uint64_t w1 = (uint64_t(3) << 62) | (((run - 1) & ((uint64_t(1) << 36) - 1)) << 24) | (vdev & 0xffffff);
    const uint64_t w2 = (uint64_t(isFree) << 63) | (offset & ~(uint64_t(1) << 63));
    return {w1, w2};
}

void addHistogramSegment(std::array<uint64_t, kHistogramBuckets>& h, uint64_t bytes, uint64_t shift) {
    if (bytes == 0) return;
    const uint64_t log2 = highBit(bytes) - 1;
    if (log2 < shift) return;   // smaller than one unit: cannot occur (S14 §4.6)
    const uint64_t j = log2 - shift;
    if (j < kHistogramBuckets - 1) ++h[j];
    else h[kHistogramBuckets - 1] += uint64_t(1) << (j - (kHistogramBuckets - 1));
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

    // This set without the ranges of `other`.
    RangeSet minus(const RangeSet& other) const {
        RangeSet out = *this;
        for (const auto& [s, e] : other.ranges()) {
            if (out.empty()) break;
            out.remove(s, e);
        }
        return out;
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
    uint16_t smBonusLength = 0;     // 24 (short header) or 320 (full header, with histogram)
    uint64_t unflushedTxg = 0;      // U_m (S15 §2.3); 0 after leaveLogScheme()
    RangeSet flushAlloc, flushFree; // UA_m, UF_m (S15 §4.3 net form)
};

struct TopLevel {
    vdev::Vdev* vdev = nullptr;
    uint32_t id = 0;
    uint64_t shift = 0;             // metaslab_shift
    uint64_t arrayObject = 0;       // metaslab_array
    uint64_t ratio = 512;           // S13 §4.6 deflate ratio
    std::vector<Metaslab> ms;
    size_t activeMs = 0;
    uint64_t unflushedObject = 0;   // `com.delphix:ms_unflushed_phys_txgs` object (S15 §2.3), 0 = none
};

struct LogMap {                     // one entry of the log index (S15 §2.1)
    uint64_t txg = 0, object = 0;
};

struct DeferredRange {
    size_t top;
    uint64_t start, end;
};

struct RecentFree {                 // a free found on disk, with its txg (S16 §5.5.2, Q4)
    size_t top;
    uint64_t start, end, txg;
};

// Object properties (S13 §2.2, S14 §2.1, §2.5 for a pool without log_spacemap).
constexpr uint8_t kTypeObjectArray = 2;
constexpr uint8_t kTypeSpaceMap = 8;
constexpr uint8_t kBonusSpaceMapHeader = 7;
constexpr uint32_t kArrayBlockSize = 512;
constexpr uint32_t kSpaceMapBlockSize = 16384;
constexpr uint8_t kSpaceMapIndirectShift = 14;
constexpr uint8_t kTypeUint64Metadata = 0xC3;   // S15 §3: unflushed-txg object
constexpr uint8_t kTypeZapMetadata = 0xC4;      // S15 §3: log index
constexpr uint64_t kLogShift = 9;               // S15 §2.2
const char* const kLogIndexEntry = "com.delphix:log_spacemap_zap";
const char* const kUnflushedEntry = "com.delphix:ms_unflushed_phys_txgs";

// A ZAP read through an object writer (dirty state included).
Result<zap::Zap> zapOn(write::ObjectWriter& os, uint64_t obj) {
    auto info = os.info(obj);
    if (!info) return info.error();
    if (!info->allocated()) return makeError(UZFS_ECORRUPT, "ZAP object " + std::to_string(obj) + " is not allocated");
    const uint32_t bs = info->dataBlockSize;
    const ByteOrder order = info->order;
    zap::BlockFetcher fetch = [&os, obj, bs, order](uint64_t blockId) -> Result<dmu::BlockData> {
        auto buf = std::make_shared<std::vector<uint8_t>>(bs);
        if (auto r = os.read(obj, blockId * bs, *buf); !r) return r.error();
        dmu::BlockData d;
        d.bytes = buf;
        d.order = order;
        return d;
    };
    zap::ZapOpenOptions opts;
    opts.maxMicroBlock = zap::kMosMicroMaxBlock;
    return zap::Zap::open(std::move(fetch), bs, opts);
}

// Looks up a uint64 entry; 0 when the entry does not exist.
Result<uint64_t> zapOptionalUint64(write::ObjectWriter& os, uint64_t obj, const std::string& name) {
    auto z = zapOn(os, obj);
    if (!z) return z.error();
    auto v = z->lookupUint64(name);
    if (!v) {
        if (v.error().code == UZFS_ENOENT) return uint64_t(0);
        return v.error();
    }
    if (*v == 0) return makeError(UZFS_ECORRUPT, name + " names object 0");
    return *v;
}

// S11 §5.9: hexadecimal integer names (accepted in either case).
bool parseHex(const std::string& s, uint64_t& v) {
    if (s.empty() || s.size() > 16) return false;
    v = 0;
    for (char c : s) {
        int d;
        if (c >= '0' && c <= '9') d = c - '0';
        else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') d = c - 'A' + 10;
        else return false;
        v = (v << 4) | uint64_t(d);
    }
    return true;
}

class Manager final : public SpaceManager {
public:
    // ---- construction ----
    static Result<std::unique_ptr<Manager>> fromRoot(vdev::Vdev& root, const std::vector<uint64_t>* shifts) {
        if (root.kind() != vdev::VdevKind::Root) return makeError(UZFS_EINVAL, "space manager needs the root vdev");
        auto m = std::make_unique<Manager>();
        m->m_root = &root;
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

    Result<void> loadMaps(write::ObjectWriter& mos, const std::vector<uint64_t>& arrays, uint64_t lastTxg,
                          const LogSpacemapSource* logs);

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
    Result<std::array<format::Dva, 3>> allocateLocked(uint64_t psize, int copies, uint64_t txg);
    void free(const format::Dva& dva, uint64_t txg, bool immediate) override;
    Result<void> claim(const format::Dva& dva, uint64_t txg) override;
    Result<bool> syncTxg(uint64_t txg, write::ObjectWriter& mos) override;

    void txgDone(uint64_t txg) override {
        std::lock_guard<std::mutex> lock(m_mutex);
        // Frees of txg f become allocatable from f + 3 (S16 §5.5.2): once
        // txg t has committed, the next txg is t + 1, so f ≤ t − 2 is released.
        while (!m_deferred.empty() && m_deferred.begin()->first + 2 <= txg) {
            const uint64_t freedIn = m_deferred.begin()->first;
            for (const auto& d : m_deferred.begin()->second) {
                // A scan's reuse hold keeps what it may still read (S22 §5.6 rule 6).
                if (m_holdOn && freedIn > m_holdAfter) {
                    m_held.push_back(d);
                    continue;
                }
                releaseRange(d);
            }
            m_deferred.erase(m_deferred.begin());
        }
    }

    // ---- scan and trim support ----
    void setReuseHold(uint64_t afterTxg) override {
        std::lock_guard<std::mutex> lock(m_mutex);
        releaseHeldLocked();
        m_holdOn = true;
        m_holdAfter = afterTxg;
    }
    void releaseReuseHold() override {
        std::lock_guard<std::mutex> lock(m_mutex);
        releaseHeldLocked();
    }
    bool reuseHoldActive() const override {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_holdOn;
    }
    std::vector<MetaslabExtent> metaslabExtents(uint32_t id) const override {
        std::lock_guard<std::mutex> lock(m_mutex);
        std::vector<MetaslabExtent> out;
        const TopLevel* t = find(id);
        if (!t) return out;
        for (const auto& ms : t->ms) out.push_back({ms.start, ms.size, ms.smObject != 0, ms.free.bytes()});
        return out;
    }
    std::vector<std::pair<uint64_t, uint64_t>> takeFreeRanges(uint32_t id, uint64_t k) override {
        std::lock_guard<std::mutex> lock(m_mutex);
        std::vector<std::pair<uint64_t, uint64_t>> out;
        auto it = m_index.find(id);
        if (it == m_index.end() || k >= m_tops[it->second].ms.size()) return out;
        Metaslab& ms = m_tops[it->second].ms[k];
        for (const auto& [s, e] : ms.free.ranges()) out.emplace_back(s, e);
        ms.free.clear();
        return out;
    }
    void returnFreeRanges(uint32_t id, const std::vector<std::pair<uint64_t, uint64_t>>& ranges) override {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto it = m_index.find(id);
        if (it == m_index.end()) return;
        TopLevel& t = m_tops[it->second];
        for (const auto& [s, e] : ranges) {
            if (s >= e || (s >> t.shift) >= t.ms.size()) continue;
            Metaslab& ms = t.ms[s >> t.shift];
            RangeSet back;
            back.add(s, e);
            const RangeSet taken = ms.allocated.intersection(s, e);   // outlives the loop
            for (const auto& [a, b] : taken.ranges()) back.remove(a, b);
            for (const auto& [a, b] : back.ranges()) ms.free.add(a, b);
        }
    }
    std::vector<std::pair<uint64_t, uint64_t>> takeFreeSubrange(uint32_t id, uint64_t start, uint64_t end) override {
        std::lock_guard<std::mutex> lock(m_mutex);
        std::vector<std::pair<uint64_t, uint64_t>> out;
        auto it = m_index.find(id);
        if (it == m_index.end() || start >= end) return out;
        TopLevel& t = m_tops[it->second];
        for (uint64_t k = start >> t.shift; k < t.ms.size() && (k << t.shift) < end; ++k) {
            Metaslab& ms = t.ms[k];
            const RangeSet part = ms.free.intersection(std::max(start, ms.start), std::min(end, ms.start + ms.size));
            for (const auto& [s, e] : part.ranges()) {
                out.emplace_back(s, e);
                ms.free.remove(s, e);
            }
        }
        return out;
    }
    void setCollectReleased(bool on) override {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_collect = on;
        if (!on) m_released.clear();
    }
    std::vector<ReleasedRange> takeReleased() override {
        std::lock_guard<std::mutex> lock(m_mutex);
        return std::exchange(m_released, {});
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

    bool logSchemePending() const override {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_logPending;
    }
    Result<void> leaveLogScheme(uint64_t txg, write::ObjectWriter& mos, LogSchemeChanges& out, bool deactivate) override;
    int64_t takeHistogramRefcountDelta() override {
        std::lock_guard<std::mutex> lock(m_mutex);
        return std::exchange(m_histogramDelta, 0);
    }
    uint64_t fullHeaderMapCount() const override {
        std::lock_guard<std::mutex> lock(m_mutex);
        uint64_t n = 0;
        for (const auto& t : m_tops)
            for (const auto& ms : t.ms) n += ms.smObject && ms.smBonusLength >= smap::kFullHeaderSize;
        for (const auto& l : m_logMaps) n += l.bonusLength >= smap::kFullHeaderSize;
        return n;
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

    // A deferred range becomes allocatable (what is still unallocated of it).
    void releaseRange(const DeferredRange& d) {
        TopLevel& t = m_tops[d.top];
        Metaslab& ms = t.ms[d.start >> t.shift];
        // Only what is still unallocated returns (defensive; nothing can
        // have allocated a deferred range).
        RangeSet back;
        back.add(d.start, d.end);
        // The intersection must outlive the loop: ranges() refers into it.
        const RangeSet taken = ms.allocated.intersection(d.start, d.end);
        for (const auto& [s, e] : taken.ranges()) back.remove(s, e);
        for (const auto& [s, e] : back.ranges()) {
            ms.free.add(s, e);
            if (m_collect && m_released.size() < kMaxReleased) m_released.push_back({t.id, s, e});
        }
        m_deferredBytes -= d.end - d.start;
    }
    void releaseHeldLocked() {
        for (const auto& d : m_held) releaseRange(d);
        m_held.clear();
        m_holdOn = false;
    }

    void refuse(std::string why) {
        ++m_refused;
        m_lastRefusal = std::move(why);
    }

    Result<void> ensureArray(TopLevel& t, write::ObjectWriter& mos, bool& dirty);
    Result<void> appendGroups(TopLevel& t, size_t k, const RangeSet& allocs, const RangeSet& frees, uint64_t txg,
                              uint64_t pass, write::ObjectWriter& mos);
    Result<void> writeHeader(const TopLevel& t, const Metaslab& ms, write::ObjectWriter& mos);
    Result<void> loadLogs(write::ObjectWriter& mos, const LogSpacemapSource& src, uint64_t lastTxg,
                          std::vector<RecentFree>& recent, uint64_t& maxTxg);

    mutable std::mutex m_mutex;
    vdev::Vdev* m_root = nullptr;
    std::vector<TopLevel> m_tops;
    std::map<uint32_t, size_t> m_index;   // vdev id -> m_tops index
    size_t m_rotor = 0;
    std::map<uint64_t, std::vector<DeferredRange>> m_deferred;   // freeing txg -> ranges
    uint64_t m_deferredBytes = 0;   // includes m_held
    // Reuse hold of a scan (setReuseHold): ranges whose deferral ended while held.
    bool m_holdOn = false;
    uint64_t m_holdAfter = 0;
    std::vector<DeferredRange> m_held;
    // Automatic trim (setCollectReleased).
    static constexpr size_t kMaxReleased = 1 << 20;
    bool m_collect = false;
    std::vector<ReleasedRange> m_released;
    uint64_t m_syncTxg = 0, m_syncPass = 0;
    uint64_t m_refused = 0;
    std::string m_lastRefusal;
    // Log space maps (S15), as found by load(); emptied by leaveLogScheme().
    struct LoadedLog : LogMap {
        std::string name;           // index entry name as stored
        uint16_t bonusLength = 0;
    };
    std::vector<LoadedLog> m_logMaps;
    uint64_t m_logIndex = 0;        // index ZAP object, 0 = none
    bool m_logPending = false;
    int64_t m_histogramDelta = 0;   // S14 §4.9, see takeHistogramRefcountDelta()
};

Result<std::array<format::Dva, 3>> Manager::allocate(uint64_t psize, int copies, uint64_t txg) {
    if (copies < 1 || copies > 3) return makeError(UZFS_EINVAL, "copies must be 1–3");
    if (psize == 0) return makeError(UZFS_EINVAL, "empty block");
    std::lock_guard<std::mutex> lock(m_mutex);
    auto r = allocateLocked(psize, copies, txg);
    if (!r && r.error().code == UZFS_ENOSPC && !m_held.empty()) {
        // The space a scan holds goes back to the allocator; the scan notices
        // (reuseHoldActive) and starts over.
        releaseHeldLocked();
        r = allocateLocked(psize, copies, txg);
    }
    return r;
}

Result<std::array<format::Dva, 3>> Manager::allocateLocked(uint64_t psize, int copies, uint64_t) {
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

Result<void> Manager::claim(const format::Dva& dva, uint64_t) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto it = m_index.find(dva.vdev);
    if (it == m_index.end()) return makeError(UZFS_EINVAL, "claim on vdev " + std::to_string(dva.vdev) + " without metaslabs");
    TopLevel& t = m_tops[it->second];
    if (dva.gang) return makeError(UZFS_ENOTSUP, "claim of a gang DVA");
    const uint64_t k = dva.offset >> t.shift;
    if (dva.asize == 0 || k >= t.ms.size()) return makeError(UZFS_EINVAL, "claim outside the metaslabs");
    Metaslab& ms = t.ms[k];
    const uint64_t s = dva.offset, e = dva.offset + dva.asize;
    if (e > ms.start + ms.size) return makeError(UZFS_EINVAL, "claim across a metaslab boundary");
    if (!ms.free.contains(s, e)) return makeError(UZFS_EEXIST, "claimed range is not free");
    recordAlloc(ms, s, e);
    return {};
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

Result<void> Manager::ensureArray(TopLevel& t, write::ObjectWriter& mos, bool& dirty) {
    // S13 §5: the metaslab array exists from the first txg the vdev is synced.
    if (t.arrayObject != 0) return {};
    auto obj = mos.createObject(kTypeObjectArray, kArrayBlockSize, 0, 0);
    if (!obj) return obj.error();
    t.arrayObject = *obj;
    std::vector<uint8_t> zeros(t.ms.size() * 8, 0);
    if (auto r = mos.write(t.arrayObject, 0, zeros); !r) return r.error();
    dirty = true;
    return {};
}

Result<void> Manager::writeHeader(const TopLevel& t, const Metaslab& ms, write::ObjectWriter& mos) {
    // S14 §2.2, §4.4: object, length, alloc; reserved words 0.
    const ByteOrder order = mos.order();
    std::vector<uint8_t> header(std::max<size_t>(ms.smBonusLength, smap::kShortHeaderSize), 0);
    codec::store64(header.data(), ms.smObject, order);
    codec::store64(header.data() + 8, ms.smLength, order);
    codec::store64(header.data() + 16, uint64_t(ms.smAlloc), order);
    if (header.size() >= smap::kFullHeaderSize) {
        // S14 §4.6, S03 §10.4.3: recomputed exactly from the free segments
        // of the metaslab as it is now (deferred frees count as free).  The
        // map's unit is 2^ashift.
        std::array<uint64_t, smap::kHistogramBuckets> h{};
        const uint64_t shift = t.vdev->ashift();
        uint64_t pos = ms.start;
        for (const auto& [s, e] : ms.allocated.ranges()) {
            if (s > pos) smap::addHistogramSegment(h, s - pos, shift);
            pos = std::max(pos, e);
        }
        if (ms.start + ms.size > pos) smap::addHistogramSegment(h, ms.start + ms.size - pos, shift);
        for (size_t i = 0; i < h.size(); ++i) codec::store64(header.data() + smap::kHistogramOffset + 8 * i, h[i], order);
    }
    return mos.setBonus(ms.smObject, header);
}

Result<void> Manager::appendGroups(TopLevel& t, size_t k, const RangeSet& allocs, const RangeSet& frees, uint64_t txg,
                                   uint64_t pass, write::ObjectWriter& mos) {
    if (allocs.empty() && frees.empty()) return {};
    Metaslab& ms = t.ms[k];
    const ByteOrder order = mos.order();
    bool dirty = false;
    if (auto r = ensureArray(t, mos, dirty); !r) return r.error();
    // S13 §2.2: the space map is created with its first entries and named in
    // the array in the same txg.  Short header: allowed whether or not
    // spacemap_histogram is enabled (S03 §10.4.3), refcount unchanged.
    if (ms.smObject == 0) {
        auto obj = mos.createObject(kTypeSpaceMap, kSpaceMapBlockSize, kBonusSpaceMapHeader,
                                    uint16_t(smap::kShortHeaderSize), kSpaceMapIndirectShift);
        if (!obj) return obj.error();
        ms.smObject = *obj;
        ms.smBonusLength = uint16_t(smap::kShortHeaderSize);
        ms.smLength = 0;
        ms.smAlloc = 0;
        uint8_t entry[8];
        codec::store64(entry, ms.smObject, order);
        if (auto r = mos.write(t.arrayObject, 8 * k, entry); !r) return r.error();
    }
    // S14 §4.5: the allocation group, then the free group; each a debug
    // entry and one-word entries in offset order.  One-word entries are valid
    // in every metaslab map, also after two-word entries (S03 §10.4.4), and
    // need no padding at block boundaries (S14 §2.5).
    const uint64_t unit = t.vdev->ashift();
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
    group(allocs, false);
    group(frees, true);
    std::vector<uint8_t> bytes(words.size() * 8);
    for (size_t i = 0; i < words.size(); ++i) codec::store64(bytes.data() + 8 * i, words[i], order);
    if (auto r = mos.write(ms.smObject, ms.smLength, bytes); !r) return r.error();
    ms.smLength += bytes.size();
    ms.smAlloc += net;
    // S14 §4.5: header in the same txg.
    return writeHeader(t, ms, mos);
}

Result<bool> Manager::syncTxg(uint64_t txg, write::ObjectWriter& mos) {
    std::lock_guard<std::mutex> lock(m_mutex);
    // S15 §5: no change of a txg ≥ U_m may reach a metaslab's own map while
    // U_m ≠ 0, so the log state must be left first (S03 §10.4.5).
    if (m_logPending)
        return makeError(UZFS_EINVAL, "space maps cannot be synced before leaveLogScheme() (S15 §4.6)");
    if (txg != m_syncTxg) {
        m_syncTxg = txg;
        m_syncPass = 0;
    }
    const uint64_t pass = ++m_syncPass;
    bool dirty = false;

    for (auto& t : m_tops) {
        if (auto r = ensureArray(t, mos, dirty); !r) return r.error();
        for (size_t k = 0; k < t.ms.size(); ++k) {
            Metaslab& ms = t.ms[k];
            if (ms.pendingAlloc.empty() && ms.pendingFree.empty()) continue;
            if (auto r = appendGroups(t, k, ms.pendingAlloc, ms.pendingFree, txg, pass, mos); !r) return r.error();
            ms.pendingAlloc.clear();
            ms.pendingFree.clear();
            dirty = true;
        }
    }
    return dirty;
}

Result<void> Manager::leaveLogScheme(uint64_t txg, write::ObjectWriter& mos, LogSchemeChanges& out, bool deactivate) {
    std::lock_guard<std::mutex> lock(m_mutex);
    out = {};
    if (!m_logPending && !(deactivate && m_logIndex)) return {};
    // S15 §4.6: sync pass 1 of txg F, before any other space map change of F.
    if (m_syncTxg == txg && m_syncPass > 0)
        return makeError(UZFS_EINVAL, "leaveLogScheme() must precede the first sync pass of its txg");

    // Step 1 (S15 §4.2): UA_m as the allocation group, UF_m as the free
    // group, debug entries txg F, pass 1.
    for (auto& t : m_tops)
        for (size_t k = 0; k < t.ms.size(); ++k) {
            Metaslab& ms = t.ms[k];
            if (ms.flushAlloc.empty() && ms.flushFree.empty()) continue;
            if (auto r = appendGroups(t, k, ms.flushAlloc, ms.flushFree, txg, 1, mos); !r) return r.error();
            ms.flushAlloc.clear();
            ms.flushFree.clear();
            ++out.flushedMetaslabs;
        }

    // Step 2: every U_m becomes 0, the records rewritten as 0 (the object and
    // its vdev ZAP entry are kept).
    for (auto& t : m_tops) {
        bool any = false;
        for (auto& ms : t.ms) {
            any |= ms.unflushedTxg != 0;
            ms.unflushedTxg = 0;
        }
        if (!any || t.unflushedObject == 0) continue;
        auto info = mos.info(t.unflushedObject);
        if (!info) return info.error();
        const uint64_t bytes = std::min<uint64_t>(t.ms.size() * 8, info->allocated() ? info->logicalSize() : 0) / 8 * 8;
        if (bytes) {
            std::vector<uint8_t> zeros(bytes, 0);
            if (auto r = mos.write(t.unflushedObject, 0, zeros); !r) return r.error();
        }
        ++out.clearedUnflushedObjects;
    }

    // Step 3: every log space map freed, its index entry removed (S14 §4.9
    // for the spacemap_histogram refcount).
    if (!m_logMaps.empty()) {
        zap::ZapWriter index(mos, m_logIndex);
        for (const auto& l : m_logMaps) {
            if (auto r = index.remove(l.name); !r) return r.error();
            if (auto r = mos.destroyObject(l.object); !r) return r.error();
            if (l.bonusLength >= smap::kFullHeaderSize) {
                --m_histogramDelta;
                ++out.fullHeaderLogMapsFreed;
            }
            ++out.freedLogMaps;
        }
        m_logMaps.clear();
    }

    // Step 4 (optional): the index itself; the caller removes the directory
    // entry and brings the log_spacemap refcount to 0.
    if (deactivate && m_logIndex) {
        if (auto r = mos.destroyObject(m_logIndex); !r) return r.error();
        m_logIndex = 0;
        out.removeLogSpacemapZapEntry = true;
        out.setLogSpacemapRefcountZero = true;
    }
    m_logPending = false;
    out.left = true;
    return {};
}

Result<void> Manager::loadLogs(write::ObjectWriter& mos, const LogSpacemapSource& src, uint64_t lastTxg,
                               std::vector<RecentFree>& recent, uint64_t& maxTxg) {
    // S15 §2.3: unflushed txgs, one object per top-level vdev.
    bool anyUnflushed = false;
    for (auto& t : m_tops) {
        const uint64_t vz = t.id < src.vdevZapTop.size() ? src.vdevZapTop[t.id] : 0;
        if (vz == 0) continue;
        auto obj = zapOptionalUint64(mos, vz, kUnflushedEntry);
        if (!obj) return obj.error();
        if (*obj == 0) continue;   // U_m = 0 for every metaslab of the vdev
        auto info = mos.info(*obj);
        if (!info) return info.error();
        if (info->type != kTypeUint64Metadata)
            return makeError(UZFS_ECORRUPT, "unflushed-txg object has the wrong type");
        t.unflushedObject = *obj;
        // Records beyond the end of the object read as 0.
        const uint64_t have = std::min<uint64_t>(t.ms.size() * 8, info->logicalSize()) / 8 * 8;
        std::vector<uint8_t> raw(t.ms.size() * 8, 0);
        if (have)
            if (auto r = mos.read(*obj, 0, std::span<uint8_t>(raw.data(), size_t(have))); !r) return r.error();
        for (size_t k = 0; k < t.ms.size(); ++k) {
            const uint64_t u = codec::load64(raw.data() + 8 * k, info->order);
            if (lastTxg && u > lastTxg)   // S15 §5: U_m ≤ the latest synced txg
                return makeError(UZFS_ECORRUPT, "unflushed txg of metaslab " + std::to_string(k) + " of vdev " +
                                                    std::to_string(t.id) + " is after the pool's txg");
            t.ms[k].unflushedTxg = u;
            anyUnflushed |= u != 0;
        }
    }

    // S15 §2.1: the index, sorted by txg.
    auto index = zapOptionalUint64(mos, src.objectDirectory, kLogIndexEntry);
    if (!index) return index.error();
    m_logIndex = *index;
    std::set<uint64_t> logTxgs;
    if (m_logIndex) {
        auto info = mos.info(m_logIndex);
        if (!info) return info.error();
        if (info->type != kTypeZapMetadata) return makeError(UZFS_ECORRUPT, "log space map index has the wrong type");
        auto z = zapOn(mos, m_logIndex);
        if (!z) return z.error();
        std::string bad;
        auto r = z->forEach([&](const zap::ZapEntry& e) {
            LoadedLog l;
            if (!parseHex(e.name, l.txg) || e.intSize != 8 || e.values.size() != 1 || e.values[0] == 0) {
                bad = "log space map index entry '" + e.name + "' is malformed";
                return false;
            }
            if (!logTxgs.insert(l.txg).second) {
                bad = "two log space maps for txg " + std::to_string(l.txg);
                return false;
            }
            l.object = e.values[0];
            l.name = e.name;
            m_logMaps.push_back(std::move(l));
            return true;
        });
        if (!r) return r.error();
        if (!bad.empty()) return makeError(UZFS_ECORRUPT, bad);
        std::sort(m_logMaps.begin(), m_logMaps.end(), [](const LoadedLog& a, const LoadedLog& b) { return a.txg < b.txg; });
    }
    // S15 §5: for every U_m ≠ 0 the index has the log of txg U_m.
    for (const auto& t : m_tops)
        for (size_t k = 0; k < t.ms.size(); ++k)
            if (t.ms[k].unflushedTxg && !logTxgs.count(t.ms[k].unflushedTxg))
                return makeError(UZFS_ECORRUPT, "metaslab " + std::to_string(k) + " of vdev " + std::to_string(t.id) +
                                                    " has unflushed txg " + std::to_string(t.ms[k].unflushedTxg) +
                                                    " but the log index has no log space map for it");

    // S15 §4.3: replay in ascending txg and word order.  S_m of every
    // metaslab an applicable entry touches is kept to derive UA_m and UF_m.
    std::map<std::pair<size_t, size_t>, RangeSet> own;
    std::set<uint64_t> seenObjects;
    for (auto& l : m_logMaps) {
        if (!seenObjects.insert(l.object).second)
            return makeError(UZFS_ECORRUPT, "log space map object named twice in the index");
        auto info = mos.info(l.object);
        if (!info) return info.error();
        if (info->type != kTypeSpaceMap) return makeError(UZFS_ECORRUPT, "log space map object has the wrong type");
        auto bonus = mos.bonus(l.object);
        if (!bonus) return bonus.error();
        if (bonus->size() < smap::kShortHeaderSize) return makeError(UZFS_ECORRUPT, "log space map header too short");
        l.bonusLength = uint16_t(bonus->size());
        const uint64_t length = codec::load64(bonus->data() + 8, info->order);
        const int64_t alloc = int64_t(codec::load64(bonus->data() + 16, info->order));
        if (length % 8) return makeError(UZFS_ECORRUPT, "log space map length not a multiple of 8");
        std::vector<uint8_t> data(length);
        if (length)
            if (auto r = mos.read(l.object, 0, data); !r) return r.error();
        auto entries = smap::decode(data, info->order, info->dataBlockSize);
        if (!entries) return entries.error();
        maxTxg = std::max(maxTxg, l.txg);
        int64_t net = 0;
        for (const auto& e : *entries) {
            // S15 §2.2: two-word entries only, shift 9, base 0.
            if (!e.twoWord) return makeError(UZFS_ECORRUPT, "log space map holds a one-word entry");
            if (e.offset > (UINT64_MAX >> kLogShift) || e.run > (UINT64_MAX >> kLogShift) ||
                (e.offset << kLogShift) > UINT64_MAX - (e.run << kLogShift))
                return makeError(UZFS_ECORRUPT, "log space map entry out of range");
            const uint64_t s = e.offset << kLogShift, len = e.run << kLogShift;
            net += (e.isFree ? -1 : 1) * int64_t(len);
            const auto& kids = m_root->children();
            if (e.vdev >= kids.size())   // S15 Q3: treated as corruption
                return makeError(UZFS_ECORRUPT, "log space map entry names top-level vdev " + std::to_string(e.vdev) +
                                                    ", which does not exist");
            if (kids[e.vdev]->kind() == vdev::VdevKind::Hole) continue;   // S15 §4.3: ignored
            auto it = m_index.find(e.vdev);
            if (it == m_index.end())
                return makeError(UZFS_ENOTSUP, "log space map entry for top-level vdev " + std::to_string(e.vdev) +
                                                   " (" + kids[e.vdev]->typeName() + "), which has no metaslabs here");
            TopLevel& t = m_tops[it->second];
            const uint64_t k = s >> t.shift;
            // S14 §4.2: the range lies inside one metaslab of the vdev.
            if (k >= t.ms.size() || len > t.ms[k].size || s - t.ms[k].start > t.ms[k].size - len)
                return makeError(UZFS_ECORRUPT, "log space map entry outside a metaslab of vdev " + std::to_string(e.vdev));
            Metaslab& ms = t.ms[k];
            if (l.txg < ms.unflushedTxg) continue;   // already in the metaslab's own map
            const auto key = std::make_pair(it->second, size_t(k));
            if (!own.count(key)) own.emplace(key, ms.allocated);
            if (e.isFree) {
                ms.allocated.remove(s, s + len);
                recent.push_back({it->second, s, s + len, l.txg});
            } else {
                ms.allocated.add(s, s + len);
            }
        }
        if (net != alloc) return makeError(UZFS_ECORRUPT, "log space map alloc field does not match its entries");
    }
    for (auto& [key, S] : own) {
        Metaslab& ms = m_tops[key.first].ms[key.second];
        ms.flushAlloc = ms.allocated.minus(S);   // UA_m
        ms.flushFree = S.minus(ms.allocated);    // UF_m
        ms.free.clear();
        ms.free.add(ms.start, ms.start + ms.size);
        for (const auto& [a, b] : ms.allocated.ranges()) ms.free.remove(a, b);
    }
    m_logPending = anyUnflushed || !m_logMaps.empty();
    return {};
}

Result<void> Manager::loadMaps(write::ObjectWriter& mos, const std::vector<uint64_t>& arrays, uint64_t lastTxg,
                               const LogSpacemapSource* logs) {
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
            // S14 §2.2: a short (24) or a full (320, with histogram) header.
            if (bonus->size() < smap::kShortHeaderSize) return makeError(UZFS_ECORRUPT, "space map header too short");
            ms.smBonusLength = uint16_t(bonus->size());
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

    if (logs)
        if (auto r = loadLogs(mos, *logs, lastTxg, recent, maxTxg); !r) return r.error();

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
    if (auto r = (*m)->loadMaps(mos, metaslabArrays, lastSyncedTxg, nullptr); !r) return r.error();
    return std::unique_ptr<SpaceManager>(std::move(m.value()));
}

Result<std::unique_ptr<SpaceManager>> SpaceManager::load(vdev::Vdev& root, write::ObjectWriter& mos,
                                                         const std::vector<uint64_t>& metaslabArrays,
                                                         const std::vector<uint64_t>& metaslabShift,
                                                         uint64_t lastSyncedTxg, const LogSpacemapSource& logs) {
    auto m = Manager::fromRoot(root, &metaslabShift);
    if (!m) return m.error();
    if (auto r = (*m)->loadMaps(mos, metaslabArrays, lastSyncedTxg, &logs); !r) return r.error();
    return std::unique_ptr<SpaceManager>(std::move(m.value()));
}

} // namespace userzfs::space
