#pragma once
#include "../storage/disk_manager.h"
#include <map>
#include <vector>
#include <string>
#include <shared_mutex>
#include <functional>

struct LunInfo {
    uint64_t lunId;
    std::string diskId;       // reference to disk in DiskManager
    bool readOnly;
    std::string alias;
    bool online;

    // Convenience accessors (resolved from DiskManager at query time)
    std::string filePath;     // populated when queried
    uint64_t sizeBytes;       // populated when queried
    uint32_t blockSize;       // populated when queried
};

class LunManager {
public:
    explicit LunManager(DiskManager* diskManager);
    ~LunManager();

    // LUN management — LUNs reference disks by diskId
    bool addLun(uint64_t lunId, const std::string& diskId,
                bool readOnly = false, const std::string& alias = "");
    bool removeLun(uint64_t lunId);
    void setLunOnline(uint64_t lunId, bool online);

    // Query
    bool lunExists(uint64_t lunId) const;
    bool lunOnline(uint64_t lunId) const;
    int lunCount() const;
    std::vector<uint64_t> allLuns() const;
    LunInfo lunInfo(uint64_t lunId) const;
    std::vector<LunInfo> allLunInfo() const;
    std::string lunDiskId(uint64_t lunId) const;
    bool isDiskAssigned(const std::string& diskId) const;  // true if diskId already mapped to a LUN

    // I/O (delegates to DiskManager's VirtualDiskStore)
    std::vector<uint8_t> readBlocks(uint64_t lunId, uint64_t lba, uint32_t count);
    bool writeBlocks(uint64_t lunId, uint64_t lba, const std::vector<uint8_t>& data);
    uint32_t blockSize(uint64_t lunId) const;
    uint64_t blockCount(uint64_t lunId) const;
    bool syncLun(uint64_t lunId);
    void syncAll();

    // Device type and properties
    DiskType lunDiskType(uint64_t lunId) const;
    bool lunIsReadOnly(uint64_t lunId) const;

    // Get underlying store for detailed info (vendor, stats)
    VirtualDiskStore* diskStore(uint64_t lunId);

    // Callbacks
    std::function<void(uint64_t)> onLunAdded;
    std::function<void(uint64_t)> onLunRemoved;
    std::function<void(uint64_t, bool)> onLunStateChanged;
    std::function<void(uint64_t, const std::string&)> onIOError;

private:
    struct LunEntry {
        uint64_t lunId;
        std::string diskId;
        bool readOnly;
        std::string alias;
        bool online;
    };

    // Thread-safety: LunManager is accessed from multiple session threads
    // (via SCSI command handlers) and the main thread (for LUN add/remove).
    // m_lock protects m_luns: read-lock for I/O and queries, write-lock
    // for add/remove. The underlying VirtualDiskStore I/O is separately
    // protected by its own std::shared_mutex.
    mutable std::shared_mutex m_lock;
    std::map<uint64_t, LunEntry> m_luns;
    DiskManager* m_diskManager;
};
