// server.h — internal state of the SMB2/3 server: connections, sessions,
// tree connects, opens, per-file state (share modes, byte-range locks,
// delete-pending), change-notify watchers and asynchronous requests.
//
// Locking: Server::state guards open tables, FileState objects, locks, notify
// watchers and async requests. VFS calls are made without it. Each connection
// is served by one thread, which processes its requests in order; responses
// to asynchronous requests (change notify, blocking locks) may be sent from
// other threads through Connection::sendRaw, which serialises socket writes.
#pragma once

#include "auth.h"
#include "crypto.h"
#include "smb2.h"
#include "transform.h"
#include "wire.h"

#include "smbfs/smb_service.h"
#include "smbfs/vfs.h"

#include <array>
#include <atomic>
#include <deque>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace userzfs::smb {

struct Server;
struct Connection;
struct Session;
struct Open;
class RpcPipe;

struct Share {
    ShareSpec spec;
    std::shared_ptr<Vfs> vfs;  // null for IPC$
    bool ipc = false;
    std::atomic<uint64_t> bytesRead{0}, bytesWritten{0}, readOps{0}, writeOps{0};
};

struct ByteLock {
    uint64_t offset = 0, length = 0;
    bool exclusive = false;
    Open* owner = nullptr;
};

struct AsyncReq;

// State shared by all opens of one file (or one named stream of it).
struct FileState {
    std::string key;
    std::string path;    // current share-relative path (follows renames)
    std::string stream;  // "" = main stream / directory
    bool directory = false;
    bool deletePending = false;
    std::vector<Open*> opens;
    std::vector<ByteLock> locks;
    std::list<std::shared_ptr<AsyncReq>> lockWaiters;
};

struct NotifyEvent {
    uint32_t action = 0;
    std::string name;  // relative to the watched directory, '\' separators
};

// Directory enumeration state of an open directory.
struct DirEnum {
    bool started = false;
    std::string pattern;
    int phase = 0;              // 0 = ".", 1 = "..", 2 = entries, 3 = done
    uint64_t cookie = 0;
    bool vfsEof = false;
    std::deque<VfsDirEntry> pending;
    bool exactName = false;     // pattern without wildcards
    uint32_t index = 0;
    bool returnedAny = false;
};

struct Open {
    uint64_t id = 0;            // persistent = volatile id
    Session* session = nullptr;
    uint32_t treeId = 0;
    std::shared_ptr<Share> share;
    std::shared_ptr<FileState> state;
    std::shared_ptr<VfsFile> file;
    std::shared_ptr<RpcPipe> pipe;
    std::string pipeName;
    bool directory = false;
    uint64_t fileId = 0;        // VFS file id
    uint32_t access = 0;
    uint32_t shareAccess = 0;
    uint32_t options = 0;
    uint64_t position = 0;
    uint32_t mode = 0;
    bool wrote = false;
    bool closed = false;
    DirEnum dir;
    // change notify
    bool watching = false;
    uint32_t notifyFilter = 0;
    bool notifyTree = false;
    std::deque<NotifyEvent> events;
    bool overflow = false;
    std::shared_ptr<AsyncReq> pendingNotify;
    uint32_t notifyBufferLength = 0;
    uint8_t resumeKey[24] = {};
};

struct AsyncReq {
    uint64_t asyncId = 0;
    uint64_t messageId = 0;
    uint64_t sessionId = 0;
    uint32_t treeId = 0;
    uint16_t command = 0;
    bool sign = false;
    bool encrypt = false;
    std::weak_ptr<Connection> conn;
    Open* open = nullptr;
    // blocking lock
    uint64_t lockOffset = 0, lockLength = 0;
    bool lockExclusive = false;
    bool done = false;
    // A final response produced before the interim response went out.
    bool interimSent = false;
    bool finalReady = false;
    uint32_t finalStatus = 0;
    Bytes finalBody;
};

struct TreeConnect {
    uint32_t id = 0;
    std::shared_ptr<Share> share;
    uint32_t maximalAccess = 0;
    bool encrypt = false;
};

struct Session {
    uint64_t id = 0;
    enum class State { InProgress, Valid } state = State::InProgress;
    std::unique_ptr<SpnegoServer> auth;
    std::string user;
    std::string domain;
    bool guest = false, anonymous = false;
    bool signingRequired = false;
    bool encryptData = false;
    uint8_t sessionKey[16] = {};
    bool haveKey = false;
    uint8_t preauth[64] = {};
    // keys
    Bytes signingKey, encryptionKey, decryptionKey, applicationKey;
    Signer signer;
    Cipher enc, dec;
    std::mutex cryptoMutex;        // serialises use of the key objects
    uint64_t nonceCounter = 0;
    uint8_t noncePrefix[4] = {};
    std::map<uint32_t, std::shared_ptr<TreeConnect>> trees;
    std::map<uint64_t, std::shared_ptr<Open>> opens;  // guarded by Server::state
    uint32_t nextTreeId = 1;
};

struct Connection : std::enable_shared_from_this<Connection> {
    Server* server = nullptr;
    int fd = -1;
    std::string peer;
    std::string localAddress;
    bool negotiated = false;
    uint16_t dialect = 0;
    uint16_t clientSecurityMode = 0;
    uint32_t clientCapabilities = 0;
    uint32_t serverCapabilities = 0;
    uint16_t serverSecurityMode = 0;
    uint8_t clientGuid[16] = {};
    std::vector<uint16_t> clientDialects;
    uint16_t cipherId = 0;
    uint16_t signingAlgorithm = kSignHmacSha256;
    bool shouldSign = false;
    uint8_t preauth[64] = {};
    bool smb1Upgraded = false;
    uint32_t maxTransact = 8 << 20, maxRead = 8 << 20, maxWrite = 8 << 20;
    std::map<uint64_t, std::shared_ptr<Session>> sessions;  // guarded by sessionMutex
    std::mutex sessionMutex;
    std::mutex sendMutex;
    std::map<uint64_t, std::shared_ptr<AsyncReq>> asyncs;  // guarded by Server::state
    std::atomic<bool> closing{false};
    std::atomic<int64_t> credits{1};

    std::shared_ptr<Session> findSession(uint64_t id) {
        std::lock_guard<std::mutex> l(sessionMutex);
        auto it = sessions.find(id);
        return it == sessions.end() ? nullptr : it->second;
    }
    bool sendRaw(const Bytes& msg);  // adds the 4-byte transport header
};

// One request inside a (possibly compounded) message.
struct Request {
    const uint8_t* msg = nullptr;  // start of this SMB2 header
    size_t len = 0;                // header + body (up to NextCommand or end)
    uint16_t creditCharge = 0;
    uint16_t command = 0;
    uint16_t creditRequest = 0;
    uint32_t flags = 0;
    uint32_t nextCommand = 0;
    uint64_t messageId = 0;
    uint64_t asyncId = 0;
    uint32_t treeId = 0;
    uint64_t sessionId = 0;
    bool encrypted = false;
    const uint8_t* body() const { return msg + kHeaderSize; }
    size_t bodyLen() const { return len - kHeaderSize; }
};

// What a handler produces for one request.
struct Reply {
    uint32_t status = st::kSuccess;
    Bytes body;
    bool async = false;           // interim STATUS_PENDING response
    uint64_t asyncId = 0;
    bool none = false;            // no response (CANCEL)
    uint64_t sessionId = 0;       // header values (default: from the request)
    uint32_t treeId = 0;
    bool overrideIds = false;
    bool signWithSessionKey = false;  // final SESSION_SETUP: sign even though not yet required
    std::shared_ptr<Session> signSession;     // session whose keys sign this reply (LOGOFF, SESSION_SETUP)
    std::shared_ptr<Session> preauthSession;  // 3.1.1: hash this reply into the session's preauth value
    bool disconnect = false;
};

// Per-compound context for related requests.
struct Chain {
    uint64_t sessionId = 0;
    uint32_t treeId = 0;
    uint64_t fileIdPersistent = UINT64_MAX, fileIdVolatile = UINT64_MAX;
    uint32_t lastStatus = 0;
    bool haveLast = false;
};

struct Server {
    SmbServiceConfig config;
    SmbService::LogSink sink;
    uint8_t serverGuid[16] = {};
    uint64_t startTime = 0;
    std::map<std::string, std::shared_ptr<Share>> shares;  // upper-case name -> share
    std::shared_ptr<Share> ipc;
    uint16_t minDialect = kDialect210, maxDialect = kDialect311;
    std::map<std::string, std::array<uint8_t, 16>> users;  // upper-case user -> NT hash

    std::mutex state;
    std::map<std::string, std::shared_ptr<FileState>> files;   // share key + file key
    std::map<Share*, std::vector<Open*>> watchers;
    std::atomic<uint64_t> nextOpenId{1}, nextSessionId{1}, nextAsyncId{1};
    std::atomic<uint32_t> sessionCount{0}, connectionCount{0};
    std::atomic<uint64_t> bytesRead{0}, bytesWritten{0}, readOps{0}, writeOps{0};

    void log(int level, const std::string& msg) {
        if (sink) sink(level, "smb", msg);
    }

    // server.cpp
    void serveConnection(const std::shared_ptr<Connection>& c);

    // Notify watchers about a change at `path` (share-relative).
    void notifyChange(Share* share, const std::string& path, uint32_t action, uint32_t filter);
    void notifyRename(Share* share, const std::string& from, const std::string& to, bool directory);
    // Completes an async request with a final response (status + body).
    void completeAsync(const std::shared_ptr<AsyncReq>& req, uint32_t status, const Bytes& body);
    // Called once the interim response of `req` has been sent.
    void interimSent(const std::shared_ptr<AsyncReq>& req);
    void sendFinal(const std::shared_ptr<AsyncReq>& req, uint32_t status, const Bytes& body);
    // Closes an open (releases locks, delete-on-close, notifies). Caller must
    // not hold `state`.
    void closeOpen(const std::shared_ptr<Open>& open);
    void closeSession(Connection& c, const std::shared_ptr<Session>& s);
};

// --- handlers (files.cpp) ---
void handleCreate(Server& srv, Connection& c, Session& s, TreeConnect& t, const Request& r, Reply& out, Chain& chain);
void handleClose(Server& srv, Connection& c, Session& s, const Request& r, Reply& out, Chain& chain);
void handleFlush(Server& srv, Connection& c, Session& s, const Request& r, Reply& out, Chain& chain);
void handleRead(Server& srv, Connection& c, Session& s, const Request& r, Reply& out, Chain& chain);
void handleWrite(Server& srv, Connection& c, Session& s, const Request& r, Reply& out, Chain& chain);
void handleLock(Server& srv, Connection& c, Session& s, const Request& r, Reply& out, Chain& chain,
                const std::shared_ptr<AsyncReq>& asyncTemplate);
void handleIoctl(Server& srv, Connection& c, Session& s, const Request& r, Reply& out, Chain& chain);
void handleQueryDirectory(Server& srv, Connection& c, Session& s, const Request& r, Reply& out, Chain& chain);
void handleChangeNotify(Server& srv, Connection& c, Session& s, const Request& r, Reply& out, Chain& chain,
                        const std::shared_ptr<AsyncReq>& asyncTemplate);
void handleQueryInfo(Server& srv, Connection& c, Session& s, const Request& r, Reply& out, Chain& chain);
void handleSetInfo(Server& srv, Connection& c, Session& s, const Request& r, Reply& out, Chain& chain);

// Looks up the open a request names (resolving the compound "last file").
// On failure returns null and sets `status`.
std::shared_ptr<Open> findOpen(Server& srv, Session& s, const uint8_t* fileIdField, Chain& chain, uint32_t& status);

// Lock waiters woken after locks are released (files.cpp).
void retryLockWaiters(Server& srv, const std::vector<std::shared_ptr<AsyncReq>>& waiters);

// Error body for a reply.
void errorBody(Reply& out, uint32_t status, const Bytes& data = {});

// errno -> NTSTATUS
uint32_t ntStatusFromErrno(int e);

// Wildcard matching per MS-FSA (*, ?, <, >, ") with simple case folding.
bool matchPattern(const std::string& pattern, const std::string& name, bool ignoreCase = true);

} // namespace userzfs::smb
