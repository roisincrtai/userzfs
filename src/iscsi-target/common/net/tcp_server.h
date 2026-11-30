#pragma once

#include "platform.h"
#include <cstdint>
#include <functional>
#include <memory>
#include <thread>
#include <atomic>
#include <string>

// ============================================================================
// TcpServer — Cross-platform TCP server with accept loop
// ============================================================================
//
// A simple, blocking TCP server that:
//  - Binds to a port and listens for connections
//  - Runs an accept loop in a dedicated std::thread
//  - Calls a callback for each new connection (passing socket fd)
//  - Supports non-blocking shutdown via eventfd (Linux) or self-pipe (macOS/Windows)

class TcpServer {
public:
    // Callback type: called for each new connection with the socket file descriptor
    using ConnectionCallback = std::function<void(SOCKET_TYPE socketFd)>;

    // Constructor: create but don't start
    explicit TcpServer(ConnectionCallback callback = nullptr);

    // Destructor: stops the server if running
    ~TcpServer();

    // Delete copy, allow move
    TcpServer(const TcpServer&) = delete;
    TcpServer& operator=(const TcpServer&) = delete;
    TcpServer(TcpServer&&) = delete;
    TcpServer& operator=(TcpServer&&) = delete;

    // ─── Server Control ────────────────────────────────────────────

    // Start listening on the specified address and port
    // Throws std::runtime_error on failure
    void start(const std::string& address = "0.0.0.0", uint16_t port = 3260);

    // Stop the server gracefully
    void stop();

    // Check if server is running
    bool isRunning() const { return m_running; }

    // Get the bound port (useful if started with port 0 for dynamic binding)
    uint16_t boundPort() const { return m_boundPort; }

    // ─── Callback ────────────────────────────────────────────

    // Set the connection callback
    void setConnectionCallback(ConnectionCallback callback) {
        m_callback = callback;
    }

private:
    ConnectionCallback m_callback;
    SOCKET_TYPE m_listenSocket;
    std::unique_ptr<std::thread> m_acceptThread;
    std::atomic<bool> m_running;
    uint16_t m_boundPort;

#ifndef _WIN32
    // Use eventfd on Linux, self-pipe on macOS
    int m_stopFd;  // eventfd on Linux, read-end of pipe on macOS
    int m_stopWrite;  // -1 on Linux (not used), write-end of pipe on macOS
#else
    // On Windows, use WSAEventSelect with manual shutdown flag
    WSAEVENT m_stopEvent;
#endif

    // The accept loop (runs in dedicated thread)
    void acceptLoop();

    // Platform-specific: signal the accept loop to stop
    void signalStop();

    // Platform-specific: check if stop signal was received
    bool shouldStop() const;
};
