// device.h — block devices used as vdevs: memory (RAM disks), files, raw disks.
#pragma once

#include "../util/result.h"

#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <vector>

namespace userzfs::platform {

enum class DeviceKind { Memory, File, Disk };

struct DeviceInfo {
    std::string name;            // RAM disk name, or path
    DeviceKind kind = DeviceKind::Memory;
    uint64_t size = 0;           // bytes
    uint32_t logicalSector = 512;
    uint32_t physicalSector = 512;
    bool readOnly = false;
    bool supportsDiscard = false;
    bool rotational = false;
};

const char* deviceKindName(DeviceKind k);

// A block device. I/O works directly on the caller's buffers (no copies for
// file and disk devices). Offsets and lengths must be multiples of the
// logical sector size. All methods are thread-safe.
class Device {
public:
    virtual ~Device() = default;
    virtual const DeviceInfo& info() const = 0;
    virtual Result<void> read(uint64_t offset, std::span<uint8_t> out) = 0;
    virtual Result<void> write(uint64_t offset, std::span<const uint8_t> in) = 0;
    // Makes completed writes durable (F_FULLFSYNC on macOS for files and disks).
    virtual Result<void> flush() = 0;
    // Deallocates a range; it then reads as zeros. Advisory where unsupported.
    virtual Result<void> discard(uint64_t offset, uint64_t length) = 0;

    struct Stats {
        uint64_t reads = 0, writes = 0, bytesRead = 0, bytesWritten = 0, flushes = 0, discards = 0;
    };
    Stats stats() const;

protected:
    Result<void> checkRange(uint64_t offset, uint64_t length) const;
    void countRead(uint64_t n);
    void countWrite(uint64_t n);
    void countFlush();
    void countDiscard();

private:
    mutable std::mutex m_statsMutex;
    Stats m_stats;
};

// Sparse memory device (allocated in 1 MiB chunks on first write).
std::shared_ptr<Device> makeMemoryDevice(const std::string& name, uint64_t size, uint32_t sectorSize = 512);

// File device. With createSize > 0 a missing file is created (sparse) at that
// size; an existing file keeps its size. Size must be a multiple of 512.
Result<std::shared_ptr<Device>> openFileDevice(const std::string& path, uint64_t createSize = 0,
                                               bool readOnly = false);

// Raw disk (/dev/rdiskN on macOS, a block device on Linux).
Result<std::shared_ptr<Device>> openDiskDevice(const std::string& path, bool readOnly = false);

// Creates a sparse file of `size` bytes for use as a file vdev (like mkfile -n).
Result<void> createFileDevice(const std::string& path, uint64_t size);

// Named RAM disks of the process, and resolution of device specifications:
//   ram:NAME     a RAM disk created with createRamDisk
//   /dev/...     a raw disk
//   other paths  a file
class DeviceRegistry {
public:
    static DeviceRegistry& instance();

    Result<std::shared_ptr<Device>> createRamDisk(const std::string& name, uint64_t size, uint32_t sectorSize = 512);
    Result<void> destroyRamDisk(const std::string& name);
    // Registers an existing device under ram:NAME (tests: fault-injecting devices).
    Result<void> addRamDisk(const std::string& name, std::shared_ptr<Device> device);
    std::vector<DeviceInfo> ramDisks() const;
    std::shared_ptr<Device> findRamDisk(const std::string& name) const;
    void clear();  // destroys all RAM disks (library shutdown)

    Result<std::shared_ptr<Device>> open(const std::string& spec, bool readOnly = false);

private:
    mutable std::mutex m_mutex;
    std::map<std::string, std::shared_ptr<Device>> m_ram;
};

constexpr const char* kRamPrefix = "ram:";

} // namespace userzfs::platform
