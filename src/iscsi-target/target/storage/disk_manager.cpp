#include "disk_manager.h"
#include <mutex>
#include <cstring>
#include <chrono>
#include <algorithm>
#include <sstream>
#include <iomanip>
#include "iscsi/digest.h"

DiskManager::DiskManager()
{
}

DiskManager::~DiskManager()
{
    std::unique_lock lock(m_lock);
    for (auto& entry : m_disks) {
        entry.second.store->close();
        delete entry.second.store;
    }
    m_disks.clear();
}

bool DiskManager::addCallbackDisk(const std::string& diskId, userzfs::VolumeIo io, const std::string& alias)
{
    std::unique_lock locker(m_lock);
    if (m_disks.find(diskId) != m_disks.end()) {
        if (onDiskError) onDiskError(diskId, "Disk ID already exists");
        return false;
    }
    uint64_t size = io.size;
    uint32_t blockSize = io.blockSize;
    VirtualDiskStore* store = new VirtualDiskStore();
    if (!store->openCallbacks(std::move(io))) {
        delete store;
        if (onDiskError) onDiskError(diskId, "Invalid volume");
        return false;
    }
    DiskEntry entry;
    entry.info.diskId = diskId;
    entry.info.type = DiskType_VirtualDisk;
    entry.info.filePath.clear();
    entry.info.sizeBytes = size;
    entry.info.blockSize = blockSize;
    entry.info.alias = alias;
    entry.store = store;
    m_disks.insert({diskId, entry});
    return true;
}

bool DiskManager::addRamDisk(const std::string& diskId, uint64_t sizeBytes,
                              uint32_t blockSize, const std::string& alias)
{
    std::unique_lock locker(m_lock);
    if (m_disks.find(diskId) != m_disks.end()) {
        if (onDiskError) onDiskError(diskId, "Disk ID already exists");
        return false;
    }

    VirtualDiskStore* store = new VirtualDiskStore();
    if (!store->createRamDisk(sizeBytes, blockSize)) {
        delete store;
        if (onDiskError) onDiskError(diskId, "Failed to create ramdisk");
        return false;
    }

    DiskEntry entry;
    entry.info.diskId = diskId;
    entry.info.type = DiskType_RamDisk;
    entry.info.filePath.clear();
    entry.info.sizeBytes = sizeBytes;
    entry.info.blockSize = blockSize;
    entry.info.alias = alias;
    entry.store = store;

    m_disks.insert({diskId, entry});
    locker.unlock();

    if (onDiskAdded) onDiskAdded(diskId);

    return true;
}

bool DiskManager::addVirtualDisk(const std::string& diskId, const std::string& filePath,
                                  uint64_t sizeBytes, uint32_t blockSize,
                                  const std::string& alias)
{
    std::unique_lock locker(m_lock);
    if (m_disks.find(diskId) != m_disks.end()) {
        if (onDiskError) onDiskError(diskId, "Disk ID already exists");
        return false;
    }

    VirtualDiskStore* store = new VirtualDiskStore();
    if (!store->create(filePath, sizeBytes, blockSize)) {
        delete store;
        if (onDiskError) onDiskError(diskId, "Failed to create virtual disk");
        return false;
    }

    DiskEntry entry;
    entry.info.diskId = diskId;
    entry.info.type = DiskType_VirtualDisk;
    entry.info.filePath = filePath;
    entry.info.sizeBytes = sizeBytes;
    entry.info.blockSize = blockSize;
    entry.info.alias = alias;
    entry.store = store;

    m_disks.insert({diskId, entry});
    locker.unlock();

    if (onDiskAdded) onDiskAdded(diskId);

    return true;
}

bool DiskManager::addExistingVirtualDisk(const std::string& diskId, const std::string& filePath,
                                          uint32_t blockSize, const std::string& alias)
{
    std::unique_lock locker(m_lock);
    if (m_disks.find(diskId) != m_disks.end()) {
        if (onDiskError) onDiskError(diskId, "Disk ID already exists");
        return false;
    }

    VirtualDiskStore* store = new VirtualDiskStore();
    if (!store->open(filePath, blockSize)) {
        delete store;
        if (onDiskError) onDiskError(diskId, "Failed to open existing virtual disk");
        return false;
    }

    DiskEntry entry;
    entry.info.diskId = diskId;
    entry.info.type = DiskType_VirtualDisk;
    entry.info.filePath = filePath;
    entry.info.sizeBytes = store->totalBytes();
    entry.info.blockSize = blockSize;
    entry.info.alias = alias;
    entry.store = store;

    m_disks.insert({diskId, entry});
    locker.unlock();

    if (onDiskAdded) onDiskAdded(diskId);

    return true;
}

bool DiskManager::addPhysicalDisk(const std::string& diskId, const std::string& devicePath,
                                    uint32_t blockSize, const std::string& alias)
{
    std::unique_lock locker(m_lock);
    if (m_disks.find(diskId) != m_disks.end()) {
        if (onDiskError) onDiskError(diskId, "Disk ID already exists");
        return false;
    }

    VirtualDiskStore* store = new VirtualDiskStore();
    if (!store->openPhysicalDisk(devicePath, blockSize)) {
        delete store;
        if (onDiskError) onDiskError(diskId, "Failed to open physical disk");
        return false;
    }

    DiskEntry entry;
    entry.info.diskId = diskId;
    entry.info.type = DiskType_PhysicalDisk;
    entry.info.filePath = devicePath;
    entry.info.sizeBytes = store->totalBytes();
    entry.info.blockSize = blockSize;
    entry.info.alias = alias;
    entry.store = store;

    m_disks.insert({diskId, entry});
    locker.unlock();

    if (onDiskAdded) onDiskAdded(diskId);

    return true;
}

bool DiskManager::addCdromDisk(const std::string& diskId, const std::string& imagePath,
                                uint32_t blockSize, const std::string& alias)
{
    std::unique_lock locker(m_lock);
    if (m_disks.find(diskId) != m_disks.end()) {
        if (onDiskError) onDiskError(diskId, "Disk ID already exists");
        return false;
    }

    VirtualDiskStore* store = new VirtualDiskStore();
    if (!store->openCdrom(imagePath, blockSize)) {
        delete store;
        if (onDiskError) onDiskError(diskId, "Failed to open CD-ROM image");
        return false;
    }

    DiskEntry entry;
    entry.info.diskId = diskId;
    entry.info.type = DiskType_CDROM;
    entry.info.filePath = imagePath;
    entry.info.sizeBytes = store->totalBytes();
    entry.info.blockSize = blockSize;
    entry.info.alias = alias;
    entry.store = store;

    m_disks.insert({diskId, entry});
    locker.unlock();

    if (onDiskAdded) onDiskAdded(diskId);

    return true;
}

bool DiskManager::addTapeDisk(const std::string& diskId, const std::string& filePath,
                                uint64_t sizeBytes, uint32_t blockSize, const std::string& alias)
{
    std::unique_lock locker(m_lock);
    if (m_disks.find(diskId) != m_disks.end()) {
        if (onDiskError) onDiskError(diskId, "Disk ID already exists");
        return false;
    }

    VirtualDiskStore* store = new VirtualDiskStore();
    if (!store->createTape(filePath, sizeBytes, blockSize)) {
        delete store;
        if (onDiskError) onDiskError(diskId, "Failed to create virtual tape");
        return false;
    }

    DiskEntry entry;
    entry.info.diskId = diskId;
    entry.info.type = DiskType_Tape;
    entry.info.filePath = filePath;
    entry.info.sizeBytes = sizeBytes;
    entry.info.blockSize = blockSize;
    entry.info.alias = alias;
    entry.store = store;

    m_disks.insert({diskId, entry});
    locker.unlock();

    if (onDiskAdded) onDiskAdded(diskId);

    return true;
}

bool DiskManager::addTapeRam(const std::string& diskId, uint64_t sizeBytes,
                               uint32_t blockSize, const std::string& alias)
{
    std::unique_lock locker(m_lock);
    if (m_disks.find(diskId) != m_disks.end()) {
        if (onDiskError) onDiskError(diskId, "Disk ID already exists");
        return false;
    }

    VirtualDiskStore* store = new VirtualDiskStore();
    if (!store->createTapeRam(sizeBytes, blockSize)) {
        delete store;
        if (onDiskError) onDiskError(diskId, "Failed to create RAM tape");
        return false;
    }

    DiskEntry entry;
    entry.info.diskId = diskId;
    entry.info.type = DiskType_Tape;
    entry.info.filePath.clear();
    entry.info.sizeBytes = sizeBytes;
    entry.info.blockSize = blockSize;
    entry.info.alias = alias;
    entry.store = store;

    m_disks.insert({diskId, entry});
    locker.unlock();

    if (onDiskAdded) onDiskAdded(diskId);

    return true;
}

bool DiskManager::addTapePhysical(const std::string& diskId, const std::string& devicePath,
                                    uint32_t blockSize, const std::string& alias)
{
    std::unique_lock locker(m_lock);
    if (m_disks.find(diskId) != m_disks.end()) {
        if (onDiskError) onDiskError(diskId, "Disk ID already exists");
        return false;
    }

    VirtualDiskStore* store = new VirtualDiskStore();
    if (!store->openTapePhysical(devicePath, blockSize)) {
        delete store;
        if (onDiskError) onDiskError(diskId, "Failed to open physical tape device");
        return false;
    }

    DiskEntry entry;
    entry.info.diskId = diskId;
    entry.info.type = DiskType_Tape;
    entry.info.filePath = devicePath;
    entry.info.sizeBytes = store->totalBytes();
    entry.info.blockSize = blockSize;
    entry.info.alias = alias;
    entry.store = store;

    m_disks.insert({diskId, entry});
    locker.unlock();

    if (onDiskAdded) onDiskAdded(diskId);

    return true;
}

bool DiskManager::addExistingTape(const std::string& diskId, const std::string& filePath,
                                    uint32_t blockSize, const std::string& alias)
{
    std::unique_lock locker(m_lock);
    if (m_disks.find(diskId) != m_disks.end()) {
        if (onDiskError) onDiskError(diskId, "Disk ID already exists");
        return false;
    }

    VirtualDiskStore* store = new VirtualDiskStore();
    if (!store->open(filePath, blockSize)) {
        delete store;
        if (onDiskError) onDiskError(diskId, "Failed to open existing tape file");
        return false;
    }
    // Mark as tape after opening
    store->setTapeMode(true);
    store->setProductId("VirtualTape");
    store->setVendorId("ISCSI");

    DiskEntry entry;
    entry.info.diskId = diskId;
    entry.info.type = DiskType_Tape;
    entry.info.filePath = filePath;
    entry.info.sizeBytes = store->totalBytes();
    entry.info.blockSize = blockSize;
    entry.info.alias = alias;
    entry.store = store;

    m_disks.insert({diskId, entry});
    locker.unlock();

    if (onDiskAdded) onDiskAdded(diskId);

    return true;
}

bool DiskManager::removeDisk(const std::string& diskId)
{
    std::unique_lock locker(m_lock);
    auto it = m_disks.find(diskId);
    if (it == m_disks.end()) {
        return false;
    }

    it->second.store->close();
    delete it->second.store;
    m_disks.erase(it);

    locker.unlock();

    if (onDiskRemoved) onDiskRemoved(diskId);

    return true;
}

bool DiskManager::diskExists(const std::string& diskId) const
{
    std::shared_lock locker(m_lock);
    return m_disks.find(diskId) != m_disks.end();
}

int DiskManager::diskCount() const
{
    std::shared_lock locker(m_lock);
    return static_cast<int>(m_disks.size());
}

std::vector<std::string> DiskManager::allDiskIds() const
{
    std::shared_lock locker(m_lock);
    std::vector<std::string> result;
    for (const auto& entry : m_disks) {
        result.push_back(entry.first);
    }
    return result;
}

DiskInfo DiskManager::diskInfo(const std::string& diskId) const
{
    std::shared_lock locker(m_lock);
    auto it = m_disks.find(diskId);
    if (it == m_disks.end()) {
        return DiskInfo();
    }
    return it->second.info;
}

std::vector<DiskInfo> DiskManager::allDiskInfo() const
{
    std::shared_lock locker(m_lock);
    std::vector<DiskInfo> result;
    for (const auto& entry : m_disks) {
        result.push_back(entry.second.info);
    }
    return result;
}

bool DiskManager::diskStats(const std::string& diskId,
                            uint64_t* bytesRead,
                            uint64_t* bytesWritten,
                            uint64_t* readOps,
                            uint64_t* writeOps) const
{
    std::shared_lock locker(m_lock);
    auto it = m_disks.find(diskId);
    if (it == m_disks.end() || it->second.store == nullptr) {
        return false;
    }

    if (bytesRead) {
        *bytesRead = it->second.store->totalBytesRead();
    }
    if (bytesWritten) {
        *bytesWritten = it->second.store->totalBytesWritten();
    }
    if (readOps) {
        *readOps = it->second.store->readOperations();
    }
    if (writeOps) {
        *writeOps = it->second.store->writeOperations();
    }
    return true;
}

VirtualDiskStore* DiskManager::diskStore(const std::string& diskId)
{
    std::shared_lock locker(m_lock);
    auto it = m_disks.find(diskId);
    if (it == m_disks.end()) {
        return nullptr;
    }
    return it->second.store;
}

void DiskManager::syncAll()
{
    std::vector<std::string> diskIds;
    {
        std::shared_lock locker(m_lock);
        for (const auto& entry : m_disks) {
            diskIds.push_back(entry.first);
        }
    }

    for (const auto& diskId : diskIds) {
        std::shared_lock locker(m_lock);
        auto it = m_disks.find(diskId);
        if (it != m_disks.end() && it->second.store) {
            it->second.store->sync();
        }
    }
}

std::string DiskManager::generateSerialNumber(const std::string& diskId)
{
    // Generate a unique 16-character hex serial from SHA-256 of diskId + timestamp
    // Matches Qt implementation: QCryptographicHash::Sha256 on (diskId + milliseconds)
    auto now = std::chrono::system_clock::now();
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count();
    std::string input = diskId + std::to_string(ms);

    unsigned char hash[uzfs_iscsi::kSha256DigestLength];
    uzfs_iscsi::sha256(input.data(), input.size(), hash);

    // Take first 8 bytes (16 hex chars), uppercase
    std::ostringstream result;
    result << std::uppercase << std::hex << std::setfill('0');
    for (int i = 0; i < 8; ++i) {
        result << std::setw(2) << static_cast<int>(hash[i]);
    }
    return result.str();
}
