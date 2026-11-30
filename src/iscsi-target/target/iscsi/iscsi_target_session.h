#pragma once

#include <mutex>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>
#include <map>
#include <set>
#include <atomic>
#include <functional>
#include <memory>
#include <chrono>

#include "iscsi/iscsi_types.h"
#include "iscsi/iscsi_pdu.h"
#include "iscsi/iscsi_auth.h"
#include "iscsi/iscsi_logger.h"
#include "scsi/scsi_command.h"
#include "../config/iscsi_config.h"

// Forward declarations
class LunManager;

// TargetAuthConfig — CHAP authentication settings
struct TargetAuthConfig {
    bool chapRequired = false;
    std::string chapUsername;
    std::string chapSecret;
    bool mutualChapEnabled = false;
    std::string mutualChapUsername;
    std::string mutualChapSecret;
};

// IscsiTargetSession — Swift-compatible C++17 iSCSI session handler
//
// Architecture (Swift port):
//   Networking:      Managed by Swift (Network.framework) on its GCD dispatch queue
//   C++ Session:     Runs on a dedicated dispatch_queue_t (conceptually)
//   Disk I/O:        Inline on session queue for mmap-backed storage (negligible latency)
//
// Callback model:
//   - onPduReceived()       called by Swift layer when PDU arrives
//   - m_sendCallback        invoked by session to send PDUs back to Swift
//   - m_logCallback         invoked for logging (optional, defaults to fprintf)
//
// Lifetime:
//   - Created by Swift layer after new TCP connection
//   - Destroyed when session logout or TCP error occurs
//   - No QObject, QThread, or Qt signal/slot machinery

class IscsiTargetSession {
public:
    // Callback types for Swift integration
    using SendPduCallback = std::function<void(const ByteArray& wireData)>;
    using DigestNegotiatedCallback = std::function<void(bool headerDigest, bool dataDigest)>;
    using LogCallback = std::function<void(const std::string& category, const std::string& message)>;

    // Constructor: Initialize session with connection-level parameters
    // parent and lunManager can be null; Swift provides LUN info dynamically
    IscsiTargetSession(const std::string& targetName,
                      LunManager* lunManager = nullptr);
    ~IscsiTargetSession();

    // Session info accessors
    SessionState state() const;
    std::string initiatorName() const;
    std::string targetName() const;
    uint16_t tsih() const;
    ByteArray isid() const;
    std::string peerAddress() const;
    uint16_t peerPort() const;
    SessionType sessionType() const;

    // Auth config
    void setAuthConfig(const TargetAuthConfig& config);
    void setAuthConfigMap(const std::map<std::string, TargetAuthConfig>& map);

    // LUN manager (can be set/updated before or after login)
    void setLunManager(LunManager* lunManager);
    void setLunManagerMap(const std::map<std::string, LunManager*>& map);

    // Target discovery
    void setAvailableTargets(const std::vector<std::string>& targetNames, uint16_t portalPort);

    // Session negotiation parameters
    void setSessionParameters(uint32_t maxRecvDataSegmentLength,
                             uint32_t maxBurstLength,
                             uint32_t firstBurstLength,
                             bool headerDigest,
                             bool dataDigest,
                             int nopIntervalSec);

    // Apply full RFC 3720 config
    void applyIscsiConfig(const IscsiConfig& cfg);

    // Stats (atomic, lock-free)
    uint64_t bytesRead() const;
    uint64_t bytesWritten() const;
    uint32_t commandCount() const;
    uint32_t outstandingCommandCount() const;

    // Negotiated session parameters (read-only accessors for UI)
    uint32_t statSN() const { return m_statSN; }
    uint32_t expCmdSN() const { return m_expCmdSN; }
    uint32_t maxCmdSN() const { return m_maxCmdSN; }
    uint32_t maxRecvDataSegmentLength() const { return m_maxRecvDataSegmentLength; }
    uint32_t maxBurstLength() const { return m_maxBurstLength; }
    uint32_t firstBurstLength() const { return m_firstBurstLength; }
    bool initialR2T() const { return m_initialR2T; }
    bool immediateData() const { return m_immediateData; }
    int maxOutstandingR2T() const { return m_maxOutstandingR2T; }
    int errorRecoveryLevel() const { return m_errorRecoveryLevel; }
    bool activeHeaderDigest() const { return m_activeHeaderDigest; }
    bool activeDataDigest() const { return m_activeDataDigest; }
    int commandWindowSize() const { return m_commandWindowSize; }
    int defaultTime2Wait() const { return m_cfgDefaultTime2Wait; }
    int defaultTime2Retain() const { return m_cfgDefaultTime2Retain; }
    int maxConnPerSession() const { return m_cfgMaxConnPerSession; }

    // Connected time (seconds since login completed)
    double connectedSeconds() const;

    // Connection info (set by Swift/SessionContext after socket is ready)
    void setConnectionInfo(const std::string& peerAddr, uint16_t peerPort, const std::string& localAddr);

    // Connection state for reconnection
    void onConnectionLost();
    void onConnectionRestored();

    // Request disconnection
    void requestDisconnect();
    // Set once the session wants its connection closed (after a login
    // reject, a cold reset, a protocol error); the connection closes it.
    bool disconnectRequested() const { return m_disconnectRequested.load(); }
    // Answers a PDU with a Reject (RFC 7143 §11.17); the BHS is echoed.
    void rejectPdu(const uint8_t* bhs, uint8_t reason);

    // NOP keep-alive timer (called by SessionContext timer thread)
    void onNopTimerFired();
    int nopIntervalMs() const { return m_nopIntervalMs; }

    // ─── Callbacks (set by Swift/SessionContext) ────────────────────────
    void setSendCallback(SendPduCallback callback);
    void setDigestNegotiatedCallback(DigestNegotiatedCallback callback);
    void setLogCallback(LogCallback callback);

    // ─── Main entry point: PDU received from Swift networking layer ─────
    void onPduReceived(const IscsiPdu& pdu);

private:
    // ─── Internal state ────────────────────────────────────────────────
    SendPduCallback m_sendCallback;
    DigestNegotiatedCallback m_digestNegotiatedCallback;
    LogCallback m_logCallback;

    LunManager* m_lunManager;
    std::map<std::string, LunManager*> m_lunManagerMap;
    std::string m_targetName;
    std::string m_initiatorName;
    std::atomic<int> m_state;
    TargetAuthConfig m_authConfig;
    std::map<std::string, TargetAuthConfig> m_authConfigMap;
    IscsiChapAuth m_chapAuth;

    std::string m_peerAddress;
    uint16_t m_peerPort;
    std::string m_localAddress;

    std::atomic<bool> m_connectionLost;

    // Session parameters
    ByteArray m_isid;
    uint16_t m_tsih;
    uint16_t m_cid;
    uint32_t m_statSN;
    uint32_t m_expCmdSN;
    uint32_t m_maxCmdSN;
    uint32_t m_maxRecvDataSegmentLength;
    std::atomic<bool> m_disconnectRequested{false};
    uint32_t m_maxBurstLength;
    uint32_t m_firstBurstLength;
    bool m_initialR2T;
    bool m_immediateData;
    int m_maxOutstandingR2T;
    int m_errorRecoveryLevel;

    // Configured limits
    uint32_t m_cfgMaxRecvDataSegmentLength;
    uint32_t m_cfgMaxBurstLength;
    uint32_t m_cfgFirstBurstLength;
    bool m_cfgHeaderDigest;
    bool m_cfgDataDigest;
    int m_cfgMaxOutstandingR2T;
    int m_cfgMaxConnPerSession;
    int m_commandWindowSize;
    int m_cfgDefaultTime2Wait;
    int m_cfgDefaultTime2Retain;

    // SCSI INQUIRY defaults
    std::string m_cfgVendorId;
    std::string m_cfgProductId;

    // Login state
    LoginStage m_currentLoginStage;
    bool m_authCompleted;
    // CHAP exchange (RFC 7143 §12.1.3): AuthMethod agreed → CHAP_A agreed and
    // challenge sent → response verified.
    enum class ChapPhase { None, WaitAlgorithm, WaitResponse };
    ChapPhase m_chapPhase = ChapPhase::None;
    uint8_t m_chapIdentifier = 0;
    ByteArray m_chapChallenge;
    // Keys for the next security-stage Login Response.
    std::vector<std::string> m_securityKeys;
    SessionType m_sessionType;

    // NOP keep-alive
    int m_nopIntervalMs;
    bool m_logoutHandled;

    // Digest state
    bool m_activeHeaderDigest;
    bool m_pendingHeaderDigest = false;   // negotiated, applied at Full Feature Phase
    bool m_pendingDataDigest = false;
    // Per-command expected data transfer length and direction, for residual
    // counts (RFC 7143 §11.4.5).  `transferred` is what a write actually took.
    struct CommandTransfer { uint32_t edtl = 0; bool read = false; bool write = false; uint32_t transferred = 0; };
    std::map<uint32_t, CommandTransfer> m_commandTransfers;
    std::mutex m_commandTransfersMutex;
    bool m_activeDataDigest;

    // Stats
    std::atomic<uint64_t> m_bytesRead;
    std::atomic<uint64_t> m_bytesWritten;
    std::atomic<uint32_t> m_commandCount;
    std::atomic<uint32_t> m_outstandingCommandCount;

    // Connected time tracking
    std::chrono::steady_clock::time_point m_connectedSince;

    // Per-LUN media state tracking (SCSI SPC-4 compliance)
    std::map<uint64_t, bool> m_mediumRemovalPrevented;  // PREVENT_ALLOW_MEDIUM_REMOVAL state
    std::set<uint64_t> m_knownLuns;                     // LUNs seen by this session (for removal detection)
    std::set<uint64_t> m_unitAttentionLuns;              // LUNs with pending UNIT ATTENTION

    // Helper: check and consume UNIT ATTENTION for a LUN.
    // Returns true if UNIT ATTENTION was pending (and sends the response).
    bool checkAndConsumeUnitAttention(const IscsiPdu& pdu, uint64_t lun);

    // Helper: detect newly-removed LUNs and set UNIT ATTENTION flags.
    void detectLunChanges(uint64_t lun);

    // Pending writes (for R2T handling)
    struct PendingWrite {
        ByteArray cdb;
        uint64_t lun;
        uint32_t expectedLength;
        ByteArray data;
        uint32_t initiatorTaskTag;
        uint32_t r2tSN;
        int outstandingR2Ts;
        uint32_t nextR2TOffset;
        uint32_t received = 0;          // bytes placed in data so far
        uint32_t unsolicitedLimit = 0;  // end of the unsolicited burst
        bool unsolicitedDone = false;   // R2Ts may be issued
        // Non-block command whose Data-Out buffer is being collected; it is
        // dispatched with the complete buffer as its data segment.
        std::shared_ptr<IscsiPdu> deferredCommand;
    };
    std::map<uint32_t, PendingWrite> m_pendingWrites;

    // Discovery
    std::vector<std::string> m_availableTargetNames;
    uint16_t m_portalPort;

    // ─── Internal helpers ─────────────────────────────────────────────
    void setState(SessionState state);
    uint32_t nextStatSN();
    void generateTSIH();

    // Logging helper
    void log(const std::string& category, const std::string& message);
    void beginTrackedScsiCommand();
    void completeTrackedScsiCommand();

    // Login processing
    void handleLoginRequest(const IscsiPdu& pdu);
    // Returns false when authentication failed (the login must be rejected).
    bool processSecurityNegotiation(const IscsiPdu& pdu, const std::map<std::string, std::string>& params);
    void processOperationalNegotiation(const IscsiPdu& pdu, const std::map<std::string, std::string>& params);
    IscsiPdu createLoginResponse(const IscsiPdu& request, uint8_t statusClass, uint8_t statusDetail,
                                uint8_t currentStage, uint8_t nextStage, bool transit);

    std::map<std::string, std::string> m_negotiatedOpParams;

    // PDU handlers
    void handleScsiCommand(const IscsiPdu& pdu);
    void dispatchScsiCommand(const IscsiPdu& pdu);
    void handleDataOut(const IscsiPdu& pdu);
    void startDataOutCollection(PendingWrite&& pw, const IscsiPdu& cmd);
    void issueR2Ts(PendingWrite& pw);
    void finishPendingWrite(uint32_t itt);
    void handleNopOut(const IscsiPdu& pdu);
    void handleLogoutRequest(const IscsiPdu& pdu);
    void handleTaskManagement(const IscsiPdu& pdu);
    void handleTextRequest(const IscsiPdu& pdu);

    // SCSI command processing (SBC disk)
    void processScsiRead(const IscsiPdu& pdu, const ByteArray& cdb, uint64_t lun);
    void processScsiWrite(const IscsiPdu& pdu, const ByteArray& cdb, uint64_t lun);
    void processScsiInquiry(const IscsiPdu& pdu, uint64_t lun);
    void processScsiReadCapacity(const IscsiPdu& pdu, const ByteArray& cdb, uint64_t lun);
    void processScsiTestUnitReady(const IscsiPdu& pdu, uint64_t lun);
    void processScsiModeSense(const IscsiPdu& pdu, const ByteArray& cdb, uint64_t lun);
    void processScsiModeSelect(const IscsiPdu& pdu, const ByteArray& cdb, uint64_t lun);
    void processScsiReportLuns(const IscsiPdu& pdu);
    void processScsiSyncCache(const IscsiPdu& pdu, uint64_t lun);
    void processScsiSyncCache16(const IscsiPdu& pdu, uint64_t lun);
    void processScsiStartStopUnit(const IscsiPdu& pdu, const ByteArray& cdb, uint64_t lun);
    void processScsiRequestSense(const IscsiPdu& pdu, const ByteArray& cdb, uint64_t lun);
    void processScsiVerify(const IscsiPdu& pdu, uint64_t lun);
    void processScsiWriteVerify(const IscsiPdu& pdu, const ByteArray& cdb, uint64_t lun);
    void processScsiReserve(const IscsiPdu& pdu, uint64_t lun);
    void processScsiRelease(const IscsiPdu& pdu, uint64_t lun);
    void processScsiWriteSame(const IscsiPdu& pdu, const ByteArray& cdb, uint64_t lun);
    void processScsiUnmap(const IscsiPdu& pdu, uint64_t lun);
    void processScsiPrefetch(const IscsiPdu& pdu, uint64_t lun);

    // CD-ROM (MMC) SCSI commands
    void processScsiReadToc(const IscsiPdu& pdu, const ByteArray& cdb, uint64_t lun);
    void processScsiGetConfiguration(const IscsiPdu& pdu, const ByteArray& cdb, uint64_t lun);
    void processScsiGetEventStatusNotification(const IscsiPdu& pdu, const ByteArray& cdb, uint64_t lun);
    void processScsiReadDiscInformation(const IscsiPdu& pdu, const ByteArray& cdb, uint64_t lun);
    void processScsiPreventAllowMediumRemoval(const IscsiPdu& pdu, const ByteArray& cdb, uint64_t lun);
    void processScsiReadTrackInformation(const IscsiPdu& pdu, const ByteArray& cdb, uint64_t lun);

    // Tape (SSC) SCSI commands
    void processScsiRewind(const IscsiPdu& pdu, uint64_t lun);
    void processScsiReadBlockLimits(const IscsiPdu& pdu, uint64_t lun);
    void processScsiWriteFilemarks(const IscsiPdu& pdu, const ByteArray& cdb, uint64_t lun);
    void processScsiSpace(const IscsiPdu& pdu, const ByteArray& cdb, uint64_t lun);
    void processScsiErase(const IscsiPdu& pdu, uint64_t lun);
    void processScsiLoadUnload(const IscsiPdu& pdu, const ByteArray& cdb, uint64_t lun);
    void processScsiLocate(const IscsiPdu& pdu, const ByteArray& cdb, uint64_t lun);
    void processScsiReadPosition(const IscsiPdu& pdu, const ByteArray& cdb, uint64_t lun);
    void processScsiReportDensitySupport(const IscsiPdu& pdu, const ByteArray& cdb, uint64_t lun);

    // Disk I/O helpers
    void asyncWriteBlocks(uint32_t itt, uint64_t lun, uint64_t lba, ByteArray data, uint32_t totalBytes);

    // Response helpers
    void sendScsiResponse(uint32_t initiatorTaskTag, uint8_t status, uint8_t response,
                         const ByteArray& senseData = ByteArray());
    void sendDataIn(uint32_t initiatorTaskTag, const ByteArray& data, bool statusFlag, uint8_t status = 0);
    void sendR2T(uint32_t initiatorTaskTag, uint32_t targetTransferTag,
                uint32_t r2tSN, uint32_t bufferOffset, uint32_t desiredLength);
    ByteArray buildSenseData(uint8_t senseKey, uint8_t asc, uint8_t ascq);
    ByteArray serializePduForWire(const IscsiPdu& pdu) const;

    // Deleted copy/move
    IscsiTargetSession(const IscsiTargetSession&) = delete;
    IscsiTargetSession& operator=(const IscsiTargetSession&) = delete;
};
