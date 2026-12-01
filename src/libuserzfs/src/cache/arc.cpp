// arc.cpp — the ARC: lists, adaptation, eviction, statistics, domains.
//
// Adaptation (doc/design/cache.md):
//   - a hit in the MRU ghost list of a buffer of b bytes moves p up by
//     b · max(1, |B2| / |B1|); an MFU ghost hit moves it down by
//     b · max(1, |B1| / |B2|) (|B1|, |B2|: ghost bytes);
//   - the metadata share m of c moves by the same delta (as a fraction of
//     c): up on a metadata ghost hit, down by delta · 100 / balance on a
//     data ghost hit (zfs_arc_meta_balance);
//   - eviction takes the kind over its share (metadata over m·c, else
//     data), then within it the MRU list when it is over its share of p,
//     else the MFU list; evicted buffers become ghosts;
//   - ghost lists are trimmed to |T1| + |B1| ≤ c and the whole to 2c;
//   - c starts at c_max, shrinks under memory pressure (free memory below
//     zfs_arc_sys_free) by at least c >> zfs_arc_shrink_shift, never below
//     c_min, and grows back by the inserted bytes once zfs_arc_grow_retry
//     seconds have passed.
#include "arc.h"

#include "l2arc.h"
#include "prefetch.h"
#include "tunables.h"

#include "../codec/compress.h"
#include "../format/objtype.h"
#include "../pool/pool_reader.h"

#include <algorithm>
#include <chrono>
#include <unordered_map>

namespace userzfs::cache {

namespace {

constexpr int kMru = 0, kMfu = 1, kMruGhost = 2, kMfuGhost = 3;
constexpr int kData = 0, kMeta = 1;
constexpr uint64_t kFrac = uint64_t(1) << 20;   // fixed-point unit of the metadata share
constexpr uint8_t kCompressOff = uint8_t(codec::CompressAlgo::Off);

uint64_t mix(uint64_t x) {
    x += 0x9e3779b97f4a7c15ull;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ull;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebull;
    return x ^ (x >> 31);
}

uint64_t mulDiv(uint64_t a, uint64_t b, uint64_t c) {
    if (c == 0) return 0;
    return uint64_t((unsigned __int128)a * b / c);
}

Result<Bytes> inflate(const Bytes& stored, uint8_t compression, uint64_t lsize) {
    if (compression == kCompressOff) return stored;
    auto out = std::make_shared<std::vector<uint8_t>>(size_t(lsize));
    auto r = codec::decompress(compression, *stored, *out);
    if (!r) return r.error();
    return Bytes(std::move(out));
}

} // namespace

size_t KeyHash::operator()(const Key& k) const { return size_t(mix(k.offset ^ mix(k.vdev ^ (k.domain << 40)))); }

bool cacheable(const format::BlockPointer& bp) {
    if (bp.embedded || bp.isHole() || bp.crypt == format::CryptVariant::Encrypted) return false;
    if (bp.dva[0].asize == 0) return false;
    const auto ck = codec::ChecksumAlgo(bp.checksum);
    return ck != codec::ChecksumAlgo::Off && ck != codec::ChecksumAlgo::NoParity;
}

bool isMetadata(const format::BlockPointer& bp) { return bp.level > 0 || format::objectTypeInfo(bp.type).metadata; }

Key keyOf(uint64_t domain, const format::BlockPointer& bp) {
    return Key{domain, bp.dva[0].vdev, bp.dva[0].offset};
}

Identity identityOf(const format::BlockPointer& bp) {
    Identity id;
    id.birth = bp.logicalBirth ^ (bp.effectivePhysicalBirth() << 1);
    id.cksum = bp.cksum;
    id.lsize = bp.lsize;
    id.psize = bp.psize;
    id.compression = bp.compression;
    id.order = bp.contentOrder;
    return id;
}

// --- structures -------------------------------------------------------------

struct Arc::Header {
    Key key;
    Identity id;
    uint64_t w0 = 0, w1 = 0, physBirth = 0;   // for cache devices (S27 §3.7)
    Bytes data;                   // null for ghosts
    uint64_t bytes = 0;           // stored bytes, or remembered bytes for ghosts
    uint64_t accessMs = 0;
    Header* prev = nullptr;
    Header* next = nullptr;
    uint8_t state = 0, kind = 0;
    uint8_t storedCompression = kCompressOff;
    bool prefetch = false;        // read ahead, no demand access yet
    bool l2ok = true;             // secondarycache allows a cache device
};

// Bytes charged per header (the header, its hash node, the buffer's
// control block): the overhead that ghosts cost too.
constexpr uint64_t kHdr = sizeof(void*) * 6 + 160;

struct Arc::Shard {
    mutable std::mutex mu;
    std::unordered_map<Key, Header*, KeyHash> map;
    List lists[kStates][2];
};

struct Arc::Counters {
    std::atomic<uint64_t> hits{0}, misses{0};
    std::atomic<uint64_t> demandDataHits{0}, demandDataMisses{0}, demandMetaHits{0}, demandMetaMisses{0};
    std::atomic<uint64_t> prefetchDataHits{0}, prefetchDataMisses{0}, prefetchMetaHits{0}, prefetchMetaMisses{0};
    std::atomic<uint64_t> mruHits{0}, mfuHits{0}, mruGhostHits{0}, mfuGhostHits{0};
    std::atomic<uint64_t> demandHitPredictivePrefetch{0};
    std::atomic<uint64_t> deleted{0}, evictions{0}, evictSkip{0}, evictedBytes{0};
    std::atomic<uint64_t> evictL2Eligible{0}, evictL2Ineligible{0};
    std::atomic<uint64_t> staleDrops{0}, invalidations{0}, inserts{0}, writePopulates{0};
    std::atomic<uint64_t> hashElements{0}, hashElementsMax{0};
    std::atomic<uint64_t> memoryThrottle{0}, cGrows{0};
    std::atomic<uint64_t> l2Hits{0}, l2Misses{0}, l2Feeds{0}, l2WritesSent{0}, l2WriteBytes{0}, l2ReadBytes{0};
    std::atomic<uint64_t> l2CksumBad{0}, l2IoError{0}, l2Dropped{0};
    std::atomic<uint64_t> decompressErrors{0};
};

// --- Arc --------------------------------------------------------------------

Arc& Arc::global() {
    static Arc* a = new Arc();   // never destroyed: domains may outlive static destruction order
    return *a;
}

Arc::Arc() : m_shards(new Shard[kShards]), m_n(new Counters) {
    for (auto& s : m_bytes)
        for (auto& k : s) k.store(0);
    m_meta.store(kFrac / 4);
    reconfigure();
}

Arc::Shard& Arc::shardOf(const Key& k) const { return m_shards[KeyHash{}(k) % kShards]; }

uint64_t Arc::nowMs() const {
    return uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now().time_since_epoch())
                        .count());
}

void Arc::account(int state, int kind, int64_t bytes) { m_bytes[state][kind].fetch_add(bytes, std::memory_order_relaxed); }

uint64_t Arc::residentKind(int kind) const {
    const int64_t v = m_bytes[kMru][kind].load(std::memory_order_relaxed) + m_bytes[kMfu][kind].load(std::memory_order_relaxed);
    return v > 0 ? uint64_t(v) : 0;
}
uint64_t Arc::resident() const { return residentKind(kData) + residentKind(kMeta); }
uint64_t Arc::size() const {
    const int64_t h = m_hdrBytes.load(std::memory_order_relaxed);
    return resident() + (h > 0 ? uint64_t(h) : 0);
}

void Arc::link(Shard& s, Header* h, int state) {
    List& l = s.lists[state][h->kind];
    h->state = uint8_t(state);
    h->prev = nullptr;
    h->next = l.head;
    if (l.head) l.head->prev = h;
    l.head = h;
    if (!l.tail) l.tail = h;
    account(state, h->kind, int64_t(h->bytes));
}

void Arc::unlink(Shard& s, Header* h) {
    List& l = s.lists[h->state][h->kind];
    if (h->prev) h->prev->next = h->next;
    else l.head = h->next;
    if (h->next) h->next->prev = h->prev;
    else l.tail = h->prev;
    h->prev = h->next = nullptr;
    account(h->state, h->kind, -int64_t(h->bytes));
}

void Arc::removeHeader(Shard& s, Header* h) {
    unlink(s, h);
    s.map.erase(h->key);
    m_hdrBytes.fetch_sub(int64_t(kHdr), std::memory_order_relaxed);
    m_n->hashElements.fetch_sub(1, std::memory_order_relaxed);
    delete h;
}

void Arc::ghostHit(int state, int kind, uint64_t bytes) {
    static std::mutex adapt;
    std::lock_guard<std::mutex> lock(adapt);
    const uint64_t c = std::max<uint64_t>(m_c.load(), 1);
    const int64_t b1v = m_bytes[kMruGhost][0].load() + m_bytes[kMruGhost][1].load();
    const int64_t b2v = m_bytes[kMfuGhost][0].load() + m_bytes[kMfuGhost][1].load();
    const uint64_t b1 = b1v > 0 ? uint64_t(b1v) : 0, b2 = b2v > 0 ? uint64_t(b2v) : 0;
    uint64_t p = m_p.load();
    uint64_t delta;
    if (state == kMruGhost) {
        delta = bytes * std::max<uint64_t>(1, b1 ? b2 / b1 : 1);
        p = std::min(c, p + delta);
    } else {
        delta = bytes * std::max<uint64_t>(1, b2 ? b1 / b2 : 1);
        p = p > delta ? p - delta : 0;
    }
    m_p.store(p);
    // Metadata share: same delta as a fraction of c; data hits damped by the balance.
    const uint64_t d = std::min<uint64_t>(mulDiv(delta, kFrac, c), kFrac / 8);
    uint64_t m = m_meta.load();
    if (kind == kMeta) {
        m = std::min<uint64_t>(kFrac - kFrac / 64, m + d);
    } else {
        const uint64_t damp = mulDiv(d, 100, std::max<uint64_t>(1, tunable(Tunable::ArcMetaBalance)));
        m = m > damp + kFrac / 64 ? m - damp : kFrac / 64;
    }
    m_meta.store(m);
}

Bytes Arc::lookup(Domain& d, const format::BlockPointer& bp, bool prefetch) {
    const Key k = keyOf(d.id(), bp);
    const Identity id = identityOf(bp);
    const int kind = isMetadata(bp) ? kMeta : kData;
    Shard& s = shardOf(k);
    Bytes data;
    uint8_t comp = kCompressOff;
    int ghost = -1;
    uint64_t ghostBytes = 0;
    {
        std::lock_guard<std::mutex> lock(s.mu);
        auto it = s.map.find(k);
        if (it != s.map.end()) {
            Header* h = it->second;
            if (!h->id.sameBlock(id)) {
                removeHeader(s, h);   // another block now lives at this DVA
                m_n->staleDrops.fetch_add(1, std::memory_order_relaxed);
            } else if (h->data) {
                data = h->data;
                comp = h->storedCompression;
                (h->state == kMru ? m_n->mruHits : m_n->mfuHits).fetch_add(1, std::memory_order_relaxed);
                if (!prefetch) {
                    const uint64_t now = nowMs();
                    int to = h->state;
                    if (h->prefetch) {
                        h->prefetch = false;   // first demand use of a prefetched buffer: stays MRU
                        m_n->demandHitPredictivePrefetch.fetch_add(1, std::memory_order_relaxed);
                    } else if (h->state == kMru && now - h->accessMs >= m_promoteMs.load(std::memory_order_relaxed)) {
                        to = kMfu;
                    }
                    unlink(s, h);
                    link(s, h, to);
                    h->accessMs = now;
                }
            } else {
                ghost = h->state;
                ghostBytes = h->bytes;
                (ghost == kMruGhost ? m_n->mruGhostHits : m_n->mfuGhostHits).fetch_add(1, std::memory_order_relaxed);
            }
        }
    }
    auto& c = *m_n;
    if (data) {
        c.hits.fetch_add(1, std::memory_order_relaxed);
        if (prefetch) (kind == kMeta ? c.prefetchMetaHits : c.prefetchDataHits).fetch_add(1, std::memory_order_relaxed);
        else (kind == kMeta ? c.demandMetaHits : c.demandDataHits).fetch_add(1, std::memory_order_relaxed);
    } else {
        c.misses.fetch_add(1, std::memory_order_relaxed);
        if (prefetch) (kind == kMeta ? c.prefetchMetaMisses : c.prefetchDataMisses).fetch_add(1, std::memory_order_relaxed);
        else (kind == kMeta ? c.demandMetaMisses : c.demandDataMisses).fetch_add(1, std::memory_order_relaxed);
    }
    if (ghost >= 0 && !prefetch) ghostHit(ghost, kind, ghostBytes);
    if (!data) return nullptr;
    if (comp == kCompressOff) return data;
    auto out = inflate(data, comp, id.lsize);
    if (!out) {
        c.decompressErrors.fetch_add(1, std::memory_order_relaxed);
        invalidate(d, bp.dva[0]);
        return nullptr;
    }
    return *out;
}

bool Arc::contains(const Domain& d, const format::BlockPointer& bp) const {
    const Key k = keyOf(d.id(), bp);
    Shard& s = shardOf(k);
    std::lock_guard<std::mutex> lock(s.mu);
    auto it = s.map.find(k);
    return it != s.map.end() && it->second->data && it->second->id.sameBlock(identityOf(bp));
}

void Arc::insert(Domain& d, const format::BlockPointer& bp, const Bytes& logical, const std::vector<uint8_t>* physical,
                 bool prefetch, const CacheHints& hints) {
    const bool meta = isMetadata(bp);
    if (!logical || !cacheable(bp) || !allows(hints.primary, meta)) return;
    Bytes stored = logical;
    uint8_t comp = kCompressOff;
    // Compressed blocks stay in their stored form with the compressed ARC,
    // and while the pool has cache devices (which take physical bytes).
    if ((tunable(Tunable::CompressedArcEnabled) || d.hasCacheDevices()) && bp.compression != kCompressOff && physical &&
        physical->size() == bp.psize && bp.psize < bp.lsize) {
        stored = std::make_shared<const std::vector<uint8_t>>(*physical);
        comp = bp.compression;
    }
    const uint64_t bytes = stored->size();
    if (bytes + kHdr > m_c.load(std::memory_order_relaxed)) return;   // can never fit
    makeRoom(bytes + kHdr);

    const Key k = keyOf(d.id(), bp);
    const Identity id = identityOf(bp);
    const int kind = meta ? kMeta : kData;
    Shard& s = shardOf(k);
    const uint64_t now = nowMs();
    std::lock_guard<std::mutex> lock(s.mu);
    auto it = s.map.find(k);
    Header* h;
    int state = kMru;
    if (it != s.map.end()) {
        h = it->second;
        const bool same = h->id.sameBlock(id);
        if (h->data && same) return;   // another reader inserted it first
        if (!h->data && same && !prefetch) state = kMfu;   // referenced again after eviction
        unlink(s, h);
        if (!same) m_n->staleDrops.fetch_add(1, std::memory_order_relaxed);
    } else {
        h = new Header();
        h->key = k;
        s.map.emplace(k, h);
        m_hdrBytes.fetch_add(int64_t(kHdr), std::memory_order_relaxed);
        const uint64_t n = m_n->hashElements.fetch_add(1, std::memory_order_relaxed) + 1;
        uint64_t mx = m_n->hashElementsMax.load(std::memory_order_relaxed);
        while (n > mx && !m_n->hashElementsMax.compare_exchange_weak(mx, n)) {}
    }
    h->id = id;
    h->w0 = bp.words[0];
    h->w1 = bp.words[1];
    h->physBirth = bp.effectivePhysicalBirth();
    h->data = std::move(stored);
    h->bytes = bytes;
    h->kind = uint8_t(kind);
    h->storedCompression = comp;
    h->prefetch = prefetch;
    h->l2ok = allows(hints.secondary, meta);
    h->accessMs = now;
    link(s, h, state);
    m_n->inserts.fetch_add(1, std::memory_order_relaxed);
}

void Arc::written(Domain& d, const format::BlockPointer& bp, std::span<const uint8_t> logical,
                  std::span<const uint8_t> physical, Policy primary) {
    if (!cacheable(bp) || !allows(primary, isMetadata(bp)) || logical.size() != bp.lsize) return;
    if (logical.size() + kHdr > m_c.load(std::memory_order_relaxed)) return;
    auto copy = std::make_shared<const std::vector<uint8_t>>(logical.begin(), logical.end());
    CacheHints h;
    h.primary = primary;
    std::vector<uint8_t> phys;
    if (bp.compression != kCompressOff && physical.size() >= bp.psize &&
        (tunable(Tunable::CompressedArcEnabled) || d.hasCacheDevices()))
        phys.assign(physical.begin(), physical.begin() + std::ptrdiff_t(bp.psize));
    insert(d, bp, copy, phys.empty() ? nullptr : &phys, false, h);
    m_n->writePopulates.fetch_add(1, std::memory_order_relaxed);
}

void Arc::invalidate(const Domain& d, const format::Dva& dva) {
    const Key k{d.id(), dva.vdev, dva.offset};
    Shard& s = shardOf(k);
    std::lock_guard<std::mutex> lock(s.mu);
    auto it = s.map.find(k);
    if (it == s.map.end()) return;
    removeHeader(s, it->second);
    m_n->invalidations.fetch_add(1, std::memory_order_relaxed);
}

void Arc::evictDomain(uint64_t domain) {
    for (int i = 0; i < kShards; ++i) {
        Shard& s = m_shards[i];
        std::lock_guard<std::mutex> lock(s.mu);
        for (auto it = s.map.begin(); it != s.map.end();) {
            Header* h = it->second;
            ++it;
            if (h->key.domain == domain) removeHeader(s, h);
        }
    }
}

void Arc::flush() {
    for (int i = 0; i < kShards; ++i) {
        Shard& s = m_shards[i];
        std::lock_guard<std::mutex> lock(s.mu);
        while (!s.map.empty()) removeHeader(s, s.map.begin()->second);
    }
}

void flushAll() { Arc::global().flush(); }

void Arc::reconfigure() {
    const uint64_t oldMax = m_cMax.load();
    const uint64_t mx = effectiveArcMax(), mn = effectiveArcMin();
    m_cMax.store(mx);
    m_cMin.store(mn);
    uint64_t c = m_c.load();
    if (c == 0 || c == oldMax) c = mx;   // a target at the old maximum follows it
    c = std::clamp(c, mn, mx);
    m_c.store(c);
    uint64_t p = m_p.load();
    if (p == 0 || p > c) p = c / 2;
    m_p.store(p);
    if (size() > c) evictTo(c, false);
}

void Arc::makeRoom(uint64_t bytes) {
    const uint64_t c = m_c.load(std::memory_order_relaxed);
    if (size() + bytes <= c) return;
    // Grow the target instead of evicting while there is no memory pressure.
    const uint64_t mx = m_cMax.load(std::memory_order_relaxed);
    if (c < mx) {
        const uint64_t now = nowMs();
        if (now - m_lastShrinkMs.load() >= tunable(Tunable::ArcGrowRetry) * 1000 &&
            availableMemory() > effectiveSysFree() + bytes) {
            uint64_t cur = c;
            const uint64_t want = std::min(mx, cur + bytes);
            if (m_c.compare_exchange_strong(cur, want)) m_n->cGrows.fetch_add(1, std::memory_order_relaxed);
            if (size() + bytes <= m_c.load()) return;
        }
    }
    const uint64_t target = m_c.load();
    evictTo(target > bytes ? target - bytes : 0, false);
}

uint64_t Arc::evictList(int state, int kind, uint64_t want, bool force, std::vector<L2Candidate>& l2) {
    uint64_t freed = 0;
    const unsigned batch = unsigned(std::max<uint64_t>(1, tunable(Tunable::ArcEvictBatchLimit)));
    const uint64_t minPf = tunable(Tunable::ArcMinPrefetchMs);
    const bool noPrefetch = tunable(Tunable::L2NoPrefetch) != 0, mfuOnly = tunable(Tunable::L2MfuOnly) != 0;
    const uint64_t now = nowMs();
    const bool anyL2 = m_l2Devices.load(std::memory_order_relaxed) > 0;
    for (int i = 0; i < kShards && freed < want; ++i) {
        Shard& s = m_shards[m_cursor.fetch_add(1, std::memory_order_relaxed) % kShards];
        std::lock_guard<std::mutex> lock(s.mu);
        Header* h = s.lists[state][kind].tail;
        unsigned n = 0;
        while (h && n < batch && freed < want) {
            Header* prev = h->prev;
            if (!force && h->prefetch && now - h->accessMs < minPf) {
                m_n->evictSkip.fetch_add(1, std::memory_order_relaxed);
                h = prev;
                continue;
            }
            // Cache devices take the physical bytes (S27 §3.8): a compressed
            // block kept decompressed cannot go.
            const bool physicalForm = h->storedCompression == h->id.compression && h->data &&
                                      h->data->size() == h->id.psize;
            const bool eligible =
                physicalForm && h->l2ok && !(noPrefetch && h->prefetch) && !(mfuOnly && state != kMfu);
            if (anyL2 && eligible) {
                L2Candidate cand;
                cand.domain = h->key.domain;
                cand.w0 = h->w0;
                cand.w1 = h->w1;
                cand.birth = h->physBirth;
                cand.lsize = h->id.lsize;
                cand.psize = h->id.psize;
                cand.compression = h->id.compression;
                cand.metadata = kind == kMeta;
                cand.prefetch = h->prefetch;
                cand.mfu = state == kMfu;
                cand.stored = h->data;
                l2.push_back(std::move(cand));
                m_n->evictL2Eligible.fetch_add(h->bytes, std::memory_order_relaxed);
            } else {
                m_n->evictL2Ineligible.fetch_add(h->bytes, std::memory_order_relaxed);
            }
            freed += h->bytes;
            m_n->evictedBytes.fetch_add(h->bytes, std::memory_order_relaxed);
            m_n->evictions.fetch_add(1, std::memory_order_relaxed);
            unlink(s, h);
            h->data.reset();
            h->prefetch = false;
            link(s, h, state + 2);   // its ghost list, remembering the size
            ++n;
            h = prev;
        }
    }
    return freed;
}

uint64_t Arc::dropGhosts(int state, int kind, uint64_t want) {
    uint64_t dropped = 0;
    const unsigned batch = unsigned(std::max<uint64_t>(1, tunable(Tunable::ArcEvictBatchLimit)));
    for (int i = 0; i < kShards && dropped < want; ++i) {
        Shard& s = m_shards[m_cursor.fetch_add(1, std::memory_order_relaxed) % kShards];
        std::lock_guard<std::mutex> lock(s.mu);
        unsigned n = 0;
        while (s.lists[state][kind].tail && n < batch && dropped < want) {
            Header* h = s.lists[state][kind].tail;
            dropped += h->bytes;
            removeHeader(s, h);
            m_n->deleted.fetch_add(1, std::memory_order_relaxed);
            ++n;
        }
    }
    return dropped;
}

void Arc::trimGhosts() {
    auto bytesOf = [&](int st, int k) {
        const int64_t v = m_bytes[st][k].load(std::memory_order_relaxed);
        return v > 0 ? uint64_t(v) : 0;
    };
    const uint64_t c = m_c.load();
    for (int guard = 0; guard < 1000; ++guard) {
        const uint64_t t1 = bytesOf(kMru, 0) + bytesOf(kMru, 1);
        const uint64_t b1 = bytesOf(kMruGhost, 0) + bytesOf(kMruGhost, 1);
        const uint64_t t2 = bytesOf(kMfu, 0) + bytesOf(kMfu, 1);
        const uint64_t b2 = bytesOf(kMfuGhost, 0) + bytesOf(kMfuGhost, 1);
        if (t1 + b1 > c && b1 > 0) {
            const int k = bytesOf(kMruGhost, kMeta) > bytesOf(kMruGhost, kData) ? kMeta : kData;
            if (dropGhosts(kMruGhost, k, t1 + b1 - c) == 0) break;
            continue;
        }
        if (t1 + t2 + b1 + b2 > 2 * c && (b1 + b2) > 0) {
            const int st = b2 > 0 ? kMfuGhost : kMruGhost;
            const int k = bytesOf(st, kMeta) > bytesOf(st, kData) ? kMeta : kData;
            if (dropGhosts(st, k, t1 + t2 + b1 + b2 - 2 * c) == 0) break;
            continue;
        }
        break;
    }
}

void Arc::evictTo(uint64_t target, bool) {
    std::vector<L2Candidate> l2;
    {
        std::lock_guard<std::mutex> el(m_evictMutex);
        for (int guard = 0; guard < 100000 && size() > target; ++guard) {
            const uint64_t need = size() - target;
            const uint64_t metaRes = residentKind(kMeta), dataRes = residentKind(kData);
            if (metaRes + dataRes == 0) {
                // Only header overhead left: drop ghosts, oldest first.
                uint64_t d = 0;
                for (int st : {kMruGhost, kMfuGhost})
                    for (int k : {kData, kMeta})
                        if (d == 0) d = dropGhosts(st, k, need);
                if (d == 0) break;
                continue;
            }
            const uint64_t c = std::max<uint64_t>(m_c.load(), 1);
            const uint64_t metaTarget = mulDiv(c, m_meta.load(), kFrac);
            int kind = metaRes > metaTarget ? kMeta : kData;
            if (residentKind(kind) == 0) kind ^= 1;
            const int64_t mruV = m_bytes[kMru][kind].load(), mfuV = m_bytes[kMfu][kind].load();
            const uint64_t mru = mruV > 0 ? uint64_t(mruV) : 0, mfu = mfuV > 0 ? uint64_t(mfuV) : 0;
            const uint64_t pk = mulDiv(mru + mfu, std::min(m_p.load(), c), c);
            int state = mru > pk ? kMru : kMfu;
            if ((state == kMru ? mru : mfu) == 0) state = state == kMru ? kMfu : kMru;
            uint64_t freed = evictList(state, kind, need, false, l2);
            if (freed == 0) freed = evictList(state, kind, need, true, l2);
            if (freed == 0)   // the chosen list had nothing it could give: any list
                for (int st : {kMru, kMfu})
                    for (int k : {kData, kMeta})
                        if (freed == 0) freed = evictList(st, k, need, true, l2);
            trimGhosts();
            if (freed == 0) break;
        }
        trimGhosts();
    }
    if (!l2.empty()) offerL2(l2);
}

void Arc::reap() {
    const uint64_t avail = availableMemory(), sysFree = effectiveSysFree();
    if (avail < sysFree) {
        const uint64_t c = m_c.load();
        const uint64_t shrink = std::max<uint64_t>(c >> tunable(Tunable::ArcShrinkShift), sysFree - avail);
        const uint64_t mn = m_cMin.load();
        const uint64_t nc = c > shrink + mn ? c - shrink : mn;
        if (nc < c) {
            m_c.store(nc);
            if (m_p.load() > nc) m_p.store(nc / 2);
            m_lastShrinkMs.store(nowMs());
            m_n->memoryThrottle.fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (size() > m_c.load()) evictTo(m_c.load(), true);
}

std::vector<std::pair<std::string, uint64_t>> Arc::stats() const {
    auto b = [&](int st, int k) {
        const int64_t v = m_bytes[st][k].load(std::memory_order_relaxed);
        return v > 0 ? uint64_t(v) : 0;
    };
    const Counters& n = *m_n;
    auto L = [](const std::atomic<uint64_t>& a) { return a.load(std::memory_order_relaxed); };
    std::vector<std::pair<std::string, uint64_t>> v = {
        {"hits", L(n.hits)},
        {"misses", L(n.misses)},
        {"demand_data_hits", L(n.demandDataHits)},
        {"demand_data_misses", L(n.demandDataMisses)},
        {"demand_metadata_hits", L(n.demandMetaHits)},
        {"demand_metadata_misses", L(n.demandMetaMisses)},
        {"prefetch_data_hits", L(n.prefetchDataHits)},
        {"prefetch_data_misses", L(n.prefetchDataMisses)},
        {"prefetch_metadata_hits", L(n.prefetchMetaHits)},
        {"prefetch_metadata_misses", L(n.prefetchMetaMisses)},
        {"mru_hits", L(n.mruHits)},
        {"mru_ghost_hits", L(n.mruGhostHits)},
        {"mfu_hits", L(n.mfuHits)},
        {"mfu_ghost_hits", L(n.mfuGhostHits)},
        {"demand_hit_predictive_prefetch", L(n.demandHitPredictivePrefetch)},
        {"deleted", L(n.deleted)},
        {"evictions", L(n.evictions)},
        {"evicted_bytes", L(n.evictedBytes)},
        {"evict_skip", L(n.evictSkip)},
        {"evict_l2_eligible", L(n.evictL2Eligible)},
        {"evict_l2_ineligible", L(n.evictL2Ineligible)},
        {"stale_drops", L(n.staleDrops)},
        {"invalidations", L(n.invalidations)},
        {"inserts", L(n.inserts)},
        {"write_populates", L(n.writePopulates)},
        {"decompress_errors", L(n.decompressErrors)},
        {"hash_elements", L(n.hashElements)},
        {"hash_elements_max", L(n.hashElementsMax)},
        {"p", m_p.load()},
        {"c", m_c.load()},
        {"c_min", m_cMin.load()},
        {"c_max", m_cMax.load()},
        {"size", size()},
        {"hdr_size", uint64_t(std::max<int64_t>(0, m_hdrBytes.load()))},
        {"data_size", residentKind(kData)},
        {"metadata_size", residentKind(kMeta)},
        {"meta", m_meta.load() * 1000 / kFrac},   // metadata share of c, per mille
        {"mru_size", b(kMru, 0) + b(kMru, 1)},
        {"mru_data", b(kMru, kData)},
        {"mru_metadata", b(kMru, kMeta)},
        {"mru_ghost_size", b(kMruGhost, 0) + b(kMruGhost, 1)},
        {"mru_ghost_data", b(kMruGhost, kData)},
        {"mru_ghost_metadata", b(kMruGhost, kMeta)},
        {"mfu_size", b(kMfu, 0) + b(kMfu, 1)},
        {"mfu_data", b(kMfu, kData)},
        {"mfu_metadata", b(kMfu, kMeta)},
        {"mfu_ghost_size", b(kMfuGhost, 0) + b(kMfuGhost, 1)},
        {"mfu_ghost_data", b(kMfuGhost, kData)},
        {"mfu_ghost_metadata", b(kMfuGhost, kMeta)},
        {"memory_throttle_count", L(n.memoryThrottle)},
        {"arc_grows", L(n.cGrows)},
        {"memory_all_bytes", physicalMemory()},
        {"memory_available_bytes", availableMemory()},
        {"arc_sys_free", effectiveSysFree()},
        {"l2_hits", L(n.l2Hits)},
        {"l2_misses", L(n.l2Misses)},
        {"l2_feeds", L(n.l2Feeds)},
        {"l2_writes_sent", L(n.l2WritesSent)},
        {"l2_write_bytes", L(n.l2WriteBytes)},
        {"l2_read_bytes", L(n.l2ReadBytes)},
        {"l2_cksum_bad", L(n.l2CksumBad)},
        {"l2_io_error", L(n.l2IoError)},
        {"l2_dropped", L(n.l2Dropped)},
    };
    uint64_t l2Size = 0, l2Asize = 0, l2Entries = 0;
    {
        std::lock_guard<std::mutex> lock(m_regMutex);
        for (auto& [id, d] : m_domains)
            for (const auto& info : d->cacheDevices()) {
                l2Asize += info.allocated;
                l2Entries += info.entries;
                l2Size += info.size;
            }
    }
    v.push_back({"l2_size", l2Size});
    v.push_back({"l2_asize", l2Asize});
    v.push_back({"l2_entries", l2Entries});
    return v;
}

// --- domains and maintenance ------------------------------------------------

uint64_t Arc::attach(Domain* d) {
    bool first;
    uint64_t id;
    {
        std::lock_guard<std::mutex> lock(m_regMutex);
        id = m_nextDomain++;
        first = m_domains.empty();
        m_domains[id] = d;
    }
    if (first) {
        std::lock_guard<std::mutex> lock(m_maintMutex);
        if (!m_maint.joinable()) {
            m_maintStop = false;
            m_maint = std::thread([this] { maintenanceLoop(); });
        }
        PrefetchPool::instance().start();
    }
    return id;
}

void Arc::detach(Domain* d) {
    bool last;
    {
        std::unique_lock<std::mutex> lock(m_regMutex);
        m_feedCv.wait(lock, [this] { return !m_feeding; });
        m_domains.erase(d->id());
        last = m_domains.empty();
    }
    if (last) {
        std::thread t;
        {
            std::lock_guard<std::mutex> lock(m_maintMutex);
            m_maintStop = true;
            t = std::move(m_maint);
        }
        m_maintCv.notify_all();
        if (t.joinable() && t.get_id() != std::this_thread::get_id()) t.join();
        else if (t.joinable()) t.detach();
        PrefetchPool::instance().stop();
    }
}

void Arc::setMaintenancePeriodMs(uint64_t ms) {
    m_maintPeriodMs.store(ms ? ms : 1000);
    m_maintCv.notify_all();
}

void Arc::resetForTesting() {
    flush();
    m_cMax.store(effectiveArcMax());
    m_cMin.store(effectiveArcMin());
    m_c.store(m_cMax.load());
    m_p.store(m_c.load() / 2);
    m_meta.store(kFrac / 4);
    m_lastShrinkMs.store(0);
}

void Arc::maintenanceNow() {
    reap();
    feedL2();
}

void Arc::offerL2(std::vector<L2Candidate>& items) {
    std::lock_guard<std::mutex> lock(m_regMutex);
    for (auto& c : items) {
        auto it = m_domains.find(c.domain);
        if (it != m_domains.end() && it->second->hasCacheDevices()) it->second->queueL2(std::move(c));
    }
    items.clear();
}

void Arc::feedL2() {
    // Device writes happen outside the registry lock; detach() waits for
    // the feed to finish before a domain goes away.
    std::vector<Domain*> doms;
    {
        std::unique_lock<std::mutex> lock(m_regMutex);
        m_feedCv.wait(lock, [this] { return !m_feeding; });
        for (auto& [id, d] : m_domains)
            if (d->hasCacheDevices()) doms.push_back(d);
        if (doms.empty()) return;
        m_feeding = true;
    }
    bool again = false;
    for (Domain* d : doms) again = d->feedL2() || again;
    {
        std::lock_guard<std::mutex> lock(m_regMutex);
        m_feeding = false;
        m_feedAgain = again;
    }
    m_feedCv.notify_all();
}

void Arc::maintenanceLoop() {
    std::unique_lock<std::mutex> lock(m_maintMutex);
    while (!m_maintStop) {
        const uint64_t feedMs = (m_feedAgain && tunable(Tunable::L2FeedAgain)) ? tunable(Tunable::L2FeedMinMs)
                                                                               : tunable(Tunable::L2FeedSecs) * 1000;
        const uint64_t wait = std::min<uint64_t>(m_maintPeriodMs.load(), std::max<uint64_t>(feedMs, 1));
        m_maintCv.wait_for(lock, std::chrono::milliseconds(wait));
        if (m_maintStop) break;
        lock.unlock();
        reap();
        const uint64_t now = nowMs();
        if (now - m_lastFeedMs >= feedMs) {
            feedL2();
            m_lastFeedMs = now;
        }
        lock.lock();
    }
}

// --- Domain -----------------------------------------------------------------

Domain::Domain(dmu::DvaSource& source, uint64_t poolGuid, std::string poolName)
    : m_source(source), m_guid(poolGuid), m_name(std::move(poolName)), m_zfetch(std::make_unique<Zfetch>()) {
    m_id = Arc::global().attach(this);
}

Domain::~Domain() {
    PrefetchPool::instance().cancel(this);
    Arc::global().detach(this);
    Arc::global().m_l2Devices.fetch_sub(int(m_l2.size()));
    Arc::global().evictDomain(m_id);
}

Result<dmu::BlockData> Domain::read(const format::BlockPointer& bp, const CacheHints& hints, bool prefetch,
                                    const DiskRead& disk) {
    if (!cacheable(bp)) return disk(nullptr);
    Arc& arc = Arc::global();
    if (Bytes b = arc.lookup(*this, bp, prefetch)) return dmu::BlockData{std::move(b), bp.contentOrder};
    if (!prefetch && PrefetchPool::instance().pending(keyOf(m_id, bp))) m_lateReads.fetch_add(1, std::memory_order_relaxed);
    if (hasCacheDevices() && !(prefetch && tunable(Tunable::L2NoPrefetch))) {
        bool found = false;
        std::vector<uint8_t> physical;
        auto r = readL2(bp, found, physical);
        if (found && r) {
            arc.insert(*this, bp, r->bytes, physical.empty() ? nullptr : &physical, prefetch, hints);
            return r;
        }
    }
    const bool keepPhysical =
        (tunable(Tunable::CompressedArcEnabled) || hasCacheDevices()) && bp.compression != kCompressOff;
    std::vector<uint8_t> physical;
    auto r = disk(keepPhysical ? &physical : nullptr);
    if (!r) return r;
    arc.insert(*this, bp, r->bytes, keepPhysical && !physical.empty() ? &physical : nullptr, prefetch, hints);
    return r;
}

Result<dmu::BlockData> Domain::readL2(const format::BlockPointer& bp, bool& found, std::vector<uint8_t>& physical) {
    found = false;
    auto& n = *Arc::global().m_n;
    std::shared_lock<std::shared_mutex> lock(m_l2Mutex);
    for (auto& dev : m_l2) {
        auto r = dev->read(bp);   // verified against the block pointer's checksum (S27 §5.4 R2)
        if (!r) {
            if (r.error().code == UZFS_ECKSUM) n.l2CksumBad.fetch_add(1, std::memory_order_relaxed);
            else if (r.error().code == UZFS_EIO) n.l2IoError.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        auto logical = inflate(r->first, r->second, bp.lsize);
        if (!logical || (*logical)->size() != bp.lsize) {
            n.l2CksumBad.fetch_add(1, std::memory_order_relaxed);
            dev->drop(bp);
            continue;
        }
        found = true;
        n.l2Hits.fetch_add(1, std::memory_order_relaxed);
        n.l2ReadBytes.fetch_add(r->first->size(), std::memory_order_relaxed);
        if (r->second != kCompressOff) physical = *r->first;
        return dmu::BlockData{std::move(*logical), bp.contentOrder};
    }
    n.l2Misses.fetch_add(1, std::memory_order_relaxed);
    return makeError(UZFS_ENOENT, "not on a cache device");
}

void Domain::written(const format::BlockPointer& bp, std::span<const uint8_t> logical, std::span<const uint8_t> physical,
                     Policy primary) {
    Arc::global().written(*this, bp, logical, physical, primary);
}

void Domain::freed(const format::BlockPointer& bp) {
    if (bp.embedded || bp.isHole() || bp.dva[0].asize == 0) return;
    Arc::global().invalidate(*this, bp.dva[0]);
    if (hasCacheDevices()) {
        std::shared_lock<std::shared_mutex> lock(m_l2Mutex);
        for (auto& dev : m_l2) dev->drop(bp);
    }
}

void Domain::dropAll() {
    Arc::global().evictDomain(m_id);
    std::shared_lock<std::shared_mutex> lock(m_l2Mutex);
    for (auto& dev : m_l2) dev->clear();
}

void Domain::noteRead(uint64_t objset, uint64_t object, uint64_t first, uint64_t n, uint64_t blockSize,
                      uint64_t maxBlockId, bool metadataObject, const CacheHints& hints, const BpOf& bpOf) {
    if (tunable(Tunable::PrefetchDisable) || !allows(hints.prefetch, metadataObject) || n == 0 || blockSize == 0) return;
    const auto ids = m_zfetch->access(objset, object, first, n, blockSize, maxBlockId,
                                      m_lateReads.load(std::memory_order_relaxed));
    if (ids.empty()) return;
    auto& pool = PrefetchPool::instance();
    Arc& arc = Arc::global();
    for (uint64_t id : ids) {
        auto bp = bpOf(id);
        if (!bp) break;   // an indirect block failed to read: stop here
        if (!cacheable(*bp) || arc.contains(*this, *bp)) continue;
        if (!pool.submit(this, *bp, hints)) continue;
    }
}

void Domain::queueL2(L2Candidate&& c) {
    std::lock_guard<std::mutex> lock(m_l2qMutex);
    const uint64_t limit = tunable(Tunable::L2WriteMax) * tunable(Tunable::L2Headroom);
    const uint64_t sz = c.stored ? c.stored->size() : 0;
    while (!m_l2q.empty() && m_l2qBytes + sz > limit) {
        m_l2qBytes -= m_l2q.front().stored ? m_l2q.front().stored->size() : 0;
        m_l2q.pop_front();
        Arc::global().m_n->l2Dropped.fetch_add(1, std::memory_order_relaxed);
    }
    if (sz > limit) return;
    m_l2qBytes += sz;
    m_l2q.push_back(std::move(c));
}

bool Domain::feedL2() {
    std::vector<std::shared_ptr<L2Device>> devs;
    {
        std::shared_lock<std::shared_mutex> lock(m_l2Mutex);
        devs = m_l2;
    }
    if (devs.empty()) return false;
    bool anyCold = false;
    for (auto& d : devs) anyCold = anyCold || !d->wrapped();
    const uint64_t budget = tunable(Tunable::L2WriteMax) + (anyCold ? tunable(Tunable::L2WriteBoost) : 0);
    std::vector<L2Candidate> batch;
    uint64_t taken = 0;
    {
        std::lock_guard<std::mutex> lock(m_l2qMutex);
        while (!m_l2q.empty() && taken < budget) {
            const uint64_t sz = m_l2q.back().stored ? m_l2q.back().stored->size() : 0;
            taken += sz;
            m_l2qBytes -= sz;
            batch.push_back(std::move(m_l2q.back()));   // most recently evicted first
            m_l2q.pop_back();
        }
    }
    auto& n = *Arc::global().m_n;
    n.l2Feeds.fetch_add(1, std::memory_order_relaxed);
    uint64_t written = 0;
    for (auto& c : batch) {
        auto& dev = devs[m_l2Next++ % devs.size()];
        auto w = dev->write(c);
        if (!w) {
            n.l2IoError.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        if (*w) {
            written += *w;
            n.l2WritesSent.fetch_add(1, std::memory_order_relaxed);
            n.l2WriteBytes.fetch_add(*w, std::memory_order_relaxed);
        }
    }
    for (auto& d : devs)   // flush, then the header naming only completed log blocks (S27 §5.5.4)
        if (!d->finishBatch()) n.l2IoError.fetch_add(1, std::memory_order_relaxed);
    return taken >= budget && written > 0;
}

Result<void> Domain::attachCacheDevice(std::shared_ptr<platform::Device> dev, const std::string& path, uint64_t guid,
                                       uint32_t ashift, bool writable) {
    {
        std::shared_lock<std::shared_mutex> lock(m_l2Mutex);
        for (auto& d : m_l2)
            if (d->path() == path || d->guid() == guid)
                return makeError(UZFS_EEXIST, path + " is already a cache device of this pool");
    }
    L2Device::Params p;
    p.poolGuid = m_guid;
    p.deviceGuid = guid;
    p.ashift = ashift;
    p.writable = writable;
    p.rebuild = tunable(Tunable::L2RebuildEnabled) != 0;
    auto l2 = L2Device::open(std::move(dev), path, p);
    if (!l2) return l2.error();
    std::unique_lock<std::shared_mutex> lock(m_l2Mutex);
    m_l2Missing.erase(std::remove_if(m_l2Missing.begin(), m_l2Missing.end(),
                                     [&](const CacheDeviceInfo& i) { return i.guid == guid; }),
                      m_l2Missing.end());
    m_l2.push_back(std::move(*l2));
    m_l2Count.store(m_l2.size());
    Arc::global().m_l2Devices.fetch_add(1);
    return {};
}

void Domain::noteUnavailableCacheDevice(const std::string& path, uint64_t guid, const std::string& why) {
    CacheDeviceInfo i;
    i.path = path;
    i.guid = guid;
    i.state = "UNAVAIL";
    i.rebuild = why;
    std::unique_lock<std::shared_mutex> lock(m_l2Mutex);
    m_l2Missing.push_back(i);
}

Result<void> Domain::detachCacheDevice(const std::string& spec) {
    auto matches = [&](const std::string& p, uint64_t guid) {
        const auto slash = p.rfind('/');
        return p == spec || (slash != std::string::npos && p.substr(slash + 1) == spec) || std::to_string(guid) == spec;
    };
    std::unique_lock<std::shared_mutex> lock(m_l2Mutex);
    for (auto it = m_l2.begin(); it != m_l2.end(); ++it)
        if (matches((*it)->path(), (*it)->guid())) {
            m_l2.erase(it);
            m_l2Count.store(m_l2.size());
            Arc::global().m_l2Devices.fetch_sub(1);
            return {};
        }
    for (auto it = m_l2Missing.begin(); it != m_l2Missing.end(); ++it)
        if (matches(it->path, it->guid)) {
            m_l2Missing.erase(it);
            return {};
        }
    return makeError(UZFS_ENOENT, "no such cache device '" + spec + "'");
}

std::vector<CacheDeviceInfo> Domain::cacheDevices() const {
    std::vector<CacheDeviceInfo> out;
    std::shared_lock<std::shared_mutex> lock(m_l2Mutex);
    for (const auto& d : m_l2) out.push_back(d->info());
    for (const auto& m : m_l2Missing) out.push_back(m);
    return out;
}

} // namespace userzfs::cache
