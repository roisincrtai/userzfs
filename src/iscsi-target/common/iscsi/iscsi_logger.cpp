#include "iscsi_logger.h"
#include <mutex>
#include <cstdio>

// ============================================================================
// Singleton
// ============================================================================

IscsiLogger* IscsiLogger::s_instance = nullptr;

IscsiLogger* IscsiLogger::instance() {
    static IscsiLogger s_logger;
    s_instance = &s_logger;
    return s_instance;
}

IscsiLogger::IscsiLogger()
    : m_minLevel(static_cast<uint8_t>(LogInfo)) {
}

void IscsiLogger::setLogCallback(LogCallback callback) {
    std::unique_lock<std::shared_mutex> lock(m_mutex);   // exclusive lock — rare path
    m_callback = std::move(callback);
    m_hasCallback.store(m_callback != nullptr, std::memory_order_release);
}

// ============================================================================
// Core Logging
// ============================================================================

void IscsiLogger::log(LogLevel level, const std::string& category, const std::string& message,
                       const std::string& direction) {
    if (level < static_cast<LogLevel>(m_minLevel.load(std::memory_order_acquire))) return;

    LogEntry entry;
    entry.timestamp = std::chrono::system_clock::now();
    entry.level = level;
    entry.category = category;
    entry.message = message;
    entry.direction = direction;

    // Fast-path: atomic check avoids lock when no callback is registered
    if (m_hasCallback.load(std::memory_order_acquire)) {
        std::shared_lock<std::shared_mutex> lock(m_mutex);   // shared (read) lock — many concurrent log() callers
        if (m_callback) {
            m_callback(entry);
        }
    }
    // Also print to stderr so launching the binary from a terminal (e.g.
    // `./CetusISCSI-Initiator.app/Contents/MacOS/CetusISCSI-Initiator`) shows
    // logs live in that terminal, AND so launches from Finder/Dock
    // surface them via the unified macOS system log (Console.app filtered
    // by the process name).  Subject to the same `m_minLevel` filter that
    // gated the callback above, so TRACE/DEBUG noise can still be
    // silenced via `setMinLevel()`.
    fprintf(stderr, "[%s] [%s] %s%s\n",
            levelToString(level).c_str(),
            category.c_str(),
            direction.empty() ? "" : (direction + " ").c_str(),
            message.c_str());
}

void IscsiLogger::trace(const std::string& category, const std::string& msg, const std::string& dir) { log(LogTrace, category, msg, dir); }
void IscsiLogger::debug(const std::string& category, const std::string& msg, const std::string& dir) { log(LogDebug, category, msg, dir); }
void IscsiLogger::info(const std::string& category, const std::string& msg, const std::string& dir) { log(LogInfo, category, msg, dir); }
void IscsiLogger::warn(const std::string& category, const std::string& msg, const std::string& dir) { log(LogWarning, category, msg, dir); }
void IscsiLogger::error(const std::string& category, const std::string& msg, const std::string& dir) { log(LogError, category, msg, dir); }

// ============================================================================
// PDU Logging Helpers
// ============================================================================

static LogLevel pduLogLevel(IscsiOpcode op) {
    switch (op) {
    case LOGIN_REQ: case LOGIN_RESP: case LOGOUT_REQ: case LOGOUT_RESP:
    case TEXT_REQ: case TEXT_RESP: case ASYNC_MSG: case REJECT:
        return LogInfo;
    case NOP_OUT: case NOP_IN:
        return LogTrace;
    default:
        return LogDebug;
    }
}

void IscsiLogger::logPduSend(const IscsiPdu& pdu, const std::string& context) {
    IscsiOpcode op = static_cast<IscsiOpcode>(pdu.opcode());
    LogLevel level = pduLogLevel(op);
    if (level < static_cast<LogLevel>(m_minLevel.load(std::memory_order_acquire))) return;

    std::string msg = pduSummary(pdu);
    if (!context.empty()) msg += " [" + context + "]";
    log(level, "PDU", msg, "TX");
}

void IscsiLogger::logPduRecv(const IscsiPdu& pdu, const std::string& context) {
    IscsiOpcode op = static_cast<IscsiOpcode>(pdu.opcode());
    LogLevel level = pduLogLevel(op);
    if (level < static_cast<LogLevel>(m_minLevel.load(std::memory_order_acquire))) return;

    std::string msg = pduSummary(pdu);
    if (!context.empty()) msg += " [" + context + "]";
    log(level, "PDU", msg, "RX");
}

void IscsiLogger::setMinLevel(LogLevel level) {
    m_minLevel.store(static_cast<uint8_t>(level), std::memory_order_release);
}

LogLevel IscsiLogger::minLevel() const {
    return static_cast<LogLevel>(m_minLevel.load(std::memory_order_acquire));
}

// ============================================================================
// Format Helpers
// ============================================================================

std::string IscsiLogger::levelToString(LogLevel level) {
    switch (level) {
    case LogTrace:   return "TRACE";
    case LogDebug:   return "DEBUG";
    case LogInfo:    return "INFO";
    case LogWarning: return "WARN";
    case LogError:   return "ERROR";
    default:         return "???";
    }
}

std::string IscsiLogger::opcodeToString(IscsiOpcode opcode) {
    switch (opcode) {
    case NOP_OUT:        return "NOP-Out";
    case SCSI_CMD:       return "SCSI-Command";
    case TASK_MGMT:      return "Task-Management-Request";
    case LOGIN_REQ:      return "Login-Request";
    case TEXT_REQ:       return "Text-Request";
    case DATA_OUT:       return "Data-Out";
    case LOGOUT_REQ:     return "Logout-Request";
    case NOP_IN:         return "NOP-In";
    case SCSI_RESP:      return "SCSI-Response";
    case TASK_MGMT_RESP: return "Task-Management-Response";
    case LOGIN_RESP:     return "Login-Response";
    case TEXT_RESP:      return "Text-Response";
    case DATA_IN:        return "Data-In";
    case LOGOUT_RESP:    return "Logout-Response";
    case R2T:            return "R2T";
    case ASYNC_MSG:      return "Async-Message";
    case REJECT:         return "Reject";
    default: {
        char buf[32];
        snprintf(buf, sizeof(buf), "Unknown(0x%02x)", static_cast<uint8_t>(opcode));
        return buf;
    }
    }
}

std::string IscsiLogger::pduSummary(const IscsiPdu& pdu) {
    IscsiOpcode op = pdu.opcode();
    std::string summary = opcodeToString(op);
    char buf[256];

    snprintf(buf, sizeof(buf), " ITT=0x%08x", pdu.initiatorTaskTag());
    summary += buf;

    uint32_t dataLen = pdu.dataSegmentLength();
    if (dataLen > 0) {
        snprintf(buf, sizeof(buf), " DataLen=%u", dataLen);
        summary += buf;
    }

    switch (op) {
    case LOGIN_REQ: case LOGIN_RESP:
        snprintf(buf, sizeof(buf), " CSG=%u NSG=%u", pdu.currentStage(), pdu.nextStage());
        summary += buf;
        if (pdu.transitBit()) summary += " T";
        if (op == LOGIN_RESP) {
            snprintf(buf, sizeof(buf), " Status=%u.%u", pdu.statusClass(), pdu.statusDetail());
            summary += buf;
        }
        break;
    case SCSI_CMD:
        snprintf(buf, sizeof(buf), " CmdSN=%u", pdu.cmdSN());
        summary += buf;
        if (pdu.getReadBit()) summary += " R";
        if (pdu.getWriteBit()) summary += " W";
        snprintf(buf, sizeof(buf), " ExpDataLen=%u", pdu.expectedDataTransferLength());
        summary += buf;
        break;
    case SCSI_RESP:
        snprintf(buf, sizeof(buf), " StatSN=%u Status=0x%02x Response=0x%02x",
                 pdu.statSN(), pdu.getScsiStatus(), pdu.getResponse());
        summary += buf;
        break;
    case DATA_IN:
        snprintf(buf, sizeof(buf), " DataSN=%u Offset=%u", pdu.dataSN(), pdu.bufferOffset());
        summary += buf;
        if (pdu.getStatusBit()) {
            snprintf(buf, sizeof(buf), " S Status=0x%02x", pdu.getScsiStatus());
            summary += buf;
        }
        if (pdu.getFinalBit()) summary += " F";
        break;
    case DATA_OUT:
        snprintf(buf, sizeof(buf), " DataSN=%u Offset=%u TTT=0x%08x",
                 pdu.dataSN(), pdu.bufferOffset(), pdu.targetTransferTag());
        summary += buf;
        if (pdu.getFinalBit()) summary += " F";
        break;
    case R2T:
        snprintf(buf, sizeof(buf), " TTT=0x%08x Offset=%u DesiredLen=%u",
                 pdu.targetTransferTag(), pdu.bufferOffset(), pdu.expectedDataTransferLength());
        summary += buf;
        break;
    case NOP_OUT: case NOP_IN:
        snprintf(buf, sizeof(buf), " TTT=0x%08x", pdu.targetTransferTag());
        summary += buf;
        break;
    case REJECT:
        snprintf(buf, sizeof(buf), " Reason=0x%02x", pdu.getReason());
        summary += buf;
        break;
    case TASK_MGMT:
        snprintf(buf, sizeof(buf), " Func=%u", pdu.getTaskManagementFunction());
        summary += buf;
        break;
    default:
        break;
    }
    return summary;
}

std::string IscsiLogger::connectionStateToString(ConnectionState state) {
    switch (state) {
    case Disconnected:    return "Disconnected";
    case Connecting:      return "Connecting";
    case Connected:       return "Connected";
    case Authenticating:  return "Authenticating";
    case Authenticated:   return "Authenticated";
    case Closing:         return "Closing";
    case ConnError:       return "Error";
    default:              return "Unknown";
    }
}

std::string IscsiLogger::sessionStateToString(SessionState state) {
    switch (state) {
    case Free:              return "Free";
    case Active:            return "Active";
    case LoggedIn:          return "LoggedIn";
    case Failed:            return "Failed";
    case LoggedOut:         return "LoggedOut";
    case LoginInProgress:   return "LoginInProgress";
    case LogoutInProgress:  return "LogoutInProgress";
    default:                return "Unknown";
    }
}

std::string IscsiLogger::loginStageToString(uint8_t stage) {
    switch (stage) {
    case SecurityNegotiation:     return "SecurityNegotiation";
    case OperationalNegotiation:  return "OperationalNegotiation";
    case FullFeaturePhase:        return "FullFeaturePhase";
    default: {
        char buf[32];
        snprintf(buf, sizeof(buf), "Unknown(%u)", stage);
        return buf;
    }
    }
}
