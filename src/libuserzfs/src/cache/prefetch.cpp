// prefetch.cpp — stream detection and the prefetch readers.

#include "prefetch.h"

#include "tunables.h"

#include <algorithm>
#include <chrono>

namespace userzfs::cache {

namespace {

constexpr size_t kQueueLimit = 8192;     // queued prefetch reads, all domains
constexpr unsigned kThreads = 4;
constexpr uint64_t kMaxIdsPerAccess = 1024;

uint64_t nowMs() {
    return uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now().time_since_epoch())
                        .count());
}

} // namespace

ZfetchCounters& zfetchCounters() {
    static auto* c = new ZfetchCounters();
    return *c;
}

// --- Zfetch -----------------------------------------------------------------

void Zfetch::reap(uint64_t now) {
    if (now - m_lastReap < 1000) return;
    m_lastReap = now;
    const uint64_t idle = tunable(Tunable::ZfetchMaxSecReap) * 1000;
    for (auto it = m_streams.begin(); it != m_streams.end();) {
        auto& v = it->second;
        v.erase(std::remove_if(v.begin(), v.end(), [&](const Stream& s) { return now - s.lastMs > idle; }), v.end());
        it = v.empty() ? m_streams.erase(it) : std::next(it);
    }
}

size_t Zfetch::streams() const {
    std::lock_guard<std::mutex> lock(m_mu);
    size_t n = 0;
    for (const auto& [k, v] : m_streams) n += v.size();
    return n;
}

std::vector<uint64_t> Zfetch::access(uint64_t objset, uint64_t object, uint64_t first, uint64_t n, uint64_t blockSize,
                                     uint64_t maxBlockId, uint64_t lateCount) {
    std::vector<uint64_t> ids;
    if (n * blockSize > tunable(Tunable::ZfetchArrayRdSz)) return ids;
    auto& counters = zfetchCounters();
    const uint64_t now = nowMs();
    const uint64_t end = first + n;
    std::lock_guard<std::mutex> lock(m_mu);
    reap(now);
    auto& v = m_streams[{objset, object}];
    for (Stream& s : v) {
        if (!(first <= s.next && s.next <= end)) continue;
        counters.hits.fetch_add(1, std::memory_order_relaxed);
        s.lastMs = now;
        if (end > s.next) {
            s.next = end;
            const uint64_t minD = tunable(Tunable::ZfetchMinDistance), maxD = tunable(Tunable::ZfetchMaxDistance);
            if (s.distance < minD) {
                s.distance = std::min(minD, s.distance * 2);
            } else if (lateCount != s.late) {
                s.distance = std::min(maxD, s.distance + s.distance / 8);
            }
            s.late = lateCount;
            s.distance = std::min(s.distance, maxD);
        }
        const uint64_t ahead = std::max<uint64_t>(1, (s.distance + blockSize - 1) / blockSize);
        uint64_t wend = s.next + ahead;
        if (maxBlockId != ~uint64_t(0)) wend = std::min(wend, maxBlockId + 1);
        uint64_t from = std::max(s.pfEnd, s.next);
        if (wend > from + kMaxIdsPerAccess) wend = from + kMaxIdsPerAccess;
        for (uint64_t b = from; b < wend; ++b) ids.push_back(b);
        s.pfEnd = std::max(s.pfEnd, wend);
        return ids;
    }
    counters.misses.fetch_add(1, std::memory_order_relaxed);
    Stream ns;
    ns.next = end;
    ns.pfEnd = end;
    ns.distance = std::max<uint64_t>(n * blockSize, blockSize);
    ns.lastMs = now;
    ns.late = lateCount;
    const size_t limit = size_t(tunable(Tunable::ZfetchMaxStreams));
    if (v.size() >= limit) {
        counters.maxStreams.fetch_add(1, std::memory_order_relaxed);
        auto lru = std::min_element(v.begin(), v.end(), [](const Stream& a, const Stream& b) { return a.lastMs < b.lastMs; });
        *lru = ns;
    } else {
        v.push_back(ns);
    }
    return ids;
}

// --- PrefetchPool -----------------------------------------------------------

PrefetchPool& PrefetchPool::instance() {
    static auto* p = new PrefetchPool();
    return *p;
}

void PrefetchPool::start() {
    std::lock_guard<std::mutex> lock(m_mu);
    if (!m_threads.empty()) return;
    m_stop = false;
    for (unsigned i = 0; i < kThreads; ++i) m_threads.emplace_back([this] { worker(); });
}

void PrefetchPool::stop() {
    std::vector<std::thread> threads;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        m_stop = true;
        threads = std::move(m_threads);
        m_threads.clear();
    }
    m_cv.notify_all();
    for (auto& t : threads)
        if (t.joinable()) t.join();
    std::lock_guard<std::mutex> lock(m_mu);
    m_q.clear();
    m_pending.clear();
}

bool PrefetchPool::submit(Domain* d, const format::BlockPointer& bp, const CacheHints& hints) {
    const Key k = keyOf(d->id(), bp);
    {
        std::lock_guard<std::mutex> lock(m_mu);
        if (m_stop || m_threads.empty() || d->m_closing) return false;
        if (m_pending.count(k)) return false;
        if (m_q.size() >= kQueueLimit) {
            zfetchCounters().dropped.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        m_pending.insert(k);
        m_q.push_back(Job{d, bp, hints, k});
    }
    m_cv.notify_one();
    return true;
}

bool PrefetchPool::pending(const Key& k) const {
    std::lock_guard<std::mutex> lock(m_mu);
    return m_pending.count(k) != 0;
}

void PrefetchPool::cancel(Domain* d) {
    std::unique_lock<std::mutex> lock(m_mu);
    d->m_closing = true;
    for (auto it = m_q.begin(); it != m_q.end();) {
        if (it->d == d) {
            m_pending.erase(it->key);
            it = m_q.erase(it);
        } else {
            ++it;
        }
    }
    m_doneCv.wait(lock, [d] { return d->m_prefetchActive == 0; });
}

void PrefetchPool::drain() {
    std::unique_lock<std::mutex> lock(m_mu);
    m_doneCv.wait(lock, [this] { return m_q.empty() && m_running == 0; });
}

void PrefetchPool::worker() {
    auto& counters = zfetchCounters();
    std::unique_lock<std::mutex> lock(m_mu);
    for (;;) {
        m_cv.wait(lock, [this] { return m_stop || !m_q.empty(); });
        if (m_stop) return;
        Job job = std::move(m_q.front());
        m_q.pop_front();
        ++job.d->m_prefetchActive;
        ++m_running;
        lock.unlock();

        counters.ioIssued.fetch_add(1, std::memory_order_relaxed);
        counters.ioActive.fetch_add(1, std::memory_order_relaxed);
        Domain& d = *job.d;
        dmu::ReadStats st;
        // The plain verified read.  A block whose read met a bad copy or a
        // failed device is not cached: the demand read will meet the damage
        // itself and repair it (self-healing belongs to the demand path).
        auto r = d.read(job.bp, job.hints, true, [&](std::vector<uint8_t>* physical) -> Result<dmu::BlockData> {
            auto got = dmu::readVerifiedBlock(d.source(), job.bp, st, dmu::ConfigTrust::Trusted, physical);
            if (got && (st.checksumErrors || st.ioErrors || st.repairsNeeded))
                return makeError(UZFS_ECKSUM, "damaged copy seen: left to the demand read");
            return got;
        });
        if (!r) counters.errors.fetch_add(1, std::memory_order_relaxed);
        counters.ioActive.fetch_sub(1, std::memory_order_relaxed);

        lock.lock();
        m_pending.erase(job.key);
        --job.d->m_prefetchActive;
        --m_running;
        m_doneCv.notify_all();
    }
}

std::vector<std::pair<std::string, uint64_t>> PrefetchPool::stats() const {
    auto& c = zfetchCounters();
    size_t queued;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        queued = m_q.size();
    }
    return {
        {"hits", c.hits.load()},
        {"misses", c.misses.load()},
        {"max_streams", c.maxStreams.load()},
        {"io_issued", c.ioIssued.load()},
        {"io_active", c.ioActive.load()},
        {"io_queued", uint64_t(queued)},
        {"io_dropped", c.dropped.load()},
        {"io_errors", c.errors.load()},
    };
}

} // namespace userzfs::cache
