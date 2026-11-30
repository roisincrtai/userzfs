// smb_service.h — SMB2/3 file server for sharing userzfs filesystems.
//
// The server is written from the published SMB2/3 protocol specifications.
// This header is the interface userzfsd uses; the protocol engine is under
// construction (see doc/design/smb.md).
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace userzfs::smb {

struct ShareSpec {
    std::string name;        // share name seen by clients
    std::string dataset;     // filesystem dataset, e.g. tank/data
    std::string comment;
    bool readOnly = false;
    bool browseable = true;
};

struct SmbServiceConfig {
    bool enabled = false;
    std::string address = "0.0.0.0";
    uint16_t port = 445;
    std::string serverName = "USERZFS";
    std::string workgroup = "WORKGROUP";
    std::string minDialect = "2.1";   // 1.0 (NT LM 0.12), 2.0.2, 2.1, 3.0, 3.0.2, 3.1.1
    std::string maxDialect = "3.1.1";
    bool requireSigning = false;
    bool requireEncryption = false;
    std::vector<ShareSpec> shares;
};

struct ShareStatus {
    std::string name;
    std::string dataset;
    bool readOnly = false;
    bool online = false;
    std::string error;
};

struct SmbServiceStatus {
    bool enabled = false;
    bool running = false;
    std::string address;
    uint16_t port = 0;
    std::string error;
    std::vector<ShareStatus> shares;
    uint32_t sessions = 0;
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
