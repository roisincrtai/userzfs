#pragma once

#include <memory>
#include <functional>
#include <string>
#include <cstdint>

#include "net/tcp_server.h"
#include "iscsi/iscsi_types.h"

// Forward declarations
class IscsiTarget;

// ============================================================================
// IscsiPortal — C++17 iSCSI portal (replaces Swift Network.framework)
// ============================================================================
//
// Manages a TCP server listening on the iSCSI port (default 3260).
// When a new connection arrives, creates an IscsiTargetConnection
// and notifies the parent IscsiTarget.

class IscsiPortal {
public:
    // Callback type: invoked when a new connection is accepted
    using NewConnectionCallback = std::function<void(SOCKET_TYPE socketFd,
                                                      const std::string& peerAddr,
                                                      uint16_t peerPort,
                                                      const std::string& localAddr)>;

    // Constructor: create but don't start
    explicit IscsiPortal(IscsiTarget* target = nullptr);

    // Destructor: stops the portal if running
    ~IscsiPortal();

    // Delete copy, allow move
    IscsiPortal(const IscsiPortal&) = delete;
    IscsiPortal& operator=(const IscsiPortal&) = delete;
    IscsiPortal(IscsiPortal&&) = default;
    IscsiPortal& operator=(IscsiPortal&&) = default;

    // ─── Portal Control ────────────────────────────────────────────

    // Start listening on the specified address and port
    // Throws std::runtime_error on failure
    void start(const std::string& address = "0.0.0.0", uint16_t port = ISCSI_DEFAULT_PORT);

    // Stop the portal gracefully
    void stop();

    // Check if portal is listening
    bool isListening() const;

    // Get the bound address and port
    std::string address() const { return m_address; }
    uint16_t port() const { return m_port; }

    // ─── Callback ────────────────────────────────────────────

    // Set the new connection callback
    void setNewConnectionCallback(NewConnectionCallback callback) {
        m_newConnectionCallback = callback;
    }

private:
    IscsiTarget* m_target;
    std::unique_ptr<TcpServer> m_server;
    NewConnectionCallback m_newConnectionCallback;
    std::string m_address;
    uint16_t m_port;

    // Internal callback for TcpServer
    void onNewConnection(SOCKET_TYPE socketFd);
};
