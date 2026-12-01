#include "virtual_disk_store.h"
#include <mutex>
#include <cstring>
#include <cstdlib>
#include <cerrno>
#include <functional>

// mmap support (POSIX - macOS/Linux)
#include <sys/mman.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>

VirtualDiskStore::VirtualDiskStore()
    : m_fd(-1),
      m_mappedData(nullptr),
      m_mappedSize(0),
      m_isRamDisk(false),
      m_isPhysicalDisk(false),
      m_isCdrom(false),
      m_isTape(false),
      m_readOnly(false),
      m_fileFd(-1),
      m_blockSize(512),
      m_totalBytes(0),
      m_vendorId("ISCSI"),
      m_productId("iSCSI Device"),
      m_productRevision("1.0"),
      m_totalBytesRead(0),
      m_totalBytesWritten(0),
      m_readOps(0),
      m_writeOps(0),
      m_tapePosition(0),
      m_tapeDataLength(0)
{
}

VirtualDiskStore::~VirtualDiskStore()
{
    close();
}

// ============================================================================
// mmap helpers
// ============================================================================

bool VirtualDiskStore::openMmap(const std::string& path, uint64_t size)
{
    m_fd = ::open(path.c_str(), O_RDWR);
    if (m_fd < 0) {
        return false;
    }

    void* ptr = ::mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, m_fd, 0);
    if (ptr == MAP_FAILED) {
        ::close(m_fd);
        m_fd = -1;
        return false;
    }

    m_mappedData = static_cast<uint8_t*>(ptr);
    m_mappedSize = size;

    // Advise the kernel we'll access this randomly (iSCSI block I/O pattern)
    ::madvise(m_mappedData, m_mappedSize, MADV_RANDOM);

    return true;
}

bool VirtualDiskStore::openMmapReadOnly(const std::string& path, uint64_t size)
{
    m_fd = ::open(path.c_str(), O_RDONLY);
    if (m_fd < 0) {
        return false;
    }

    void* ptr = ::mmap(nullptr, size, PROT_READ, MAP_PRIVATE, m_fd, 0);
    if (ptr == MAP_FAILED) {
        ::close(m_fd);
        m_fd = -1;
        return false;
    }

    m_mappedData = static_cast<uint8_t*>(ptr);
    m_mappedSize = size;

    ::madvise(m_mappedData, m_mappedSize, MADV_RANDOM);

    return true;
}

void VirtualDiskStore::closeMmap()
{
    if (m_mappedData != nullptr) {
        if (m_isRamDisk) {
            // Ramdisk: free malloc'd memory
            ::free(m_mappedData);
        } else {
            // mmap: flush dirty pages and unmap
            ::msync(m_mappedData, m_mappedSize, MS_SYNC);
            ::munmap(m_mappedData, m_mappedSize);
        }
        m_mappedData = nullptr;
        m_mappedSize = 0;
    }
    if (m_fd >= 0) {
        ::close(m_fd);
        m_fd = -1;
    }
}

// ============================================================================
// Create / Open / Close
// ============================================================================

bool VirtualDiskStore::create(const std::string& filePath, uint64_t sizeBytes, uint32_t blockSize)
{
    std::lock_guard<std::mutex> locker(m_ioMutex);

    if (isMapped() || m_fileFd >= 0) {
        if (onIOError) onIOError("Disk already open");
        return false;
    }

    if (sizeBytes == 0 || blockSize == 0) {
        if (onIOError) onIOError("Invalid size or block size");
        return false;
    }

    // Create and resize the file using POSIX for sparse file support
    int fd = ::open(filePath.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        if (onIOError) onIOError(std::string("Cannot create file: ") + strerror(errno));
        return false;
    }

    // ftruncate creates a sparse file — no zero-fill, space allocated on write
    if (::ftruncate(fd, sizeBytes) != 0) {
        if (onIOError) onIOError(std::string("Cannot resize file: ") + strerror(errno));
        ::close(fd);
        return false;
    }
    ::close(fd);

    m_filePath = filePath;
    m_blockSize = blockSize;
    m_totalBytes = sizeBytes;

    // Try mmap first for zero-copy I/O
    if (openMmap(filePath, sizeBytes)) {
        m_totalBytesRead.store(0, std::memory_order_relaxed);
        m_totalBytesWritten.store(0, std::memory_order_relaxed);
        m_readOps.store(0, std::memory_order_relaxed);
        m_writeOps.store(0, std::memory_order_relaxed);
        return true;
    }

    // Fallback to pread/pwrite if mmap fails
    m_fileFd = ::open(filePath.c_str(), O_RDWR);
    if (m_fileFd < 0) {
        if (onIOError) onIOError(std::string("Cannot open file: ") + strerror(errno));
        return false;
    }

    m_totalBytesRead.store(0, std::memory_order_relaxed);
    m_totalBytesWritten.store(0, std::memory_order_relaxed);
    m_readOps.store(0, std::memory_order_relaxed);
    m_writeOps.store(0, std::memory_order_relaxed);

    return true;
}

bool VirtualDiskStore::createRamDisk(uint64_t sizeBytes, uint32_t blockSize)
{
    std::lock_guard<std::mutex> locker(m_ioMutex);

    if (isMapped() || m_fileFd >= 0) {
        if (onIOError) onIOError("Disk already open");
        return false;
    }

    if (sizeBytes == 0 || blockSize == 0) {
        if (onIOError) onIOError("Invalid size or block size");
        return false;
    }

    // Allocate zeroed memory for the ramdisk
    void* ptr = ::calloc(1, sizeBytes);
    if (!ptr) {
        if (onIOError) onIOError(std::string("Cannot allocate ") + std::to_string(sizeBytes) + " bytes for ramdisk");
        return false;
    }

    m_mappedData = static_cast<uint8_t*>(ptr);
    m_mappedSize = sizeBytes;
    m_isRamDisk = true;
    m_filePath.clear();   // no backing file
    m_blockSize = blockSize;
    m_totalBytes = sizeBytes;
    m_vendorId = "ISCSI";
    m_productId = "RamDisk";

    m_totalBytesRead.store(0, std::memory_order_relaxed);
    m_totalBytesWritten.store(0, std::memory_order_relaxed);
    m_readOps.store(0, std::memory_order_relaxed);
    m_writeOps.store(0, std::memory_order_relaxed);

    return true;
}

DiskType VirtualDiskStore::diskType() const
{
    if (m_isTape) return DiskType_Tape;
    if (m_isRamDisk) return DiskType_RamDisk;
    if (m_isPhysicalDisk) return DiskType_PhysicalDisk;
    if (m_isCdrom) return DiskType_CDROM;
    return DiskType_VirtualDisk;
}

bool VirtualDiskStore::isReadOnly() const
{
    return m_readOnly;
}

void VirtualDiskStore::setTapeMode(bool tape)
{
    m_isTape = tape;
}

bool VirtualDiskStore::open(const std::string& filePath, uint32_t blockSize)
{
    std::lock_guard<std::mutex> locker(m_ioMutex);

    if (isMapped() || m_fileFd >= 0) {
        if (onIOError) onIOError("Disk already open");
        return false;
    }

    if (blockSize == 0) {
        if (onIOError) onIOError("Invalid block size");
        return false;
    }

    struct stat statbuf;
    if (stat(filePath.c_str(), &statbuf) != 0) {
        if (onIOError) onIOError("File does not exist");
        return false;
    }

    m_filePath = filePath;
    m_blockSize = blockSize;
    m_totalBytes = statbuf.st_size;

    // Try mmap first
    if (openMmap(filePath, m_totalBytes)) {
        m_totalBytesRead.store(0, std::memory_order_relaxed);
        m_totalBytesWritten.store(0, std::memory_order_relaxed);
        m_readOps.store(0, std::memory_order_relaxed);
        m_writeOps.store(0, std::memory_order_relaxed);
        return true;
    }

    // Fallback to pread/pwrite
    m_fileFd = ::open(filePath.c_str(), O_RDWR);
    if (m_fileFd < 0) {
        if (onIOError) onIOError(std::string("Cannot open file: ") + strerror(errno));
        return false;
    }

    m_totalBytesRead.store(0, std::memory_order_relaxed);
    m_totalBytesWritten.store(0, std::memory_order_relaxed);
    m_readOps.store(0, std::memory_order_relaxed);
    m_writeOps.store(0, std::memory_order_relaxed);

    return true;
}

bool VirtualDiskStore::openPhysicalDisk(const std::string& devicePath, uint32_t blockSize)
{
    std::lock_guard<std::mutex> locker(m_ioMutex);

    if (isMapped() || m_fileFd >= 0) {
        if (onIOError) onIOError("Disk already open");
        return false;
    }

    if (blockSize == 0) {
        if (onIOError) onIOError("Invalid block size");
        return false;
    }

    // Open the raw block device
    int fd = ::open(devicePath.c_str(), O_RDWR);
    if (fd < 0) {
        if (onIOError) onIOError(std::string("Cannot open device: ") + strerror(errno));
        return false;
    }

    // Get device size via lseek to end
    off_t devSize = ::lseek(fd, 0, SEEK_END);
    if (devSize <= 0) {
        if (onIOError) onIOError("Cannot determine device size");
        ::close(fd);
        return false;
    }
    ::lseek(fd, 0, SEEK_SET);

    m_filePath = devicePath;
    m_blockSize = blockSize;
    m_totalBytes = static_cast<uint64_t>(devSize);
    m_isPhysicalDisk = true;
    m_readOnly = false;
    m_vendorId = "ISCSI";
    m_productId = "PhysicalDisk";

    // Physical disks: use direct file I/O (no mmap on block devices)
    m_fileFd = fd;

    m_totalBytesRead.store(0, std::memory_order_relaxed);
    m_totalBytesWritten.store(0, std::memory_order_relaxed);
    m_readOps.store(0, std::memory_order_relaxed);
    m_writeOps.store(0, std::memory_order_relaxed);

    return true;
}

bool VirtualDiskStore::openCdrom(const std::string& imagePath, uint32_t blockSize)
{
    std::lock_guard<std::mutex> locker(m_ioMutex);

    if (isMapped() || m_fileFd >= 0) {
        if (onIOError) onIOError("Disk already open");
        return false;
    }

    if (blockSize == 0) {
        if (onIOError) onIOError("Invalid block size");
        return false;
    }

    struct stat statbuf;
    if (stat(imagePath.c_str(), &statbuf) != 0) {
        if (onIOError) onIOError("Image file does not exist");
        return false;
    }

    m_filePath = imagePath;
    m_blockSize = blockSize;
    m_totalBytes = statbuf.st_size;
    m_isCdrom = true;
    m_readOnly = true;
    m_vendorId = "ISCSI";
    m_productId = "CDROM";

    // Try read-only mmap for zero-copy I/O
    if (openMmapReadOnly(imagePath, m_totalBytes)) {
        m_totalBytesRead.store(0, std::memory_order_relaxed);
        m_totalBytesWritten.store(0, std::memory_order_relaxed);
        m_readOps.store(0, std::memory_order_relaxed);
        m_writeOps.store(0, std::memory_order_relaxed);
        return true;
    }

    // Fallback to pread if mmap fails
    m_fileFd = ::open(imagePath.c_str(), O_RDONLY);
    if (m_fileFd < 0) {
        if (onIOError) onIOError(std::string("Cannot open image: ") + strerror(errno));
        m_isCdrom = false;
        m_readOnly = false;
        return false;
    }

    m_totalBytesRead.store(0, std::memory_order_relaxed);
    m_totalBytesWritten.store(0, std::memory_order_relaxed);
    m_readOps.store(0, std::memory_order_relaxed);
    m_writeOps.store(0, std::memory_order_relaxed);

    return true;
}

bool VirtualDiskStore::createTape(const std::string& filePath, uint64_t sizeBytes, uint32_t blockSize)
{
    if (!create(filePath, sizeBytes, blockSize)) {
        return false;
    }
    m_isTape = true;
    m_vendorId = "ISCSI";
    m_productId = "VirtualTape";
    return true;
}

bool VirtualDiskStore::createTapeRam(uint64_t sizeBytes, uint32_t blockSize)
{
    if (!createRamDisk(sizeBytes, blockSize)) {
        return false;
    }
    m_isTape = true;
    m_vendorId = "ISCSI";
    m_productId = "RamTape";
    return true;
}

bool VirtualDiskStore::openTapePhysical(const std::string& devicePath, uint32_t blockSize)
{
    if (!openPhysicalDisk(devicePath, blockSize)) {
        return false;
    }
    m_isTape = true;
    m_vendorId = "ISCSI";
    m_productId = "PhysicalTape";
    return true;
}

bool VirtualDiskStore::openCallbacks(userzfs::VolumeIo io)
{
    std::lock_guard<std::mutex> locker(m_ioMutex);
    if (!io.read || io.size == 0 || io.blockSize == 0 || io.size % io.blockSize != 0) return false;
    m_callbacks = std::move(io);
    m_isCallback = true;
    m_readOnly = m_callbacks.readOnly || !m_callbacks.write;
    m_blockSize = m_callbacks.blockSize;
    m_totalBytes = m_callbacks.size;
    return true;
}

void VirtualDiskStore::close()
{
    // Write lock on m_mmapLock: waits for all in-flight I/O (read locks)
    // to complete before we munmap the data. This prevents use-after-free
    // crashes when close() races with readBlocks/writeBlocks/sync.
    std::unique_lock writeLock(m_mmapLock);
    std::lock_guard<std::mutex> locker(m_ioMutex);

    closeMmap();
    m_isCallback = false;
    m_callbacks = userzfs::VolumeIo{};
    m_isRamDisk = false;
    m_isPhysicalDisk = false;
    m_isCdrom = false;
    m_isTape = false;
    m_readOnly = false;

    if (m_fileFd >= 0) {
        ::close(m_fileFd);
        m_fileFd = -1;
    }
    m_filePath.clear();
    m_totalBytes = 0;
    m_totalBytesRead.store(0, std::memory_order_relaxed);
    m_totalBytesWritten.store(0, std::memory_order_relaxed);
    m_readOps.store(0, std::memory_order_relaxed);
    m_writeOps.store(0, std::memory_order_relaxed);
    m_tapePosition.store(0, std::memory_order_release);
    m_tapeDataLength.store(0, std::memory_order_release);
}

bool VirtualDiskStore::isOpen() const
{
    return m_isCallback || isMapped() || (m_fileFd >= 0);
}

// ============================================================================
// Properties
// ============================================================================

std::string VirtualDiskStore::filePath() const { return m_filePath; }
uint64_t VirtualDiskStore::totalBytes() const { return m_totalBytes; }
uint32_t VirtualDiskStore::blockSize() const { return m_blockSize; }

uint64_t VirtualDiskStore::blockCount() const
{
    if (m_blockSize == 0) return 0;
    return m_totalBytes / m_blockSize;
}

std::string VirtualDiskStore::vendorId() const { return m_vendorId; }
void VirtualDiskStore::setVendorId(const std::string& vendor) { m_vendorId = vendor; }
std::string VirtualDiskStore::productId() const { return m_productId; }
void VirtualDiskStore::setProductId(const std::string& product) { m_productId = product; }
std::string VirtualDiskStore::productRevision() const { return m_productRevision; }
void VirtualDiskStore::setProductRevision(const std::string& revision) { m_productRevision = revision; }
std::string VirtualDiskStore::serialNumber() const { return m_serialNumber; }
void VirtualDiskStore::setSerialNumber(const std::string& serial) { m_serialNumber = serial; }

// ============================================================================
// I/O Operations - mmap path is lock-free for reads/writes
// ============================================================================

std::vector<uint8_t> VirtualDiskStore::readBlocks(uint64_t lba, uint32_t count)
{
    uint64_t offset = lba * m_blockSize;
    uint64_t bytesToRead = static_cast<uint64_t>(count) * m_blockSize;

    if (offset >= m_totalBytes) {
        if (onIOError) onIOError("LBA out of range");
        return std::vector<uint8_t>();
    }

    if (offset + bytesToRead > m_totalBytes) {
        if (onIOError) onIOError("Read extends beyond disk");
        return std::vector<uint8_t>();
    }

    if (m_isCallback) {
        std::vector<uint8_t> data(bytesToRead);
        if (!m_callbacks.read(offset, data.data(), data.size())) {
            if (onIOError) onIOError("volume read failed");
            return std::vector<uint8_t>();
        }
        m_totalBytesRead.fetch_add(bytesToRead, std::memory_order_relaxed);
        m_readOps.fetch_add(1, std::memory_order_relaxed);
        return data;
    }

    if (isMapped()) {
        std::shared_lock readLock(m_mmapLock);
        if (!isMapped()) {
            if (onIOError) onIOError("Disk closed during read");
            return std::vector<uint8_t>();
        }
        std::vector<uint8_t> data(m_mappedData + offset, m_mappedData + offset + bytesToRead);
        m_totalBytesRead.fetch_add(bytesToRead, std::memory_order_relaxed);
        m_readOps.fetch_add(1, std::memory_order_relaxed);
        return data;
    }

    // File fallback path (mutex protected)
    std::lock_guard<std::mutex> locker(m_ioMutex);
    if (m_fileFd < 0) {
        if (onIOError) onIOError("Disk not open");
        return std::vector<uint8_t>();
    }

    std::vector<uint8_t> data(bytesToRead);
    ssize_t nread = ::pread(m_fileFd, data.data(), bytesToRead, offset);
    if (nread < 0 || static_cast<size_t>(nread) < bytesToRead) {
        if (onIOError) onIOError(std::string("Read error: ") + strerror(errno));
        return std::vector<uint8_t>();
    }

    m_totalBytesRead.fetch_add(nread, std::memory_order_relaxed);
    m_readOps.fetch_add(1, std::memory_order_relaxed);

    return data;
}

bool VirtualDiskStore::writeBlocks(uint64_t lba, const std::vector<uint8_t>& data)
{
    if (data.empty()) {
        return true;
    }

    if (m_readOnly) {
        if (onIOError) onIOError("Write rejected: disk is read-only");
        return false;
    }

    uint64_t offset = lba * m_blockSize;
    uint64_t bytesToWrite = data.size();
    if (m_isCallback) {
        if (offset + bytesToWrite > m_totalBytes) {
            if (onIOError) onIOError("Write extends beyond disk");
            return false;
        }
        if (!m_callbacks.write(offset, data.data(), data.size())) {
            if (onIOError) onIOError("volume write failed");
            return false;
        }
        m_totalBytesWritten.fetch_add(bytesToWrite, std::memory_order_relaxed);
        m_writeOps.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    if (offset >= m_totalBytes) {
        if (onIOError) onIOError("LBA out of range");
        return false;
    }

    if (offset + bytesToWrite > m_totalBytes) {
        if (onIOError) onIOError("Write extends beyond disk");
        return false;
    }

    if (isMapped()) {
        std::shared_lock readLock(m_mmapLock);
        if (!isMapped()) {
            if (onIOError) onIOError("Disk closed during write");
            return false;
        }
        memcpy(m_mappedData + offset, data.data(), bytesToWrite);
        m_totalBytesWritten.fetch_add(bytesToWrite, std::memory_order_relaxed);
        m_writeOps.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    // File fallback path (mutex protected)
    std::lock_guard<std::mutex> locker(m_ioMutex);
    if (m_fileFd < 0) {
        if (onIOError) onIOError("Disk not open");
        return false;
    }

    ssize_t nwritten = ::pwrite(m_fileFd, data.data(), bytesToWrite, offset);
    if (nwritten < 0 || static_cast<size_t>(nwritten) < bytesToWrite) {
        if (onIOError) onIOError(std::string("Write error: ") + strerror(errno));
        return false;
    }

    m_totalBytesWritten.fetch_add(nwritten, std::memory_order_relaxed);
    m_writeOps.fetch_add(1, std::memory_order_relaxed);

    return true;
}

bool VirtualDiskStore::sync()
{
    if (m_isCallback) return !m_callbacks.flush || m_callbacks.flush();
    if (m_isRamDisk) {
        // Ramdisk: nothing to flush, data is in memory only
        return true;
    }

    if (isMapped()) {
        // msync flushes dirty pages to disk.
        std::shared_lock readLock(m_mmapLock);
        if (!isMapped()) {
            return false;
        }
        return ::msync(m_mappedData, m_mappedSize, MS_SYNC) == 0;
    }

    std::lock_guard<std::mutex> locker(m_ioMutex);
    if (m_fileFd < 0) {
        return false;
    }
    return ::fsync(m_fileFd) == 0;
}

// ============================================================================
// Stats (lock-free atomic reads)
// ============================================================================

uint64_t VirtualDiskStore::totalBytesRead() const {
    return m_totalBytesRead.load(std::memory_order_relaxed);
}
uint64_t VirtualDiskStore::totalBytesWritten() const {
    return m_totalBytesWritten.load(std::memory_order_relaxed);
}
uint64_t VirtualDiskStore::readOperations() const {
    return m_readOps.load(std::memory_order_relaxed);
}
uint64_t VirtualDiskStore::writeOperations() const {
    return m_writeOps.load(std::memory_order_relaxed);
}

// ============================================================================
// Tape position tracking
// ============================================================================

uint64_t VirtualDiskStore::tapePosition() const {
    return m_tapePosition.load(std::memory_order_acquire);
}

void VirtualDiskStore::setTapePosition(uint64_t pos) {
    m_tapePosition.store(pos, std::memory_order_release);
}

bool VirtualDiskStore::isTape() const {
    return m_isTape;
}

bool VirtualDiskStore::isBOT() const {
    return m_isTape && m_tapePosition.load(std::memory_order_acquire) == 0;
}

bool VirtualDiskStore::isEOT() const {
    return m_isTape && m_tapePosition.load(std::memory_order_acquire) >= m_tapeDataLength.load(std::memory_order_acquire);
}

uint64_t VirtualDiskStore::tapeDataLength() const {
    return m_tapeDataLength.load(std::memory_order_acquire);
}

void VirtualDiskStore::setTapeDataLength(uint64_t len) {
    m_tapeDataLength.store(len, std::memory_order_release);
}
