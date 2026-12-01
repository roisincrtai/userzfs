// block_reader.h — the verified read path: block pointer -> logical bytes
// (spec S07 with S02 checksums and S04 compression).
//
// For each DVA copy and each vdev variant: read psize, verify the checksum,
// then decompress to lsize.  Gang blocks are assembled; embedded pointers are
// decoded without I/O; holes read as zeros.  Encrypted blocks are refused
// until M13.
#pragma once

#include "../cache/policy.h"
#include "../format/blkptr.h"
#include "../pool/pool_reader.h"
#include "../util/result.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace userzfs::cache { class Domain; }   // cache/arc.h

namespace userzfs::dmu {

// A block's logical contents, in the byte order the writer used.
struct BlockData {
    std::shared_ptr<const std::vector<uint8_t>> bytes;
    ByteOrder order = ByteOrder::Little;
    size_t size() const { return bytes ? bytes->size() : 0; }
    const uint8_t* data() const { return bytes ? bytes->data() : nullptr; }
};

struct ReadStats {
    uint64_t blocks = 0, bytes = 0, checksumErrors = 0, repairsNeeded = 0, gangBlocks = 0, embedded = 0;
    uint64_t ioErrors = 0;     // variants that failed with UZFS_EIO (a device read failed or is missing)
};

// Where the bytes of DVA copies come from.  The pool's top-level vdevs in
// production (BlockReader); an in-memory double in unit tests.  The verified
// read logic below sees only this interface.
struct TopLevelInfo {
    bool exists = false;        // the index names a top-level vdev of the configuration
    bool hole = false;          // a hole vdev (S05): never addressed by a valid DVA
    bool sizeKnown = false;     // asize can be checked (false while the vdev is missing)
    uint32_t ashift = 9;        // sector shift: DVA reads are rounded up to 2^ashift (S07 §4.2)
    uint64_t asize = 0;         // allocatable bytes
    uint32_t nparity = 0;       // raidz parity columns (S07 §4.10 gang rule for check 9), else 0
};

class DvaSource {
public:
    virtual ~DvaSource() = default;
    virtual TopLevelInfo topLevel(uint32_t vdev) = 0;
    // Same contract as vdev::Vdev::readDva (variants, UZFS_ENOENT, UZFS_EIO).
    virtual Result<void> readDva(const format::Dva& dva, std::span<uint8_t> out, int variant) = 0;
};

// How validity check 9 of S07 §4.10 treats a DVA that fails it.
enum class ConfigTrust {
    // The trusted configuration (after the MOS configuration replaced the
    // label configuration, S05 §8.5): one failing DVA invalidates the whole
    // block pointer.  The default, and the stricter reading.
    Trusted,
    // The label configuration while the MOS is read during import: each
    // failing DVA is skipped and the block is read from the others.
    Untrusted,
};

// Reads, verifies and decompresses one block from `source` (S07 §4.2–4.8).
// With `physical`, a compressed block's verified stored bytes are copied
// there too (the compressed ARC keeps them).
Result<BlockData> readVerifiedBlock(DvaSource& source, const format::BlockPointer& bp, ReadStats& stats,
                                    ConfigTrust trust = ConfigTrust::Trusted,
                                    std::vector<uint8_t>* physical = nullptr);

// The pool's top-level vdevs as a DvaSource.
std::unique_ptr<DvaSource> makePoolDvaSource(pool::PoolReader& pool);

class BlockReader {
public:
    explicit BlockReader(pool::PoolReader& pool);
    // A reader over any DvaSource (tests, tools).  pool() must not be called on it.
    explicit BlockReader(DvaSource& source);
    ~BlockReader();

    // Reads and verifies one block.  UZFS_ECKSUM when no copy verifies.
    // With the cache enabled, through the ARC and cache devices; `hints`
    // are the dataset's primarycache / secondarycache / prefetch values.
    Result<BlockData> read(const format::BlockPointer& bp, const cache::CacheHints& hints = {});

    // Puts the process-wide ARC in front of this reader (cache/arc.h):
    // pool readers enable it, scrub and tools read uncached.  The cache
    // domain lives as long as the reader; its buffers go with it.
    void enableCache(uint64_t poolGuid, const std::string& poolName);
    cache::Domain* cache() const { return m_cache.get(); }
    // Predictive prefetch: a demand read of blocks [first, first + n) of an
    // object; `bpOf` gives a level-0 block pointer by block id.  No-op
    // without the cache.
    void noteRead(uint64_t objset, uint64_t object, uint64_t first, uint64_t n, uint64_t blockSize,
                  uint64_t maxBlockId, bool metadataObject, const cache::CacheHints& hints,
                  const std::function<Result<format::BlockPointer>(uint64_t)>& bpOf);

    const ReadStats& stats() const { return m_stats; }
    pool::PoolReader& pool() { return *m_pool; }
    void setConfigTrust(ConfigTrust trust) { m_trust = trust; }
    ConfigTrust configTrust() const { return m_trust; }

    // Self-healing hook (S22 §5.6, last rule): called after a read that met
    // a copy failing its checksum or a failed device read, or found no good
    // copy at all.  `recovered`: the read returned good data;
    // `checksumSeen`: some copy failed its checksum (not only I/O errors).
    using DamageHandler = std::function<void(const format::BlockPointer& bp, bool recovered, bool checksumSeen)>;
    void setDamageHandler(DamageHandler handler) { m_damage = std::move(handler); }

private:
    pool::PoolReader* m_pool = nullptr;
    std::unique_ptr<DvaSource> m_ownSource;   // for pool-backed readers
    DvaSource* m_source = nullptr;
    std::unique_ptr<cache::Domain> m_cache;   // destroyed before the source it reads
    Result<BlockData> readDisk(const format::BlockPointer& bp, std::vector<uint8_t>* physical);
    ReadStats m_stats;
    ConfigTrust m_trust = ConfigTrust::Trusted;
    DamageHandler m_damage;
};

} // namespace userzfs::dmu
