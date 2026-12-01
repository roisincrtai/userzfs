// volume_io.h — a block device served through callbacks: how the daemon
// hands a ZFS volume to the iSCSI and NBD services without either service
// depending on the pool engine.
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace userzfs {

struct VolumeIo {
    uint64_t size = 0;           // bytes
    uint32_t blockSize = 512;    // logical block size offered to clients
    bool readOnly = true;
    // Each returns true on success.  Calls may come from several threads.
    std::function<bool(uint64_t offset, void* buf, size_t len)> read;
    std::function<bool(uint64_t offset, const void* buf, size_t len)> write;   // unset when read-only
    std::function<bool()> flush;
    // Keeps whatever the callbacks need alive (the open volume).
    std::shared_ptr<void> owner;
};

// Opens volume `name` (pool/volume or pool/volume@snapshot).  Returns false
// and sets `error` when it cannot be served.
using VolumeOpener = std::function<bool(const std::string& name, bool readOnly, VolumeIo& out, std::string& error)>;

} // namespace userzfs
