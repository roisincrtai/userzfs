// arc.h — the adaptive replacement cache (ARC) of verified blocks, shared by
// every pool the process has open (doc/design/cache.md).
//
// Buffers are keyed by (pool domain, DVA[0] vdev, DVA[0] offset) and must
// also match the block pointer's birth txg, checksum and sizes, so a DVA
// that is freed and reused, or rewritten in place within a txg, can never
// serve stale bytes.  Four lists per kind (data, metadata): most recently
// used (MRU), most frequently used (MFU), and the ghost lists of each, which
// remember evicted buffers without their data.  A ghost hit moves the MRU
// target p (towards the list that would have hit) and the metadata share of
// the target c.  The table is split into shards with their own locks;
// sizes and targets are atomics.  Readers get shared, immutable buffers, so
// eviction never invalidates bytes a reader holds.
//
// A Domain is one open pool as the cache sees it (owned by the pool's
// BlockReader): its buffers, its prefetch streams and its cache devices
// (L2ARC).  Destroying the domain (pool export) drops all of them.
#pragma once

#include "policy.h"

#include "../dmu/block_reader.h"
#include "../format/blkptr.h"
#include "../platform/device.h"
#include "../util/result.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace userzfs::cache {

using Bytes = std::shared_ptr<const std::vector<uint8_t>>;

struct Key {
    uint64_t domain = 0, vdev = 0, offset = 0;
    bool operator==(const Key& o) const { return domain == o.domain && vdev == o.vdev && offset == o.offset; }
};
struct KeyHash {
    size_t operator()(const Key& k) const;
};

// What a cached block must match besides its key.
struct Identity {
    uint64_t birth = 0;           // logical and physical birth folded
    Cksum cksum;
    uint64_t lsize = 0, psize = 0;
    uint8_t compression = 2;
    ByteOrder order = ByteOrder::Little;
    bool sameBlock(const Identity& o) const {
        return birth == o.birth && cksum == o.cksum && lsize == o.lsize && psize == o.psize &&
               compression == o.compression && order == o.order;
    }
};

// True for block pointers whose contents the cache may hold: real,
// unencrypted, checksummed blocks (holes and embedded pointers need no I/O).
bool cacheable(const format::BlockPointer& bp);
bool isMetadata(const format::BlockPointer& bp);
Key keyOf(uint64_t domain, const format::BlockPointer& bp);
Identity identityOf(const format::BlockPointer& bp);

class Domain;
class L2Device;
class Zfetch;

// A buffer leaving the ARC that may be written to a cache device: the
// block's physical bytes as stored in the pool (S27 §3.8).
struct L2Candidate {
    uint64_t domain = 0;
    uint64_t w0 = 0, w1 = 0;      // DVA[0] words (S07 §2.1)
    uint64_t birth = 0;           // physical birth
    uint64_t lsize = 0, psize = 0;
    uint8_t compression = 2;      // the block's (and the stored bytes') compression
    bool metadata = false, prefetch = false, mfu = false;
    Bytes stored;                 // psize bytes
};

struct CacheDeviceInfo {
    std::string path;
    uint64_t guid = 0;
    uint64_t logEntries = 0;      // N_e (S27 §5.3)
    uint64_t logBlocks = 0;
    uint64_t rebuilt = 0;         // entries restored at import
    std::string rebuild;          // result of the rebuild walk
    uint64_t size = 0;            // usable bytes
    uint64_t allocated = 0;       // bytes of live entries (rounded to sectors)
    uint64_t entries = 0;
    uint64_t hits = 0, misses = 0, writes = 0, bytesWritten = 0, bytesRead = 0;
    uint64_t checksumErrors = 0, ioErrors = 0;
    bool wrapped = false;
    std::string state = "ONLINE";
};

class Arc {
public:
    static Arc& global();

    // The resolved limits and adaptive targets.
    uint64_t c() const { return m_c.load(std::memory_order_relaxed); }
    uint64_t p() const { return m_p.load(std::memory_order_relaxed); }
    uint64_t cMax() const { return m_cMax.load(std::memory_order_relaxed); }
    uint64_t cMin() const { return m_cMin.load(std::memory_order_relaxed); }
    // Bytes held: buffers plus header overhead (ghost headers included).
    uint64_t size() const;
    // Metadata share of c, as a fraction of 2^20.
    uint64_t metaFraction() const { return m_meta.load(std::memory_order_relaxed); }

    // Looks a block up.  A hit returns its logical bytes (decompressed when
    // stored compressed) and updates the lists; a ghost hit adapts the
    // targets.  `prefetch`: the caller is a prefetch read.
    Bytes lookup(Domain& d, const format::BlockPointer& bp, bool prefetch);
    // Whether the block is resident (no statistics, no list changes).
    bool contains(const Domain& d, const format::BlockPointer& bp) const;
    // Adds verified contents read from disk or a cache device.
    // `physical`, when given, holds the stored (compressed) bytes for the
    // compressed ARC.
    void insert(Domain& d, const format::BlockPointer& bp, const Bytes& logical, const std::vector<uint8_t>* physical,
                bool prefetch, const CacheHints& hints);
    // A block just written: it enters the ARC when `primary` allows.
    // `physical` are the stored bytes (equal to `logical` when uncompressed).
    void written(Domain& d, const format::BlockPointer& bp, std::span<const uint8_t> logical,
                 std::span<const uint8_t> physical, Policy primary);
    // Drops whatever the ARC holds at a DVA (frees).
    void invalidate(const Domain& d, const format::Dva& dva);
    // Drops every buffer and ghost of a domain.
    void evictDomain(uint64_t domain);
    // Drops everything (testing: `zinject -a`).
    void flush();
    // Re-reads the tunables: limits, then evicts down to the new target.
    void reconfigure();
    // Memory-pressure check (zfs_arc_sys_free); called periodically.
    void reap();

    // arcstats, in the order the tools print them.
    std::vector<std::pair<std::string, uint64_t>> stats() const;

    // Testing: the delay before a second access promotes a buffer from MRU
    // to MFU (accesses closer together count as one, as a sequential read
    // touching a block several times should).  Default 62 ms.
    void setPromoteDelayMs(uint64_t ms) { m_promoteMs.store(ms); }
    // Testing: the maintenance thread's period (ms); 0 restores 1000.
    void setMaintenancePeriodMs(uint64_t ms);
    // Runs one maintenance pass now (reap + cache-device feed).
    void maintenanceNow();
    // Testing: drops every buffer and restores the adaptive state (c at
    // c_max, p = c / 2, metadata share 1/4, no recent shrink).
    void resetForTesting();

    // Domain registry (Domain's constructor and destructor).
    uint64_t attach(Domain* d);
    void detach(Domain* d);
    // Hands eviction candidates to their domains' cache-device queues.
    void offerL2(std::vector<L2Candidate>& items);

private:
    friend class Domain;
    Arc();
    struct Header;
    struct List {
        Header* head = nullptr;   // newest
        Header* tail = nullptr;   // oldest
    };
    static constexpr int kStates = 4;   // MRU, MFU, MRU ghost, MFU ghost
    static constexpr int kShards = 64;
    struct Shard;

    Shard& shardOf(const Key& k) const;
    void link(Shard& s, Header* h, int state);
    void unlink(Shard& s, Header* h);
    void removeHeader(Shard& s, Header* h);
    void account(int state, int kind, int64_t bytes);
    uint64_t resident() const;
    uint64_t residentKind(int kind) const;
    void ghostHit(int state, int kind, uint64_t bytes);
    // Makes room for `bytes`: grows c when allowed, else evicts.
    void makeRoom(uint64_t bytes);
    void evictTo(uint64_t target, bool fromReap);
    uint64_t evictList(int state, int kind, uint64_t want, bool force, std::vector<L2Candidate>& l2);
    uint64_t dropGhosts(int state, int kind, uint64_t want);
    void trimGhosts();
    uint64_t nowMs() const;
    void maintenanceLoop();
    void feedL2();

    mutable std::unique_ptr<Shard[]> m_shards;
    std::atomic<int64_t> m_bytes[kStates][2];     // resident bytes (MRU/MFU) or remembered bytes (ghosts)
    std::atomic<int64_t> m_hdrBytes{0};
    std::atomic<uint64_t> m_c{0}, m_p{0}, m_cMax{0}, m_cMin{0}, m_meta{0};
    std::atomic<uint64_t> m_promoteMs{62};
    std::atomic<uint64_t> m_lastShrinkMs{0};
    std::atomic<unsigned> m_cursor{0};
    std::mutex m_evictMutex;                       // one evictor at a time

    // statistics
    struct Counters;
    std::unique_ptr<Counters> m_n;

    // domains and the maintenance thread
    mutable std::mutex m_regMutex;
    std::map<uint64_t, Domain*> m_domains;
    uint64_t m_nextDomain = 1;
    std::thread m_maint;
    std::mutex m_maintMutex;
    std::condition_variable m_maintCv;
    bool m_maintStop = false;
    std::atomic<uint64_t> m_maintPeriodMs{1000};
    uint64_t m_lastFeedMs = 0;
    std::atomic<bool> m_feedAgain{false};
    bool m_feeding = false;                        // feedL2 runs outside m_regMutex
    std::condition_variable m_feedCv;
    std::atomic<int> m_l2Devices{0};               // cache devices over all domains
};

// One open pool, as the cache sees it.
class Domain {
public:
    Domain(dmu::DvaSource& source, uint64_t poolGuid, std::string poolName);
    ~Domain();
    Domain(const Domain&) = delete;
    Domain& operator=(const Domain&) = delete;

    uint64_t id() const { return m_id; }
    uint64_t poolGuid() const { return m_guid; }
    const std::string& poolName() const { return m_name; }
    dmu::DvaSource& source() { return m_source; }

    // The read path through the cache: the ARC, then the cache devices,
    // then `disk` (the verified read; it fills `physical` with the stored
    // bytes when asked and the block is compressed).
    using DiskRead = std::function<Result<dmu::BlockData>(std::vector<uint8_t>* physical)>;
    Result<dmu::BlockData> read(const format::BlockPointer& bp, const CacheHints& hints, bool prefetch,
                                const DiskRead& disk);
    // Writes and frees of the pool's writer.
    void written(const format::BlockPointer& bp, std::span<const uint8_t> logical, std::span<const uint8_t> physical,
                 Policy primary);
    void freed(const format::BlockPointer& bp);
    // Drops the pool's buffers (ARC and cache-device index).
    void dropAll();

    // Predictive prefetch: a demand read of blocks [first, first + n) of an
    // object (`objset` identifies the object set).  `bpOf` gives the block
    // pointer of a level-0 block of that object (a hole when there is none).
    using BpOf = std::function<Result<format::BlockPointer>(uint64_t blockId)>;
    void noteRead(uint64_t objset, uint64_t object, uint64_t first, uint64_t n, uint64_t blockSize,
                  uint64_t maxBlockId, bool metadataObject, const CacheHints& hints, const BpOf& bpOf);

    // Cache devices (L2ARC, S27).  The pool layer records them in the MOS
    // and labels them; the domain opens them (header, rebuild) and feeds them.
    // `writable` = false keeps an existing index readable without writing.
    Result<void> attachCacheDevice(std::shared_ptr<platform::Device> dev, const std::string& path, uint64_t guid,
                                   uint32_t ashift, bool writable);
    // A listed cache device that could not be opened (zpool status UNAVAIL).
    void noteUnavailableCacheDevice(const std::string& path, uint64_t guid, const std::string& why);
    // By path, last path component or GUID (decimal).
    Result<void> detachCacheDevice(const std::string& spec);
    std::vector<CacheDeviceInfo> cacheDevices() const;
    bool hasCacheDevices() const { return m_l2Count.load(std::memory_order_relaxed) > 0; }

private:
    friend class Arc;
    friend class PrefetchPool;
    void queueL2(L2Candidate&& c);
    // One feed: writes queued candidates to the cache devices.  Returns
    // true when the whole budget was used.
    bool feedL2();
    Result<dmu::BlockData> readL2(const format::BlockPointer& bp, bool& found, std::vector<uint8_t>& physical);

    dmu::DvaSource& m_source;
    uint64_t m_guid;
    std::string m_name;
    uint64_t m_id = 0;

    std::unique_ptr<Zfetch> m_zfetch;

    mutable std::shared_mutex m_l2Mutex;
    std::vector<std::shared_ptr<L2Device>> m_l2;
    std::vector<CacheDeviceInfo> m_l2Missing;
    std::atomic<size_t> m_l2Count{0};
    size_t m_l2Next = 0;
    std::mutex m_l2qMutex;
    std::deque<L2Candidate> m_l2q;
    uint64_t m_l2qBytes = 0;

    // demand reads that found their block still queued for prefetch
    std::atomic<uint64_t> m_lateReads{0};
    // prefetch reads in flight (PrefetchPool)
    int m_prefetchActive = 0;
    bool m_closing = false;
};

// Drops every cached buffer of every pool (uzfs_arc_flush).
void flushAll();

} // namespace userzfs::cache
