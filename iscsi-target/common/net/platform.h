#pragma once

#include <cstdint>
#include <string>

// ============================================================================
// Platform-Specific Socket Abstraction
// ============================================================================
//
// This header provides a consistent interface for socket operations across
// Windows (Winsock2) and POSIX systems (macOS, Linux, etc.).

#ifdef _WIN32
    #include <winsock2.h>
    #include <ws2tcpip.h>
    #include <windows.h>

    #pragma comment(lib, "ws2_32.lib")
    #pragma comment(lib, "wsock32.lib")

    typedef SOCKET SOCKET_TYPE;
    constexpr SOCKET_TYPE INVALID_SOCKET_VALUE = INVALID_SOCKET;
    constexpr int SOCKET_ERROR_VALUE = SOCKET_ERROR;

    // Helper for Windows socket startup/cleanup
    class WsaInitializer {
    public:
        WsaInitializer() {
            WSADATA wsa_data;
            int result = WSAStartup(MAKEWORD(2, 2), &wsa_data);
            if (result != 0) {
                throw std::runtime_error("WSAStartup failed");
            }
        }
        ~WsaInitializer() {
            WSACleanup();
        }
    };

#else
    #include <sys/socket.h>
    #include <netinet/in.h>
    #include <netinet/tcp.h>
    #include <arpa/inet.h>
    #include <unistd.h>
    #include <fcntl.h>
    #include <errno.h>
    #include <cstring>

    typedef int SOCKET_TYPE;
    constexpr SOCKET_TYPE INVALID_SOCKET_VALUE = -1;
    constexpr int SOCKET_ERROR_VALUE = -1;

    // POSIX systems don't need WSA initialization
    class WsaInitializer {
    public:
        WsaInitializer() {}
        ~WsaInitializer() {}
    };

#endif

// ============================================================================
// Cross-Platform Socket Functions
// ============================================================================

namespace Socket {

// Close a socket (works on all platforms)
inline int close(SOCKET_TYPE sock) {
#ifdef _WIN32
    return closesocket(sock);
#else
    return ::close(sock);
#endif
}

// Get the last socket error
inline int getLastError() {
#ifdef _WIN32
    return WSAGetLastError();
#else
    return errno;
#endif
}

// Convert error code to string
inline std::string errorString(int errorCode) {
#ifdef _WIN32
    char buffer[256];
    FormatMessageA(
        FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
        nullptr,
        errorCode,
        MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
        buffer,
        sizeof(buffer),
        nullptr
    );
    return std::string(buffer);
#else
    return std::string(strerror(errorCode));
#endif
}

// Set socket to non-blocking mode
inline int setNonBlocking(SOCKET_TYPE sock, bool nonBlocking) {
#ifdef _WIN32
    u_long mode = nonBlocking ? 1 : 0;
    return ioctlsocket(sock, FIONBIO, &mode);
#else
    int flags = fcntl(sock, F_GETFL, 0);
    if (flags == -1) return -1;
    if (nonBlocking) {
        flags |= O_NONBLOCK;
    } else {
        flags &= ~O_NONBLOCK;
    }
    return fcntl(sock, F_SETFL, flags);
#endif
}

// Shutdown a socket (both directions)
inline int shutdown(SOCKET_TYPE sock) {
#ifdef _WIN32
    return ::shutdown(sock, SD_BOTH);
#else
    return ::shutdown(sock, SHUT_RDWR);
#endif
}

}  // namespace Socket
