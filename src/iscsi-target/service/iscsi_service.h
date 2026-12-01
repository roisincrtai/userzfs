// iscsi_service.h — runs the iSCSI target core inside userzfsd.
//
// The daemon fills an IscsiServiceConfig (from userzfs.yaml) and calls
// start(). The service owns the disk manager, target core and portal.
#pragma once

#include "volume_io.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace userzfs::iscsi {

enum class LunBackend { Ram, File, Volume };

struct LunSpec {
    uint64_t lun = 0;
    LunBackend backend = LunBackend::Ram;
    std::string path;        // File: image path
    std::string volume;      // Volume: pool/dataset (served once the pool engine exists)
    uint64_t sizeBytes = 0;  // Ram, File (created when missing)
    uint32_t blockSize = 512;
    bool readOnly = false;
    std::string alias;
};

struct TargetSpec {
    std::string iqn;
    std::string alias;
    bool chapRequired = false;
    std::string chapUser;
    std::string chapSecret;
    bool mutualChap = false;
    std::string mutualChapUser;
    std::string mutualChapSecret;
    std::vector<LunSpec> luns;
};

struct IscsiServiceConfig {
    bool enabled = false;
    bool bonjour = true;      // advertise each target as _iscsi._tcp
    std::string address = "0.0.0.0";
    uint16_t port = 3260;
    uint32_t maxRecvDataSegmentLength = 262144;
    uint32_t maxBurstLength = 1048576;
    uint32_t firstBurstLength = 262144;
    bool initialR2T = false;
    bool immediateData = true;
    bool headerDigest = false;
    bool dataDigest = false;
    std::string stateDir;
    std::vector<TargetSpec> targets;
    // Opens `volume` LUNs (set by the daemon; unset = volumes unavailable).
    userzfs::VolumeOpener openVolume;
};

struct LunStatus {
    uint64_t lun = 0;
    std::string backend;
    std::string source;
    uint64_t sizeBytes = 0;
    uint32_t blockSize = 0;
    bool readOnly = false;
    bool online = false;
    std::string error;
    uint64_t readOps = 0, writeOps = 0, bytesRead = 0, bytesWritten = 0;
};

struct SessionStatus {
    std::string initiator;
    std::string address;
    uint64_t bytesRead = 0;
    uint64_t bytesWritten = 0;
    double connectedSeconds = 0;
};

struct TargetStatus {
    std::string iqn;
    std::string alias;
    std::vector<LunStatus> luns;
    std::vector<SessionStatus> sessions;
};

struct IscsiServiceStatus {
    bool enabled = false;
    bool running = false;
    std::string address;
    uint16_t port = 0;
    std::string error;
    std::vector<TargetStatus> targets;
};

class IscsiService {
public:
    using LogSink = std::function<void(int level, const std::string& category,
                                       const std::string& message)>;

    explicit IscsiService(LogSink sink);
    ~IscsiService();

    IscsiService(const IscsiService&) = delete;
    IscsiService& operator=(const IscsiService&) = delete;

    // Starts the portal and creates targets and LUNs. Returns false and sets
    // status().error if the portal cannot start. LUN failures are reported
    // per LUN and do not stop the service.
    bool start(const IscsiServiceConfig& config);
    void stop();

    IscsiServiceStatus status() const;

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

} // namespace userzfs::iscsi
