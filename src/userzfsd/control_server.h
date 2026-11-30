// control_server.h — accepts userzfs_cli connections on the control socket.
#pragma once

#include "json.h"

#include <atomic>
#include <functional>
#include <list>
#include <mutex>
#include <thread>

namespace userzfs::daemon {

class ControlServer {
public:
    using Handler = std::function<json::Value(const json::Value& request)>;

    ControlServer() = default;
    ~ControlServer();

    // Takes ownership of a listening socket (from control::listenUnix).
    void start(int listenFd, Handler handler);
    // Stops accepting, closes client connections and joins all threads.
    void stop();

private:
    void acceptLoop();
    void serveClient(int fd);

    int m_listenFd = -1;
    int m_wakePipe[2] = {-1, -1};
    Handler m_handler;
    std::atomic<bool> m_running{false};
    std::thread m_acceptThread;
    std::mutex m_mutex;
    std::list<std::thread> m_clients;
    std::list<int> m_clientFds;
};

} // namespace userzfs::daemon
