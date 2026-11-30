#pragma once

#include "iscsi_types.h"
#include "iscsi_pdu.h"
#include <cstdint>
#include <string>
#include <functional>
#include <shared_mutex>
#include <atomic>
#include <chrono>

// ============================================================================
// Log Level
// ============================================================================

enum LogLevel : uint8_t {
    LogTrace = 0,
    LogDebug = 1,
    LogInfo = 2,
    LogWarning = 3,
    LogError = 4
};

// ============================================================================
// Log Entry
// ============================================================================

struct LogEntry {
    std::chrono::system_clock::time_point timestamp;
    LogLevel level;
    std::string category;   // e.g., "PDU", "Login", "SCSI", "Connection", "Session"
    std::string message;
    std::string direction;  // "TX", "RX", or "" for internal events
};

// ============================================================================
// IscsiLogger - Protocol Logger (Singleton)
// ============================================================================
// Replaced Qt signals with a callback-based approach.
// Swift UI layer registers a callback to receive log entries.

class IscsiLogger {
public:
    using LogCallback = std::function<void(const LogEntry&)>;

    static IscsiLogger* instance();

    // Set callback for log entries (replaces Qt signal)
    void setLogCallback(LogCallback callback);

    // Logging methods
    void log(LogLevel level, const std::string& category, const std::string& message,
             const std::string& direction = "");

    // Convenience methods
    void trace(const std::string& category, const std::string& msg, const std::string& dir = "");
    void debug(const std::string& category, const std::string& msg, const std::string& dir = "");
    void info(const std::string& category, const std::string& msg, const std::string& dir = "");
    void warn(const std::string& category, const std::string& msg, const std::string& dir = "");
    void error(const std::string& category, const std::string& msg, const std::string& dir = "");

    // PDU logging helpers
    void logPduSend(const IscsiPdu& pdu, const std::string& context = "");
    void logPduRecv(const IscsiPdu& pdu, const std::string& context = "");

    // Minimum log level filter
    void setMinLevel(LogLevel level);
    LogLevel minLevel() const;

    // Format helpers
    static std::string levelToString(LogLevel level);
    static std::string opcodeToString(IscsiOpcode opcode);
    static std::string pduSummary(const IscsiPdu& pdu);
    static std::string connectionStateToString(ConnectionState state);
    static std::string sessionStateToString(SessionState state);
    static std::string loginStageToString(uint8_t stage);

private:
    IscsiLogger();
    static IscsiLogger* s_instance;
    std::atomic<uint8_t> m_minLevel;
    std::atomic<bool> m_hasCallback{false};   // fast-path: skip lock when no callback
    mutable std::shared_mutex m_mutex;        // shared (read) for log(), exclusive (write) for setLogCallback()
    LogCallback m_callback;
};
