// control_protocol.cpp — framing and Unix-domain socket helpers.

#include "control_protocol.h"

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

namespace userzfs::control {

namespace {

bool writeAll(int fd, const void* buf, size_t len) {
    const char* p = static_cast<const char*>(buf);
    while (len > 0) {
#ifdef MSG_NOSIGNAL
        ssize_t n = ::send(fd, p, len, MSG_NOSIGNAL);
#else
        ssize_t n = ::send(fd, p, len, 0);
#endif
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        p += n;
        len -= static_cast<size_t>(n);
    }
    return true;
}

bool readAll(int fd, void* buf, size_t len) {
    char* p = static_cast<char*>(buf);
    while (len > 0) {
        ssize_t n = ::recv(fd, p, len, 0);
        if (n == 0) return false;
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        p += n;
        len -= static_cast<size_t>(n);
    }
    return true;
}

std::string dirName(const std::string& path) {
    size_t slash = path.rfind('/');
    if (slash == std::string::npos) return ".";
    if (slash == 0) return "/";
    return path.substr(0, slash);
}

std::string baseName(const std::string& path) {
    size_t slash = path.rfind('/');
    return slash == std::string::npos ? path : path.substr(slash + 1);
}

// Runs `op` with a sockaddr_un for `path`. When the path does not fit in
// sun_path, the operation runs with the working directory temporarily set to
// the socket's directory and only the file name in sun_path. Callers use this
// before starting threads (daemon) or in a single-threaded process (CLI).
template <class Op>
int withSockaddr(const std::string& path, std::string& error, Op op) {
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (path.size() < sizeof(addr.sun_path)) {
        std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);
        return op(addr);
    }
    std::string base = baseName(path);
    if (base.size() >= sizeof(addr.sun_path)) {
        error = "socket file name too long: " + base;
        return -1;
    }
    int cwd = ::open(".", O_RDONLY | O_CLOEXEC);
    if (cwd < 0 || ::chdir(dirName(path).c_str()) != 0) {
        error = "cannot enter socket directory " + dirName(path) + ": " + std::strerror(errno);
        if (cwd >= 0) ::close(cwd);
        return -1;
    }
    std::memcpy(addr.sun_path, base.c_str(), base.size() + 1);
    int r = op(addr);
    int saved = errno;
    if (::fchdir(cwd) != 0) { /* best effort */ }
    ::close(cwd);
    errno = saved;
    return r;
}

} // namespace

bool sendMessage(int fd, const json::Value& msg) {
    std::string body = msg.dump();
    if (body.size() > kMaxFrame) return false;
    uint32_t n = static_cast<uint32_t>(body.size());
    unsigned char hdr[4] = {static_cast<unsigned char>(n >> 24), static_cast<unsigned char>(n >> 16),
                            static_cast<unsigned char>(n >> 8), static_cast<unsigned char>(n)};
    return writeAll(fd, hdr, 4) && writeAll(fd, body.data(), body.size());
}

bool recvMessage(int fd, json::Value& msg, std::string* error) {
    unsigned char hdr[4];
    if (!readAll(fd, hdr, 4)) {
        if (error) *error = "connection closed";
        return false;
    }
    uint32_t n = (uint32_t(hdr[0]) << 24) | (uint32_t(hdr[1]) << 16) | (uint32_t(hdr[2]) << 8) |
                 uint32_t(hdr[3]);
    if (n == 0 || n > kMaxFrame) {
        if (error) *error = "bad frame length " + std::to_string(n);
        return false;
    }
    std::string body(n, '\0');
    if (!readAll(fd, body.data(), n)) {
        if (error) *error = "connection closed mid-frame";
        return false;
    }
    try {
        msg = json::Value::parse(body);
    } catch (const std::exception& e) {
        if (error) *error = e.what();
        return false;
    }
    return true;
}

int listenUnix(const std::string& path, std::string& error) {
    int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        error = std::string("socket: ") + std::strerror(errno);
        return -1;
    }
    ::fcntl(fd, F_SETFD, FD_CLOEXEC);

    // Refuse to take over a socket that a running daemon still answers on.
    std::string probeErr;
    int probe = connectUnix(path, probeErr);
    if (probe >= 0) {
        ::close(probe);
        ::close(fd);
        error = "another userzfsd is listening on " + path;
        return -1;
    }
    struct stat st{};
    if (::lstat(path.c_str(), &st) == 0) {
        if (!S_ISSOCK(st.st_mode)) {
            ::close(fd);
            error = path + " exists and is not a socket";
            return -1;
        }
        ::unlink(path.c_str());  // stale socket from an earlier run
    }

    int r = withSockaddr(path, error, [&](const sockaddr_un& addr) {
        return ::bind(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr));
    });
    if (r != 0) {
        if (error.empty()) error = "bind " + path + ": " + std::strerror(errno);
        ::close(fd);
        return -1;
    }
    ::chmod(path.c_str(), 0660);
    if (::listen(fd, 16) != 0) {
        error = std::string("listen: ") + std::strerror(errno);
        ::close(fd);
        ::unlink(path.c_str());
        return -1;
    }
    return fd;
}

int connectUnix(const std::string& path, std::string& error) {
    int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        error = std::string("socket: ") + std::strerror(errno);
        return -1;
    }
    ::fcntl(fd, F_SETFD, FD_CLOEXEC);
#ifdef SO_NOSIGPIPE
    int one = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
    int r = withSockaddr(path, error, [&](const sockaddr_un& addr) {
        return ::connect(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr));
    });
    if (r != 0) {
        if (error.empty()) error = "connect " + path + ": " + std::strerror(errno);
        ::close(fd);
        return -1;
    }
    return fd;
}

json::Value makeRequest(const std::string& cmd, json::Value args) {
    json::Value v = json::Value::object();
    v.set("cmd", cmd);
    v.set("args", std::move(args));
    return v;
}

json::Value makeOk(json::Value result) {
    json::Value v = json::Value::object();
    v.set("ok", true);
    v.set("result", std::move(result));
    return v;
}

json::Value makeError(const std::string& message, int code) {
    json::Value v = json::Value::object();
    v.set("ok", false);
    v.set("error", message);
    v.set("code", code);
    return v;
}

} // namespace userzfs::control
