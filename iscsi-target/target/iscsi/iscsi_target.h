#pragma once

#include <string>
#include <vector>
#include <map>
#include <memory>
#include <functional>
#include <shared_mutex>

#include "net/platform.h"
#include "../iscsi/iscsi_target_session.h"

class IscsiTargetSession;
class SessionContext;
class LunManager;
class DiskManager;
class IscsiPortal;
class TargetConfigManager;

// Forward declares from other modules
struct IscsiConfig;

// Target-level configuration
struct TargetConfig {
    std::string targetName;  // IQN
    std::string alias;
    TargetAuthConfig authConfig;
    bool enabled = true;
    std::string listenAddress = "0.0.0.0";
    uint16_t listenPort = 3260;
};

struct TargetSessionSnapshot {
    std::string initiatorName;
    std::string initiatorAddress;
    uint16_t initiatorPort = 0;
    uint64_t bytesRead = 0;
    uint64_t bytesWritten = 0;
    uint32_t commandCount = 0;
    uint32_t outstandingCommandCount = 0;

    // Session IDs
    std::string isidHex;   // 6-byte ISID as hex string
    uint16_t tsih = 0;
    uint8_t sessionState = 0;  // SessionState enum value

    // Sequence numbers
    uint32_t statSN = 0;
    uint32_t expCmdSN = 0;
    uint32_t maxCmdSN = 0;

    // Negotiated parameters
    uint32_t maxRecvDataSegmentLength = 0;
    uint32_t maxBurstLength = 0;
    uint32_t firstBurstLength = 0;
    bool initialR2T = false;
    bool immediateData = true;
    int maxOutstandingR2T = 0;
    int errorRecoveryLevel = 0;
    bool headerDigest = false;
    bool dataDigest = false;
    int commandWindowSize = 0;
    int defaultTime2Wait = 0;
    int defaultTime2Retain = 0;
    int maxConnPerSession = 0;

    // Connected time in seconds
    double connectedSeconds = 0;
};

// IscsiTarget — Top-level target controller (C++17 Swift-compatible version)
//
// Manages:
//   - Target configurations (IQNs, LUN mappings)
//   - Session lifecycle (create, destroy, reconnect)
//   - Portal (listening socket)
//   - LUN managers (per target)
//   - Shared DiskManager for all LUN managers

class IscsiTarget {
public:
    using ErrorCallback = std::function<void(const std::string& error)>;

    explicit IscsiTarget(DiskManager* diskManager, TargetConfigManager* configManager = nullptr);
    ~IscsiTarget();

    // Accessors
    DiskManager* diskManager() const;
    class IscsiPortal* portal() const;

    // Target management
    bool addTarget(const TargetConfig& config);
    // New sessions pick up protocol settings saved by the app.
    bool reloadIscsiConfig();
    void removeTarget(const std::string& targetName);
    void updateTarget(const TargetConfig& config);
    std::vector<TargetConfig> targets() const;
    TargetConfig targetConfig(const std::string& targetName) const;
    bool hasTarget(const std::string& targetName) const;

    // LUN management (delegates to per-target LunManager)
    LunManager* lunManager(const std::string& targetName);

    // Portal management
    bool startPortal(const std::string& address = "0.0.0.0", uint16_t port = 3260);
    void stopPortal();
    bool isPortalRunning() const;

    // Session info
    std::vector<IscsiTargetSession*> activeSessions() const;
    std::vector<IscsiTargetSession*> sessionsForTarget(const std::string& targetName) const;
    int sessionCount() const;
    int sessionCountForTarget(const std::string& targetName) const;
    std::vector<TargetSessionSnapshot> sessionSnapshotsForTarget(const std::string& targetName) const;

    // Available target names for discovery
    std::vector<std::string> targetNames() const;

    // Callbacks (set by Swift)
    void setErrorCallback(ErrorCallback callback);

    // Called by Swift when a new TCP connection arrives
    // Returns the created session (or nullptr on error)
    IscsiTargetSession* onNewConnection(SOCKET_TYPE socketFd,
                                       const std::string& peerAddr,
                                       uint16_t peerPort,
                                       const std::string& localAddr);

private:
    std::map<std::string, TargetConfig> m_targets;
    std::map<std::string, LunManager*> m_lunManagers;
    std::vector<SessionContext*> m_sessionContexts;
    std::vector<SessionContext*> m_pendingContexts;
    DiskManager* m_diskManager;
    TargetConfigManager* m_configManager;
    IscsiPortal* m_portal;
    ErrorCallback m_errorCallback;
    mutable std::shared_mutex m_stateLock;

    void log(const std::string& category, const std::string& message);
};
