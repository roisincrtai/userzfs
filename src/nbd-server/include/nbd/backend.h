// backend.h — block devices served by the NBD server.
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "volume_io.h"

namespace userzfs::nbd {

// One run of blocks with the same allocation state (base:allocation flags).
struct Extent {
    uint64_t length = 0;
    uint32_t flags = 0;  // kStateHole | kStateZero
};

// All methods are thread-safe. Errors are NBD wire error values (protocol.h);
// 0 means success.
class BlockBackend {
public:
    virtual ~BlockBackend() = default;

    virtual uint64_t size() const = 0;
    virtual uint32_t minBlockSize() const = 0;
    virtual uint32_t preferredBlockSize() const { return 4096; }
    virtual bool readOnly() const = 0;
    // True if writes from one connection are visible to all others after a
    // flush (allows NBD multi-conn).
    virtual bool canMultiConn() const { return true; }
    // True if write-zeroes can be done without writing data (FAST_ZERO).
    virtual bool canFastZero() const = 0;

    virtual uint32_t read(uint64_t offset, void* dst, size_t length) = 0;
    virtual uint32_t write(uint64_t offset, const void* src, size_t length, bool fua) = 0;
    virtual uint32_t flush() = 0;
    virtual uint32_t trim(uint64_t offset, uint64_t length) = 0;
    // mayDeallocate: the range may become a hole; fastOnly: fail with
    // ENOTSUP rather than writing zero data.
    virtual uint32_t writeZeroes(uint64_t offset, uint64_t length, bool mayDeallocate, bool fastOnly) = 0;
    virtual uint32_t blockStatus(uint64_t offset, uint64_t length, std::vector<Extent>& out) = 0;
};

// Sparse memory-backed device (64 KiB chunks allocated on first write).
std::unique_ptr<BlockBackend> makeRamBackend(uint64_t size, uint32_t blockSize, bool readOnly = false);

// File-backed device. Creates the file (sparse) at `size` when missing; an
// existing file keeps its size. Returns nullptr and sets `error` on failure.
std::unique_ptr<BlockBackend> openFileBackend(const std::string& path, uint64_t size, uint32_t blockSize,
                                              bool readOnly, std::string& error);

// A device served through callbacks (a ZFS volume from the daemon).
std::unique_ptr<BlockBackend> makeCallbackBackend(VolumeIo io);

} // namespace userzfs::nbd
