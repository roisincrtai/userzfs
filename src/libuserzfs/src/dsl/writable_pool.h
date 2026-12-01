// writable_pool.h — a pool open for writing: creation (S18 §6.5), volumes
// (§6.6–6.7), the txg sync loop with DSL accounting (S16 §5.6, §5.9) and the
// commit (S16 §5.7).  Version 1: pools at version 5000 with no features
// enabled, one writer, synchronous sync.
#pragma once

#include "../codec/nvlist.h"
#include "../dmu/block_reader.h"
#include "../pool/pool_reader.h"
#include "../pool/pool_writer.h"
#include "../space/space_manager.h"
#include "../write/object_writer.h"
#include "deadlist.h"
#include "dsl_records.h"
#include "pool_view.h"

#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <vector>

namespace userzfs::dsl {

struct CreateOptions {
    std::string name;
    std::vector<pool::TopLevelSpec> tops;
    uint32_t ashift = 0;            // 0: from the devices
    bool force = false;
    std::string hostname;           // empty: this host's name
};

class WritablePool;

// A volume open for reading and writing.  Calls may come from several
// threads; they serialise on the pool.
class WritableVolume {
public:
    ~WritableVolume();
    uint64_t size() const { return m_size; }
    uint32_t blockSize() const { return m_blockSize; }
    bool readOnly() const { return m_readOnly; }
    Result<void> read(uint64_t offset, std::span<uint8_t> out);
    Result<void> write(uint64_t offset, std::span<const uint8_t> data);
    // Commits everything written so far (a txg sync).
    Result<void> flush();

private:
    friend class WritablePool;
    WritableVolume(WritablePool& pool, std::string name, uint64_t dsObj, uint64_t size, uint32_t blockSize, bool ro)
        : m_pool(&pool), m_name(std::move(name)), m_dsObj(dsObj), m_size(size), m_blockSize(blockSize), m_readOnly(ro) {}
    WritablePool* m_pool;
    std::string m_name;
    [[maybe_unused]] uint64_t m_dsObj;
    uint64_t m_size;
    uint32_t m_blockSize;
    bool m_readOnly;
};

class WritablePool {
public:
    ~WritablePool();

    // zpool create: builds the vdev tree, writes labels, creates the MOS and
    // DSL of txg 4 and commits it.
    static Result<std::unique_ptr<WritablePool>> create(const CreateOptions& options);
    // Read-write import of an existing pool (version 5000, no features):
    // opens the candidate's devices read-write.
    static Result<std::unique_ptr<WritablePool>> open(const pool::PoolCandidate& candidate);

    const std::string& name() const { return m_name; }
    uint64_t guid() const { return m_guid; }
    uint64_t lastTxg() const { return m_lastTxg; }
    vdev::Vdev& root() { return *m_root; }
    const NvList& config() const { return m_config; }
    space::SpaceStats spaceStats() const;
    // Space available to datasets (S13 §4.9): deflated normal class space
    // minus slop, deferred frees and everything charged to the root directory.
    uint64_t availableBytes();

    // zfs create -V: a volume `name` (pool/a/b) of `volsize` bytes.
    Result<void> createVolume(const std::string& name, uint64_t volsize, uint32_t volblocksize);
    Result<std::unique_ptr<WritableVolume>> openVolume(const std::string& name, bool readOnly);
    // zfs destroy of a volume or a volume clone without snapshots (S19 §5.7,
    // §5.8 in one txg).
    Result<void> destroyVolume(const std::string& name);
    // zfs snapshot ds@s (S18 §6.10, S19 §5.5).
    Result<void> createSnapshot(const std::string& name);
    // Several snapshots in one txg (§6.10.7): all are checked first, then
    // created together, or none is.
    Result<void> createSnapshots(const std::vector<std::string>& names);
    // zfs destroy ds@s (S18 §6.12, S19 §5.6).
    Result<void> destroySnapshot(const std::string& name);
    // zfs destroy -d: destroy now, or mark for deferred destroy when held or
    // cloned (S18 §6.12.2).
    Result<void> destroySnapshotDeferred(const std::string& name);
    // zfs hold / release / holds (S18 §6.12.5).
    Result<void> hold(const std::string& snapshot, const std::string& tag);
    Result<void> release(const std::string& snapshot, const std::string& tag);
    Result<std::vector<std::pair<std::string, uint64_t>>> holds(const std::string& snapshot);
    // zfs rollback ds@s to the newest snapshot (S18 §6.14).
    Result<void> rollback(const std::string& snapshot);
    // zfs clone ds@s pool/new (S18 §6.15).
    Result<void> cloneSnapshot(const std::string& snapshot, const std::string& target);

    // Syncs and commits the open txg if anything changed.
    Result<void> sync();
    // Syncs, then writes the labels with state "exported" (S05 §7.1).
    // Nothing may be used afterwards.
    Result<void> exportPool();
    // zpool destroy: like export, with the labels marked destroyed (state 2).
    Result<void> destroyPool();

    // Checks the DSL identities of S16 §5.9.7 and S19 §6 on the current
    // (synced) state; returns one line per violation.
    Result<std::vector<std::string>> checkInvariants();

    // Datasets as the read-only view describes them (names, kinds, space).
    Result<std::vector<DatasetInfo>> datasets();

private:
    friend class WritableVolume;
    WritablePool() = default;

    struct Dataset {
        std::string name;
        uint64_t dirObj = 0, dsObj = 0;
        bool snapshot = false;
        uint64_t objsetType = 0;
        std::unique_ptr<write::WritableObjectSet> os;   // opened on first write
        uint64_t pendingBytes = 0;
        // Blocks killed by the last sync that the previous snapshot still
        // references (S16 §5.9.3 case B): they go to the deadlist.
        uint64_t prevSnapTxg = 0;
        std::vector<format::BlockPointer> killedHeld;
    };

    // Creation steps.
    Result<uint64_t> newDirectory(uint64_t parent, const std::string& name);
    Result<uint64_t> newDataset(uint64_t dir, uint64_t originSnap, uint64_t creationTxg);
    Result<uint64_t> newDeadlist(bool withKeyZero);
    Result<uint64_t> newBpobj(uint32_t blockSize, bool compressionOff);
    Result<void> addHexKey(uint64_t zapObj, uint64_t value);
    Result<void> writeConfigObject();
    NvList buildPoolConfig() const;

    // Records (through the MOS writer: dirty state included).
    Result<DirRecord> dir(uint64_t obj);
    Result<void> putDir(uint64_t obj, const DirRecord& r);
    Result<DatasetRecord> ds(uint64_t obj);
    Result<void> putDs(uint64_t obj, const DatasetRecord& r);
    Result<uint64_t> zapLookup(uint64_t zapObj, const std::string& name);
    Result<void> zapForEach(uint64_t zapObj, const std::function<void(const std::string&, uint64_t)>& fn);

    // Accounting (S16 §5.9).
    Result<void> chargeDirectory(uint64_t dirObj, int64_t used, int64_t comp, int64_t uncomp, bool headBorn);
    Result<void> loadCatalog();
    Dataset* findDataset(const std::string& name);
    Result<write::WritableObjectSet*> objsetFor(Dataset& d);
    void installKillHandler(Dataset& d);
    Result<void> syncDataset(Dataset& d, uint64_t txg);
    Result<void> processFreeBpobj(uint64_t txg);
    Result<DatasetInfo> describe(Dataset& d);

    Result<void> syncLocked();
    Result<void> processSyncBplist(uint64_t txg);
    // Blocks of the tree under `bp` with allocation birth > minBirth.
    Result<void> collectTree(const format::BlockPointer& bp, std::vector<format::BlockPointer>& out, uint64_t minBirth = 0);
    Result<void> snapshotCheck(const std::string& name);
    Result<void> destroySnapshotLocked(const std::string& name);
    Result<void> snapshotApply(const std::string& name, uint64_t creationTime);
    Result<void> removeKeyFromClones(uint64_t dirObj, uint64_t key, uint64_t afterTxg);
    Result<void> commit(uint64_t txg, const format::BlockPointer& rootBp, bool configChanged);

    std::mutex m_mutex;
    std::string m_name;
    uint64_t m_guid = 0;
    uint64_t m_lastTxg = 0;        // last committed txg
    uint64_t m_openTxg = 0;        // txg being filled
    std::unique_ptr<pool::PoolReader> m_reader;   // open(): owns the vdev tree
    std::unique_ptr<vdev::Vdev> m_ownRoot;        // create(): owns the vdev tree
    vdev::Vdev* m_root = nullptr;
    std::unique_ptr<dmu::DvaSource> m_source;
    std::unique_ptr<dmu::BlockReader> m_blocks;
    std::unique_ptr<space::SpaceManager> m_space;
    std::unique_ptr<write::BlockWriter> m_writer;
    std::unique_ptr<write::WritableObjectSet> m_mos;
    NvList m_config;               // the pool configuration (MOS form)
    NvList m_vdevTree;
    bool m_configDirty = false;
    bool m_newPool = false;
    uint64_t m_configObj = 0;
    uint64_t m_syncBplist = 0;     // object of sync_bplist (S16 §5.5.3)
    uint64_t m_freeBpobj = 0;      // object of free_bpobj (S16 §5.5.4)
    uint64_t m_rootDir = 0, m_mosDir = 0, m_freeDir = 0, m_originDir = 0, m_originSnap = 0;
    std::map<std::string, std::unique_ptr<Dataset>> m_datasets;
    // Features (S03): GUID -> refcount, and whether it lives in features_for_read.
    struct FeatureState { uint64_t refcount = 0; bool forRead = false; };
    std::map<std::string, FeatureState> m_features;
    uint64_t m_featuresForRead = 0, m_featuresForWrite = 0;
    SharedEmpty m_empty;          // empty_bpobj (S16 3.5)
    Result<void> applyFeatureChanges();
    Result<void> featureAdd(const std::string& name, int64_t delta);
    bool featureActive(const std::string& name) const;
    Result<void> requireDatasetOpsSupported(const std::string& what, const std::vector<uint64_t>& objects);
    // $MOS charges waiting for the next pass (S16 §5.6 rule 6).
    int64_t m_mosUsed = 0, m_mosComp = 0;
    bool m_adminDirty = false;     // DSL changes in the open txg
    bool m_exported = false;
    uint64_t m_state = 0;          // pool state written to the config (0 active, 1 exported)
    std::string m_hostname;
};

} // namespace userzfs::dsl
