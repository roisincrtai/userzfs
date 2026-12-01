#pragma once
#include <mutex>
#include <string>
#include <cstdint>
#include <vector>
#include <atomic>
#include <functional>
#include <shared_mutex>

#include "volume_io.h"

enum DiskType {
    DiskType_VirtualDisk = 0,
    DiskType_RamDisk = 1,
    DiskType_PhysicalDisk = 2,
    DiskType_CDROM = 3,
    DiskType_Tape = 4
};

class VirtualDiskStore {
public:
    explicit VirtualDiskStore();
    ~VirtualDiskStore();

    // Create/open/close
    bool create(const std::string& filePath, uint64_t sizeBytes, uint32_t blockSize = 512);
    bool createRamDisk(uint64_t sizeBytes, uint32_t blockSize = 512);
    bool open(const std::string& filePath, uint32_t blockSize = 512);
    bool openPhysicalDisk(const std::string& devicePath, uint32_t blockSize = 512);
    bool openCdrom(const std::string& imagePath, uint32_t blockSize = 2048);
    bool createTape(const std::string& filePath, uint64_t sizeBytes, uint32_t blockSize = 512);
    bool createTapeRam(uint64_t sizeBytes, uint32_t blockSize = 512);
    bool openTapePhysical(const std::string& devicePath, uint32_t blockSize = 512);
    // A disk served through callbacks (a ZFS volume from userzfsd).
    bool openCallbacks(userzfs::VolumeIo io);
    void close();
    bool isOpen() const;
    DiskType diskType() const;
    bool isReadOnly() const;
    void setTapeMode(bool tape);       // Mark an already-open store as tape device

    // Properties
    std::string filePath() const;
    uint64_t totalBytes() const;
    uint32_t blockSize() const;
    uint64_t blockCount() const;

    // Vendor info (for SCSI INQUIRY)
    std::string vendorId() const;
    void setVendorId(const std::string& vendor);
    std::string productId() const;
    void setProductId(const std::string& product);
    std::string productRevision() const;
    void setProductRevision(const std::string& revision);
    std::string serialNumber() const;
    void setSerialNumber(const std::string& serial);

    // I/O operations (thread-safe)
    std::vector<uint8_t> readBlocks(uint64_t lba, uint32_t count);
    bool writeBlocks(uint64_t lba, const std::vector<uint8_t>& data);
    bool sync();

    // Stats (lock-free atomics for high-frequency access)
    uint64_t totalBytesRead() const;
    uint64_t totalBytesWritten() const;
    uint64_t readOperations() const;
    uint64_t writeOperations() const;

    // Tape position tracking
    uint64_t tapePosition() const;
    void setTapePosition(uint64_t pos);
    bool isTape() const;
    bool isBOT() const;  // Beginning of tape
    bool isEOT() const;  // End of tape/data
    uint64_t tapeDataLength() const;  // Current data length on tape
    void setTapeDataLength(uint64_t len);

    // Callback for I/O errors
    std::function<void(const std::string&)> onIOError;

private:
    // mmap-based I/O for high performance
    int m_fd;                      // File descriptor for mmap
    uint8_t* m_mappedData;         // mmap'd pointer (or malloc'd for ramdisk)
    uint64_t m_mappedSize;         // Size of the mapping
    bool m_isRamDisk;              // true if memory-backed (malloc), false if mmap
    bool m_isCallback = false;     // served through m_callbacks
    userzfs::VolumeIo m_callbacks;
    bool m_isPhysicalDisk;         // true if raw block device
    bool m_isCdrom;                // true if ISO/DMG read-only image
    bool m_isTape;                 // true if virtual tape device
    bool m_readOnly;               // true if disk is read-only (cdrom, or user-set)

    // Fallback FILE* for platforms where mmap fails
    int m_fileFd;                  // File descriptor for fallback file I/O

    std::string m_filePath;
    uint32_t m_blockSize;
    uint64_t m_totalBytes;
    mutable std::mutex m_ioMutex;              // Protects open/close for file fallback path
    mutable std::shared_mutex m_mmapLock;      // Protects mmap lifecycle: read-lock for I/O, write-lock for close

    // Vendor info
    std::string m_vendorId;
    std::string m_productId;
    std::string m_productRevision;
    std::string m_serialNumber;

    // Stats (atomic for lock-free concurrent access)
    std::atomic<uint64_t> m_totalBytesRead;
    std::atomic<uint64_t> m_totalBytesWritten;
    std::atomic<uint64_t> m_readOps;
    std::atomic<uint64_t> m_writeOps;

    bool openMmap(const std::string& path, uint64_t size);
    bool openMmapReadOnly(const std::string& path, uint64_t size);
    void closeMmap();
    bool isMapped() const { return m_mappedData != nullptr; }

    // Tape position tracking
    std::atomic<uint64_t> m_tapePosition;     // Current block position on tape
    std::atomic<uint64_t> m_tapeDataLength;   // Total written data length in blocks
};
