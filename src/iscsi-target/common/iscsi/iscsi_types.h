#pragma once

#include <cstdint>
#include <cstring>
#include <vector>

// RFC 7143 - iSCSI Protocol Specification

// ============================================================================
// Opcodes
// ============================================================================

enum IscsiOpcode : uint8_t {
    // Initiator opcodes
    NOP_OUT = 0x00,
    SCSI_CMD = 0x01,
    TASK_MGMT = 0x02,
    LOGIN_REQ = 0x03,
    TEXT_REQ = 0x04,
    DATA_OUT = 0x05,
    LOGOUT_REQ = 0x06,

    // Target opcodes
    NOP_IN = 0x20,
    SCSI_RESP = 0x21,
    TASK_MGMT_RESP = 0x22,
    LOGIN_RESP = 0x23,
    TEXT_RESP = 0x24,
    DATA_IN = 0x25,
    LOGOUT_RESP = 0x26,
    R2T = 0x31,
    ASYNC_MSG = 0x32,
    REJECT = 0x3F
};

// ============================================================================
// Login Stage
// ============================================================================

enum LoginStage : uint8_t {
    SecurityNegotiation = 0,
    OperationalNegotiation = 1,
    FullFeaturePhase = 3
};

// ============================================================================
// Session Type
// ============================================================================

enum SessionType : uint8_t {
    Normal,
    Discovery
};

// ============================================================================
// Task Management Function
// ============================================================================

enum TaskManagementFunction : uint8_t {
    AbortTask = 1,
    AbortTaskSet = 2,
    ClearACA = 3,
    ClearTaskSet = 4,
    LogicalUnitReset = 5,
    TargetWarmReset = 6,
    TargetColdReset = 7
};

// ============================================================================
// Error Recovery Level
// ============================================================================

enum ErrorRecoveryLevel : uint8_t {
    Session = 0,
    Digest = 1,
    Connection = 2
};

// ============================================================================
// Connection State
// ============================================================================

enum ConnectionState : uint8_t {
    Disconnected,
    Connecting,
    Connected,
    Authenticating,
    Authenticated,
    Closing,
    ConnError
};

// ============================================================================
// Session State
// ============================================================================

enum SessionState : uint8_t {
    Free = 0,
    Active = 1,
    LoggedIn = 2,
    Failed = 3,
    LoggedOut = 4,
    LoginInProgress = 5,
    LogoutInProgress = 6
};

// ============================================================================
// Constants
// ============================================================================

constexpr uint8_t ISCSI_VERSION = 0x00;
constexpr uint16_t ISCSI_DEFAULT_PORT = 3260;
constexpr int ISCSI_BHS_SIZE = 48;
constexpr uint32_t MAX_RECV_DATA_SEGMENT_LENGTH = 1048576;      // 1 MB
constexpr uint32_t MAX_BURST_LENGTH = 1048576;                  // 1 MB
constexpr uint32_t FIRST_BURST_LENGTH = 262144;                 // 256 KB
constexpr uint16_t DEFAULT_TIME2WAIT = 2;
constexpr uint16_t DEFAULT_TIME2RETAIN = 20;

// iSCSI PDU flags for various opcodes
constexpr uint8_t ISCSI_FLAG_IMMEDIATE = 0x40;
constexpr uint8_t ISCSI_FLAG_FINAL = 0x80;

// Login request/response flags
constexpr uint8_t ISCSI_LOGIN_FLAG_TRANSIT = 0x80;
constexpr uint8_t ISCSI_LOGIN_FLAG_CONTINUE = 0x40;

// ============================================================================
// Convenience type alias (replaces QByteArray)
// ============================================================================

using ByteArray = std::vector<uint8_t>;

// ============================================================================
// ISID Structure (6 bytes: Initiator Session ID)
// ============================================================================

struct ISID {
    uint8_t typeQualifier[2];
    uint8_t reserved[4];

    ISID() {
        memset(typeQualifier, 0, 2);
        memset(reserved, 0, 4);
    }

    ByteArray toByteArray() const {
        ByteArray data(6);
        memcpy(data.data(), typeQualifier, 2);
        memcpy(data.data() + 2, reserved, 4);
        return data;
    }

    static ISID fromByteArray(const ByteArray& data) {
        ISID isid;
        if (data.size() >= 6) {
            isid.typeQualifier[0] = data[0];
            isid.typeQualifier[1] = data[1];
            isid.reserved[0] = data[2];
            isid.reserved[1] = data[3];
            isid.reserved[2] = data[4];
            isid.reserved[3] = data[5];
        }
        return isid;
    }
};
