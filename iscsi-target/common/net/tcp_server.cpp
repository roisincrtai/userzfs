#include "tcp_server.h"
#include <cstring>
#include <stdexcept>
#include <sstream>

#ifdef _WIN32
    #include <winsock2.h>
    #include <ws2tcpip.h>
    #include <windows.h>
#else
    #include <sys/socket.h>
    #include <netinet/in.h>
    #include <arpa/inet.h>
    #include <unistd.h>
    #include <fcntl.h>
    #include <errno.h>
    #include <poll.h>
    #ifdef __linux__
        #include <sys/eventfd.h>
    #endif
#endif

// ============================================================================
// Constructor / Destructor
// ============================================================================

TcpServer::TcpServer(ConnectionCallback callback)
    : m_callback(callback),
      m_listenSocket(INVALID_SOCKET_VALUE),
      m_running(false),
      m_boundPort(0)
#ifndef _WIN32
      , m_stopFd(-1), m_stopWrite(-1)
#else
      , m_stopEvent(nullptr)
#endif
{
}

TcpServer::~TcpServer() {
    stop();
}

// ============================================================================
// Server Control
// ============================================================================

void TcpServer::start(const std::string& address, uint16_t port) {
    if (m_running) {
        throw std::runtime_error("TcpServer::start: server already running");
    }

    // ─── Create listen socket ──────────────────────────────────────

    m_listenSocket = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (m_listenSocket == INVALID_SOCKET_VALUE) {
        int err = Socket::getLastError();
        throw std::runtime_error("TcpServer::start: socket() failed - " + Socket::errorString(err));
    }

    // ─── Set socket options ────────────────────────────────────────

    // Allow address reuse
#ifdef _WIN32
    BOOL reuseAddr = TRUE;
    if (setsockopt(m_listenSocket, SOL_SOCKET, SO_REUSEADDR,
                   reinterpret_cast<const char*>(&reuseAddr), sizeof(reuseAddr)) == SOCKET_ERROR) {
        int err = WSAGetLastError();
        Socket::close(m_listenSocket);
        throw std::runtime_error("TcpServer::start: setsockopt(SO_REUSEADDR) failed - " + Socket::errorString(err));
    }
#else
    int reuseAddr = 1;
    if (setsockopt(m_listenSocket, SOL_SOCKET, SO_REUSEADDR, &reuseAddr, sizeof(reuseAddr)) == -1) {
        int err = errno;
        Socket::close(m_listenSocket);
        throw std::runtime_error("TcpServer::start: setsockopt(SO_REUSEADDR) failed - " + Socket::errorString(err));
    }
#endif

    // ─── Bind socket ──────────────────────────────────────────────

    struct sockaddr_in serverAddr{};
    serverAddr.sin_family = AF_INET;
    serverAddr.sin_port = htons(port);

    // Parse address (0.0.0.0 for all interfaces)
    if (inet_pton(AF_INET, address.c_str(), &serverAddr.sin_addr) != 1) {
        Socket::close(m_listenSocket);
        throw std::runtime_error("TcpServer::start: invalid address - " + address);
    }

    if (bind(m_listenSocket, reinterpret_cast<const struct sockaddr*>(&serverAddr),
             sizeof(serverAddr)) == SOCKET_ERROR_VALUE) {
        int err = Socket::getLastError();
        Socket::close(m_listenSocket);
        throw std::runtime_error("TcpServer::start: bind() failed - " + Socket::errorString(err));
    }

    // ─── Get bound port (for dynamic binding with port 0) ──────────

    struct sockaddr_in boundAddr{};
    socklen_t boundAddrLen = sizeof(boundAddr);
    if (getsockname(m_listenSocket, reinterpret_cast<struct sockaddr*>(&boundAddr),
                    &boundAddrLen) == SOCKET_ERROR_VALUE) {
        int err = Socket::getLastError();
        Socket::close(m_listenSocket);
        throw std::runtime_error("TcpServer::start: getsockname() failed - " + Socket::errorString(err));
    }
    m_boundPort = ntohs(boundAddr.sin_port);

    // ─── Listen ────────────────────────────────────────────────────

    if (listen(m_listenSocket, 128) == SOCKET_ERROR_VALUE) {
        int err = Socket::getLastError();
        Socket::close(m_listenSocket);
        throw std::runtime_error("TcpServer::start: listen() failed - " + Socket::errorString(err));
    }

    // ─── Setup stop mechanism ──────────────────────────────────────

#ifdef __linux__
    // Use eventfd on Linux
    m_stopFd = eventfd(0, EFD_NONBLOCK);
    if (m_stopFd == -1) {
        int err = errno;
        Socket::close(m_listenSocket);
        throw std::runtime_error("TcpServer::start: eventfd() failed - " + Socket::errorString(err));
    }
#elif defined(_WIN32)
    // Use WSAEvent on Windows
    m_stopEvent = WSACreateEvent();
    if (m_stopEvent == WSA_INVALID_EVENT) {
        int err = WSAGetLastError();
        Socket::close(m_listenSocket);
        throw std::runtime_error("TcpServer::start: WSACreateEvent() failed - " + Socket::errorString(err));
    }
#else
    // Use self-pipe on macOS and other POSIX systems
    int pipeFds[2];
    if (pipe(pipeFds) == -1) {
        int err = errno;
        Socket::close(m_listenSocket);
        throw std::runtime_error("TcpServer::start: pipe() failed - " + Socket::errorString(err));
    }
    m_stopFd = pipeFds[0];  // read-end
    m_stopWrite = pipeFds[1];  // write-end

    // Make read-end non-blocking
    if (fcntl(m_stopFd, F_SETFL, O_NONBLOCK) == -1) {
        int err = errno;
        Socket::close(m_listenSocket);
        ::close(m_stopFd);
        ::close(m_stopWrite);
        throw std::runtime_error("TcpServer::start: fcntl() failed - " + Socket::errorString(err));
    }
#endif

    // ─── Start accept thread ───────────────────────────────────────

    m_running = true;
    m_acceptThread = std::make_unique<std::thread>(&TcpServer::acceptLoop, this);
}

void TcpServer::stop() {
    if (!m_running) {
        return;
    }

    m_running = false;
    signalStop();

    // Wait for accept thread to finish
    if (m_acceptThread && m_acceptThread->joinable()) {
        m_acceptThread->join();
    }

    // Clean up listen socket
    if (m_listenSocket != INVALID_SOCKET_VALUE) {
        Socket::close(m_listenSocket);
        m_listenSocket = INVALID_SOCKET_VALUE;
    }

    // Clean up stop mechanism
#ifdef __linux__
    if (m_stopFd != -1) {
        ::close(m_stopFd);
        m_stopFd = -1;
    }
#elif defined(_WIN32)
    if (m_stopEvent != nullptr) {
        WSACloseEvent(m_stopEvent);
        m_stopEvent = nullptr;
    }
#else
    // macOS/POSIX
    if (m_stopFd != -1) {
        ::close(m_stopFd);
        m_stopFd = -1;
    }
    if (m_stopWrite != -1) {
        ::close(m_stopWrite);
        m_stopWrite = -1;
    }
#endif
}

// ============================================================================
// Accept Loop
// ============================================================================

void TcpServer::acceptLoop() {
#ifdef _WIN32
    // Use WSAWaitForMultipleEvents on Windows
    SOCKET socks[2] = {m_listenSocket, WSA_INVALID_SOCKET};
    DWORD numSocks = 1;
    DWORD events[2];
    events[0] = FD_ACCEPT;

    if (WSAEventSelect(m_listenSocket, m_stopEvent, FD_ACCEPT) == SOCKET_ERROR) {
        // Error occurred, exit
        return;
    }

    while (m_running) {
        DWORD dwRet = WSAWaitForMultipleEvents(1, &m_stopEvent, FALSE, WSA_INFINITE, FALSE);

        if (dwRet == WSA_WAIT_FAILED || !m_running) {
            break;
        }

        WSANETWORKEVENTS networkEvents;
        if (WSAEnumNetworkEvents(m_listenSocket, m_stopEvent, &networkEvents) == SOCKET_ERROR) {
            break;
        }

        if (networkEvents.lNetworkEvents & FD_ACCEPT) {
            if (networkEvents.iErrorCode[FD_ACCEPT_BIT] == 0) {
                struct sockaddr_in clientAddr{};
                int clientAddrLen = sizeof(clientAddr);

                SOCKET clientSocket = accept(m_listenSocket,
                                            reinterpret_cast<struct sockaddr*>(&clientAddr),
                                            &clientAddrLen);

                if (clientSocket != INVALID_SOCKET) {
                    if (m_callback) {
                        m_callback(clientSocket);
                    }
                }
            }
        }
    }

    WSAEventSelect(m_listenSocket, m_stopEvent, 0);

#else
    // Use poll/select on POSIX systems

#ifdef __linux__
    struct pollfd fds[2];
    fds[0].fd = m_listenSocket;
    fds[0].events = POLLIN;
    fds[1].fd = m_stopFd;
    fds[1].events = POLLIN;
    int numFds = 2;
#else
    // macOS: use poll with self-pipe
    struct pollfd fds[2];
    fds[0].fd = m_listenSocket;
    fds[0].events = POLLIN;
    fds[1].fd = m_stopFd;
    fds[1].events = POLLIN;
    int numFds = 2;
#endif

    while (m_running) {
        int pollRet = poll(fds, numFds, -1);

        if (pollRet == -1) {
            int err = errno;
            if (err == EINTR) {
                continue;  // Retry on interrupt
            }
            break;  // Error occurred
        }

        if (!m_running) {
            break;
        }

        // Check if stop signal was received
        if (fds[1].revents & POLLIN) {
            break;
        }

        // Check if accept is ready
        if (fds[0].revents & POLLIN) {
            struct sockaddr_in clientAddr{};
            socklen_t clientAddrLen = sizeof(clientAddr);

            SOCKET_TYPE clientSocket = accept(m_listenSocket,
                                             reinterpret_cast<struct sockaddr*>(&clientAddr),
                                             &clientAddrLen);

            if (clientSocket != INVALID_SOCKET_VALUE) {
                if (m_callback) {
                    m_callback(clientSocket);
                }
            } else {
                int err = errno;
                if (err != EINTR && err != EAGAIN && err != EWOULDBLOCK) {
                    break;  // Fatal error
                }
            }
        }
    }

#endif
}

// ============================================================================
// Platform-Specific Helpers
// ============================================================================

void TcpServer::signalStop() {
#ifdef __linux__
    if (m_stopFd != -1) {
        uint64_t val = 1;
        ::write(m_stopFd, &val, sizeof(val));
    }
#elif defined(_WIN32)
    if (m_stopEvent != nullptr) {
        WSASetEvent(m_stopEvent);
    }
#else
    // macOS/POSIX: write to self-pipe
    if (m_stopWrite != -1) {
        uint8_t byte = 1;
        ::write(m_stopWrite, &byte, 1);
    }
#endif
}

bool TcpServer::shouldStop() const {
#ifdef __linux__
    if (m_stopFd != -1) {
        uint64_t val;
        return ::read(m_stopFd, &val, sizeof(val)) > 0;
    }
    return false;
#elif defined(_WIN32)
    return WSAResetEvent(m_stopEvent) != FALSE;
#else
    // macOS/POSIX
    if (m_stopFd != -1) {
        uint8_t byte;
        return ::read(m_stopFd, &byte, 1) > 0;
    }
    return false;
#endif
}
