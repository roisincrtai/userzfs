// smb_service.h — SMB2/3 file server for sharing userzfs filesystems.
//
// The server is written from the published SMB2/3 protocol specifications
// (see doc/design/smb.md). This header is the interface userzfsd uses; shares
// are served from Vfs objects (smbfs/vfs.h) that a factory supplied by the
// daemon opens.
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "smbfs/vfs.h"

namespace userzfs::smb {

struct ShareSpec {
    std::string name;        // share name seen by clients
    std::string dataset;     // filesystem dataset, e.g. tank/data; "mem:NAME" = in-memory filesystem
    std::string comment;
    bool readOnly = false;
    bool browseable = true;
};

// A local account. `ntHash` (32 hex digits, MD4 of the UTF-16LE password)
// may be given instead of the password.
struct SmbUser {
    std::string name;
    std::string password;
    std::string ntHash;
};

// Opens the filesystem behind a share; returns nullptr and sets `error` when
// it cannot be served.
using VfsFactory = std::function<std::shared_ptr<Vfs>(const ShareSpec& share, std::string& error)>;

struct SmbServiceConfig {
    bool enabled = false;
    bool bonjour = true;      // advertise the server as _smb._tcp (+ _device-info._tcp)
    std::string address = "0.0.0.0";
    uint16_t port = 445;
    std::string serverName = "USERZFS";
    std::string workgroup = "WORKGROUP";
    std::string minDialect = "2.1";   // 1.0 (NT LM 0.12), 2.0.2, 2.1, 3.0, 3.0.2, 3.1.1
    std::string maxDialect = "3.1.1";
    bool requireSigning = false;
    bool requireEncryption = false;
    std::vector<SmbUser> users;
    bool guestOk = false;     // unknown users log on as guest; anonymous sessions allowed
    std::vector<ShareSpec> shares;
    // Opens share filesystems (set by the daemon). Unset: only "mem:" shares work.
    VfsFactory openVfs;
};

struct ShareStatus {
    std::string name;
    std::string dataset;
    bool readOnly = false;
    bool online = false;
    std::string error;
    uint64_t bytesRead = 0, bytesWritten = 0, readOps = 0, writeOps = 0;
};

struct SmbServiceStatus {
    bool enabled = false;
    bool running = false;
    std::string address;
    uint16_t port = 0;
    std::string error;
    std::vector<ShareStatus> shares;
    uint32_t connections = 0;
    uint32_t sessions = 0;
    uint64_t bytesRead = 0, bytesWritten = 0, readOps = 0, writeOps = 0;
};

class SmbService {
public:
    using LogSink = std::function<void(int level, const std::string& category,
                                       const std::string& message)>;

    explicit SmbService(LogSink sink);
    ~SmbService();

    SmbService(const SmbService&) = delete;
    SmbService& operator=(const SmbService&) = delete;

    bool start(const SmbServiceConfig& config);
    void stop();
    SmbServiceStatus status() const;

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

} // namespace userzfs::smb
