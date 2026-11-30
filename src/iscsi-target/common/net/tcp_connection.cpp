#include "tcp_connection.h"
#include <cstring>
#include <stdexcept>
#include <sstream>

#ifdef _WIN32
    #include <winsock2.h>
    #include <ws2tcpip.h>
#else
    #include <sys/socket.h>
    #include <netinet/in.h>
    #include <netinet/tcp.h>
    #include <arpa/inet.h>
    #include <unistd.h>
    #include <errno.h>
#endif

// ============================================================================
// Constructor / Destructor
// ============================================================================

TcpConnection::TcpConnection(SOCKET_TYPE socketFd)
    : m_socketFd(socketFd), m_peerCached(false), m_localCached(false) {
    if (m_socketFd.load(std::memory_order_acquire) == INVALID_SOCKET_VALUE) {
        throw std::runtime_error("TcpConnection: invalid socket descriptor");
    }
    memset(&m_peerAddr, 0, sizeof(m_peerAddr));
    memset(&m_localAddr, 0, sizeof(m_localAddr));
}

TcpConnection::~TcpConnection() {
    close();
}

// ============================================================================
// Send / Recv
// ============================================================================

void TcpConnection::send(const uint8_t* data, size_t len) {
    if (m_socketFd.load(std::memory_order_acquire) == INVALID_SOCKET_VALUE) {
        throw std::runtime_error("TcpConnection::send: socket not connected");
    }
    if (len == 0) {
        return;
    }

    size_t sent = 0;
    while (sent < len) {
        const SOCKET_TYPE socketFd = m_socketFd.load(std::memory_order_acquire);
        if (socketFd == INVALID_SOCKET_VALUE) {
            throw std::runtime_error("TcpConnection::send: socket not connected");
        }

        size_t toSend = len - sent;

#ifdef _WIN32
        int n = ::send(socketFd, reinterpret_cast<const char*>(data + sent),
                       static_cast<int>(toSend), 0);
        if (n == SOCKET_ERROR) {
            int err = WSAGetLastError();
            throw std::runtime_error("TcpConnection::send: " + Socket::errorString(err));
        }
#else
        ssize_t n = ::send(socketFd, data + sent, toSend, MSG_NOSIGNAL);
        if (n == -1) {
            int err = errno;
            if (err == EINTR) {
                continue;  // Retry on interrupt
            }
            throw std::runtime_error("TcpConnection::send: " + Socket::errorString(err));
        }
#endif

        if (n == 0) {
            throw std::runtime_error("TcpConnection::send: connection closed");
        }
        sent += static_cast<size_t>(n);
    }
}

size_t TcpConnection::recv(uint8_t* buffer, size_t len) {
    const SOCKET_TYPE socketFd = m_socketFd.load(std::memory_order_acquire);
    if (socketFd == INVALID_SOCKET_VALUE) {
        throw std::runtime_error("TcpConnection::recv: socket not connected");
    }
    if (len == 0) {
        return 0;
    }

#ifdef _WIN32
    int n = ::recv(socketFd, reinterpret_cast<char*>(buffer),
                   static_cast<int>(len), 0);
    if (n == SOCKET_ERROR) {
        int err = WSAGetLastError();
        throw std::runtime_error("TcpConnection::recv: " + Socket::errorString(err));
    }
    if (n == 0) {
        // Connection closed
        SOCKET_TYPE expected = socketFd;
        m_socketFd.compare_exchange_strong(expected, INVALID_SOCKET_VALUE,
                                           std::memory_order_acq_rel);
        return 0;
    }
    return static_cast<size_t>(n);
#else
    ssize_t n = ::recv(socketFd, buffer, len, 0);
    if (n == -1) {
        int err = errno;
        if (err == EINTR) {
            return 0;  // Treat EINTR as no data available
        }
        throw std::runtime_error("TcpConnection::recv: " + Socket::errorString(err));
    }
    if (n == 0) {
        // Connection closed by peer
        SOCKET_TYPE expected = socketFd;
        m_socketFd.compare_exchange_strong(expected, INVALID_SOCKET_VALUE,
                                           std::memory_order_acq_rel);
        return 0;
    }
    return static_cast<size_t>(n);
#endif
}

void TcpConnection::readExact(uint8_t* buffer, size_t len) {
    if (m_socketFd.load(std::memory_order_acquire) == INVALID_SOCKET_VALUE) {
        throw std::runtime_error("TcpConnection::readExact: socket not connected");
    }
    if (len == 0) {
        return;
    }

    size_t received = 0;
    while (received < len) {
        const SOCKET_TYPE socketFd = m_socketFd.load(std::memory_order_acquire);
        if (socketFd == INVALID_SOCKET_VALUE) {
            throw std::runtime_error("TcpConnection::readExact: socket not connected");
        }

        size_t remaining = len - received;

#ifdef _WIN32
        int n = ::recv(socketFd, reinterpret_cast<char*>(buffer + received),
                       static_cast<int>(remaining), 0);
        if (n == SOCKET_ERROR) {
            int err = WSAGetLastError();
            throw std::runtime_error("TcpConnection::readExact: " + Socket::errorString(err));
        }
        if (n == 0) {
            throw std::runtime_error("TcpConnection::readExact: connection closed");
        }
#else
        ssize_t n = ::recv(socketFd, buffer + received, remaining, 0);
        if (n == -1) {
            int err = errno;
            if (err == EINTR) {
                continue;  // Retry on interrupt
            }
            throw std::runtime_error("TcpConnection::readExact: " + Socket::errorString(err));
        }
        if (n == 0) {
            throw std::runtime_error("TcpConnection::readExact: connection closed");
        }
#endif

        received += static_cast<size_t>(n);
    }
}

// ============================================================================
// Connection Management
// ============================================================================

void TcpConnection::close() {
    const SOCKET_TYPE socketFd = m_socketFd.exchange(INVALID_SOCKET_VALUE,
                                                     std::memory_order_acq_rel);
    if (socketFd != INVALID_SOCKET_VALUE) {
        Socket::shutdown(socketFd);
        Socket::close(socketFd);
    }
}

// ============================================================================
// Socket Options
// ============================================================================

void TcpConnection::setTcpNoDelay(bool noDelay) {
    const SOCKET_TYPE socketFd = m_socketFd.load(std::memory_order_acquire);
    if (socketFd == INVALID_SOCKET_VALUE) {
        throw std::runtime_error("TcpConnection::setTcpNoDelay: socket not connected");
    }

#ifdef _WIN32
    BOOL opt = noDelay ? TRUE : FALSE;
    if (setsockopt(socketFd, IPPROTO_TCP, TCP_NODELAY,
                   reinterpret_cast<const char*>(&opt), sizeof(opt)) == SOCKET_ERROR) {
        int err = WSAGetLastError();
        throw std::runtime_error("TcpConnection::setTcpNoDelay: " + Socket::errorString(err));
    }
#else
    int opt = noDelay ? 1 : 0;
    if (setsockopt(socketFd, IPPROTO_TCP, TCP_NODELAY, &opt, sizeof(opt)) == -1) {
        int err = errno;
        throw std::runtime_error("TcpConnection::setTcpNoDelay: " + Socket::errorString(err));
    }
#endif
}

void TcpConnection::setSocketBufferSize(int sendSize, int recvSize) {
    const SOCKET_TYPE socketFd = m_socketFd.load(std::memory_order_acquire);
    if (socketFd == INVALID_SOCKET_VALUE) {
        throw std::runtime_error("TcpConnection::setSocketBufferSize: socket not connected");
    }

#ifdef _WIN32
    int snd = sendSize;
    if (setsockopt(socketFd, SOL_SOCKET, SO_SNDBUF,
                   reinterpret_cast<const char*>(&snd), sizeof(snd)) == SOCKET_ERROR) {
        int err = WSAGetLastError();
        throw std::runtime_error("TcpConnection::setSocketBufferSize(SO_SNDBUF): " + Socket::errorString(err));
    }
    int rcv = recvSize;
    if (setsockopt(socketFd, SOL_SOCKET, SO_RCVBUF,
                   reinterpret_cast<const char*>(&rcv), sizeof(rcv)) == SOCKET_ERROR) {
        int err = WSAGetLastError();
        throw std::runtime_error("TcpConnection::setSocketBufferSize(SO_RCVBUF): " + Socket::errorString(err));
    }
#else
    int snd = sendSize;
    if (setsockopt(socketFd, SOL_SOCKET, SO_SNDBUF, &snd, sizeof(snd)) == -1) {
        int err = errno;
        throw std::runtime_error("TcpConnection::setSocketBufferSize(SO_SNDBUF): " + Socket::errorString(err));
    }
    int rcv = recvSize;
    if (setsockopt(socketFd, SOL_SOCKET, SO_RCVBUF, &rcv, sizeof(rcv)) == -1) {
        int err = errno;
        throw std::runtime_error("TcpConnection::setSocketBufferSize(SO_RCVBUF): " + Socket::errorString(err));
    }
#endif
}

// ============================================================================
// Socket Info Queries
// ============================================================================

void TcpConnection::cachePeerAddr() const {
    if (m_peerCached) {
        return;
    }

    const SOCKET_TYPE socketFd = m_socketFd.load(std::memory_order_acquire);
    if (socketFd == INVALID_SOCKET_VALUE) {
        throw std::runtime_error("TcpConnection::cachePeerAddr: socket not connected");
    }

    socklen_t len = sizeof(m_peerAddr);
    if (getpeername(socketFd, reinterpret_cast<struct sockaddr*>(&m_peerAddr), &len) == -1) {
        int err = Socket::getLastError();
        throw std::runtime_error("TcpConnection::cachePeerAddr: " + Socket::errorString(err));
    }
    m_peerCached = true;
}

void TcpConnection::cacheLocalAddr() const {
    if (m_localCached) {
        return;
    }

    const SOCKET_TYPE socketFd = m_socketFd.load(std::memory_order_acquire);
    if (socketFd == INVALID_SOCKET_VALUE) {
        throw std::runtime_error("TcpConnection::cacheLocalAddr: socket not connected");
    }

    socklen_t len = sizeof(m_localAddr);
    if (getsockname(socketFd, reinterpret_cast<struct sockaddr*>(&m_localAddr), &len) == -1) {
        int err = Socket::getLastError();
        throw std::runtime_error("TcpConnection::cacheLocalAddr: " + Socket::errorString(err));
    }
    m_localCached = true;
}

std::string TcpConnection::addressToString(const struct sockaddr_storage& addr) {
    char buffer[INET6_ADDRSTRLEN];
    const struct sockaddr* sa = reinterpret_cast<const struct sockaddr*>(&addr);

    if (sa->sa_family == AF_INET) {
        const struct sockaddr_in* sin = reinterpret_cast<const struct sockaddr_in*>(&addr);
        if (inet_ntop(AF_INET, &sin->sin_addr, buffer, sizeof(buffer)) != nullptr) {
            return std::string(buffer);
        }
    } else if (sa->sa_family == AF_INET6) {
        const struct sockaddr_in6* sin6 = reinterpret_cast<const struct sockaddr_in6*>(&addr);
        if (inet_ntop(AF_INET6, &sin6->sin6_addr, buffer, sizeof(buffer)) != nullptr) {
            return std::string(buffer);
        }
    }

    return "unknown";
}

uint16_t TcpConnection::addressPort(const struct sockaddr_storage& addr) {
    const struct sockaddr* sa = reinterpret_cast<const struct sockaddr*>(&addr);

    if (sa->sa_family == AF_INET) {
        const struct sockaddr_in* sin = reinterpret_cast<const struct sockaddr_in*>(&addr);
        return ntohs(sin->sin_port);
    } else if (sa->sa_family == AF_INET6) {
        const struct sockaddr_in6* sin6 = reinterpret_cast<const struct sockaddr_in6*>(&addr);
        return ntohs(sin6->sin6_port);
    }

    return 0;
}

std::string TcpConnection::peerAddress() const {
    cachePeerAddr();
    return addressToString(m_peerAddr);
}

uint16_t TcpConnection::peerPort() const {
    cachePeerAddr();
    return addressPort(m_peerAddr);
}

std::string TcpConnection::localAddress() const {
    cacheLocalAddr();
    return addressToString(m_localAddr);
}

uint16_t TcpConnection::localPort() const {
    cacheLocalAddr();
    return addressPort(m_localAddr);
}
