#include "lun_manager.h"
#include <mutex>
#include <set>
#include <algorithm>

LunManager::LunManager(DiskManager* diskManager)
    : m_diskManager(diskManager)
{
}

LunManager::~LunManager()
{
    std::unique_lock lock(m_lock);
    m_luns.clear();
}

bool LunManager::addLun(uint64_t lunId, const std::string& diskId,
                         bool readOnly, const std::string& alias)
{
    std::unique_lock locker(m_lock);

    if (m_luns.find(lunId) != m_luns.end()) {
        return false;
    }

    // Enforce unique disk-per-LUN: a disk can only be assigned to one LUN
    // within this target. Prevents data corruption from concurrent I/O through
    // multiple LUN paths to the same backing store.
    for (const auto& entry : m_luns) {
        if (entry.second.diskId == diskId) {
            if (onIOError) {
                onIOError(lunId, "Disk '" + diskId + "' is already assigned to LUN " + std::to_string(entry.first));
            }
            return false;
        }
    }

    // Verify the disk exists in DiskManager
    if (!m_diskManager->diskExists(diskId)) {
        if (onIOError) {
            onIOError(lunId, "Disk '" + diskId + "' not found");
        }
        return false;
    }

    LunEntry entry;
    entry.lunId = lunId;
    entry.diskId = diskId;
    entry.readOnly = readOnly;
    entry.alias = alias;
    entry.online = true;

    m_luns.insert({lunId, entry});
    locker.unlock();

    if (onLunAdded) onLunAdded(lunId);

    return true;
}

bool LunManager::removeLun(uint64_t lunId)
{
    std::unique_lock locker(m_lock);

    auto it = m_luns.find(lunId);
    if (it == m_luns.end()) {
        return false;
    }

    m_luns.erase(it);
    locker.unlock();

    if (onLunRemoved) onLunRemoved(lunId);

    return true;
}

void LunManager::setLunOnline(uint64_t lunId, bool online)
{
    std::unique_lock locker(m_lock);

    auto it = m_luns.find(lunId);
    if (it == m_luns.end()) {
        return;
    }

    if (it->second.online != online) {
        it->second.online = online;
        locker.unlock();

        if (onLunStateChanged) onLunStateChanged(lunId, online);
    }
}

bool LunManager::lunExists(uint64_t lunId) const
{
    std::shared_lock locker(m_lock);
    return m_luns.find(lunId) != m_luns.end();
}

bool LunManager::lunOnline(uint64_t lunId) const
{
    std::shared_lock locker(m_lock);
    auto it = m_luns.find(lunId);
    if (it == m_luns.end()) {
        return false;
    }
    return it->second.online;
}

int LunManager::lunCount() const
{
    std::shared_lock locker(m_lock);
    return static_cast<int>(m_luns.size());
}

std::vector<uint64_t> LunManager::allLuns() const
{
    std::shared_lock locker(m_lock);
    std::vector<uint64_t> result;
    for (const auto& entry : m_luns) {
        result.push_back(entry.first);
    }
    return result;
}

LunInfo LunManager::lunInfo(uint64_t lunId) const
{
    std::string diskId;
    {
        std::shared_lock locker(m_lock);
        auto it = m_luns.find(lunId);
        if (it == m_luns.end()) {
            return LunInfo();
        }

        const LunEntry& entry = it->second;
        diskId = entry.diskId;

        LunInfo info;
        info.lunId = entry.lunId;
        info.diskId = entry.diskId;
        info.readOnly = entry.readOnly;
        info.alias = entry.alias;
        info.online = entry.online;
        // Will fill in disk info below
    }

    // Resolve disk info from DiskManager (outside lock)
    DiskInfo dinfo = m_diskManager->diskInfo(diskId);
    LunInfo result;
    result.lunId = lunId;
    result.diskId = diskId;
    result.filePath = dinfo.filePath;
    result.sizeBytes = dinfo.sizeBytes;
    result.blockSize = dinfo.blockSize;

    return result;
}

std::vector<LunInfo> LunManager::allLunInfo() const
{
    std::shared_lock locker(m_lock);
    std::vector<LunInfo> result;
    for (const auto& entry : m_luns) {
        result.push_back(lunInfo(entry.first));
    }
    return result;
}

std::string LunManager::lunDiskId(uint64_t lunId) const
{
    std::shared_lock locker(m_lock);
    auto it = m_luns.find(lunId);
    if (it == m_luns.end()) {
        return "";
    }
    return it->second.diskId;
}

bool LunManager::isDiskAssigned(const std::string& diskId) const
{
    std::shared_lock locker(m_lock);
    for (const auto& entry : m_luns) {
        if (entry.second.diskId == diskId)
            return true;
    }
    return false;
}

std::vector<uint8_t> LunManager::readBlocks(uint64_t lunId, uint64_t lba, uint32_t count)
{
    std::string diskId;
    bool online = false;
    {
        std::shared_lock locker(m_lock);
        auto it = m_luns.find(lunId);
        if (it == m_luns.end()) {
            return std::vector<uint8_t>();
        }

        diskId = it->second.diskId;
        online = it->second.online;
    }

    if (!online) {
        return std::vector<uint8_t>();
    }

    VirtualDiskStore* store = m_diskManager->diskStore(diskId);
    if (!store) {
        return std::vector<uint8_t>();
    }

    return store->readBlocks(lba, count);
}

bool LunManager::writeBlocks(uint64_t lunId, uint64_t lba, const std::vector<uint8_t>& data)
{
    std::string diskId;
    bool online = false;
    bool readOnly = false;
    {
        std::shared_lock locker(m_lock);
        auto it = m_luns.find(lunId);
        if (it == m_luns.end()) {
            return false;
        }

        diskId = it->second.diskId;
        online = it->second.online;
        readOnly = it->second.readOnly;
    }

    if (!online) {
        return false;
    }

    if (readOnly) {
        if (onIOError) {
            onIOError(lunId, "LUN is read-only");
        }
        return false;
    }

    VirtualDiskStore* store = m_diskManager->diskStore(diskId);
    if (!store) {
        return false;
    }

    return store->writeBlocks(lba, data);
}

DiskType LunManager::lunDiskType(uint64_t lunId) const
{
    std::string diskId;
    {
        std::shared_lock locker(m_lock);
        auto it = m_luns.find(lunId);
        if (it == m_luns.end()) {
            return DiskType_VirtualDisk;
        }
        diskId = it->second.diskId;
    }

    VirtualDiskStore* store = m_diskManager->diskStore(diskId);
    if (!store) {
        return DiskType_VirtualDisk;
    }
    return store->diskType();
}

bool LunManager::lunIsReadOnly(uint64_t lunId) const
{
    std::string diskId;
    bool lunReadOnly = false;
    {
        std::shared_lock locker(m_lock);
        auto it = m_luns.find(lunId);
        if (it == m_luns.end()) {
            return false;
        }
        diskId = it->second.diskId;
        lunReadOnly = it->second.readOnly;
    }

    if (lunReadOnly) {
        return true;
    }

    VirtualDiskStore* store = m_diskManager->diskStore(diskId);
    if (store && store->isReadOnly()) {
        return true;
    }
    return false;
}

uint32_t LunManager::blockSize(uint64_t lunId) const
{
    std::string diskId;
    {
        std::shared_lock locker(m_lock);
        auto it = m_luns.find(lunId);
        if (it == m_luns.end()) {
            return 0;
        }
        diskId = it->second.diskId;
    }

    VirtualDiskStore* store = m_diskManager->diskStore(diskId);
    if (!store) {
        return 0;
    }
    return store->blockSize();
}

uint64_t LunManager::blockCount(uint64_t lunId) const
{
    std::string diskId;
    {
        std::shared_lock locker(m_lock);
        auto it = m_luns.find(lunId);
        if (it == m_luns.end()) {
            return 0;
        }
        diskId = it->second.diskId;
    }

    VirtualDiskStore* store = m_diskManager->diskStore(diskId);
    if (!store) {
        return 0;
    }
    return store->blockCount();
}

bool LunManager::syncLun(uint64_t lunId)
{
    std::string diskId;
    {
        std::shared_lock locker(m_lock);
        auto it = m_luns.find(lunId);
        if (it == m_luns.end()) {
            return false;
        }
        diskId = it->second.diskId;
    }

    VirtualDiskStore* store = m_diskManager->diskStore(diskId);
    if (!store) {
        return false;
    }
    return store->sync();
}

void LunManager::syncAll()
{
    std::set<std::string> synced;
    std::vector<std::string> diskIds;
    {
        std::shared_lock locker(m_lock);
        for (const auto& entry : m_luns) {
            if (synced.find(entry.second.diskId) == synced.end()) {
                diskIds.push_back(entry.second.diskId);
                synced.insert(entry.second.diskId);
            }
        }
    }

    // Perform I/O outside lock
    for (const auto& diskId : diskIds) {
        VirtualDiskStore* store = m_diskManager->diskStore(diskId);
        if (store) {
            store->sync();
        }
    }
}

VirtualDiskStore* LunManager::diskStore(uint64_t lunId)
{
    std::string diskId;
    {
        std::shared_lock locker(m_lock);
        auto it = m_luns.find(lunId);
        if (it == m_luns.end()) {
            return nullptr;
        }
        diskId = it->second.diskId;
    }

    return m_diskManager->diskStore(diskId);
}
