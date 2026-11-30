#pragma once

#include "platform.h"
#include <atomic>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>
#include <stdexcept>

// ============================================================================
// TcpConnection — Cross-platform TCP socket wrapper
// ============================================================================
//
// A thin, thread-safe wrapper around a connected socket.
// Provides blocking send/recv operations with proper error handling and
// platform abstraction.

class TcpConnection {
public:
    // Constructor: wrap an existing connected socket
    explicit TcpConnection(SOCKET_TYPE socketFd);

    // Destructor: closes the socket if still open
    ~TcpConnection();

    // Delete copy/move
    TcpConnection(const TcpConnection&) = delete;
    TcpConnection& operator=(const TcpConnection&) = delete;
    TcpConnection(TcpConnection&&) = delete;
    TcpConnection& operator=(TcpConnection&&) = delete;

    // ─── Core Send/Recv ────────────────────────────────────────────

    // Send all data with automatic retry on EINTR
    // Throws std::runtime_error on failure
    void send(const uint8_t* data, size_t len);

    // Receive available data (may be less than requested)
    // Returns number of bytes received, throws on error
    size_t recv(uint8_t* buffer, size_t len);

    // Read exactly len bytes, retrying until all data is received
    // Throws std::runtime_error on connection close or error
    void readExact(uint8_t* buffer, size_t len);

    // ─── Connection Management ────────────────────────────────────────

    // Close the socket gracefully (shutdown + close)
    void close();

    // Check if still connected
    bool isConnected() const { return m_socketFd.load() != INVALID_SOCKET_VALUE; }

    // Get the raw socket descriptor (use with caution)
    SOCKET_TYPE socketFd() const { return m_socketFd.load(); }

    // ─── Socket Options ────────────────────────────────────────────

    // Disable Nagle's algorithm for lower latency
    void setTcpNoDelay(bool noDelay);

    // Set socket send and receive buffer sizes (SO_SNDBUF / SO_RCVBUF)
    void setSocketBufferSize(int sendSize, int recvSize);

    // ─── Socket Info Queries ────────────────────────────────────────

    // Get peer (remote) address as string
    std::string peerAddress() const;

    // Get peer (remote) port
    uint16_t peerPort() const;

    // Get local address as string
    std::string localAddress() const;

    // Get local port
    uint16_t localPort() const;

private:
    std::atomic<SOCKET_TYPE> m_socketFd;
    mutable struct sockaddr_storage m_peerAddr;
    mutable struct sockaddr_storage m_localAddr;
    mutable bool m_peerCached;
    mutable bool m_localCached;

    // Cache peer/local addresses on first query
    void cachePeerAddr() const;
    void cacheLocalAddr() const;

    // Helper to format sockaddr_storage as IP string
    static std::string addressToString(const struct sockaddr_storage& addr);
    static uint16_t addressPort(const struct sockaddr_storage& addr);
};
