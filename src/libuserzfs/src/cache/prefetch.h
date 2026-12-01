// prefetch.h — predictive prefetch: sequential stream detection per object
// (zfetch) and the worker threads that read ahead into the ARC.
#pragma once

#include "arc.h"
#include "policy.h"

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <map>
#include <mutex>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

namespace userzfs::cache {

// Sequential stream detection of one domain.  A stream is created by a read
// that continues no known stream; a read that continues a stream is a hit
// and moves the prefetch window forward.  The window (distance) starts at
// the read size, doubles on every hit up to zfetch_min_distance, and grows
// by 1/8 per hit up to zfetch_max_distance while demand reads still find
// prefetches in flight (prefetch is late).
class Zfetch {
public:
    // Block ids to prefetch after a demand read of [first, first + n).
    // `lateCount` is the domain's count of demand reads that found their
    // block still queued for prefetch.
    std::vector<uint64_t> access(uint64_t objset, uint64_t object, uint64_t first, uint64_t n, uint64_t blockSize,
                                 uint64_t maxBlockId, uint64_t lateCount);
    size_t streams() const;

private:
    struct Stream {
        uint64_t next = 0;        // block id the stream expects next
        uint64_t pfEnd = 0;       // prefetch issued up to (exclusive)
        uint64_t distance = 0;    // bytes ahead of `next`
        uint64_t lastMs = 0;
        uint64_t late = 0;        // domain late count when last grown
    };
    void reap(uint64_t now);
    mutable std::mutex m_mu;
    std::map<std::pair<uint64_t, uint64_t>, std::vector<Stream>> m_streams;
    uint64_t m_lastReap = 0;
};

// The process's prefetch readers.  Jobs carry their domain; a domain being
// destroyed cancels its queued jobs and waits for the running ones.
class PrefetchPool {
public:
    static PrefetchPool& instance();
    void start();
    void stop();
    // Queues a read; false when it is already queued, the queue is full or
    // the domain is closing.
    bool submit(Domain* d, const format::BlockPointer& bp, const CacheHints& hints);
    // Whether a read of that block is queued or running.
    bool pending(const Key& k) const;
    void cancel(Domain* d);
    // Waits until no job is queued or running (tests).
    void drain();
    std::vector<std::pair<std::string, uint64_t>> stats() const;

private:
    PrefetchPool() = default;
    struct Job {
        Domain* d;
        format::BlockPointer bp;
        CacheHints hints;
        Key key;
    };
    void worker();
    mutable std::mutex m_mu;
    std::condition_variable m_cv, m_doneCv;
    std::deque<Job> m_q;
    std::unordered_set<Key, KeyHash> m_pending;
    std::vector<std::thread> m_threads;
    bool m_stop = false;
    int m_running = 0;
};

// zfetchstats counters (shared by every domain).
struct ZfetchCounters {
    std::atomic<uint64_t> hits{0}, misses{0}, maxStreams{0}, ioIssued{0}, ioActive{0}, dropped{0}, errors{0};
};
ZfetchCounters& zfetchCounters();

} // namespace userzfs::cache
