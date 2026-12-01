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
#include "properties.h"

#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <vector>

namespace userzfs::scan { class ScanEngine; class TrimEngine; }   // scan/scrub.h, scan/trim.h
namespace userzfs::zpl {   // zpl/zpl.h, zpl/zil.h
class Filesystem;
struct FsParams;
struct ZilHeader;
enum class SetattrConvention;
}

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
    WritableVolume(WritablePool& pool, std::string name, uint64_t dsObj, uint64_t size, uint32_t blockSize, bool ro,
                   uint64_t serial = 0)
        : m_pool(&pool), m_name(std::move(name)), m_dsObj(dsObj), m_size(size), m_blockSize(blockSize), m_readOnly(ro),
          m_serial(serial) {}
    WritablePool* m_pool;
    std::string m_name;            // follows renames and promotions (resolveHandle)
    [[maybe_unused]] uint64_t m_dsObj;
    uint64_t m_size;
    uint32_t m_blockSize;
    bool m_readOnly;
    uint64_t m_serial;             // the catalog entry this handle was opened on
};

// A filesystem (or a filesystem snapshot, read-only) open for the file
// layer (zpl/zpl.h; writable_fs.cpp).  Calls may come from several threads;
// they serialise on the pool, and each modifying call is done in the open
// txg (one operation, one txg).
class WritableFilesystem {
public:
    ~WritableFilesystem();
    const std::string& name() const { return m_name; }
    bool readOnly() const { return m_readOnly; }
    // Runs `fn` on the filesystem under the pool lock.  `modifies`: fn
    // changes the filesystem; `bytes` of new data count against the space a
    // dataset may still take (S20 §6.10) and the dirty-data limit.
    Result<void> run(const std::function<Result<void>(zpl::Filesystem&)>& fn, bool modifies, uint64_t bytes = 0);
    // Durability of everything done so far (fsync): commits the open txg
    // (no intent log is written, S17 §5.7).
    Result<void> commit();
    // Space: total and available bytes of the dataset, used bytes.
    struct Space {
        uint64_t used = 0, available = 0, referenced = 0;
    };
    Result<Space> space();

private:
    friend class WritablePool;
    WritableFilesystem(WritablePool& pool, std::string name, uint64_t serial, bool ro);
    WritablePool* m_pool;
    std::string m_name;
    uint64_t m_serial;
    bool m_readOnly;
    std::unique_ptr<zpl::Filesystem> m_fs;
    uint64_t m_instance = 0, m_propGen = ~uint64_t(0);
    std::unique_ptr<dmu::ObjectSet> m_snapOs;           // snapshots: read through the read-only adapter
    std::unique_ptr<write::ObjectWriter> m_snapObjects;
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
    // §5.8 in one txg); filesystems too (no snapshots, no children).
    Result<void> destroyVolume(const std::string& name);

    // --- filesystems (writable_fs.cpp; S18 §6.6, S33 §5.2) ---------------
    struct FilesystemOptions {
        std::vector<std::pair<std::string, std::string>> props;   // -o; normalization, utf8only, casesensitivity included
        bool parents = false;                                      // -p
    };
    Result<void> createFilesystem(const std::string& name, const FilesystemOptions& opts);
    // A filesystem head (readOnly as asked) or a filesystem snapshot (always
    // read-only).  A head whose intent log holds records that were never
    // replayed opens read-only only (S17 §5.5).
    Result<std::unique_ptr<WritableFilesystem>> openFilesystem(const std::string& name, bool readOnly);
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
    // zfs rename of a filesystem or volume, in place or to another parent
    // (S18 §6.18); rename_promote.cpp.
    Result<void> renameDataset(const std::string& from, const std::string& to);
    // zfs rename ds@s ds@t; recursive: snapshot s of ds and of every
    // descendant, all or nothing in one txg (S18 §6.19).
    Result<void> renameSnapshot(const std::string& from, const std::string& to, bool recursive);
    // zfs promote of a clone (S18 §6.16).
    Result<void> promote(const std::string& clone);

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

    // --- history, scrub, trim (history.cpp, scan/) -----------------------
    // Pool history (S08 §3.6): a command record ("zpool scrub tank"), and an
    // internal record (operation, detail; dsname/dsid for dataset records)
    // in the open txg.  Both take the pool lock; code that already holds it
    // calls logInternalLocked.
    Result<void> logCommand(const std::string& command);
    Result<void> logInternal(const std::string& operation, const std::string& detail,
                             const std::string& dsname = {}, uint64_t dsid = 0);
    // Every record, oldest first.
    Result<std::vector<NvList>> history();
    // The scrub (S22) and trim (S23) engines; they live as long as the pool.
    scan::ScanEngine& scanEngine() { return *m_scan; }
    // The pool's cache domain (ARC buffers, prefetch streams, cache devices).
    cache::Domain* cacheDomain() { return m_blocks ? m_blocks->cache() : nullptr; }
    scan::TrimEngine& trimEngine() { return *m_trim; }

    // --- properties (S20; property_writer.cpp) ---------------------------
    // zfs create -V with options: a non-sparse volume gets refreservation =
    // auto(V, B) (S20 §6.11); `props` are stored as local values.
    struct VolumeOptions {
        bool sparse = true;
        std::vector<std::pair<std::string, std::string>> props;
    };
    Result<void> createVolume(const std::string& name, uint64_t volsize, uint32_t volblocksize, const VolumeOptions& opts);
    // zfs get (names empty or {"all"}: every property).
    Result<std::vector<props::PropValue>> getProperties(const std::string& dataset, const std::vector<std::string>& names);
    // zfs set prop=value...: all checked first, then applied (S20 §6.2, §6.6).
    Result<void> setProperties(const std::string& dataset, const std::vector<std::pair<std::string, std::string>>& values);
    // zfs inherit [-r] [-S] (S20 §6.2): received = revert to the received value.
    Result<void> inheritProperty(const std::string& dataset, const std::string& prop, bool recursive, bool received);
    // zpool get / zpool set (S20 §6.14).  `health` is the vdev tree's state.
    Result<std::vector<props::PropValue>> poolProperties(const std::vector<std::string>& names, const std::string& health);
    Result<void> setPoolProperties(const std::vector<std::pair<std::string, std::string>>& values);
    // zpool upgrade: enables every feature this library knows (S03 §5.1),
    // never activating any beyond the activate-on-enable ones.  Returns the
    // short names newly enabled.
    Result<std::vector<std::string>> upgradeFeatures();

    // --- cache devices (S27; l2cache.cpp) --------------------------------
    // zpool add POOL cache DEV...: auxiliary labels (S27 §3.2), the MOS
    // `l2cache` list (§3.1) rewritten in one txg, then each device opened
    // for the ARC (header, rebuild; §5.1, §5.3).  A device with a pool
    // member label needs `force`.
    Result<void> addCacheDevices(const std::vector<std::string>& specs, bool force);
    // zpool remove POOL DEV of a cache device, by path, last path component
    // or GUID (§5.2): the list is rewritten, the device's labels and header
    // are left alone.
    Result<void> removeCacheDevice(const std::string& spec);
    // Feature short name -> "disabled" / "enabled" / "active".
    std::vector<std::pair<std::string, std::string>> featureStates();

private:
    class PropMos;   // properties' MOS reader (property_writer.cpp)
    friend class WritableVolume;
    friend class WritableFilesystem;
    friend struct RenamePromote;   // rename_promote.cpp
    friend class scan::ScanEngine;   // scan/scrub.cpp
    friend class scan::TrimEngine;   // scan/trim.cpp
    // History (history.cpp).
    Result<void> logInternalLocked(const std::string& operation, const std::string& detail,
                                   const std::string& dsname = {}, uint64_t dsid = 0);
    Result<void> historyAppendLocked(const NvList& record);
    Result<uint64_t> historyObjectLocked(bool createIfMissing);
    static std::string creationHistoryText();
    // Scrub and trim engines (scan/background.cpp): created with the pool
    // (resume = continue what an import finds recorded), stopped before export.
    void startBackgroundWork(bool resume);
    void stopBackgroundWork();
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
        // Identity of the catalog entry; kept when a rename or promotion
        // changes `name` (open volume handles follow it).
        inline static std::atomic<uint64_t> s_nextSerial{1};
        uint64_t serial = s_nextSerial++;
        uint64_t volsize = 0;   // volumes: current size once known (property_writer.cpp)
        // Filesystems (writable_fs.cpp): an intent log with records never
        // replayed (S17 §5.5) blocks writes; the delete queue is drained
        // on the first modification after import (S33 §5.4).
        bool zilBlocked = false;
        std::string zilDetail;
        bool drained = false;
    };
    // The entry a volume handle was opened on, under its current name
    // (updates `name`); null when it is gone (rename_promote.cpp).
    Dataset* resolveHandle(std::string& name, uint64_t serial);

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
    // With refresv R > 0 the directory's own used changes by the
    // refreservation-adjusted Δ of S16 §5.9.2 (u0 = head unique before).
    Result<void> chargeDirectory(uint64_t dirObj, int64_t used, int64_t comp, int64_t uncomp, bool headBorn,
                                 uint64_t refresv = 0, uint64_t u0 = 0);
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
    // --- filesystems (writable_fs.cpp) ---
    uint64_t m_propGeneration = 0;   // bumped by refreshPolicies (property changes)
    Result<zpl::FsParams> fsParamsLocked(Dataset& d);
    std::optional<uint64_t> zplPropertyLocked(uint64_t dsObj, const std::string& prop);
    // userquota@… / userused@… and the other S37 names (writable_fs.cpp):
    // nullopt when `name` is not one of them.
    std::optional<Result<props::PropValue>> quotaPropertyGetLocked(Dataset& d, const std::string& name);
    std::optional<Result<void>> quotaPropertySetLocked(Dataset& d, const std::string& name, const std::string& value);
    Result<uint64_t> propertyNumberLocked(Dataset& d, const std::string& name);   // property_writer.cpp
    // --- intent logs (intent_log.cpp; S17 §5.4–5.6) ---
    std::function<Result<std::vector<uint8_t>>(const format::BlockPointer&)> rawLogReader();
    zpl::SetattrConvention setattrConventionLocked();
    Result<uint64_t> claimIntentLogsLocked();   // returns the highest birth claimed
    Result<void> freeIntentLogBlocksLocked(const zpl::ZilHeader& h);
    Result<void> deactivateZilSaXattrLocked(uint64_t dsObj);
    Result<void> destroyIntentLogLocked(Dataset& d, bool keepFirst);
    Result<void> replayIntentLogLocked(Dataset& d, zpl::Filesystem* fs);
    Result<void> prepareForWriteLocked(Dataset& d, zpl::Filesystem* fs);
    Result<void> resetIntentLogHeaderLocked(Dataset& d);
    Result<void> freeLogOfRootLocked(const format::BlockPointer& rootBp);
    void applyAccountingMode(Dataset& d);
    Result<void> createFilesystemLocked(const std::string& name, const FilesystemOptions& opts);
    uint64_t m_state = 0;          // pool state written to the config (0 active, 1 exported)
    std::string m_hostname;

    // --- properties (property_writer.cpp) ---
    std::string m_cachefile;       // pool `cachefile` (never stored, S20 §6.14)
    // --- cache devices (l2cache.cpp) ---
    std::vector<NvList> m_l2cache;   // the MOS l2cache list (S27 §3.1)
    uint64_t m_l2cacheObj = 0;
    std::vector<std::string> m_searchedDevices;   // devices the import looked at (cache devices that moved)
    void loadCacheDevices();          // import: open the listed devices (failures never fail the import)
    Result<void> writeL2cacheLocked();
    uint64_t m_loadGuid = 0;
    props::PoolContext propContext();
    props::DatasetRef propRef(Dataset& d);
    Result<void> setPropertiesLocked(Dataset& d, const std::vector<std::pair<std::string, std::string>>& values);
    Result<void> applyDatasetPolicy(Dataset& d);
    Result<void> refreshPolicies();
    bool featureEnabled(const std::string& name) const;
    Result<void> enableFeatureLocked(const std::string& name, std::vector<std::string>& enabled);
    // Effective refreservation of a head (S20 §6.9; 0 for none).
    uint64_t refreservationOf(uint64_t dirObj);
    // Directory used +delta into breakdown[bucket], propagated (S16 §5.9.6).
    Result<void> addDirUsed(uint64_t dirObj, int64_t delta, int bucket);
    // breakdown[4] after the head's unique changed (S16 §5.9.7).
    Result<void> refreservationUniqueChanged(uint64_t dirObj, uint64_t uniqueBefore, uint64_t uniqueAfter);
    Result<void> setReservationField(uint64_t dirObj, uint64_t v);
    // Per-dataset features (S03 §5.4, S18 §6.8).
    Result<std::map<std::string, uint64_t>> datasetFeatureEntries(uint64_t dsObj);
    Result<void> activateDatasetFeature(uint64_t dsObj, const std::string& feature);
    Result<void> copyDatasetFeatures(uint64_t fromDs, uint64_t toDs);
    Result<void> dropDatasetFeatures(uint64_t dsObj);
    Result<void> matchDatasetFeatures(uint64_t dsObj, uint64_t likeDs);
    Result<void> activateBornFeatures(Dataset& d);
    Result<void> touchSnapshotsChanged(uint64_t dirObj);
    Result<void> releaseExtendedDir(uint64_t dirObj);
    bool extendedObjectHandled(uint64_t obj);
    // Snapshot refreservation room (S18 §6.10.1) and rollback checks (§6.14.1).
    Result<void> snapshotPropertyCheck(Dataset& head);
    Result<void> rollbackPropertyCheck(Dataset& head, uint64_t snapObj);
    void propertyInvariants(std::vector<std::string>& bad);
    Result<void> logPropertyChange(const std::string& op, const std::string& text, const std::string& dsname, uint64_t dsid);
    // Bytes a head may still take (S20 §6.10 `available`); limits cached per
    // catalog entry, dropped when properties change.
    uint64_t writeRoom(Dataset& d);
    std::map<uint64_t, std::pair<uint64_t, uint64_t>> m_limitCache;   // serial -> (refreservation, refquota)

    // --- scrub and trim engines (scan/background.cpp) ---
    // Keep these the last members: they are destroyed first, which joins
    // their threads while the rest of the pool still exists.
    struct EngineDeleter {
        void operator()(scan::ScanEngine* e) const;
        void operator()(scan::TrimEngine* e) const;
    };
    std::unique_ptr<scan::ScanEngine, EngineDeleter> m_scan;
    std::unique_ptr<scan::TrimEngine, EngineDeleter> m_trim;
};

} // namespace userzfs::dsl
