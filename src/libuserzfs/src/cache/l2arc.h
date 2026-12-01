// l2arc.h — a cache device (L2ARC) in the persistent format of spec S27.
//
// Layout (S27 §3.3): labels and boot region [0, 4 MiB), the device header
// [4 MiB, 4 MiB + H) with H = max(512, 2^ashift), the rotary cache region
// [S, E) with S = 4 MiB + H and E = A − 512 KiB, the back labels.  Buffers
// are the blocks' physical bytes exactly as stored in the pool (§3.8),
// each a whole number of 2^ashift sectors, so the requesting block
// pointer's checksum verifies them (§5.4 R2): the device is never
// authoritative.  Entries are described by log blocks of N_e entries
// (§3.6, §3.7, §5.5.3; none on devices with E < 1 GiB) chained from the
// device header (§3.4, §5.5.4), which lets a later import rebuild the index
// (§5.4).  Buffers written after the newest log block are in memory only.
#pragma once

#include "arc.h"

#include "../platform/device.h"

#include <array>
#include <map>
#include <memory>
#include <shared_mutex>
#include <string>
#include <unordered_map>

namespace userzfs::cache {

// Key of a cached buffer on a device: DVA[0] as its two words (S07 §2.1).
struct L2Key {
    uint64_t w0 = 0, w1 = 0;
    bool operator==(const L2Key& o) const { return w0 == o.w0 && w1 == o.w1; }
};
struct L2KeyHash {
    size_t operator()(const L2Key& k) const;
};
L2Key l2KeyOf(const format::BlockPointer& bp);

// S27 §3.5.
struct LogPointer {
    uint64_t address = 0, payloadSize = 0, payloadStart = 0, props = 0;
    Cksum cksum;
    uint64_t storedSize() const { return ((props >> 16) & 0xffff) * 512 + 512; }
    uint8_t compression() const { return uint8_t((props >> 32) & 0x7f); }
    bool zero() const { return address == 0 && payloadSize == 0 && payloadStart == 0 && props == 0; }
};

// S27 §5.6.
bool rotaryOverlap(uint64_t b, uint64_t t, uint64_t x);

class L2Device {
public:
    struct Params {
        uint64_t poolGuid = 0;
        uint64_t deviceGuid = 0;
        uint32_t ashift = 9;
        bool writable = true;       // header writes and cache writes allowed
        bool rebuild = true;        // l2arc_rebuild_enabled
    };
    // Opens a device for a pool (S27 §5.3 steps 4–6): reads the header and
    // rebuilds the index when it is acceptable, else writes a fresh header.
    static Result<std::shared_ptr<L2Device>> open(std::shared_ptr<platform::Device> dev, const std::string& path,
                                                  const Params& p);

    const std::string& path() const { return m_path; }
    uint64_t guid() const { return m_p.deviceGuid; }
    uint32_t ashift() const { return m_p.ashift; }
    bool wrapped() const;
    uint64_t logEntries() const { return m_ne; }          // N_e
    uint64_t regionStart() const { return m_start; }      // S
    uint64_t regionEnd() const { return m_end; }          // E
    uint64_t rebuiltEntries() const { return m_rebuilt; }
    std::string rebuildResult() const;

    // Writes one buffer (physical bytes) at the hand, appends its log entry
    // and commits a log block when N_e entries are open.  Returns the bytes
    // written (0 when it is present already or cannot be placed).
    Result<uint64_t> write(const L2Candidate& c);
    // Ends a feed batch: flushes the device, then writes the header with the
    // current state (S27 §5.5.4).  No-op when nothing changed.
    Result<void> finishBatch();
    // The verified stored bytes of `bp` (checksum of the block pointer) and
    // their compression.  UZFS_ENOENT when absent, UZFS_ECKSUM when the
    // bytes do not verify (the entry is dropped), UZFS_EIO on read errors.
    Result<std::pair<Bytes, uint8_t>> read(const format::BlockPointer& bp);
    bool contains(const format::BlockPointer& bp) const;
    void drop(const format::BlockPointer& bp);
    void clear();
    CacheDeviceInfo info() const;

private:
    struct Entry {
        uint64_t address = 0;
        uint32_t asize = 0;
        uint64_t birth = 0;          // physical birth
        uint64_t lsize = 0, psize = 0;
        uint8_t compression = 2;
        bool metadata = false;
    };
    L2Device() = default;
    uint64_t roundA(uint64_t v) const { return (v + m_unit - 1) / m_unit * m_unit; }
    void eraseEntry(std::unordered_map<L2Key, Entry, L2KeyHash>::iterator it);
    void evictRange(uint64_t from, uint64_t to);
    // Makes room for `w` bytes at the hand (S27 §5.5.2).
    void plan(uint64_t w);
    Result<void> commitLogBlock();
    Result<void> writeHeader();
    void freshState();
    bool readHeader();               // true when acceptable (S27 §5.3 step 5)
    void rebuild();                  // S27 §5.4
    bool pointerValid(const LogPointer& p) const;

    std::shared_ptr<platform::Device> m_dev;
    std::string m_path;
    Params m_p;
    uint64_t m_unit = 512;           // 2^ashift
    uint64_t m_headerSize = 512;     // H
    uint64_t m_start = 0, m_end = 0; // S, E
    uint64_t m_ne = 0;               // N_e
    // rotary state
    uint64_t m_hand = 0, m_evict = 0;
    bool m_first = true;
    LogPointer m_newest, m_second;
    uint64_t m_logBytes = 0, m_logCount = 0;
    std::map<uint64_t, uint64_t> m_logBlocks;     // address -> stored size, for log bytes/count
    std::vector<std::array<uint8_t, 64>> m_open;  // entries of the open log block
    uint64_t m_openStart = 0, m_openPayload = 0;
    bool m_dirty = false;            // header needs rewriting
    uint64_t m_rebuilt = 0;
    std::string m_rebuildResult = "none";

    mutable std::shared_mutex m_mu;
    std::unordered_map<L2Key, Entry, L2KeyHash> m_index;
    std::map<uint64_t, L2Key> m_byOffset;
    uint64_t m_allocated = 0;
    mutable std::atomic<uint64_t> m_hits{0}, m_misses{0}, m_writes{0}, m_bytesWritten{0}, m_bytesRead{0},
        m_cksumErrors{0}, m_ioErrors{0};
};

// S27 §3.4, §4.
constexpr uint64_t kL2HeaderOffset = 4ull << 20;
constexpr uint64_t kL2HeaderMagic = 0x5A46534341434845ull;   // "ZFSCACHE"
constexpr uint64_t kL2LogMagic = 0x4C4F47424C4B4844ull;      // "LOGBLKHD"
constexpr uint64_t kL2Version = 1;
constexpr uint64_t kL2LogBlockSize = 65536;
constexpr uint64_t kL2MaxEntries = 1022;
constexpr uint64_t kL2MinSizeForLogs = 1ull << 30;
constexpr uint64_t kL2BackLabels = 512ull << 10;

} // namespace userzfs::cache
