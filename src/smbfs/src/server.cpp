// server.cpp — SMB2/3 connections: transport framing, message signing and
// encryption, compounding, credits, async responses, NEGOTIATE (including the
// SMB1 multi-protocol upgrade), SESSION_SETUP, LOGOFF, TREE_CONNECT,
// TREE_DISCONNECT, ECHO and CANCEL. File commands are in files.cpp.

#include "server.h"

#include "rpc.h"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

namespace userzfs::smb {

using namespace crypto;

namespace {

const char* dialectName(uint16_t d) {
    switch (d) {
    case kDialect202: return "2.0.2";
    case kDialect210: return "2.1";
    case kDialect300: return "3.0";
    case kDialect302: return "3.0.2";
    case kDialect311: return "3.1.1";
    }
    return "?";
}

bool recvAll(int fd, void* buf, size_t len) {
    uint8_t* p = static_cast<uint8_t*>(buf);
    while (len > 0) {
        ssize_t n = ::recv(fd, p, len, 0);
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

void sha512Update(uint8_t h[64], const uint8_t* msg, size_t len) {
    Sha512 s;
    s.update(h, 64);
    s.update(msg, len);
    s.final(h);
}


} // namespace

// ---------------------------------------------------------------------------
// shared helpers

void errorBody(Reply& out, uint32_t status, const Bytes& data) {
    out.status = status;
    out.body.clear();
    Writer w(out.body);
    w.u16(9);
    w.u8(0);   // ErrorContextCount
    w.u8(0);
    w.u32(uint32_t(data.size()));
    if (data.empty()) w.u8(0);
    else w.bytes(data);
}

uint32_t ntStatusFromErrno(int e) {
    switch (e) {
    case 0: return st::kSuccess;
    case ENOENT: return st::kObjectNameNotFound;
    case ENOTDIR: return st::kNotADirectory;
    case EISDIR: return st::kFileIsADirectory;
    case EEXIST: return st::kObjectNameCollision;
    case ENOTEMPTY: return st::kDirectoryNotEmpty;
    case EACCES:
    case EPERM: return st::kAccessDenied;
    case EROFS: return st::kMediaWriteProtected;
    case ENOSPC: return st::kDiskFull;
    case EDQUOT: return st::kQuotaExceeded;
    case EFBIG: return st::kDiskFull;
    case EINVAL: return st::kInvalidParameter;
    case ENAMETOOLONG: return st::kObjectNameInvalid;
    case ENOTSUP: return st::kNotSupported;
    case EXDEV: return st::kNotSameDevice;
    case EBUSY: return st::kSharingViolation;
    case ENOMEM: return st::kNoMemory;
#if defined(ENOATTR) && ENOATTR != ENOENT
    case ENOATTR: return st::kObjectNameNotFound;
#endif
    default: return st::kUnexpectedIoError;
    }
}

bool Connection::sendRaw(const Bytes& msg) {
    if (closing.load()) return false;
    uint8_t hdr[4] = {0, uint8_t(msg.size() >> 16), uint8_t(msg.size() >> 8), uint8_t(msg.size())};
    iovec iov[2] = {{hdr, 4}, {const_cast<uint8_t*>(msg.data()), msg.size()}};
    std::lock_guard<std::mutex> l(sendMutex);
    size_t total = 4 + msg.size();
    int cnt = 2;
    iovec* v = iov;
    while (total > 0) {
#ifdef MSG_NOSIGNAL
        msghdr mh{};
        mh.msg_iov = v;
        mh.msg_iovlen = cnt;
        ssize_t n = ::sendmsg(fd, &mh, MSG_NOSIGNAL);
#else
        ssize_t n = ::writev(fd, v, cnt);
#endif
        if (n < 0) {
            if (errno == EINTR) continue;
            closing.store(true);
            return false;
        }
        total -= size_t(n);
        size_t k = size_t(n);
        while (cnt > 0 && k >= v->iov_len) {
            k -= v->iov_len;
            ++v;
            --cnt;
        }
        if (cnt > 0) {
            v->iov_base = static_cast<uint8_t*>(v->iov_base) + k;
            v->iov_len -= k;
        }
    }
    return true;
}

// ---------------------------------------------------------------------------
// signing and encryption

namespace {

void signMessage(Connection& c, Session& s, uint8_t* msg, size_t len) {
    (void)c;
    wr32(msg + 16, rd32(msg + 16) | kFlagSigned);
    std::memset(msg + 48, 0, 16);
    uint8_t sig[16];
    std::lock_guard<std::mutex> l(s.cryptoMutex);
    s.signer.sign(msg, len, true, sig);
    std::memcpy(msg + 48, sig, 16);
}

bool verifyMessage(Connection& c, Session& s, const uint8_t* msg, size_t len) {
    (void)c;
    uint8_t sig[16];
    std::lock_guard<std::mutex> l(s.cryptoMutex);
    s.signer.sign(msg, len, false, sig);
    return constantTimeEqual(sig, msg + 48, 16);
}

void deriveKeys(Connection& c, Session& s) {
    SmbKeys k = deriveSmbKeys(c.dialect, c.cipherId, s.sessionKey, s.preauth);
    s.signingKey = k.signing;
    s.applicationKey = k.application;
    s.encryptionKey = k.encryption;
    s.decryptionKey = k.decryption;
    s.signer.init(c.dialect, c.signingAlgorithm, s.signingKey);
    if (c.cipherId && c.dialect >= kDialect300) {
        s.enc.init(c.cipherId, s.encryptionKey);
        s.dec.init(c.cipherId, s.decryptionKey);
    } else {
        s.encryptionKey.clear();
        s.decryptionKey.clear();
    }
    randomBytes(s.noncePrefix, 4);
}

Bytes encryptMessage(Connection& c, Session& s, const Bytes& plain) {
    (void)c;
    std::lock_guard<std::mutex> l(s.cryptoMutex);
    uint8_t nonce[16] = {};
    wr64(nonce, ++s.nonceCounter);
    std::memcpy(nonce + 8, s.noncePrefix, 4);
    return s.enc.encrypt(nonce, s.id, plain.data(), plain.size());
}

} // namespace

// ---------------------------------------------------------------------------
// async completion and notify

void Server::completeAsync(const std::shared_ptr<AsyncReq>& req, uint32_t status, const Bytes& body) {
    {
        std::lock_guard<std::mutex> l(state);
        if (req->done || req->finalReady) return;
        if (!req->interimSent) {
            req->finalReady = true;
            req->finalStatus = status;
            req->finalBody = body;
            return;
        }
        req->done = true;
        if (auto conn = req->conn.lock()) conn->asyncs.erase(req->asyncId);
    }
    sendFinal(req, status, body);
}

void Server::interimSent(const std::shared_ptr<AsyncReq>& req) {
    uint32_t status = 0;
    Bytes body;
    {
        std::lock_guard<std::mutex> l(state);
        req->interimSent = true;
        if (!req->finalReady || req->done) return;
        req->done = true;
        if (auto conn = req->conn.lock()) conn->asyncs.erase(req->asyncId);
        status = req->finalStatus;
        body.swap(req->finalBody);
    }
    sendFinal(req, status, body);
}

void Server::sendFinal(const std::shared_ptr<AsyncReq>& req, uint32_t status, const Bytes& body) {
    auto conn = req->conn.lock();
    if (!conn) return;
    Bytes msg(kHeaderSize);
    uint8_t* h = msg.data();
    wr32(h, kSmb2Magic);
    wr16(h + 4, 64);
    wr16(h + 6, 0);
    wr32(h + 8, status);
    wr16(h + 12, req->command);
    wr16(h + 14, 0);
    wr32(h + 16, kFlagServerToRedir | kFlagAsync);
    wr64(h + 24, req->messageId);
    wr64(h + 32, req->asyncId);
    wr64(h + 40, req->sessionId);
    msg.insert(msg.end(), body.begin(), body.end());
    auto s = conn->findSession(req->sessionId);
    if (s && req->encrypt && !s->encryptionKey.empty()) {
        conn->sendRaw(encryptMessage(*conn, *s, msg));
        return;
    }
    if (s && req->sign && !s->signingKey.empty()) signMessage(*conn, *s, msg.data(), msg.size());
    conn->sendRaw(msg);
}

void Server::notifyChange(Share* share, const std::string& path, uint32_t action, uint32_t filter) {
    std::string parent, name = path;
    size_t slash = path.rfind('/');
    if (slash != std::string::npos) {
        parent = path.substr(0, slash);
        name = path.substr(slash + 1);
    }
    struct Done {
        std::shared_ptr<AsyncReq> req;
        uint32_t status;
        Bytes body;
    };
    std::vector<Done> complete;
    {
        std::lock_guard<std::mutex> l(state);
        auto it = watchers.find(share);
        if (it == watchers.end()) return;
        for (Open* w : it->second) {
            if (!w->watching || w->closed || !(w->notifyFilter & filter)) continue;
            const std::string& dir = w->state->path;
            std::string rel;
            if (parent == dir) {
                rel = name;
            } else if (w->notifyTree && (dir.empty() || (parent.size() > dir.size() &&
                                                         parent.compare(0, dir.size(), dir) == 0 &&
                                                         parent[dir.size()] == '/'))) {
                rel = dir.empty() ? path : path.substr(dir.size() + 1);
            } else {
                continue;
            }
            std::replace(rel.begin(), rel.end(), '/', '\\');
            if (w->events.size() >= 512) w->overflow = true;
            else w->events.push_back({action, rel});
            if (w->pendingNotify) {
                // Build the response now; deliver after unlocking.
                auto req = w->pendingNotify;
                w->pendingNotify.reset();
                Bytes buf;
                uint32_t status = st::kSuccess;
                if (w->overflow) {
                    status = st::kNotifyEnumDir;
                } else {
                    Writer bw(buf);
                    size_t prev = SIZE_MAX;
                    for (const NotifyEvent& ev : w->events) {
                        bw.align(4);
                        if (prev != SIZE_MAX) bw.put32(prev, uint32_t(buf.size() - prev));
                        prev = buf.size();
                        Bytes n16 = toUtf16(ev.name);
                        bw.u32(0);
                        bw.u32(ev.action);
                        bw.u32(uint32_t(n16.size()));
                        bw.bytes(n16);
                    }
                    if (buf.size() > w->notifyBufferLength) {
                        status = st::kNotifyEnumDir;
                        buf.clear();
                    }
                }
                w->events.clear();
                w->overflow = false;
                Bytes body;
                Writer rw(body);
                rw.u16(9);
                rw.u16(buf.empty() ? 0 : 72);
                rw.u32(uint32_t(buf.size()));
                if (buf.empty()) rw.u8(0);
                else rw.bytes(buf);
                if (status != st::kSuccess) {
                    Reply e;
                    errorBody(e, status);
                    body = e.body;
                }
                complete.push_back({req, status, std::move(body)});
            }
        }
    }
    for (auto& d : complete) completeAsync(d.req, d.status, d.body);
}

void Server::notifyRename(Share* share, const std::string& from, const std::string& to, bool directory) {
    uint32_t filter = directory ? kNotifyDirName : kNotifyFileName;
    std::string fp = from.substr(0, from.rfind('/') == std::string::npos ? 0 : from.rfind('/'));
    std::string tp = to.substr(0, to.rfind('/') == std::string::npos ? 0 : to.rfind('/'));
    if (fp == tp) {
        notifyChange(share, from, kActionRenamedOld, filter);
        notifyChange(share, to, kActionRenamedNew, filter);
    } else {
        notifyChange(share, from, kActionRemoved, filter);
        notifyChange(share, to, kActionAdded, filter);
    }
}

// ---------------------------------------------------------------------------
// open/session teardown

void Server::closeOpen(const std::shared_ptr<Open>& o) {
    std::vector<std::shared_ptr<AsyncReq>> cancelled, retry;
    std::shared_ptr<AsyncReq> notify;
    bool deleteNow = false;
    std::string path, stream;
    bool dir = false;
    {
        std::lock_guard<std::mutex> l(state);
        if (o->closed) return;
        o->closed = true;
        if (o->pendingNotify) {
            notify = o->pendingNotify;
            o->pendingNotify.reset();
        }
        if (o->watching) {
            auto& v = watchers[o->share.get()];
            v.erase(std::remove(v.begin(), v.end(), o.get()), v.end());
        }
        if (o->state) {
            FileState& fs = *o->state;
            fs.opens.erase(std::remove(fs.opens.begin(), fs.opens.end(), o.get()), fs.opens.end());
            size_t before = fs.locks.size();
            fs.locks.erase(std::remove_if(fs.locks.begin(), fs.locks.end(),
                                          [&](const ByteLock& b) { return b.owner == o.get(); }),
                           fs.locks.end());
            for (auto it = fs.lockWaiters.begin(); it != fs.lockWaiters.end();) {
                if ((*it)->open == o.get()) {
                    cancelled.push_back(*it);
                    it = fs.lockWaiters.erase(it);
                } else {
                    ++it;
                }
            }
            if (before != fs.locks.size())
                for (auto& wq : fs.lockWaiters) retry.push_back(wq);
            if (fs.opens.empty()) {
                if (fs.deletePending) {
                    deleteNow = true;
                    path = fs.path;
                    stream = fs.stream;
                    dir = fs.directory;
                }
                files.erase(fs.key);
            }
        }
    }
    if (notify) {
        Reply e;
        errorBody(e, st::kNotifyCleanup);
        completeAsync(notify, st::kNotifyCleanup, e.body);
    }
    for (auto& a : cancelled) {
        Reply e;
        errorBody(e, st::kCancelled);
        completeAsync(a, st::kCancelled, e.body);
    }
    if (o->file && o->wrote) {
        o->file->flush();
        if (o->share && !o->share->ipc && !o->directory)
            notifyChange(o->share.get(), o->state ? o->state->path : std::string(), kActionModified,
                         kNotifyLastWrite | kNotifySize);
    }
    o->file.reset();
    if (deleteNow && o->share && o->share->vfs) {
        Vfs& v = *o->share->vfs;
        int e;
        if (!stream.empty()) {
            e = v.removeStream(path, stream);
            if (!e) notifyChange(o->share.get(), path, kActionRemovedStream, kNotifyStreamName);
        } else {
            e = dir ? v.rmdir(path) : v.unlink(path);
            if (!e) notifyChange(o->share.get(), path, kActionRemoved, dir ? kNotifyDirName : kNotifyFileName);
        }
        if (e) log(3, "delete-on-close of '" + path + "' failed: " + std::strerror(e));
    }
    // Wake blocked lock waiters (they re-check conflicts).
    if (!retry.empty()) retryLockWaiters(*this, retry);
}

void Server::closeSession(Connection& c, const std::shared_ptr<Session>& s) {
    std::vector<std::shared_ptr<Open>> opens;
    {
        std::lock_guard<std::mutex> l(state);
        for (auto& [id, o] : s->opens) opens.push_back(o);
        s->opens.clear();
    }
    for (auto& o : opens) closeOpen(o);
    {
        std::lock_guard<std::mutex> l(c.sessionMutex);
        if (c.sessions.erase(s->id) && s->state == Session::State::Valid) sessionCount.fetch_sub(1);
    }
}

// ---------------------------------------------------------------------------
// per-connection request processing

namespace {

void buildNegotiateResponse(Server& srv, Connection& c, Reply& out, const std::vector<std::pair<uint16_t, Bytes>>& ctxs) {
    Bytes& b = out.body;
    b.clear();
    Writer w(b);
    Bytes token = SpnegoServer::initialToken();
    w.u16(65);
    w.u16(c.serverSecurityMode);
    w.u16(c.dialect);
    w.u16(uint16_t(ctxs.size()));
    w.bytes(srv.serverGuid, 16);
    w.u32(c.serverCapabilities);
    w.u32(c.maxTransact);
    w.u32(c.maxRead);
    w.u32(c.maxWrite);
    w.u64(ntTimeNow());
    w.u64(0);  // ServerStartTime
    w.u16(uint16_t(kHeaderSize + 64));
    w.u16(uint16_t(token.size()));
    size_t ctxOffField = b.size();
    w.u32(0);
    w.bytes(token);
    if (!ctxs.empty()) {
        while ((b.size() + kHeaderSize) % 8) b.push_back(0);
        w.put32(ctxOffField, uint32_t(b.size() + kHeaderSize));
        for (size_t i = 0; i < ctxs.size(); ++i) {
            if (i) while ((b.size() + kHeaderSize) % 8) b.push_back(0);
            w.u16(ctxs[i].first);
            w.u16(uint16_t(ctxs[i].second.size()));
            w.u32(0);
            w.bytes(ctxs[i].second);
        }
    }
}

void setupConnectionCaps(Server& srv, Connection& c) {
    c.serverSecurityMode = kSigningEnabled | (srv.config.requireSigning ? kSigningRequired : 0);
    c.serverCapabilities = 0;
    if (c.dialect >= kDialect210) c.serverCapabilities |= kCapLargeMtu;
    if ((c.dialect == kDialect300 || c.dialect == kDialect302) && (c.clientCapabilities & kCapEncryption))
        c.serverCapabilities |= kCapEncryption;
    if (c.dialect < kDialect210) {
        c.maxTransact = c.maxRead = c.maxWrite = 65536;
    }
    if (c.dialect == kDialect300 || c.dialect == kDialect302) {
        if (c.clientCapabilities & kCapEncryption) c.cipherId = kCipherAes128Ccm;
        c.signingAlgorithm = kSignAesCmac;
    }
}

void handleNegotiate(Server& srv, Connection& c, const Request& r, Reply& out) {
    const uint8_t* b = r.body();
    size_t n = r.bodyLen();
    if (c.negotiated || n < 36) {
        out.disconnect = true;
        return;
    }
    uint16_t count = rd16(b + 2);
    if (count == 0 || 36 + size_t(count) * 2 > n) {
        errorBody(out, st::kInvalidParameter);
        return;
    }
    c.clientSecurityMode = rd16(b + 4);
    c.clientCapabilities = rd32(b + 8);
    std::memcpy(c.clientGuid, b + 12, 16);
    c.clientDialects.clear();
    uint16_t best = 0;
    for (uint16_t i = 0; i < count; ++i) {
        uint16_t d = rd16(b + 36 + 2 * i);
        c.clientDialects.push_back(d);
        if (d >= srv.minDialect && d <= srv.maxDialect &&
            (d == kDialect202 || d == kDialect210 || d == kDialect300 || d == kDialect302 || d == kDialect311))
            best = std::max(best, d);
    }
    if (!best) {
        errorBody(out, st::kNotSupported);
        out.disconnect = true;
        return;
    }
    c.dialect = best;
    std::vector<std::pair<uint16_t, Bytes>> ctxs;
    if (best == kDialect311) {
        uint32_t ctxOff = rd32(b + 28);
        uint16_t ctxCount = rd16(b + 32);
        bool havePreauth = false;
        std::vector<uint16_t> ciphers, signs;
        size_t off = ctxOff;
        for (uint16_t i = 0; i < ctxCount; ++i) {
            off = (off + 7) & ~size_t(7);
            if (off + 8 > r.len) break;
            uint16_t type = rd16(r.msg + off);
            uint16_t dlen = rd16(r.msg + off + 2);
            const uint8_t* d = r.msg + off + 8;
            if (off + 8 + dlen > r.len) break;
            if (type == kCtxPreauth && dlen >= 4) {
                uint16_t hc = rd16(d);
                for (uint16_t k = 0; k < hc && 4 + 2 * k + 2 <= dlen; ++k)
                    if (rd16(d + 4 + 2 * k) == kHashSha512) havePreauth = true;
            } else if (type == kCtxEncryption && dlen >= 2) {
                uint16_t cc = rd16(d);
                for (uint16_t k = 0; k < cc && 2 + 2 * k + 2 <= dlen; ++k) ciphers.push_back(rd16(d + 2 + 2 * k));
            } else if (type == kCtxSigning && dlen >= 2) {
                uint16_t sc = rd16(d);
                for (uint16_t k = 0; k < sc && 2 + 2 * k + 2 <= dlen; ++k) signs.push_back(rd16(d + 2 + 2 * k));
            }
            off += 8 + dlen;
        }
        if (!havePreauth) {
            errorBody(out, st::kInvalidParameter);
            out.disconnect = true;
            return;
        }
        Bytes pre;
        Writer pw(pre);
        pw.u16(1);
        pw.u16(32);
        pw.u16(kHashSha512);
        uint8_t salt[32];
        randomBytes(salt, 32);
        pw.bytes(salt, 32);
        ctxs.push_back({kCtxPreauth, pre});
        if (!ciphers.empty()) {
            static const uint16_t pref[] = {kCipherAes128Gcm, kCipherAes128Ccm, kCipherAes256Gcm, kCipherAes256Ccm};
            uint16_t chosen = 0;
            for (uint16_t p : pref)
                if (std::find(ciphers.begin(), ciphers.end(), p) != ciphers.end()) {
                    chosen = p;
                    break;
                }
            c.cipherId = chosen;
            Bytes enc;
            Writer ew(enc);
            ew.u16(1);
            ew.u16(chosen);
            ctxs.push_back({kCtxEncryption, enc});
        }
        c.signingAlgorithm = kSignAesCmac;
        if (!signs.empty()) {
            static const uint16_t pref[] = {kSignAesGmac, kSignAesCmac, kSignHmacSha256};
            uint16_t chosen = kSignAesCmac;
            for (uint16_t p : pref)
                if (std::find(signs.begin(), signs.end(), p) != signs.end()) {
                    chosen = p;
                    break;
                }
            c.signingAlgorithm = chosen;
            Bytes sg;
            Writer sw(sg);
            sw.u16(1);
            sw.u16(chosen);
            ctxs.push_back({kCtxSigning, sg});
        }
        std::memset(c.preauth, 0, 64);
        sha512Update(c.preauth, r.msg, r.len);
    }
    setupConnectionCaps(srv, c);
    c.negotiated = true;
    buildNegotiateResponse(srv, c, out, ctxs);
    srv.log(1, c.peer + ": negotiated SMB " + dialectName(c.dialect) +
                   (c.cipherId ? " (encryption available)" : ""));
}

// SMB1 NEGOTIATE carrying SMB2 dialect strings: answer with an SMB2
// NEGOTIATE response (MS-SMB2 3.3.5.3).
bool handleSmb1Negotiate(Server& srv, Connection& c, const uint8_t* msg, size_t len, Bytes& resp) {
    if (len < 35 || msg[4] != 0x72 || c.negotiated) return false;
    size_t words = msg[32];
    size_t off = 33 + 2 * words;
    if (off + 2 > len) return false;
    size_t bc = rd16(msg + off);
    off += 2;
    const uint8_t* p = msg + off;
    const uint8_t* end = msg + std::min(len, off + bc);
    bool wildcard = false, d202 = false;
    while (p < end) {
        if (*p != 0x02) break;
        ++p;
        const uint8_t* z = static_cast<const uint8_t*>(std::memchr(p, 0, size_t(end - p)));
        if (!z) break;
        std::string name(reinterpret_cast<const char*>(p), size_t(z - p));
        if (name == "SMB 2.???") wildcard = true;
        if (name == "SMB 2.002") d202 = true;
        p = z + 1;
    }
    uint16_t dialect;
    if (wildcard && srv.maxDialect >= kDialect210) dialect = kDialectWildcard;
    else if (d202 && srv.minDialect <= kDialect202) dialect = kDialect202;
    else return false;
    c.dialect = dialect;
    if (dialect == kDialect202) {
        c.negotiated = true;
        setupConnectionCaps(srv, c);
    } else {
        c.serverSecurityMode = kSigningEnabled | (srv.config.requireSigning ? kSigningRequired : 0);
        c.serverCapabilities = kCapLargeMtu;
    }
    Reply out;
    buildNegotiateResponse(srv, c, out, {});
    resp.assign(kHeaderSize, 0);
    uint8_t* h = resp.data();
    wr32(h, kSmb2Magic);
    wr16(h + 4, 64);
    wr16(h + 14, 1);
    wr32(h + 16, kFlagServerToRedir);
    resp.insert(resp.end(), out.body.begin(), out.body.end());
    if (dialect == kDialectWildcard) c.smb1Upgraded = true;
    return true;
}

void handleSessionSetup(Server& srv, Connection& c, const Request& r, Reply& out) {
    const uint8_t* b = r.body();
    size_t n = r.bodyLen();
    if (n < 24) {
        errorBody(out, st::kInvalidParameter);
        return;
    }
    uint8_t flags = b[2];
    uint8_t secMode = b[3];
    uint16_t sbOff = rd16(b + 12), sbLen = rd16(b + 14);
    uint64_t previous = rd64(b + 16);
    (void)previous;
    if (sbLen && (sbOff < kHeaderSize || size_t(sbOff) + sbLen > r.len)) {
        errorBody(out, st::kInvalidParameter);
        return;
    }
    if (flags & kSessionSetupBinding) {
        errorBody(out, st::kRequestNotAccepted);
        return;
    }
    const SmbServiceConfig& cfg = srv.config;
    bool canEncrypt = c.cipherId != 0;
    if (cfg.requireEncryption && !canEncrypt) {
        errorBody(out, st::kAccessDenied);
        return;
    }
    std::shared_ptr<Session> s;
    bool reauth = false;
    if (r.sessionId == 0) {
        s = std::make_shared<Session>();
        s->id = srv.nextSessionId.fetch_add(1);
        std::memcpy(s->preauth, c.preauth, 64);
        std::lock_guard<std::mutex> l(c.sessionMutex);
        c.sessions[s->id] = s;
    } else {
        s = c.findSession(r.sessionId);
        if (!s) {
            errorBody(out, st::kUserSessionDeleted);
            return;
        }
        reauth = s->state == Session::State::Valid;
    }
    if (!s->auth) {
        AuthConfig ac;
        ac.netbiosName = cfg.serverName;
        ac.domain = cfg.workgroup;
        ac.guestOk = cfg.guestOk;
        Server* sp = &srv;
        ac.lookup = [sp](const std::string& user, uint8_t hash[16]) {
            auto it = sp->users.find(asciiUpper(user));
            if (it == sp->users.end()) return false;
            std::memcpy(hash, it->second.data(), 16);
            return true;
        };
        s->auth = std::make_unique<SpnegoServer>(ac);
    }
    if (c.dialect == kDialect311 && !reauth) sha512Update(s->preauth, r.msg, r.len);
    Bytes token;
    AuthResult res = s->auth->step(r.msg + sbOff, sbLen, token);
    out.overrideIds = true;
    out.sessionId = s->id;
    auto fail = [&](uint32_t status) {
        errorBody(out, status);
        if (!reauth) {
            std::lock_guard<std::mutex> l(c.sessionMutex);
            c.sessions.erase(s->id);
        } else {
            s->auth.reset();
        }
    };
    auto body = [&](uint16_t sessionFlags) {
        out.body.clear();
        Writer w(out.body);
        w.u16(9);
        w.u16(sessionFlags);
        w.u16(uint16_t(kHeaderSize + 8));
        w.u16(uint16_t(token.size()));
        if (token.empty()) w.u8(0);
        else w.bytes(token);
    };
    switch (res) {
    case AuthResult::Continue:
        out.status = st::kMoreProcessingRequired;
        body(0);
        if (c.dialect == kDialect311 && !reauth) out.preauthSession = s;
        return;
    case AuthResult::Failed:
        srv.log(2, c.peer + ": authentication failed for '" + s->auth->ntlm().user() + "'");
        fail(st::kLogonFailure);
        return;
    default:
        break;
    }
    bool guest = res == AuthResult::Guest, anon = res == AuthResult::Anonymous;
    if ((guest || anon) && (cfg.requireSigning || cfg.requireEncryption)) {
        fail(st::kAccessDenied);
        return;
    }
    if (!reauth) {
        s->user = s->auth->ntlm().user();
        s->domain = s->auth->ntlm().domain();
        s->guest = guest;
        s->anonymous = anon;
        if (res == AuthResult::User) {
            std::memcpy(s->sessionKey, s->auth->ntlm().sessionKey(), 16);
            s->haveKey = true;
            deriveKeys(c, *s);
            s->signingRequired = (secMode & kSigningRequired) || cfg.requireSigning ||
                                 (c.clientSecurityMode & kSigningRequired);
            if (cfg.requireEncryption && c.dialect >= kDialect300) {
                s->encryptData = true;
                s->signingRequired = false;
            }
        }
        s->state = Session::State::Valid;
        srv.sessionCount.fetch_add(1);
        srv.log(2, c.peer + ": session for " + (anon ? std::string("anonymous") : guest ? "guest '" + s->user + "'" : "'" + s->user + "'") +
                       " (SMB " + dialectName(c.dialect) + (s->encryptData ? ", encrypted" : s->signingRequired ? ", signed" : "") + ")");
    }
    s->auth.reset();
    uint16_t sf = (guest ? kSessionIsGuest : 0) | (anon ? kSessionIsNull : 0) | (s->encryptData ? kSessionEncryptData : 0);
    out.status = st::kSuccess;
    body(sf);
    if (s->haveKey && !s->guest && !s->anonymous) {
        out.signWithSessionKey = true;
        out.signSession = s;
    } else {
        out.signSession.reset();
    }
}

void handleTreeConnect(Server& srv, Connection& c, Session& s, const Request& r, Reply& out) {
    (void)c;
    const uint8_t* b = r.body();
    if (r.bodyLen() < 8) {
        errorBody(out, st::kInvalidParameter);
        return;
    }
    uint16_t off = rd16(b + 4), len = rd16(b + 6);
    if (off < kHeaderSize || size_t(off) + len > r.len) {
        errorBody(out, st::kInvalidParameter);
        return;
    }
    std::string path = utf16ToUtf8(r.msg + off, len);
    size_t slash = path.rfind('\\');
    std::string name = slash == std::string::npos ? path : path.substr(slash + 1);
    std::shared_ptr<Share> share;
    if (iequals(name, "IPC$")) {
        share = srv.ipc;
    } else {
        auto it = srv.shares.find(asciiUpper(name));
        if (it != srv.shares.end()) share = it->second;
    }
    if (!share) {
        errorBody(out, st::kBadNetworkName);
        return;
    }
    if (s.anonymous && !share->ipc) {
        errorBody(out, st::kAccessDenied);
        return;
    }
    auto t = std::make_shared<TreeConnect>();
    t->share = share;
    t->maximalAccess = share->ipc ? 0x001f01ff : share->spec.readOnly ? 0x001200a9 : kFileAllAccess;
    t->id = s.nextTreeId++;
    s.trees[t->id] = t;
    out.overrideIds = true;
    out.sessionId = s.id;
    out.treeId = t->id;
    Writer w(out.body);
    w.u16(16);
    w.u8(share->ipc ? kShareTypePipe : kShareTypeDisk);
    w.u8(0);
    w.u32(share->ipc ? kShareFlagNoCaching : kShareFlagManualCaching);
    w.u32(0);
    w.u32(t->maximalAccess);
    srv.log(1, c.peer + ": tree connect to " + share->spec.name);
}

} // namespace

void Server::serveConnection(const std::shared_ptr<Connection>& conn) {
    Connection& c = *conn;
    Bytes frame;
    std::vector<std::shared_ptr<AsyncReq>> newAsyncs;
    for (;;) {
        uint8_t th[4];
        if (!recvAll(c.fd, th, 4)) break;
        size_t len = (size_t(th[1]) << 16) | (size_t(th[2]) << 8) | th[3];
        if (th[0] == 0x85) continue;  // NetBIOS keep-alive
        if (th[0] == 0x81) {          // NetBIOS session request: accept
            frame.resize(len);
            if (!recvAll(c.fd, frame.data(), len)) break;
            Bytes pos = {0x82, 0, 0, 0};
            std::lock_guard<std::mutex> l(c.sendMutex);
            if (::send(c.fd, pos.data(), 4, 0) != 4) break;
            continue;
        }
        if (th[0] != 0 || len < 4 || len > (16u << 20) + 4096) break;
        frame.resize(len);
        if (!recvAll(c.fd, frame.data(), len)) break;
        uint32_t magic = rd32(frame.data());

        if (magic == kSmb1Magic) {
            Bytes resp;
            if (!handleSmb1Negotiate(*this, c, frame.data(), frame.size(), resp)) {
                log(2, c.peer + ": SMB1 client without SMB2 dialects; closing");
                break;
            }
            c.sendRaw(resp);
            continue;
        }

        Bytes plain;
        const uint8_t* data = frame.data();
        size_t dlen = frame.size();
        bool encrypted = false;
        std::shared_ptr<Session> encSession;
        if (magic == kTransformMagic) {
            if (dlen < 52 + kHeaderSize) break;
            uint64_t sid = rd64(data + 44);
            encSession = c.findSession(sid);
            bool ok = false;
            if (encSession && !encSession->decryptionKey.empty()) {
                std::lock_guard<std::mutex> l(encSession->cryptoMutex);
                ok = encSession->dec.decrypt(data, dlen, plain);
            }
            if (!ok) {
                log(2, c.peer + ": message failed decryption; closing");
                break;
            }
            data = plain.data();
            dlen = plain.size();
            encrypted = true;
        } else if (magic != kSmb2Magic) {
            log(2, c.peer + ": unknown protocol id; closing");
            break;
        }

        // Process the (compound) message.
        struct Item {
            Request req;
            Reply rep;
        };
        std::vector<Item> items;
        Chain chain;
        size_t off = 0;
        bool disconnect = false;
        newAsyncs.clear();
        while (off + kHeaderSize <= dlen) {
            const uint8_t* h = data + off;
            if (rd32(h) != kSmb2Magic || rd16(h + 4) != 64) {
                disconnect = true;
                break;
            }
            Item it;
            Request& r = it.req;
            r.msg = h;
            r.creditCharge = rd16(h + 6);
            r.command = rd16(h + 12);
            r.creditRequest = rd16(h + 14);
            r.flags = rd32(h + 16);
            r.nextCommand = rd32(h + 20);
            r.messageId = rd64(h + 24);
            if (r.flags & kFlagAsync) r.asyncId = rd64(h + 32);
            else r.treeId = rd32(h + 36);
            r.sessionId = rd64(h + 40);
            r.encrypted = encrypted;
            if (r.nextCommand) {
                if (r.nextCommand < kHeaderSize || off + r.nextCommand > dlen || (r.nextCommand & 7)) {
                    disconnect = true;
                    break;
                }
                r.len = r.nextCommand;
            } else {
                r.len = dlen - off;
            }
            if (r.flags & kFlagRelated) {
                if (items.empty()) {
                    errorBody(it.rep, st::kInvalidParameter);
                } else {
                    r.sessionId = chain.sessionId;
                    r.treeId = chain.treeId;
                }
            }
            Reply& rep = it.rep;
            if (rep.status == st::kSuccess && rep.body.empty()) {
                // Dispatch.
                std::shared_ptr<Session> s;
                std::shared_ptr<TreeConnect> t;
                bool needSession = r.command != kNegotiate && r.command != kSessionSetup && r.command != kEcho &&
                                   r.command != kCancel;
                if (!c.negotiated && r.command != kNegotiate) {
                    disconnect = true;
                    break;
                }
                if (r.command >= kCommandCount) {
                    errorBody(rep, st::kInvalidParameter);
                } else if (needSession) {
                    s = c.findSession(r.sessionId);
                    if (!s || s->state != Session::State::Valid) {
                        errorBody(rep, st::kUserSessionDeleted);
                    } else if (encrypted && encSession && encSession->id != s->id) {
                        errorBody(rep, st::kAccessDenied);
                    } else if (s->encryptData && !encrypted) {
                        errorBody(rep, st::kAccessDenied);
                    } else if (!encrypted && (r.flags & kFlagSigned) && !s->signingKey.empty() &&
                               !verifyMessage(c, *s, r.msg, r.len)) {
                        log(2, c.peer + ": bad signature on command " + std::to_string(r.command));
                        errorBody(rep, st::kAccessDenied);
                    } else if (!encrypted && !(r.flags & kFlagSigned) && s->signingRequired) {
                        errorBody(rep, st::kAccessDenied);
                    } else if (r.command != kLogoff && r.command != kTreeConnect) {
                        auto ti = s->trees.find(r.treeId);
                        if (ti == s->trees.end()) errorBody(rep, st::kNetworkNameDeleted);
                        else t = ti->second;
                    }
                }
                if (rep.body.empty()) {
                    auto tmpl = std::make_shared<AsyncReq>();
                    tmpl->messageId = r.messageId;
                    tmpl->sessionId = r.sessionId;
                    tmpl->treeId = r.treeId;
                    tmpl->command = r.command;
                    tmpl->conn = conn;
                    tmpl->encrypt = encrypted;
                    tmpl->sign = s && !encrypted && !s->signingKey.empty() && (s->signingRequired || (r.flags & kFlagSigned));
                    switch (r.command) {
                    case kNegotiate: handleNegotiate(*this, c, r, rep); break;
                    case kSessionSetup: handleSessionSetup(*this, c, r, rep); break;
                    case kLogoff:
                        closeSession(c, s);
                        rep.signSession = s;
                        rep.body = {4, 0, 0, 0};
                        break;
                    case kTreeConnect: handleTreeConnect(*this, c, *s, r, rep); break;
                    case kTreeDisconnect: {
                        std::vector<std::shared_ptr<Open>> opens;
                        {
                            std::lock_guard<std::mutex> l(state);
                            for (auto oi = s->opens.begin(); oi != s->opens.end();) {
                                if (oi->second->treeId == t->id) {
                                    opens.push_back(oi->second);
                                    oi = s->opens.erase(oi);
                                } else {
                                    ++oi;
                                }
                            }
                        }
                        for (auto& o : opens) closeOpen(o);
                        s->trees.erase(t->id);
                        rep.body = {4, 0, 0, 0};
                        break;
                    }
                    case kEcho: rep.body = {4, 0, 0, 0}; break;
                    case kCancel: {
                        rep.none = true;
                        std::shared_ptr<AsyncReq> target;
                        {
                            std::lock_guard<std::mutex> l(state);
                            for (auto& [aid, a] : c.asyncs)
                                if (((r.flags & kFlagAsync) && aid == r.asyncId) ||
                                    (!(r.flags & kFlagAsync) && a->messageId == r.messageId)) {
                                    target = a;
                                    break;
                                }
                            if (target) {
                                if (target->open && target->open->pendingNotify == target)
                                    target->open->pendingNotify.reset();
                                if (target->open && target->open->state) {
                                    auto& wq = target->open->state->lockWaiters;
                                    wq.remove(target);
                                }
                            }
                        }
                        if (target) {
                            Reply e;
                            errorBody(e, st::kCancelled);
                            completeAsync(target, st::kCancelled, e.body);
                        }
                        break;
                    }
                    case kCreate: handleCreate(*this, c, *s, *t, r, rep, chain); break;
                    case kClose: handleClose(*this, c, *s, r, rep, chain); break;
                    case kFlush: handleFlush(*this, c, *s, r, rep, chain); break;
                    case kRead: handleRead(*this, c, *s, r, rep, chain); break;
                    case kWrite: handleWrite(*this, c, *s, r, rep, chain); break;
                    case kLock: handleLock(*this, c, *s, r, rep, chain, tmpl); break;
                    case kIoctl: handleIoctl(*this, c, *s, r, rep, chain); break;
                    case kQueryDirectory: handleQueryDirectory(*this, c, *s, r, rep, chain); break;
                    case kChangeNotify: handleChangeNotify(*this, c, *s, r, rep, chain, tmpl); break;
                    case kQueryInfo: handleQueryInfo(*this, c, *s, r, rep, chain); break;
                    case kSetInfo: handleSetInfo(*this, c, *s, r, rep, chain); break;
                    case kOplockBreak: errorBody(rep, st::kInvalidOplockProtocol); break;
                    default: errorBody(rep, st::kNotImplemented); break;
                    }
                    if (rep.async) {
                        std::lock_guard<std::mutex> l(state);
                        auto ai = c.asyncs.find(rep.asyncId);
                        if (ai != c.asyncs.end()) newAsyncs.push_back(ai->second);
                    }
                }
            }
            if (rep.disconnect) disconnect = true;
            if (sink) {
                char line[160];
                std::snprintf(line, sizeof(line), "%s: cmd %u mid %llu flags 0x%x%s%s -> 0x%08x%s", c.peer.c_str(), unsigned(r.command),
                              static_cast<unsigned long long>(r.messageId), r.flags, encrypted ? " enc" : "", (r.flags & kFlagRelated) ? " (related)" : "",
                              rep.status, rep.async ? " (async)" : "");
                log(0, line);
            }
            // Chain context for related requests.
            chain.sessionId = rep.overrideIds ? rep.sessionId : r.sessionId;
            chain.treeId = rep.overrideIds && rep.treeId ? rep.treeId : r.treeId;
            chain.lastStatus = rep.status;
            chain.haveLast = true;
            items.push_back(std::move(it));
            if (!r.nextCommand) break;
            off += r.nextCommand;
        }
        if (disconnect && items.empty()) break;

        // Assemble the response.
        Bytes out;
        std::shared_ptr<Session> encryptWith;
        if (encrypted) encryptWith = encSession;
        size_t lastStart = SIZE_MAX;
        for (size_t i = 0; i < items.size(); ++i) {
            Item& it = items[i];
            if (it.rep.none) continue;
            if (lastStart != SIZE_MAX) {
                while (out.size() % 8) out.push_back(0);
                wr32(out.data() + lastStart + 20, uint32_t(out.size() - lastStart));
            }
            size_t start = out.size();
            lastStart = start;
            out.resize(start + kHeaderSize);
            uint8_t* h = out.data() + start;
            const Request& r = it.req;
            Reply& rep = it.rep;
            wr32(h, kSmb2Magic);
            wr16(h + 4, 64);
            wr16(h + 6, r.creditCharge);
            wr32(h + 8, rep.status);
            wr16(h + 12, r.command);
            // Credits: grant what was asked, keeping at least one outstanding.
            int64_t charge = std::max<int64_t>(1, r.creditCharge);
            int64_t want = std::max<int64_t>(1, r.creditRequest);
            int64_t outstanding = c.credits.load() - charge;
            int64_t grant = std::min<int64_t>(want, std::max<int64_t>(1, 8192 - outstanding));
            if (outstanding + grant < 1) grant = 1 - outstanding;
            c.credits.store(outstanding + grant);
            wr16(h + 14, uint16_t(grant));
            uint32_t flags = kFlagServerToRedir | (r.flags & kFlagRelated) | (r.flags & kFlagPriorityMask);
            if (rep.async) flags |= kFlagAsync;
            wr32(h + 16, flags);
            wr64(h + 24, r.messageId);
            if (rep.async) {
                wr64(h + 32, rep.asyncId);
            } else {
                wr32(h + 32, 0);
                wr32(h + 36, rep.overrideIds && rep.treeId ? rep.treeId : r.treeId);
            }
            wr64(h + 40, rep.overrideIds ? rep.sessionId : r.sessionId);
            out.insert(out.end(), rep.body.begin(), rep.body.end());
        }
        // Sign each response (after padding is final).
        if (!out.empty() && !encryptWith) {
            size_t pos = 0;
            for (size_t i = 0; i < items.size(); ++i) {
                Item& it = items[i];
                if (it.rep.none) continue;
                uint32_t next = rd32(out.data() + pos + 20);
                size_t mlen = next ? next : out.size() - pos;
                const Request& r = it.req;
                std::shared_ptr<Session> s;
                if (it.rep.signSession) s = it.rep.signSession;
                else if (r.command != kSessionSetup && r.command != kNegotiate) s = c.findSession(r.sessionId);
                bool sign = s && !s->signingKey.empty() && s->state == Session::State::Valid &&
                            (it.rep.signWithSessionKey || s->signingRequired || (r.flags & kFlagSigned));
                if (sign) signMessage(c, *s, out.data() + pos, mlen);
                // 3.1.1 preauth integrity: NEGOTIATE response and non-final SESSION_SETUP responses.
                if (r.command == kNegotiate && c.dialect == kDialect311 && it.rep.status == st::kSuccess)
                    sha512Update(c.preauth, out.data() + pos, mlen);
                if (r.command == kSessionSetup && it.rep.status == st::kMoreProcessingRequired && it.rep.preauthSession)
                    sha512Update(it.rep.preauthSession->preauth, out.data() + pos, mlen);
                if (!next) break;
                pos += next;
            }
        }
        if (!out.empty()) {
            bool ok;
            if (encryptWith) {
                ok = c.sendRaw(encryptMessage(c, *encryptWith, out));
            } else {
                ok = c.sendRaw(out);
            }
            if (!ok) break;
        }
        // Interim responses are out: release any final response that raced.
        for (auto& a : newAsyncs) interimSent(a);
        if (disconnect) break;
    }
}

} // namespace userzfs::smb
