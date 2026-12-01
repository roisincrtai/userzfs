// smb_service.cpp — SMB service lifecycle: shares, accounts, the TCP
// listener and one thread per connection (protocol in server.cpp).

#include "smbfs/smb_service.h"

#include "server.h"

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <list>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#include <arpa/inet.h>

namespace userzfs::smb {

namespace {

// In-memory filesystems outlive service restarts within the process.
std::shared_ptr<Vfs> memoryVfs(const std::string& name) {
    static std::mutex m;
    static std::map<std::string, std::shared_ptr<Vfs>> fs;
    std::lock_guard<std::mutex> l(m);
    auto& v = fs[name];
    if (!v) v = makeMemoryVfs(name);
    return v;
}

uint16_t dialectValue(const std::string& s) {
    if (s == "1.0" || s == "2.0.2") return kDialect202;
    if (s == "2.1") return kDialect210;
    if (s == "3.0") return kDialect300;
    if (s == "3.0.2") return kDialect302;
    return kDialect311;
}

std::string peerName(const sockaddr_storage& ss) {
    char host[NI_MAXHOST] = "?", port[NI_MAXSERV] = "?";
    ::getnameinfo(reinterpret_cast<const sockaddr*>(&ss), ss.ss_family == AF_INET6 ? sizeof(sockaddr_in6) : sizeof(sockaddr_in),
                  host, sizeof(host), port, sizeof(port), NI_NUMERICHOST | NI_NUMERICSERV);
    return std::string(host) + ":" + port;
}

} // namespace

struct SmbService::Impl {
    LogSink sink;
    mutable std::mutex mutex;
    SmbServiceStatus status;
    std::unique_ptr<Server> server;
    int listenFd = -1;
    int wake[2] = {-1, -1};
    std::atomic<bool> running{false};
    std::thread acceptThread;
    std::mutex connMutex;
    struct Worker {
        std::thread thread;
        std::shared_ptr<std::atomic<bool>> done;
    };
    std::list<Worker> threads;
    std::list<std::shared_ptr<Connection>> conns;

    void log(int level, const std::string& msg) {
        if (sink) sink(level, "smb", msg);
    }

    void acceptLoop() {
        pollfd fds[2] = {{listenFd, POLLIN, 0}, {wake[0], POLLIN, 0}};
        while (running.load()) {
            fds[0].revents = fds[1].revents = 0;
            int r = ::poll(fds, 2, -1);
            if (r < 0) {
                if (errno == EINTR) continue;
                break;
            }
            if (fds[1].revents) break;
            if (!(fds[0].revents & POLLIN)) continue;
            sockaddr_storage ss{};
            socklen_t sl = sizeof(ss);
            int fd = ::accept(listenFd, reinterpret_cast<sockaddr*>(&ss), &sl);
            if (fd < 0) continue;
            ::fcntl(fd, F_SETFD, FD_CLOEXEC);
            int one = 1;
            ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
#ifdef SO_NOSIGPIPE
            ::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
            int bufsz = 4 << 20;
            ::setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &bufsz, sizeof(bufsz));
            ::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &bufsz, sizeof(bufsz));
            auto c = std::make_shared<Connection>();
            c->server = server.get();
            c->fd = fd;
            c->peer = peerName(ss);
            std::lock_guard<std::mutex> l(connMutex);
            // Reap finished connection threads.
            for (auto it = threads.begin(); it != threads.end();) {
                if (it->done->load()) {
                    it->thread.join();
                    it = threads.erase(it);
                } else {
                    ++it;
                }
            }
            conns.push_back(c);
            auto done = std::make_shared<std::atomic<bool>>(false);
            threads.push_back({std::thread(), done});
            threads.back().thread = std::thread([this, c, done] {
                Server& srv = *server;
                srv.connectionCount.fetch_add(1);
                srv.log(1, "connection from " + c->peer);
                srv.serveConnection(c);
                c->closing.store(true);
                // Tear down sessions (closes opens, releases locks).
                std::vector<std::shared_ptr<Session>> sessions;
                {
                    std::lock_guard<std::mutex> sl(c->sessionMutex);
                    for (auto& [id, s] : c->sessions) sessions.push_back(s);
                }
                for (auto& s : sessions) srv.closeSession(*c, s);
                {
                    std::lock_guard<std::mutex> sl(srv.state);
                    c->asyncs.clear();
                }
                srv.connectionCount.fetch_sub(1);
                srv.log(1, "connection from " + c->peer + " closed");
                std::lock_guard<std::mutex> l2(connMutex);
                ::close(c->fd);
                c->fd = -1;
                conns.remove(c);
                done->store(true);
            });
        }
    }
};

SmbService::SmbService(LogSink sink) : m_impl(std::make_unique<Impl>()) { m_impl->sink = std::move(sink); }

SmbService::~SmbService() { stop(); }

bool SmbService::start(const SmbServiceConfig& cfg) {
    Impl& d = *m_impl;
    stop();
    auto srv = std::make_unique<Server>();
    srv->config = cfg;
    srv->sink = d.sink;
    crypto::randomBytes(srv->serverGuid, 16);
    uint64_t sid0;
    crypto::randomBytes(&sid0, sizeof(sid0));
    srv->nextSessionId.store((sid0 & 0x00ffffff00000000ULL) | 1);
    srv->minDialect = dialectValue(cfg.minDialect);
    srv->maxDialect = dialectValue(cfg.maxDialect);
    if (srv->minDialect > srv->maxDialect) srv->minDialect = srv->maxDialect;
    srv->ipc = std::make_shared<Share>();
    srv->ipc->ipc = true;
    srv->ipc->spec.name = "IPC$";

    SmbServiceStatus st;
    st.enabled = cfg.enabled;
    st.address = cfg.address;
    st.port = cfg.port;
    for (const SmbUser& u : cfg.users) {
        std::array<uint8_t, 16> h{};
        if (!u.ntHash.empty()) {
            crypto::Bytes b = crypto::fromHex(u.ntHash);
            if (b.size() != 16) {
                d.log(4, "user '" + u.name + "': nt_hash must be 32 hex digits; account ignored");
                continue;
            }
            std::memcpy(h.data(), b.data(), 16);
        } else {
            ntHash(u.password, h.data());
        }
        srv->users[asciiUpper(u.name)] = h;
    }
    for (const ShareSpec& sh : cfg.shares) {
        ShareStatus ss;
        ss.name = sh.name;
        ss.dataset = sh.dataset;
        ss.readOnly = sh.readOnly;
        if (!cfg.enabled) {
            st.shares.push_back(ss);
            continue;
        }
        std::string error;
        std::shared_ptr<Vfs> vfs;
        if (sh.dataset.compare(0, 4, "mem:") == 0) {
            std::string name = sh.dataset.substr(4);
            if (name.empty()) error = "mem: dataset needs a name (mem:NAME)";
            else vfs = memoryVfs(name);
        } else if (cfg.openVfs) {
            vfs = cfg.openVfs(sh, error);
            if (!vfs && error.empty()) error = "cannot open " + sh.dataset;
        } else {
            error = "filesystem datasets are not available in this process";
        }
        if (vfs) {
            auto share = std::make_shared<Share>();
            share->spec = sh;
            share->vfs = vfs;
            srv->shares[asciiUpper(sh.name)] = share;
            ss.online = true;
        } else {
            ss.error = error;
            d.log(3, "share '" + sh.name + "': " + error);
        }
        st.shares.push_back(ss);
    }
    if (!cfg.enabled) {
        std::lock_guard<std::mutex> l(d.mutex);
        d.status = st;
        return true;
    }
    if (cfg.minDialect == "1.0")
        d.log(2, "SMB1 is not served; clients starting with SMB1 are upgraded to SMB2 when they offer it");

    // Listener.
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_PASSIVE | AI_NUMERICHOST | AI_NUMERICSERV;
    addrinfo* res = nullptr;
    std::string port = std::to_string(cfg.port);
    std::string error;
    int rc = ::getaddrinfo(cfg.address.empty() ? nullptr : cfg.address.c_str(), port.c_str(), &hints, &res);
    int fd = -1;
    if (rc != 0) {
        error = "bad listen address " + cfg.address + ": " + ::gai_strerror(rc);
    } else {
        fd = ::socket(res->ai_family, res->ai_socktype, res->ai_protocol);
        int one = 1;
        if (fd >= 0) ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        if (fd < 0 || ::bind(fd, res->ai_addr, res->ai_addrlen) != 0 || ::listen(fd, 64) != 0) {
            error = "cannot listen on " + cfg.address + ":" + port + ": " + std::strerror(errno);
            if (fd >= 0) ::close(fd);
            fd = -1;
        }
        ::freeaddrinfo(res);
    }
    if (fd < 0 || ::pipe(d.wake) != 0) {
        if (fd >= 0) ::close(fd);
        if (error.empty()) error = "pipe failed";
        st.error = error;
        d.log(4, error);
        std::lock_guard<std::mutex> l(d.mutex);
        d.status = st;
        return false;
    }
    ::fcntl(fd, F_SETFD, FD_CLOEXEC);
    d.listenFd = fd;
    // Changes made outside this server reach change-notify watchers.
    for (auto& [key, share] : srv->shares) {
        Server* sp = srv.get();
        Share* sh = share.get();
        share->vfs->setChangeListener([sp, sh](const VfsChange& ch) {
            uint32_t filter = ch.what;
            if (!filter) {
                switch (ch.kind) {
                case VfsChange::Added:
                case VfsChange::Removed:
                case VfsChange::RenamedOld:
                case VfsChange::RenamedNew: filter = ch.directory ? kNotifyDirName : kNotifyFileName; break;
                case VfsChange::Modified: filter = kNotifyLastWrite | kNotifySize | kNotifyAttributes; break;
                default: filter = kNotifyStreamName | kNotifyStreamSize | kNotifyStreamWrite; break;
                }
            }
            sp->notifyChange(sh, ch.path, uint32_t(ch.kind), filter);
        });
    }
    d.server = std::move(srv);
    d.running.store(true);
    d.acceptThread = std::thread([&d] { d.acceptLoop(); });
    st.running = true;
    {
        std::lock_guard<std::mutex> l(d.mutex);
        d.status = st;
    }
    d.log(2, "listening on " + cfg.address + ":" + port + " with " + std::to_string(d.server->shares.size()) +
                 " share(s), dialects " + cfg.minDialect + "-" + cfg.maxDialect +
                 (cfg.requireEncryption ? ", encryption required" : cfg.requireSigning ? ", signing required" : ""));
    return true;
}

void SmbService::stop() {
    Impl& d = *m_impl;
    if (d.running.exchange(false)) {
        char x = 'x';
        (void)!::write(d.wake[1], &x, 1);
        if (d.acceptThread.joinable()) d.acceptThread.join();
        {
            std::lock_guard<std::mutex> l(d.connMutex);
            for (auto& c : d.conns)
                if (c->fd >= 0) ::shutdown(c->fd, SHUT_RDWR);
        }
        std::list<Impl::Worker> threads;
        {
            std::lock_guard<std::mutex> l(d.connMutex);
            threads.swap(d.threads);
        }
        for (auto& t : threads)
            if (t.thread.joinable()) t.thread.join();
        ::close(d.listenFd);
        d.listenFd = -1;
        for (int& fd : d.wake) {
            if (fd >= 0) ::close(fd);
            fd = -1;
        }
        for (auto& [key, share] : d.server->shares) share->vfs->setChangeListener(nullptr);
        d.server.reset();
        d.log(2, "stopped");
    }
    std::lock_guard<std::mutex> l(d.mutex);
    d.status.running = false;
}

SmbServiceStatus SmbService::status() const {
    const Impl& d = *m_impl;
    std::lock_guard<std::mutex> l(d.mutex);
    SmbServiceStatus s = d.status;
    if (d.server && s.running) {
        s.connections = d.server->connectionCount.load();
        s.sessions = d.server->sessionCount.load();
        s.bytesRead = d.server->bytesRead.load();
        s.bytesWritten = d.server->bytesWritten.load();
        s.readOps = d.server->readOps.load();
        s.writeOps = d.server->writeOps.load();
        for (ShareStatus& ss : s.shares) {
            auto it = d.server->shares.find(asciiUpper(ss.name));
            if (it == d.server->shares.end()) continue;
            ss.bytesRead = it->second->bytesRead.load();
            ss.bytesWritten = it->second->bytesWritten.load();
            ss.readOps = it->second->readOps.load();
            ss.writeOps = it->second->writeOps.load();
        }
    }
    return s;
}

} // namespace userzfs::smb
