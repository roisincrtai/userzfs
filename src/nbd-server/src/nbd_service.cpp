// nbd_service.cpp — NBD listeners, negotiation and transmission.

#include "nbd/nbd_service.h"

#include "nbd/backend.h"
#include "nbd/protocol.h"

#include <algorithm>
#include <arpa/inet.h>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <list>
#include <map>
#include <mutex>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>

namespace userzfs::nbd {

namespace {

// --- byte helpers (network byte order) ---

void put16(uint8_t* p, uint16_t v) { p[0] = uint8_t(v >> 8); p[1] = uint8_t(v); }
void put32(uint8_t* p, uint32_t v) { for (int i = 0; i < 4; ++i) p[i] = uint8_t(v >> (24 - 8 * i)); }
void put64(uint8_t* p, uint64_t v) { for (int i = 0; i < 8; ++i) p[i] = uint8_t(v >> (56 - 8 * i)); }
uint16_t get16(const uint8_t* p) { return uint16_t((p[0] << 8) | p[1]); }
uint32_t get32(const uint8_t* p) { return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3]; }
uint64_t get64(const uint8_t* p) { return (uint64_t(get32(p)) << 32) | get32(p + 4); }

class Conn {
public:
    explicit Conn(int fd) : m_fd(fd) {}
    int fd() const { return m_fd; }

    bool readAll(void* buf, size_t len) {
        uint8_t* p = static_cast<uint8_t*>(buf);
        while (len > 0) {
            ssize_t n = ::recv(m_fd, p, len, 0);
            if (n == 0) return false;
            if (n < 0) {
                if (errno == EINTR) continue;
                return false;
            }
            p += n;
            len -= size_t(n);
        }
        return true;
    }

    bool discard(uint64_t len) {
        uint8_t buf[4096];
        while (len > 0) {
            size_t n = size_t(std::min<uint64_t>(len, sizeof(buf)));
            if (!readAll(buf, n)) return false;
            len -= n;
        }
        return true;
    }

    // Sends header and payload with one gather write (no payload copy).
    bool send(const void* hdr, size_t hlen, const void* data = nullptr, size_t dlen = 0) {
        iovec iov[2] = {{const_cast<void*>(hdr), hlen}, {const_cast<void*>(data), dlen}};
        int cnt = dlen ? 2 : 1;
        size_t total = hlen + dlen;
        while (total > 0) {
#ifdef MSG_NOSIGNAL
            msghdr msg{};
            msg.msg_iov = iov;
            msg.msg_iovlen = cnt;
            ssize_t n = ::sendmsg(m_fd, &msg, MSG_NOSIGNAL);
#else
            ssize_t n = ::writev(m_fd, iov, cnt);
#endif
            if (n < 0) {
                if (errno == EINTR) continue;
                return false;
            }
            total -= size_t(n);
            size_t k = size_t(n);
            for (int i = 0; i < cnt && k > 0; ++i) {
                size_t take = std::min(k, iov[i].iov_len);
                iov[i].iov_base = static_cast<uint8_t*>(iov[i].iov_base) + take;
                iov[i].iov_len -= take;
                k -= take;
            }
        }
        return true;
    }

private:
    int m_fd;
};

struct Export {
    ExportSpec spec;
    std::unique_ptr<BlockBackend> backend;
    ExportStatus status;
    std::atomic<uint64_t> bytesRead{0}, bytesWritten{0}, readOps{0}, writeOps{0};
};

const char* backendName(ExportBackend b) {
    switch (b) {
    case ExportBackend::Ram: return "ram";
    case ExportBackend::File: return "file";
    case ExportBackend::Volume: return "volume";
    }
    return "?";
}

} // namespace

struct NbdService::Impl {
    LogSink sink;
    mutable std::mutex mutex;
    NbdServiceConfig config;
    NbdServiceStatus status;
    std::map<std::string, std::shared_ptr<Export>> exports;  // name → export (online only)
    std::vector<int> listenFds;
    std::string unixPath;
    int wake[2] = {-1, -1};
    std::atomic<bool> running{false};
    std::thread acceptThread;
    std::mutex connMutex;
    std::list<std::thread> connThreads;
    std::vector<std::thread::id> connDone;   // finished connection threads, joined by the accept loop
    std::list<int> connFds;
    std::atomic<uint32_t> connections{0};
    std::atomic<uint64_t> bytesRead{0}, bytesWritten{0}, readOps{0}, writeOps{0};

    // Joins the connection threads that have finished: a joinable thread
    // keeps its stack until it is joined, so a long-running server that
    // never reaped them would grow by one stack per connection.
    void reapLocked() {
        if (connDone.empty()) return;
        for (auto it = connThreads.begin(); it != connThreads.end();) {
            if (std::find(connDone.begin(), connDone.end(), it->get_id()) != connDone.end()) {
                it->join();
                it = connThreads.erase(it);
            } else {
                ++it;
            }
        }
        connDone.clear();
    }

    void log(int level, const std::string& msg) {
        if (sink) sink(level, "nbd", msg);
    }

    std::shared_ptr<Export> findExport(const std::string& name) {
        std::lock_guard<std::mutex> lock(mutex);
        auto it = exports.find(name);
        return it == exports.end() ? nullptr : it->second;
    }

    std::vector<std::shared_ptr<Export>> allExports() {
        std::lock_guard<std::mutex> lock(mutex);
        std::vector<std::shared_ptr<Export>> v;
        for (auto& [n, e] : exports) v.push_back(e);
        return v;
    }

    uint16_t txFlags(const Export& e) const {
        uint16_t f = kTxHasFlags | kTxSendFlush | kTxSendFua | kTxSendTrim | kTxSendWriteZeroes | kTxSendDf |
                     kTxSendCache;
        if (e.backend->readOnly()) f |= kTxReadOnly;
        if (e.backend->canMultiConn()) f |= kTxCanMultiConn;
        if (e.backend->canFastZero()) f |= kTxSendFastZero;
        return f;
    }

    // ---------------------------------------------------------------------
    // listeners

    bool listenTcp(std::string& error) {
        addrinfo hints{};
        hints.ai_family = AF_UNSPEC;
        hints.ai_socktype = SOCK_STREAM;
        hints.ai_flags = AI_PASSIVE | AI_NUMERICHOST | AI_NUMERICSERV;
        addrinfo* res = nullptr;
        std::string port = std::to_string(config.port);
        int rc = ::getaddrinfo(config.address.empty() ? nullptr : config.address.c_str(), port.c_str(), &hints, &res);
        if (rc != 0) {
            error = "bad listen address " + config.address + ": " + ::gai_strerror(rc);
            return false;
        }
        int fd = ::socket(res->ai_family, res->ai_socktype, res->ai_protocol);
        int one = 1;
        if (fd >= 0) ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        if (fd < 0 || ::bind(fd, res->ai_addr, res->ai_addrlen) != 0 || ::listen(fd, 64) != 0) {
            error = "cannot listen on " + config.address + ":" + port + ": " + std::strerror(errno);
            if (fd >= 0) ::close(fd);
            ::freeaddrinfo(res);
            return false;
        }
        ::freeaddrinfo(res);
        ::fcntl(fd, F_SETFD, FD_CLOEXEC);
        listenFds.push_back(fd);
        return true;
    }

    bool listenUnix(std::string& error) {
        if (config.unixSocket.empty()) return true;
        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        if (config.unixSocket.size() >= sizeof(addr.sun_path)) {
            error = "NBD unix socket path too long: " + config.unixSocket;
            return false;
        }
        struct stat st {};
        if (::lstat(config.unixSocket.c_str(), &st) == 0 && S_ISSOCK(st.st_mode)) ::unlink(config.unixSocket.c_str());
        std::memcpy(addr.sun_path, config.unixSocket.c_str(), config.unixSocket.size() + 1);
        int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
        if (fd < 0 || ::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 || ::listen(fd, 64) != 0) {
            error = "cannot listen on " + config.unixSocket + ": " + std::strerror(errno);
            if (fd >= 0) ::close(fd);
            return false;
        }
        ::fcntl(fd, F_SETFD, FD_CLOEXEC);
        listenFds.push_back(fd);
        unixPath = config.unixSocket;
        return true;
    }

    void acceptLoop() {
        std::vector<pollfd> fds;
        for (int fd : listenFds) fds.push_back({fd, POLLIN, 0});
        fds.push_back({wake[0], POLLIN, 0});
        while (running.load()) {
            for (auto& p : fds) p.revents = 0;
            int r = ::poll(fds.data(), nfds_t(fds.size()), -1);
            if (r < 0) {
                if (errno == EINTR) continue;
                break;
            }
            if (fds.back().revents) break;
            for (size_t i = 0; i + 1 < fds.size(); ++i) {
                if (!(fds[i].revents & POLLIN)) continue;
                int c = ::accept(fds[i].fd, nullptr, nullptr);
                if (c < 0) continue;
                ::fcntl(c, F_SETFD, FD_CLOEXEC);
                int one = 1;
                ::setsockopt(c, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));  // fails harmlessly on unix sockets
#ifdef SO_NOSIGPIPE
                ::setsockopt(c, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
                std::lock_guard<std::mutex> lock(connMutex);
                reapLocked();
                connFds.push_back(c);
                connThreads.emplace_back([this, c] {
                    connections.fetch_add(1);
                    serve(c);
                    connections.fetch_sub(1);
                    std::lock_guard<std::mutex> l(connMutex);
                    connFds.remove(c);
                    ::close(c);
                    connDone.push_back(std::this_thread::get_id());
                });
            }
        }
    }

    // ---------------------------------------------------------------------
    // negotiation

    struct Session {
        bool noZeroes = false;
        bool structured = false;
        bool extended = false;
        std::string metaExport;   // export the SET_META_CONTEXT applied to
        bool baseAllocation = false;
        std::shared_ptr<Export> exp;
    };

    bool optReply(Conn& c, uint32_t opt, uint32_t type, const std::vector<uint8_t>& data = {}) {
        uint8_t h[20];
        put64(h, kOptReplyMagic);
        put32(h + 8, opt);
        put32(h + 12, type);
        put32(h + 16, uint32_t(data.size()));
        return c.send(h, sizeof(h), data.data(), data.size());
    }

    bool optError(Conn& c, uint32_t opt, uint32_t type, const std::string& msg) {
        return optReply(c, opt, type, std::vector<uint8_t>(msg.begin(), msg.end()));
    }

    static bool readString(const std::vector<uint8_t>& d, size_t& pos, std::string& out) {
        if (pos + 4 > d.size()) return false;
        uint32_t len = get32(d.data() + pos);
        pos += 4;
        if (len > d.size() - pos) return false;
        out.assign(reinterpret_cast<const char*>(d.data() + pos), len);
        pos += len;
        return true;
    }

    std::vector<uint8_t> infoExport(const Export& e) {
        std::vector<uint8_t> d(12);
        put16(d.data(), kInfoExport);
        put64(d.data() + 2, e.backend->size());
        put16(d.data() + 10, txFlags(e));
        return d;
    }

    // Returns true when transmission should start; `quit` set to end the session.
    bool negotiate(Conn& c, Session& s, bool& quit) {
        uint8_t hello[18];
        put64(hello, kNbdMagic);
        put64(hello + 8, kOptMagic);
        put16(hello + 16, kFlagFixedNewstyle | kFlagNoZeroes);
        if (!c.send(hello, sizeof(hello))) return quit = true, false;
        uint8_t cf[4];
        if (!c.readAll(cf, 4)) return quit = true, false;
        uint32_t clientFlags = get32(cf);
        if (!(clientFlags & kClientFlagFixedNewstyle)) {
            log(3, "client without fixed newstyle negotiation refused");
            return quit = true, false;
        }
        s.noZeroes = clientFlags & kClientFlagNoZeroes;

        for (;;) {
            uint8_t oh[16];
            if (!c.readAll(oh, sizeof(oh))) return quit = true, false;
            if (get64(oh) != kOptMagic) return quit = true, false;
            uint32_t opt = get32(oh + 8), len = get32(oh + 12);
            if (len > kMaxOptionLength) {
                if (!c.discard(len)) return quit = true, false;
                if (opt == kOptExportName) return quit = true, false;
                if (!optError(c, opt, kRepErrTooBig, "option data too large")) return quit = true, false;
                continue;
            }
            std::vector<uint8_t> d(len);
            if (len && !c.readAll(d.data(), len)) return quit = true, false;

            switch (opt) {
            case kOptExportName: {
                std::string name(d.begin(), d.end());
                auto e = findExport(name);
                if (!e) {
                    log(3, "client asked for unknown export '" + name + "'");
                    return quit = true, false;
                }
                std::vector<uint8_t> r(10 + (s.noZeroes ? 0 : 124), 0);
                put64(r.data(), e->backend->size());
                put16(r.data() + 8, txFlags(*e));
                if (!c.send(r.data(), r.size())) return quit = true, false;
                s.exp = e;
                return true;
            }
            case kOptAbort:
                optReply(c, opt, kRepAck);
                return quit = true, false;
            case kOptList: {
                if (len != 0) { if (!optError(c, opt, kRepErrInvalid, "LIST takes no data")) return quit = true, false; break; }
                for (auto& e : allExports()) {
                    std::vector<uint8_t> r(4 + e->spec.name.size());
                    put32(r.data(), uint32_t(e->spec.name.size()));
                    std::memcpy(r.data() + 4, e->spec.name.data(), e->spec.name.size());
                    if (!optReply(c, opt, kRepServer, r)) return quit = true, false;
                }
                if (!optReply(c, opt, kRepAck)) return quit = true, false;
                break;
            }
            case kOptStartTls:
                if (!optError(c, opt, kRepErrUnsup, "TLS is not configured")) return quit = true, false;
                break;
            case kOptInfo:
            case kOptGo: {
                size_t pos = 0;
                std::string name;
                if (!readString(d, pos, name) || pos + 2 > d.size()) {
                    if (!optError(c, opt, kRepErrInvalid, "malformed INFO/GO request")) return quit = true, false;
                    break;
                }
                uint16_t n = get16(d.data() + pos);
                pos += 2;
                if (pos + size_t(n) * 2 != d.size()) {
                    if (!optError(c, opt, kRepErrInvalid, "malformed information request list")) return quit = true, false;
                    break;
                }
                bool wantName = false, wantDesc = false;
                for (uint16_t i = 0; i < n; ++i) {
                    uint16_t t = get16(d.data() + pos + 2 * i);
                    wantName |= t == kInfoName;
                    wantDesc |= t == kInfoDescription;
                }
                auto e = findExport(name);
                if (!e) {
                    if (!optError(c, opt, kRepErrUnknown, "no export named '" + name + "'")) return quit = true, false;
                    break;
                }
                if (!optReply(c, opt, kRepInfo, infoExport(*e))) return quit = true, false;
                if (wantName) {
                    std::vector<uint8_t> r(2 + e->spec.name.size());
                    put16(r.data(), kInfoName);
                    std::memcpy(r.data() + 2, e->spec.name.data(), e->spec.name.size());
                    if (!optReply(c, opt, kRepInfo, r)) return quit = true, false;
                }
                if (wantDesc && !e->spec.description.empty()) {
                    std::vector<uint8_t> r(2 + e->spec.description.size());
                    put16(r.data(), kInfoDescription);
                    std::memcpy(r.data() + 2, e->spec.description.data(), e->spec.description.size());
                    if (!optReply(c, opt, kRepInfo, r)) return quit = true, false;
                }
                std::vector<uint8_t> bs(14);
                put16(bs.data(), kInfoBlockSize);
                put32(bs.data() + 2, e->backend->minBlockSize());
                put32(bs.data() + 6, std::max(e->backend->minBlockSize(), e->backend->preferredBlockSize()));
                put32(bs.data() + 10, kMaxPayload);
                if (!optReply(c, opt, kRepInfo, bs)) return quit = true, false;
                if (!optReply(c, opt, kRepAck)) return quit = true, false;
                if (opt == kOptGo) {
                    if (s.metaExport != name) s.baseAllocation = false;
                    s.exp = e;
                    return true;
                }
                break;
            }
            case kOptStructuredReply:
                if (len != 0) { if (!optError(c, opt, kRepErrInvalid, "takes no data")) return quit = true, false; break; }
                s.structured = true;
                if (!optReply(c, opt, kRepAck)) return quit = true, false;
                break;
            case kOptExtendedHeaders:
                if (len != 0) { if (!optError(c, opt, kRepErrInvalid, "takes no data")) return quit = true, false; break; }
                s.extended = true;
                s.structured = true;
                if (!optReply(c, opt, kRepAck)) return quit = true, false;
                break;
            case kOptListMetaContext:
            case kOptSetMetaContext: {
                size_t pos = 0;
                std::string name;
                bool okParse = readString(d, pos, name) && pos + 4 <= d.size();
                std::vector<std::string> queries;
                if (okParse) {
                    uint32_t nq = get32(d.data() + pos);
                    pos += 4;
                    for (uint32_t i = 0; i < nq && okParse; ++i) {
                        std::string q;
                        okParse = readString(d, pos, q);
                        queries.push_back(q);
                    }
                    okParse = okParse && pos == d.size();
                }
                if (!okParse) {
                    if (!optError(c, opt, kRepErrInvalid, "malformed meta context request")) return quit = true, false;
                    break;
                }
                if (opt == kOptSetMetaContext && !s.structured) {
                    if (!optError(c, opt, kRepErrInvalid, "structured replies must be negotiated first")) return quit = true, false;
                    break;
                }
                if (!findExport(name)) {
                    if (!optError(c, opt, kRepErrUnknown, "no export named '" + name + "'")) return quit = true, false;
                    break;
                }
                bool match = false;
                if (opt == kOptListMetaContext && queries.empty()) match = true;
                for (const auto& q : queries) {
                    if (q == kMetaBaseAllocation) match = true;
                    else if (opt == kOptListMetaContext && q == "base:") match = true;
                }
                if (opt == kOptSetMetaContext) {
                    s.metaExport = name;
                    s.baseAllocation = match;
                }
                if (match) {
                    std::string ctx = kMetaBaseAllocation;
                    std::vector<uint8_t> r(4 + ctx.size());
                    put32(r.data(), opt == kOptSetMetaContext ? 1u : 0u);
                    std::memcpy(r.data() + 4, ctx.data(), ctx.size());
                    if (!optReply(c, opt, kRepMetaContext, r)) return quit = true, false;
                }
                if (!optReply(c, opt, kRepAck)) return quit = true, false;
                break;
            }
            default:
                if (!optError(c, opt, kRepErrUnsup, "option " + std::to_string(opt) + " not supported"))
                    return quit = true, false;
            }
        }
    }

    // ---------------------------------------------------------------------
    // transmission

    struct Request {
        uint16_t flags = 0;
        uint16_t type = 0;
        uint64_t cookie = 0;
        uint64_t offset = 0;
        uint64_t length = 0;
    };

    bool simpleReply(Conn& c, uint64_t cookie, uint32_t error, const void* data = nullptr, size_t len = 0) {
        uint8_t h[16];
        put32(h, kSimpleReplyMagic);
        put32(h + 4, error);
        put64(h + 8, cookie);
        return c.send(h, sizeof(h), data, len);
    }

    bool chunk(Conn& c, const Session& s, const Request& rq, uint16_t flags, uint16_t type, const void* payloadHead,
               size_t headLen, const void* data = nullptr, size_t dataLen = 0) {
        // Header + optional payload prefix are assembled in one buffer; bulk data is gathered.
        uint8_t buf[64];
        size_t hlen;
        uint64_t plen = headLen + dataLen;
        if (s.extended) {
            put32(buf, kExtendedReplyMagic);
            put16(buf + 4, flags);
            put16(buf + 6, type);
            put64(buf + 8, rq.cookie);
            put64(buf + 16, rq.offset);
            put64(buf + 24, plen);
            hlen = 32;
        } else {
            put32(buf, kStructuredReplyMagic);
            put16(buf + 4, flags);
            put16(buf + 6, type);
            put64(buf + 8, rq.cookie);
            put32(buf + 16, uint32_t(plen));
            hlen = 20;
        }
        if (headLen > sizeof(buf) - hlen) return false;
        std::memcpy(buf + hlen, payloadHead, headLen);
        return c.send(buf, hlen + headLen, data, dataLen);
    }

    bool replyStatus(Conn& c, const Session& s, const Request& rq, uint32_t error) {
        if (!s.structured) return simpleReply(c, rq.cookie, error);
        if (error == 0) return chunk(c, s, rq, kReplyFlagDone, kReplyNone, nullptr, 0);
        uint8_t p[6];
        put32(p, error);
        put16(p + 4, 0);
        return chunk(c, s, rq, kReplyFlagDone, kReplyError, p, sizeof(p));
    }

    bool readRequest(Conn& c, const Session& s, Request& rq, bool& bad) {
        bad = false;
        if (s.extended) {
            uint8_t h[32];
            if (!c.readAll(h, sizeof(h))) return false;
            if (get32(h) != kExtendedRequestMagic) return bad = true, false;
            rq.flags = get16(h + 4);
            rq.type = get16(h + 6);
            rq.cookie = get64(h + 8);
            rq.offset = get64(h + 16);
            rq.length = get64(h + 24);
        } else {
            uint8_t h[28];
            if (!c.readAll(h, sizeof(h))) return false;
            if (get32(h) != kRequestMagic) return bad = true, false;
            rq.flags = get16(h + 4);
            rq.type = get16(h + 6);
            rq.cookie = get64(h + 8);
            rq.offset = get64(h + 16);
            rq.length = get32(h + 24);
        }
        return true;
    }

    void transmit(Conn& c, Session& s) {
        Export& e = *s.exp;
        BlockBackend& dev = *e.backend;
        const uint64_t size = dev.size();
        std::vector<uint8_t> buf;
        for (;;) {
            Request rq;
            bool badMagic = false;
            if (!readRequest(c, s, rq, badMagic)) {
                if (badMagic) log(3, "bad request magic; closing connection");
                return;
            }
            bool inRange = rq.offset <= size && rq.length <= size - rq.offset;
            switch (rq.type) {
            case kCmdRead: {
                if (!inRange || rq.length > kMaxPayload) {
                    if (!replyStatus(c, s, rq, kErrInval)) return;
                    break;
                }
                buf.resize(size_t(rq.length));
                uint32_t err = dev.read(rq.offset, buf.data(), size_t(rq.length));
                if (err) {
                    if (!replyStatus(c, s, rq, err)) return;
                    break;
                }
                bytesRead.fetch_add(rq.length);
                readOps.fetch_add(1);
                e.bytesRead.fetch_add(rq.length);
                e.readOps.fetch_add(1);
                if (!s.structured) {
                    if (!simpleReply(c, rq.cookie, 0, buf.data(), buf.size())) return;
                } else {
                    uint8_t off[8];
                    put64(off, rq.offset);
                    if (!chunk(c, s, rq, kReplyFlagDone, kReplyOffsetData, off, 8, buf.data(), buf.size())) return;
                }
                break;
            }
            case kCmdWrite: {
                if (rq.length > kMaxPayload) {
                    log(3, "write payload too large; closing connection");
                    return;  // cannot safely skip an unbounded payload
                }
                buf.resize(size_t(rq.length));
                if (rq.length && !c.readAll(buf.data(), buf.size())) return;
                uint32_t err = 0;
                if (dev.readOnly()) err = kErrPerm;
                else if (!inRange) err = rq.offset > size ? kErrInval : kErrNoSpc;
                else err = dev.write(rq.offset, buf.data(), buf.size(), rq.flags & kCmdFlagFua);
                if (!err) {
                    bytesWritten.fetch_add(rq.length);
                    writeOps.fetch_add(1);
                    e.bytesWritten.fetch_add(rq.length);
                    e.writeOps.fetch_add(1);
                }
                if (!replyStatus(c, s, rq, err)) return;
                break;
            }
            case kCmdDisc:
                dev.flush();
                return;
            case kCmdFlush:
                if (!replyStatus(c, s, rq, dev.flush())) return;
                break;
            case kCmdTrim: {
                uint32_t err = dev.readOnly() ? kErrPerm : !inRange ? kErrInval : dev.trim(rq.offset, rq.length);
                if (!err && (rq.flags & kCmdFlagFua)) err = dev.flush();
                if (!replyStatus(c, s, rq, err)) return;
                break;
            }
            case kCmdCache:
                if (!replyStatus(c, s, rq, inRange ? 0 : kErrInval)) return;
                break;
            case kCmdWriteZeroes: {
                uint32_t err;
                if (dev.readOnly()) err = kErrPerm;
                else if (!inRange) err = kErrInval;
                else if ((rq.flags & kCmdFlagFastZero) && !dev.canFastZero()) err = kErrNotSup;
                else err = dev.writeZeroes(rq.offset, rq.length, !(rq.flags & kCmdFlagNoHole), rq.flags & kCmdFlagFastZero);
                if (!err && (rq.flags & kCmdFlagFua)) err = dev.flush();
                if (!replyStatus(c, s, rq, err)) return;
                break;
            }
            case kCmdBlockStatus: {
                if (!s.structured || !s.baseAllocation || !inRange || rq.length == 0) {
                    if (!replyStatus(c, s, rq, kErrInval)) return;
                    break;
                }
                std::vector<Extent> ext;
                uint32_t err = dev.blockStatus(rq.offset, rq.length, ext);
                if (err) {
                    if (!replyStatus(c, s, rq, err)) return;
                    break;
                }
                if ((rq.flags & kCmdFlagReqOne) && ext.size() > 1) ext.resize(1);
                std::vector<uint8_t> payload;
                if (s.extended) {
                    payload.resize(8 + 16 * ext.size());
                    put32(payload.data(), 1);
                    put32(payload.data() + 4, uint32_t(ext.size()));
                    for (size_t i = 0; i < ext.size(); ++i) {
                        put64(payload.data() + 8 + 16 * i, ext[i].length);
                        put64(payload.data() + 16 + 16 * i, ext[i].flags);
                    }
                } else {
                    // 32-bit descriptor lengths: split very long extents.
                    std::vector<Extent> split;
                    for (const auto& x : ext) {
                        uint64_t left = x.length;
                        while (left > 0) {
                            uint64_t n = std::min<uint64_t>(left, 0x80000000ULL);
                            split.push_back({n, x.flags});
                            left -= n;
                            if (rq.flags & kCmdFlagReqOne) break;
                        }
                        if ((rq.flags & kCmdFlagReqOne) && !split.empty()) break;
                    }
                    payload.resize(4 + 8 * split.size());
                    put32(payload.data(), 1);
                    for (size_t i = 0; i < split.size(); ++i) {
                        put32(payload.data() + 4 + 8 * i, uint32_t(split[i].length));
                        put32(payload.data() + 8 + 8 * i, split[i].flags);
                    }
                }
                uint16_t type = s.extended ? kReplyBlockStatusExt : kReplyBlockStatus;
                if (!chunk(c, s, rq, kReplyFlagDone, type, nullptr, 0, payload.data(), payload.size())) return;
                break;
            }
            default:
                if (!replyStatus(c, s, rq, kErrInval)) return;
            }
        }
    }

    void serve(int fd) {
        Conn c(fd);
        Session s;
        bool quit = false;
        if (!negotiate(c, s, quit) || quit || !s.exp) return;
        log(1, "client attached to export '" + s.exp->spec.name + "'" + (s.extended ? " (extended headers)" : s.structured ? " (structured replies)" : ""));
        transmit(c, s);
    }
};

NbdService::NbdService(LogSink sink) : m_impl(std::make_unique<Impl>()) { m_impl->sink = std::move(sink); }

NbdService::~NbdService() { stop(); }

bool NbdService::start(const NbdServiceConfig& cfg) {
    Impl& d = *m_impl;
    {
        std::lock_guard<std::mutex> lock(d.mutex);
        d.config = cfg;
        d.status = {};
        d.status.enabled = cfg.enabled;
        d.status.address = cfg.address;
        d.status.port = cfg.port;
        d.status.unixSocket = cfg.unixSocket;
        d.exports.clear();
        if (!cfg.enabled) return true;
        for (const ExportSpec& spec : cfg.exports) {
            auto e = std::make_shared<Export>();
            e->spec = spec;
            ExportStatus& st = e->status;
            st.name = spec.name;
            st.backend = backendName(spec.backend);
            st.blockSize = spec.blockSize;
            st.readOnly = spec.readOnly;
            std::string error;
            switch (spec.backend) {
            case ExportBackend::Ram:
                st.source = "memory";
                e->backend = makeRamBackend(spec.sizeBytes, spec.blockSize, spec.readOnly);
                break;
            case ExportBackend::File:
                st.source = spec.path;
                e->backend = openFileBackend(spec.path, spec.sizeBytes, spec.blockSize, spec.readOnly, error);
                break;
            case ExportBackend::Volume:
                st.source = spec.volume;
                if (!cfg.openVolume) {
                    error = "volumes are not available in this process";
                } else {
                    VolumeIo io;
                    if (cfg.openVolume(spec.volume, spec.readOnly, io, error)) {
                        if (spec.blockSize && io.size % spec.blockSize == 0) io.blockSize = spec.blockSize;
                        st.readOnly = io.readOnly;
                        st.blockSize = io.blockSize;
                        e->backend = makeCallbackBackend(std::move(io));
                    }
                }
                break;
            }
            if (e->backend) {
                st.sizeBytes = e->backend->size();
                st.online = true;
                d.exports[spec.name] = e;
            } else {
                st.error = error;
                d.log(spec.backend == ExportBackend::Volume ? 3 : 4, "export '" + spec.name + "': " + error);
            }
            d.status.exports.push_back(st);
        }
    }
    std::string error;
    if (!d.listenTcp(error) || !d.listenUnix(error)) {
        for (int fd : d.listenFds) ::close(fd);
        d.listenFds.clear();
        std::lock_guard<std::mutex> lock(d.mutex);
        d.status.error = error;
        d.log(4, error);
        return false;
    }
    if (::pipe(d.wake) != 0) {
        std::lock_guard<std::mutex> lock(d.mutex);
        d.status.error = "pipe failed";
        return false;
    }
    d.running.store(true);
    d.acceptThread = std::thread([&d] { d.acceptLoop(); });
    {
        std::lock_guard<std::mutex> lock(d.mutex);
        d.status.running = true;
    }
    d.log(2, "listening on " + cfg.address + ":" + std::to_string(cfg.port) +
                 (cfg.unixSocket.empty() ? "" : " and " + cfg.unixSocket) + " with " +
                 std::to_string(d.exports.size()) + " export(s)");
    return true;
}

void NbdService::stop() {
    Impl& d = *m_impl;
    if (d.running.exchange(false)) {
        char x = 'x';
        (void)!::write(d.wake[1], &x, 1);
        if (d.acceptThread.joinable()) d.acceptThread.join();
        {
            std::lock_guard<std::mutex> lock(d.connMutex);
            for (int fd : d.connFds) ::shutdown(fd, SHUT_RDWR);
        }
        std::list<std::thread> threads;
        {
            std::lock_guard<std::mutex> lock(d.connMutex);
            threads.swap(d.connThreads);
        }
        for (auto& t : threads)
            if (t.joinable()) t.join();
        for (int fd : d.listenFds) ::close(fd);
        d.listenFds.clear();
        if (!d.unixPath.empty()) ::unlink(d.unixPath.c_str());
        for (int& fd : d.wake) {
            if (fd >= 0) ::close(fd);
            fd = -1;
        }
        for (auto& e : d.allExports()) e->backend->flush();
        d.log(2, "stopped");
    }
    std::lock_guard<std::mutex> lock(d.mutex);
    d.status.running = false;
}

NbdServiceStatus NbdService::status() const {
    const Impl& d = *m_impl;
    std::lock_guard<std::mutex> lock(d.mutex);
    NbdServiceStatus s = d.status;
    s.connections = d.connections.load();
    s.bytesRead = d.bytesRead.load();
    s.bytesWritten = d.bytesWritten.load();
    s.readOps = d.readOps.load();
    s.writeOps = d.writeOps.load();
    for (ExportStatus& es : s.exports) {
        auto it = d.exports.find(es.name);
        if (it == d.exports.end()) continue;
        es.readOps = it->second->readOps.load();
        es.writeOps = it->second->writeOps.load();
        es.bytesRead = it->second->bytesRead.load();
        es.bytesWritten = it->second->bytesWritten.load();
    }
    return s;
}

} // namespace userzfs::nbd
