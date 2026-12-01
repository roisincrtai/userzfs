// pools.h — imported pools of userzfsd and the zpool/zfs commands that act
// on them.
#pragma once

#include "config.h"
#include "json.h"
#include "userzfs.h"
#include "volume_io.h"
#include "smbfs/vfs.h"

#include <atomic>
#include <condition_variable>
#include <map>
#include <mutex>
#include <thread>
#include <optional>
#include <string>
#include <vector>

namespace userzfs::daemon {

class PoolManager {
public:
    explicit PoolManager(const Config& config);
    ~PoolManager();

    // Imports the pools the configuration names (pools: import: true).
    void importConfigured();
    // Closes every imported pool.
    void exportAll();

    // zpool <sub> argv... and zfs <sub> argv...; nullopt = not handled here.
    std::optional<json::Value> zpool(const std::string& sub, const std::vector<std::string>& argv);
    std::optional<json::Value> zfs(const std::string& sub, const std::vector<std::string>& argv);

    // Opens a volume for the iSCSI and NBD services (VolumeOpener).  Volumes
    // of pools imported read-write are served writable unless readOnly.
    bool openVolume(const std::string& name, bool readOnly, VolumeIo& out, std::string& error);
    // Opens a filesystem dataset (or a filesystem snapshot, read-only) for
    // the SMB service (pools_fs.cpp).  Counts as served like a volume.
    std::shared_ptr<smb::Vfs> openFilesystem(const std::string& dataset, bool readOnly, std::string& error);

    // Names of the imported pools (daemon.status).
    std::vector<std::string> imported() const;
    // A pool's status document (uzfs_pool_info), or null.
    json::Value info(const std::string& pool) const;
    // Appends the command record of a successful administrative command to
    // the history of the pool it acts on (pools_scan.cpp).
    void logHistory(const std::string& group, const std::string& sub, const std::vector<std::string>& argv,
                    const json::Value& result);
    // Cache devices of every imported pool, each with its "pool".
    json::Value cacheDevices() const;
    // Why a configured pool is not imported (empty if it is or was not tried).
    std::string importError(const std::string& pool) const;

private:
    // Device specs for an import: the -d locations, or the scan list plus the
    // devices of configured pools.  Folders contribute their plausible vdev
    // files (one level deep); /dev is never swept.
    std::vector<std::string> deviceSpecs(const std::vector<std::string>& dirs) const;
    static std::vector<std::string> partitionsOf(const std::string& wholeDisk);
    json::Value import(const std::vector<std::string>& argv);
    json::Value datasets(const std::string& pool) const;   // array of dataset objects
    json::Value create(const std::vector<std::string>& argv);
    json::Value zfsCreate(const std::vector<std::string>& argv);
    json::Value zfsDestroy(const std::vector<std::string>& argv);
    void syncLoop();
    // zpool scrub / trim / clear / wait / history / events (pools_scan.cpp).
    std::optional<json::Value> zpoolScan(const std::string& sub, const std::vector<std::string>& argv);
    void mergeScanStatus(json::Value& doc, uzfs_pool_t* pool) const;   // caller holds m_mutex
    uzfs_pool_t* poolFor(const std::string& name, bool needWritable, json::Value& error) const;   // ditto
    json::Value waitFor(const std::string& name, const std::string& activity);
    // zfs get / set / inherit and zpool get / set / upgrade (pools_props.cpp).
    std::optional<json::Value> zpoolProps(const std::string& sub, const std::vector<std::string>& argv);
    std::optional<json::Value> zfsProps(const std::string& sub, const std::vector<std::string>& argv);
    // zpool add/remove of cache devices (cache_cmds.cpp).
    std::optional<json::Value> zpoolCache(const std::string& sub, const std::vector<std::string>& argv);
    json::Value cacheDevicesOf(uzfs_pool_t* pool) const;   // caller holds m_mutex

    const Config& m_config;
    mutable std::mutex m_mutex;
    std::map<std::string, uzfs_pool_t*> m_pools;
    std::map<std::string, int> m_servedVolumes;   // pool -> volumes open in services
    std::map<std::string, std::string> m_importErrors;   // configured pool -> why it is not imported
    std::map<std::string, bool> m_writable;       // pool -> imported read-write
    std::map<std::string, int> m_servedNames;     // volume -> handles open in services
    // Periodic txg sync of writable pools (every 5 s).
    std::thread m_syncThread;
    std::mutex m_syncMutex;
    std::condition_variable m_syncCv;
    bool m_stopSync = false;
};

} // namespace userzfs::daemon
