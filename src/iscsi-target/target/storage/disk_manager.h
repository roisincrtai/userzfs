#pragma once
#include "virtual_disk_store.h"
#include <map>
#include <vector>
#include <string>
#include <shared_mutex>
#include <functional>

struct DiskInfo {
    std::string diskId;           // unique identifier (user-provided name)
    DiskType type;            // DiskType_RamDisk or DiskType_VirtualDisk
    std::string filePath;         // empty for ramdisk
    uint64_t sizeBytes;
    uint32_t blockSize;
    std::string alias;
};

class DiskManager {
public:
    explicit DiskManager();
    ~DiskManager();

    // Disk creation
    bool addRamDisk(const std::string& diskId, uint64_t sizeBytes,
                    uint32_t blockSize = 512, const std::string& alias = "");
    // A disk served through callbacks (a ZFS volume from userzfsd).
    bool addCallbackDisk(const std::string& diskId, userzfs::VolumeIo io, const std::string& alias = "");
    bool addVirtualDisk(const std::string& diskId, const std::string& filePath,
                        uint64_t sizeBytes, uint32_t blockSize = 512,
                        const std::string& alias = "");
    bool addExistingVirtualDisk(const std::string& diskId, const std::string& filePath,
                                uint32_t blockSize = 512, const std::string& alias = "");
    bool addPhysicalDisk(const std::string& diskId, const std::string& devicePath,
                         uint32_t blockSize = 512, const std::string& alias = "");
    bool addCdromDisk(const std::string& diskId, const std::string& imagePath,
                      uint32_t blockSize = 2048, const std::string& alias = "");
    bool addTapeDisk(const std::string& diskId, const std::string& filePath,
                     uint64_t sizeBytes, uint32_t blockSize = 512,
                     const std::string& alias = "");
    bool addTapeRam(const std::string& diskId, uint64_t sizeBytes,
                    uint32_t blockSize = 512, const std::string& alias = "");
    bool addTapePhysical(const std::string& diskId, const std::string& devicePath,
                         uint32_t blockSize = 512, const std::string& alias = "");
    bool addExistingTape(const std::string& diskId, const std::string& filePath,
                         uint32_t blockSize = 512, const std::string& alias = "");
    bool removeDisk(const std::string& diskId);

    // Query
    bool diskExists(const std::string& diskId) const;
    int diskCount() const;
    std::vector<std::string> allDiskIds() const;
    DiskInfo diskInfo(const std::string& diskId) const;
    std::vector<DiskInfo> allDiskInfo() const;
    bool diskStats(const std::string& diskId,
                   uint64_t* bytesRead,
                   uint64_t* bytesWritten,
                   uint64_t* readOps,
                   uint64_t* writeOps) const;

    // Access underlying store
    VirtualDiskStore* diskStore(const std::string& diskId);

    // Flush all disk data to backing storage
    void syncAll();

    // Callbacks
    std::function<void(const std::string&)> onDiskAdded;
    std::function<void(const std::string&)> onDiskRemoved;
    std::function<void(const std::string&, const std::string&)> onDiskError;

    // Generate a unique serial number from diskId (public for use by TargetMainWindow)
    static std::string generateSerialNumber(const std::string& diskId);

private:
    struct DiskEntry {
        DiskInfo info;
        VirtualDiskStore* store;
    };
    std::map<std::string, DiskEntry> m_disks;
    mutable std::shared_mutex m_lock;
};
