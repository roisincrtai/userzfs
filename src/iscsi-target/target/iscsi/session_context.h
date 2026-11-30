#pragma once

#include <string>
#include <memory>
#include <functional>
#include <cstdint>
#include <atomic>
#include <mutex>
#include <thread>
#include <deque>
#include <condition_variable>

#include "iscsi_target_session.h"
#include "iscsi_target_connection.h"

// SessionContext — Bridges Swift network layer with C++ iSCSI session
//
// Architecture:
//   Swift Network.framework       → onPduReceived() callback
//   IscsiTargetSession            → session logic, SCSI handlers
//   Swift dispatch_queue_t        → serializes session operations (conceptually)
//
// Responsibilities:
//   1. Create session object
//   2. Wire callbacks: Swift network → session PDU handler
//   3. Wire callbacks: session → Swift network (send PDUs)
//   4. Manage session lifecycle

class SessionContext {
public:
    // Callback types for Swift integration
    using SendPduCallback = std::function<void(const ByteArray& wireData)>;
    using SessionCallback = std::function<void(SessionContext*)>;

    // Constructor
    SessionContext(const std::string& peerAddr, uint16_t peerPort, const std::string& localAddr);
    ~SessionContext();

    // Session accessor
    IscsiTargetSession* session() const;

    // Accessors (thread-safe, values immutable after login)
    uint16_t tsih() const;
    ByteArray isid() const;
    std::string initiatorName() const;
    bool isLoggedIn() const;
    bool isConnectionActive() const;

    // Set callbacks (called by Swift layer)
    void setSendPduCallback(SendPduCallback callback);

    // Called by Swift when connection info is ready
    void onConnectionReady();

    // Called by Swift when session is finishing
    void onSessionFinished();

    // Native TCP wiring: attach accepted socket to this session context
    bool attachConnection(SOCKET_TYPE socketFd, const std::string& peerAddr, uint16_t peerPort, const std::string& localAddr);
    void closeConnection();

private:
    std::string m_peerAddr;
    uint16_t m_peerPort;
    std::string m_localAddr;

    std::unique_ptr<IscsiTargetSession> m_session;
    std::unique_ptr<IscsiTargetConnection> m_connection;
    SendPduCallback m_sendCallback;
    mutable std::mutex m_connectionMutex;

    std::thread m_cmdThread;
    std::deque<IscsiPdu> m_rxQueue;
    std::mutex m_queueMutex;
    std::condition_variable m_queueCv;
    std::atomic<bool> m_cmdRunning;

    std::atomic<bool> m_stopped;

    void enqueuePdu(const IscsiPdu& pdu);
    void commandLoop();
    void nopTimerLoop();
    void log(const std::string& category, const std::string& message);

    // NOP keep-alive timer (fires onNopTimerFired on CMD thread)
    std::thread m_nopThread;
    std::mutex m_nopMutex;
    std::condition_variable m_nopCv;
    std::atomic<bool> m_nopRunning;
};
