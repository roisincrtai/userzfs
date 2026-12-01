// pools_fs.cpp — filesystem datasets served over SMB (zfs_vfs.cpp).
#include "pools.h"

#include "logger.h"
#include "zfs_vfs.h"

namespace userzfs::daemon {

using json::Value;

std::shared_ptr<smb::Vfs> PoolManager::openFilesystem(const std::string& dataset, bool readOnly, std::string& error) {
    const std::string pool = dataset.substr(0, dataset.find_first_of("/@"));
    uzfs_pool_t* handle = nullptr;
    bool writable = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto it = m_pools.find(pool);
        if (it == m_pools.end()) {
            error = "pool " + pool + " is not imported";
            return nullptr;
        }
        handle = it->second;
        writable = !readOnly && m_writable[pool] && dataset.find('@') == std::string::npos;
        ++m_servedVolumes[pool];
        ++m_servedNames[dataset];
    }
    // The snapshots of the dataset, for .zfs/snapshot (S33 §5.5).
    SnapshotLister lister = [this, handle, dataset]() {
        std::vector<std::pair<std::string, uint64_t>> out;
        std::lock_guard<std::mutex> lock(m_mutex);
        char* text = nullptr;
        if (uzfs_pool_datasets(handle, &text) != UZFS_OK) return out;
        Value doc = Value::parse(text ? text : "{}");
        uzfs_free(text);
        for (const Value& d : doc.get("datasets").items()) {
            const std::string& n = d.get("name").asString();
            if (n.rfind(dataset + "@", 0) == 0) out.emplace_back(n.substr(dataset.size() + 1), uint64_t(d.get("objsetid").asInt()));
        }
        return out;
    };
    auto onClose = [this, pool, dataset]() {
        std::lock_guard<std::mutex> l(m_mutex);
        if (--m_servedVolumes[pool] <= 0) m_servedVolumes.erase(pool);
        if (--m_servedNames[dataset] <= 0) m_servedNames.erase(dataset);
    };
    auto vfs = makeZfsVfs(handle, dataset, !writable, lister, onClose, error);
    if (!vfs) return nullptr;
    logInfo("smb", dataset + ": filesystem opened for serving" + std::string(vfs->readOnly() ? " (read-only)" : ""));
    return vfs;
}

} // namespace userzfs::daemon
