// pools.h — imported pools of userzfsd and the zpool/zfs commands that act
// on them (milestone M1: read-only).
#pragma once

#include "config.h"
#include "json.h"
#include "userzfs.h"
#include "volume_io.h"

#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace userzfs::daemon {

class PoolManager {
public:
    explicit PoolManager(const Config& config) : m_config(config) {}
    ~PoolManager();

    // Imports the pools the configuration names (pools: import: true).
    void importConfigured();
    // Closes every imported pool.
    void exportAll();

    // zpool <sub> argv... and zfs <sub> argv...; nullopt = not handled here.
    std::optional<json::Value> zpool(const std::string& sub, const std::vector<std::string>& argv);
    std::optional<json::Value> zfs(const std::string& sub, const std::vector<std::string>& argv);

    // Opens a volume for the iSCSI and NBD services (VolumeOpener).  Volumes
    // are served read-only until the write path exists.
    bool openVolume(const std::string& name, bool readOnly, VolumeIo& out, std::string& error);

    // Names of the imported pools (daemon.status).
    std::vector<std::string> imported() const;
    // A pool's status document (uzfs_pool_info), or null.
    json::Value info(const std::string& pool) const;

private:
    // Device specs for an import: the -d locations, or the scan list plus the
    // devices of configured pools.  Folders contribute their plausible vdev
    // files (one level deep); /dev is never swept.
    std::vector<std::string> deviceSpecs(const std::vector<std::string>& dirs) const;
    json::Value import(const std::vector<std::string>& argv);
    json::Value datasets(const std::string& pool) const;   // array of dataset objects

    const Config& m_config;
    mutable std::mutex m_mutex;
    std::map<std::string, uzfs_pool_t*> m_pools;
    std::map<std::string, int> m_servedVolumes;   // pool -> volumes open in services
};

} // namespace userzfs::daemon
