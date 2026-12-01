// control_server.cpp

#include "control_server.h"

#include "control_protocol.h"
#include "logger.h"

#include <algorithm>
#include <mutex>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

namespace userzfs::daemon {

ControlServer::~ControlServer() { stop(); }

void ControlServer::start(int listenFd, Handler handler) {
    m_listenFd = listenFd;
    m_handler = std::move(handler);
    if (::pipe(m_wakePipe) != 0) {
        logError("control", std::string("pipe: ") + std::strerror(errno));
        return;
    }
    ::fcntl(m_wakePipe[0], F_SETFD, FD_CLOEXEC);
    ::fcntl(m_wakePipe[1], F_SETFD, FD_CLOEXEC);
    m_running.store(true);
    m_acceptThread = std::thread([this] { acceptLoop(); });
}

void ControlServer::stop() {
    if (!m_running.exchange(false)) return;
    if (m_wakePipe[1] >= 0) {
        char c = 'x';
        (void)!::write(m_wakePipe[1], &c, 1);
    }
    if (m_acceptThread.joinable()) m_acceptThread.join();
    {
        // Wake clients blocked in recv().
        std::lock_guard<std::mutex> lock(m_mutex);
        for (int fd : m_clientFds) ::shutdown(fd, SHUT_RDWR);
    }
    std::list<std::thread> clients;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        clients.swap(m_clients);
    }
    for (std::thread& t : clients)
        if (t.joinable()) t.join();
    if (m_listenFd >= 0) ::close(m_listenFd);
    for (int& fd : m_wakePipe)
        if (fd >= 0) {
            ::close(fd);
            fd = -1;
        }
    m_listenFd = -1;
}

void ControlServer::acceptLoop() {
    while (m_running.load()) {
        pollfd fds[2] = {{m_listenFd, POLLIN, 0}, {m_wakePipe[0], POLLIN, 0}};
        int r = ::poll(fds, 2, -1);
        if (r < 0) {
            if (errno == EINTR) continue;
            logError("control", std::string("poll: ") + std::strerror(errno));
            break;
        }
        if (fds[1].revents) break;
        if (!(fds[0].revents & POLLIN)) continue;
        int fd = ::accept(m_listenFd, nullptr, nullptr);
        if (fd < 0) {
            if (errno != EINTR && errno != ECONNABORTED)
                logWarn("control", std::string("accept: ") + std::strerror(errno));
            continue;
        }
        ::fcntl(fd, F_SETFD, FD_CLOEXEC);
#ifdef SO_NOSIGPIPE
        int one = 1;
        ::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
        std::lock_guard<std::mutex> lock(m_mutex);
        // Join finished clients first: an unjoined thread keeps its stack.
        if (!m_done.empty()) {
            for (auto it = m_clients.begin(); it != m_clients.end();) {
                if (std::find(m_done.begin(), m_done.end(), it->get_id()) != m_done.end()) {
                    it->join();
                    it = m_clients.erase(it);
                } else {
                    ++it;
                }
            }
            m_done.clear();
        }
        m_clientFds.push_back(fd);
        m_clients.emplace_back([this, fd] { serveClient(fd); });
    }
}

void ControlServer::serveClient(int fd) {
    for (;;) {
        json::Value request;
        std::string err;
        if (!control::recvMessage(fd, request, &err)) break;
        json::Value response;
        try {
            response = m_handler(request);
        } catch (const std::exception& e) {
            response = control::makeError(std::string("internal error: ") + e.what());
        }
        if (!control::sendMessage(fd, response)) break;
    }
    std::lock_guard<std::mutex> lock(m_mutex);
    m_clientFds.remove(fd);
    ::close(fd);
    m_done.push_back(std::this_thread::get_id());
}

} // namespace userzfs::daemon
