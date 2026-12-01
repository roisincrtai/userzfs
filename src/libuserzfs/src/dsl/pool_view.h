// pool_view.h — a pool imported read-only: its MOS, configuration,
// features, DSL tree and volumes (specs S08, S18, S12, S03).
#pragma once

#include "../codec/features.h"
#include "../codec/nvlist.h"
#include "../dmu/objset.h"
#include "../pool/pool_reader.h"
#include "../zap/zap.h"

#include <cstdint>
#include <map>
#include <set>
#include <span>
#include <memory>
#include <string>
#include <vector>

namespace userzfs::dsl {

enum class DatasetKind { Filesystem, Volume, Snapshot };

const char* datasetKindName(DatasetKind k);   // "filesystem", "volume", "snapshot"

struct DatasetInfo {
    std::string name;            // pool/fs, pool/fs@snap
    DatasetKind kind = DatasetKind::Filesystem;
    bool volumeSnapshot = false; // snapshot of a volume
    uint64_t object = 0;         // dataset object (objsetid)
    uint64_t directory = 0;      // DSL directory object
    uint64_t used = 0;           // S18 §5.4
    uint64_t referenced = 0;
    uint64_t compressed = 0, uncompressed = 0;
    uint64_t creationTime = 0, creationTxg = 0, guid = 0;
    std::string origin;          // clones: full name of the origin snapshot
    uint64_t originObject = 0;   // clones: the origin snapshot's dataset object
    uint64_t volsize = 0, volblocksize = 0;   // volumes and their snapshots
    bool inconsistent = false;
    bool hasAvailable = false;   // writable pools report available space
    uint64_t available = 0;
};

// A volume opened for reading (S12).
class VolumeReader {
public:
    uint64_t size() const { return m_size; }
    uint64_t blockSize() const { return m_blockSize; }
    // Bytes [offset, offset + out.size()) of the volume; must lie within size().
    Result<void> read(uint64_t offset, std::span<uint8_t> out);

private:
    friend class PoolView;
    VolumeReader(std::unique_ptr<dmu::ObjectSet> os, dmu::Dnode data, uint64_t size, uint64_t blockSize)
        : m_os(std::move(os)), m_data(std::move(data)), m_size(size), m_blockSize(blockSize) {}
    std::unique_ptr<dmu::ObjectSet> m_os;
    dmu::Dnode m_data;
    uint64_t m_size, m_blockSize;
};

class PoolView {
public:
    // Imports read-only (S08 §6.3): MOS, object directory, config, features,
    // DSL root.  Refuses pools with active features this library cannot read.
    static Result<std::unique_ptr<PoolView>> open(std::unique_ptr<pool::PoolReader> reader);

    const std::string& name() const { return m_name; }
    uint64_t guid() const { return m_guid; }
    uint64_t txg() const;
    uint64_t version() const { return m_version; }
    const NvList& config() const { return m_config; }        // the MOS config (authoritative)
    const codec::ImportCheck& featureCheck() const { return m_featureCheck; }
    // Feature name (or GUID when unknown) -> refcount, for read and write ZAPs.
    const std::map<std::string, uint64_t>& features() const { return m_features; }
    pool::PoolReader& reader() { return *m_reader; }
    dmu::BlockReader& blocks() { return *m_blocks; }
    dmu::ObjectSet& mos() { return *m_mos; }

    // Every filesystem, volume and snapshot (S18 §6.2), in walk order.
    Result<std::vector<DatasetInfo>> datasets();
    Result<DatasetInfo> dataset(const std::string& name);
    Result<std::unique_ptr<VolumeReader>> openVolume(const std::string& name);
    // The dataset's cache policies (primarycache, secondarycache, prefetch).
    cache::CacheHints cacheHints(const DatasetInfo& info);

private:
    PoolView() = default;
    Result<zap::Zap> zapObject(uint64_t object);
    Result<void> walk(uint64_t dirObj, const std::string& name, std::vector<DatasetInfo>& out);
    Result<DatasetInfo> describe(uint64_t dsObj, const std::string& name, bool snapshot);

    std::unique_ptr<pool::PoolReader> m_reader;
    std::unique_ptr<dmu::BlockReader> m_blocks;
    std::unique_ptr<dmu::ObjectSet> m_mos;
    std::string m_name;
    uint64_t m_guid = 0, m_version = 0, m_rootDir = 0, m_originSnapshot = 0;
    NvList m_config;
    codec::ImportCheck m_featureCheck;
    std::map<std::string, uint64_t> m_features;
};

} // namespace userzfs::dsl
