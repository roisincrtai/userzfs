// nbd_service.h — NBD server inside userzfsd.
//
// Implements the NBD protocol: fixed newstyle negotiation (EXPORT_NAME, ABORT,
// LIST, INFO, GO, STRUCTURED_REPLY, LIST/SET_META_CONTEXT with
// base:allocation, EXTENDED_HEADERS; STARTTLS is refused until TLS support
// lands) and transmission (READ, WRITE, DISC, FLUSH, TRIM, CACHE,
// WRITE_ZEROES with NO_HOLE/FAST_ZERO, BLOCK_STATUS with REQ_ONE, FUA, DF)
// with simple, structured and extended replies.
#pragma once

#include <cstdint>
#include <functional>

#include "nbd/backend.h"
#include <memory>
#include <string>
#include <vector>

namespace userzfs::nbd {

enum class ExportBackend { Ram, File, Volume };

struct ExportSpec {
    std::string name;
    std::string description;
    ExportBackend backend = ExportBackend::Ram;
    std::string path;        // File
    std::string volume;      // Volume: pool/dataset (served once the pool engine exists)
    uint64_t sizeBytes = 0;  // Ram; File when created
    uint32_t blockSize = 512;
    bool readOnly = false;
};

struct NbdServiceConfig {
    bool enabled = false;
    bool bonjour = true;      // advertise the server as _nbd._tcp
    std::string address = "0.0.0.0";
    uint16_t port = 10809;
    std::string unixSocket;  // optional nbd+unix listener
    std::vector<ExportSpec> exports;
    // Opens `volume` exports (set by the daemon; unset = volumes unavailable).
    VolumeOpener openVolume;
};

struct ExportStatus {
    std::string name;
    std::string backend;
    std::string source;
    uint64_t sizeBytes = 0;
    uint32_t blockSize = 0;
    bool readOnly = false;
    bool online = false;
    std::string error;
    uint64_t readOps = 0, writeOps = 0, bytesRead = 0, bytesWritten = 0;
};

struct NbdServiceStatus {
    bool enabled = false;
    bool running = false;
    std::string address;
    uint16_t port = 0;
    std::string unixSocket;
    std::string error;
    std::vector<ExportStatus> exports;
    uint32_t connections = 0;
    uint64_t bytesRead = 0;
    uint64_t bytesWritten = 0;
    uint64_t readOps = 0;
    uint64_t writeOps = 0;
};

class NbdService {
public:
    using LogSink = std::function<void(int level, const std::string& category,
                                       const std::string& message)>;

    explicit NbdService(LogSink sink);
    ~NbdService();

    NbdService(const NbdService&) = delete;
    NbdService& operator=(const NbdService&) = delete;

    bool start(const NbdServiceConfig& config);
    void stop();
    NbdServiceStatus status() const;

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

} // namespace userzfs::nbd
