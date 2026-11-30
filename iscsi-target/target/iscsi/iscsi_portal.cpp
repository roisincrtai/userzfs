#include "iscsi_portal.h"
#include "iscsi_target.h"
#include <stdexcept>
#include <cstring>

#ifdef _WIN32
    #include <winsock2.h>
    #include <ws2tcpip.h>
#else
    #include <sys/socket.h>
    #include <netinet/in.h>
    #include <arpa/inet.h>
#endif

// ============================================================================
// Constructor / Destructor
// ============================================================================

IscsiPortal::IscsiPortal(IscsiTarget* target)
    : m_target(target),
      m_server(nullptr),
      m_address("0.0.0.0"),
      m_port(ISCSI_DEFAULT_PORT) {
}

IscsiPortal::~IscsiPortal() {
    stop();
}

// ============================================================================
// Portal Control
// ============================================================================

void IscsiPortal::start(const std::string& address, uint16_t port) {
    if (isListening()) {
        throw std::runtime_error("IscsiPortal::start: portal already listening");
    }

    m_address = address;
    m_port = port;

    // Create TCP server with callback
    m_server = std::make_unique<TcpServer>(
        [this](SOCKET_TYPE socketFd) { onNewConnection(socketFd); }
    );

    try {
        m_server->start(address, port);
    } catch (const std::exception& e) {
        m_server.reset();
        throw;
    }
}

void IscsiPortal::stop() {
    if (m_server) {
        m_server->stop();
        m_server.reset();
    }
}

bool IscsiPortal::isListening() const {
    return m_server && m_server->isRunning();
}

// ============================================================================
// Internal Callbacks
// ============================================================================

void IscsiPortal::onNewConnection(SOCKET_TYPE socketFd) {
    // Get peer and local addresses
    struct sockaddr_storage peerAddr{}, localAddr{};
    socklen_t peerLen = sizeof(peerAddr);
    socklen_t localLen = sizeof(localAddr);

    std::string peerAddrStr = "unknown";
    uint16_t peerPort = 0;
    std::string localAddrStr = "unknown";

    // Get peer address
    if (getpeername(socketFd, reinterpret_cast<struct sockaddr*>(&peerAddr), &peerLen) == 0) {
        char buffer[INET6_ADDRSTRLEN];
        const struct sockaddr* sa = reinterpret_cast<const struct sockaddr*>(&peerAddr);

        if (sa->sa_family == AF_INET) {
            const struct sockaddr_in* sin = reinterpret_cast<const struct sockaddr_in*>(&peerAddr);
            peerPort = ntohs(sin->sin_port);
            if (inet_ntop(AF_INET, &sin->sin_addr, buffer, sizeof(buffer)) != nullptr) {
                peerAddrStr = std::string(buffer);
            }
        } else if (sa->sa_family == AF_INET6) {
            const struct sockaddr_in6* sin6 = reinterpret_cast<const struct sockaddr_in6*>(&peerAddr);
            peerPort = ntohs(sin6->sin6_port);
            if (inet_ntop(AF_INET6, &sin6->sin6_addr, buffer, sizeof(buffer)) != nullptr) {
                peerAddrStr = std::string(buffer);
            }
        }
    }

    // Get local address
    if (getsockname(socketFd, reinterpret_cast<struct sockaddr*>(&localAddr), &localLen) == 0) {
        char buffer[INET6_ADDRSTRLEN];
        const struct sockaddr* sa = reinterpret_cast<const struct sockaddr*>(&localAddr);

        if (sa->sa_family == AF_INET) {
            const struct sockaddr_in* sin = reinterpret_cast<const struct sockaddr_in*>(&localAddr);
            if (inet_ntop(AF_INET, &sin->sin_addr, buffer, sizeof(buffer)) != nullptr) {
                localAddrStr = std::string(buffer);
            }
        } else if (sa->sa_family == AF_INET6) {
            const struct sockaddr_in6* sin6 = reinterpret_cast<const struct sockaddr_in6*>(&localAddr);
            if (inet_ntop(AF_INET6, &sin6->sin6_addr, buffer, sizeof(buffer)) != nullptr) {
                localAddrStr = std::string(buffer);
            }
        }
    }

    // Invoke callback if registered
    if (m_newConnectionCallback) {
        m_newConnectionCallback(socketFd, peerAddrStr, peerPort, localAddrStr);
    } else if (m_target) {
        // Default: notify IscsiTarget (requires onIncomingConnection method)
        // This is a fallback; the preferred pattern is to set the callback explicitly
    }
}
