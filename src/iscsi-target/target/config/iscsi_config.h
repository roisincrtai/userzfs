#pragma once

#include <string>
#include <cstdint>

// ============================================================================
// IscsiConfig — Comprehensive RFC 3720 iSCSI Configuration
// ============================================================================
// All configurable iSCSI parameters from RFC 3720 (chapters 12-13) plus
// operational parameters from open-iscsi. Organized by functional area.
// Each parameter includes its RFC default and negotiation semantics.
//
// Persistence: these structs are serialized as nested JSON by
// target/src/config/target_config_manager_json.mm (Apple; NSJSONSerialization)
// — the same engine Swift uses — so the on-disk file is byte-for-byte
// interoperable with target/src/ui/ConfigManager.swift.  The layout matches
// examples/iscsi_target.json.

// ---------- Portal / Network ----------
struct PortalConfig {
    uint16_t listenPort       = 3260;
    std::string listenAddress    = "0.0.0.0";
    bool    autoStart        = true;         // start portal on app launch
    int     maxConnections   = 128;          // max concurrent TCP connections
    int     maxSessions      = 128;          // max concurrent iSCSI sessions
    int     refreshIntervalMs = 1000;        // UI plot refresh interval (range 100..2000 ms, step 100)

    void resetDefaults();
};

// ---------- Login / Session Negotiation (RFC 3720 §12) ----------
struct SessionConfig {
    // RFC 3720 §12.12: Declarative — each side declares its own max receive
    uint32_t maxRecvDataSegmentLength = 1048576;  // 1 MB; range 512-16777215

    // RFC 3720 §12.12: MIN semantics
    uint32_t maxBurstLength    = 1048576;         // 1 MB; range 512-16777215
    uint32_t firstBurstLength  = 262144;          // 256 KB; range 512-16777215

    // RFC 3720 §12.11: OR semantics (Yes if either side says Yes)
    // Target prefers InitialR2T=No — allows initiator to send unsolicited
    // write data immediately, avoiding R2T round-trip latency.
    bool initialR2T = false;

    // RFC 3720 §12.11: AND semantics (Yes only if both agree)
    // Target prefers ImmediateData=Yes — initiator sends first burst of
    // write data piggybacked on the SCSI command PDU for zero-latency writes.
    bool immediateData = true;

    // RFC 3720 §12.15: MIN semantics
    // Higher values enable R2T pipelining — target can issue multiple R2Ts
    // concurrently, keeping the data pipeline full for better throughput.
    int maxOutstandingR2T = 64;                  // range 1-65535

    // RFC 3720 §12.14: MIN semantics (only 1 supported)
    int maxConnPerSession = 1;                   // range 1-65535

    // Command window size: MaxCmdSN = ExpCmdSN + commandWindowSize.
    // Controls how many SCSI commands the initiator can have in-flight.
    // Larger values improve multi-LUN concurrent throughput.
    int commandWindowSize = 64;                  // range 1-256

    // RFC 3720 §12.17: both fixed to Yes (we require ordered)
    bool dataPDUInOrder       = true;
    bool dataSequenceInOrder  = true;

    void resetDefaults();
};

// ---------- Data Integrity / Digests (RFC 3720 §12.1) ----------
struct DigestConfig {
    // RFC 3720 §12.1: Single-value selection from initiator's offer list
    bool headerDigest = true;   // prefer CRC32C if initiator offers it
    bool dataDigest   = false;  // prefer None unless explicitly enabled

    void resetDefaults();
};

// ---------- Error Recovery (RFC 3720 §12.16-12.18) ----------
struct ErrorRecoveryConfig {
    // RFC 3720 §12.18: MIN semantics — 0=session, 1=digest, 2=connection
    int errorRecoveryLevel = 0;                   // we only support 0

    // RFC 3720 §12.15: MAX semantics — seconds before reconnect
    int defaultTime2Wait   = 2;                   // range 0-3600

    // RFC 3720 §12.16: MIN semantics — seconds to retain session state
    int defaultTime2Retain = 0;                   // range 0-3600

    void resetDefaults();
};

// ---------- Timers / Keep-alive ----------
struct TimerConfig {
    int nopInterval     = 30;   // seconds between NOP-In keep-alives (5-300)
    int nopTimeout      = 30;   // seconds to wait for NOP response (5-300)
    int loginTimeout    = 30;   // seconds max for login phase (5-120)
    int logoutTimeout   = 15;   // seconds max for logout phase (5-60)

    void resetDefaults();
};

// ---------- Authentication (RFC 3720 §11) ----------
struct AuthConfig {
    // Global default auth policy (can be overridden per target)
    bool    chapRequired        = false;
    bool    mutualChapEnabled   = false;
    // Per-target auth credentials are in TargetPersistentConfig::authConfig
    // These global fields only set the default policy

    void resetDefaults();
};

// ---------- Bonjour / mDNS Target Advertisement ----------
// Controls whether the target registers each published IQN as an
// _iscsi._tcp.local. Bonjour service instance.  Initiators browsing the
// same service type can then discover targets without typing IP addresses.
// The publisher is implemented in src/bonjour/bonjour_publisher.{h,cpp}
// using Apple's <dns_sd.h>.  Requires com.apple.security.network.server
// on the target under sandbox (already granted).
struct BonjourConfig {
    bool enabled = true;                      // default: publish on
    std::string servicePrefix = "iSCSI Target"; // display-name prefix

    void resetDefaults();
};

// ---------- Storage Defaults ----------
struct StorageDefaultsConfig {
    std::string defaultVirtualDiskPath;   // set dynamically from home directory
    uint64_t defaultDiskSizeMB = 256; // 256 MB

    // SCSI INQUIRY defaults — used when the disk store has no per-disk override
    std::string defaultVendorId  = "CETUS";    // T10 vendor identification: 8 characters at most, padded with spaces
    std::string defaultProductId = "iSCSI Device"; // 16-char max, padded with spaces

    void resetDefaults();
};

// ============================================================================
// IscsiConfig — Aggregate of all configuration groups
// ============================================================================

// Config schema version — increment when defaults change to trigger upgrade
// v1: initial JSON config
// v2: MaxRecvDataSegmentLength/MaxBurstLength 256KB→1MB, FirstBurstLength 64KB→256KB, ImmediateData default true
// v3: ImmediateData=Yes + InitialR2T=No (fast unsolicited writes), MaxOutstandingR2T 1→4
static constexpr int ISCSI_CONFIG_VERSION = 3;

class IscsiConfig {
public:
    IscsiConfig();

    int configVersion = ISCSI_CONFIG_VERSION;

    // Functional groups
    PortalConfig          portal;
    SessionConfig         session;
    DigestConfig          digest;
    ErrorRecoveryConfig   errorRecovery;
    TimerConfig           timers;
    AuthConfig            auth;
    BonjourConfig         bonjour;
    StorageDefaultsConfig storageDefaults;

    void resetDefaults();
};
