// files.cpp — CREATE (dispositions, options, share modes, create contexts),
// CLOSE, FLUSH, READ, WRITE (files and named pipes), LOCK (byte-range locks,
// blocking locks) and IOCTL/FSCTL.

#include "fileops.h"

#include "rpc.h"
#include "security.h"

#include <algorithm>
#include <arpa/inet.h>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <netinet/in.h>
#include <sys/socket.h>

namespace userzfs::smb {

// ---------------------------------------------------------------------------
// helpers

std::string parentPath(const std::string& path) {
    size_t s = path.rfind('/');
    return s == std::string::npos ? std::string() : path.substr(0, s);
}

std::string baseName(const std::string& path) {
    size_t s = path.rfind('/');
    return s == std::string::npos ? path : path.substr(s + 1);
}

std::string vfsPathToClient(const std::string& path) {
    std::string r = path;
    std::replace(r.begin(), r.end(), '/', '\\');
    return r;
}

bool clientPathToVfs(const std::string& name, std::string& path, std::string& stream, bool& streamIsData,
                     uint32_t& status) {
    path.clear();
    stream.clear();
    streamIsData = true;
    std::string n = name;
    while (!n.empty() && n[0] == '\\') n.erase(0, 1);
    while (!n.empty() && n.back() == '\\') n.pop_back();
    std::vector<std::string> parts;
    size_t i = 0;
    while (i <= n.size() && !n.empty()) {
        size_t j = n.find('\\', i);
        if (j == std::string::npos) j = n.size();
        parts.push_back(n.substr(i, j - i));
        i = j + 1;
    }
    for (size_t k = 0; k < parts.size(); ++k) {
        std::string& p = parts[k];
        bool last = k + 1 == parts.size();
        if (last) {
            size_t colon = p.find(':');
            if (colon != std::string::npos) {
                std::string rest = p.substr(colon + 1);
                p = p.substr(0, colon);
                std::string type;
                size_t c2 = rest.find(':');
                if (c2 != std::string::npos) {
                    type = asciiUpper(rest.substr(c2 + 1));
                    rest = rest.substr(0, c2);
                }
                if (!type.empty() && type != "$DATA" && type != "$INDEX_ALLOCATION") {
                    status = st::kObjectNameInvalid;
                    return false;
                }
                if (type == "$INDEX_ALLOCATION") streamIsData = false;
                if (rest.find_first_of("/\\:*?\"<>|") != std::string::npos) {
                    status = st::kObjectNameInvalid;
                    return false;
                }
                stream = rest;
                if (p.empty() && k == 0 && parts.size() == 1 && stream.empty()) {
                    // "::$DATA" on the root: the root itself
                }
            }
        }
        if (p.empty()) {
            if (parts.size() == 1 && last) break;  // root with a stream suffix
            status = st::kObjectNameInvalid;
            return false;
        }
        if (p == "." || p == "..") {
            status = st::kObjectNameInvalid;
            return false;
        }
        for (unsigned char ch : p)
            if (ch < 0x20 || std::strchr("/:*?\"<>|", ch)) {
                status = (ch == '*' || ch == '?' || ch == '<' || ch == '>' || ch == '"') ? st::kObjectNameInvalid
                                                                                          : st::kObjectNameInvalid;
                return false;
            }
        if (p.size() > 255 * 3) {
            status = st::kObjectNameInvalid;
            return false;
        }
        if (!path.empty()) path += '/';
        path += p;
    }
    return true;
}

int openAttr(Open& o, VfsAttr& a) {
    if (o.pipe) {
        a = {};
        a.attributes = vfsattr::kNormal;
        a.nlink = 1;
        return 0;
    }
    if (!o.file) return EBADF;
    return o.file->getattr(a);
}

uint32_t fileAttributes(const VfsAttr& a) {
    uint32_t v = a.attributes & ~vfsattr::kDirectory;
    if (a.directory) v |= vfsattr::kDirectory;
    v &= ~vfsattr::kNormal;
    if (v == 0) v = vfsattr::kNormal;
    return v;
}

uint64_t ntOr(uint64_t t, uint64_t fallback) { return t ? t : fallback; }

void renameFileStates(Server& srv, Share* share, const std::string& from, const std::string& to) {
    std::string prefix = std::to_string(reinterpret_cast<uintptr_t>(share)) + ":";
    std::lock_guard<std::mutex> l(srv.state);
    for (auto& [k, fs] : srv.files) {
        if (k.compare(0, prefix.size(), prefix) != 0) continue;
        if (fs->path == from) fs->path = to;
        else if (fs->path.size() > from.size() && fs->path.compare(0, from.size(), from) == 0 &&
                 fs->path[from.size()] == '/')
            fs->path = to + fs->path.substr(from.size());
    }
}

uint32_t eaSizeOf(Vfs& vfs, const std::string& path) {
    std::vector<std::string> names;
    if (vfs.listXattrs(path, names) || names.empty()) return 0;
    uint32_t total = 0;
    for (const std::string& n : names) {
        std::vector<uint8_t> v;
        if (vfs.getXattr(path, n, v)) continue;
        total += uint32_t((8 + n.size() + 1 + v.size() + 3) & ~size_t(3));
    }
    return total;
}

bool dirEmpty(Vfs& vfs, const std::string& path) {
    std::shared_ptr<VfsFile> f;
    if (vfs.open(path, "", false, f)) return true;
    std::vector<VfsDirEntry> e;
    bool eof = false;
    if (f->readdir(0, 1, e, eof)) return true;
    return e.empty();
}

std::shared_ptr<Open> findOpen(Server& srv, Session& s, const uint8_t* fid, Chain& chain, uint32_t& status) {
    uint64_t persistent = rd64(fid), vol = rd64(fid + 8);
    if (persistent == UINT64_MAX && vol == UINT64_MAX) {
        if (chain.fileIdVolatile == UINT64_MAX) {
            status = chain.haveLast && chain.lastStatus != st::kSuccess ? chain.lastStatus : st::kFileClosed;
            return nullptr;
        }
        persistent = chain.fileIdPersistent;
        vol = chain.fileIdVolatile;
    }
    std::lock_guard<std::mutex> l(srv.state);
    auto it = s.opens.find(vol);
    if (it == s.opens.end() || it->second->id != persistent || it->second->closed) {
        status = st::kFileClosed;
        return nullptr;
    }
    chain.fileIdPersistent = persistent;
    chain.fileIdVolatile = vol;
    return it->second;
}

namespace {

uint32_t mapGeneric(uint32_t a, uint32_t maximal) {
    if (a & kGenericRead) a |= kFileGenericRead;
    if (a & kGenericWrite) a |= kFileGenericWrite;
    if (a & kGenericExecute) a |= kFileGenericExecute;
    if (a & kGenericAll) a |= kFileAllAccess;
    if (a & kMaximumAllowed) a |= maximal;
    return a & ~(kGenericRead | kGenericWrite | kGenericExecute | kGenericAll | kMaximumAllowed);
}

bool shareConflict(const Open& e, uint32_t access, uint32_t shareAccess) {
    const uint32_t rd = kFileReadData | kFileExecute, wr = kFileWriteData | kFileAppendData;
    if ((access & rd) && !(e.shareAccess & kShareRead)) return true;
    if ((access & wr) && !(e.shareAccess & kShareWrite)) return true;
    if ((access & kDelete) && !(e.shareAccess & kShareDelete)) return true;
    if ((e.access & rd) && !(shareAccess & kShareRead)) return true;
    if ((e.access & wr) && !(shareAccess & kShareWrite)) return true;
    if ((e.access & kDelete) && !(shareAccess & kShareDelete)) return true;
    return false;
}

std::string stateKey(Share* share, uint64_t fileId, const std::string& stream) {
    return std::to_string(reinterpret_cast<uintptr_t>(share)) + ":" + std::to_string(fileId) + ":" + asciiLower(stream);
}

void putContext(Bytes& out, const char* name, const Bytes& data, size_t& lastNextField) {
    // Contexts are 8-byte aligned relative to the start of the context list,
    // which itself starts 8-byte aligned in the message.
    while (out.size() % 8) out.push_back(0);
    if (lastNextField != SIZE_MAX) wr32(out.data() + lastNextField, uint32_t(out.size() - lastNextField));
    size_t start = out.size();
    lastNextField = start;
    Writer w(out);
    size_t nlen = std::strlen(name);
    w.u32(0);
    w.u16(16);
    w.u16(uint16_t(nlen));
    w.u16(0);
    w.u16(uint16_t(data.empty() ? 0 : 24));
    w.u32(uint32_t(data.size()));
    w.bytes(name, nlen);
    while ((out.size() - start) % 8) out.push_back(0);
    if (!data.empty()) w.bytes(data);
}

RpcServerInfo rpcInfo(Server& srv) {
    RpcServerInfo info;
    info.serverName = srv.config.serverName;
    info.workgroup = srv.config.workgroup;
    info.comment = "userzfs";
    for (auto& [k, sh] : srv.shares) {
        if (!sh->spec.browseable) continue;
        info.shares.push_back({sh->spec.name, 0, sh->spec.comment, "C:\\" + sh->spec.name});
    }
    std::sort(info.shares.begin(), info.shares.end(),
              [](const RpcShareInfo& a, const RpcShareInfo& b) { return asciiUpper(a.name) < asciiUpper(b.name); });
    info.shares.push_back({"IPC$", 0x80000003, "IPC Service", ""});
    return info;
}

void createResponse(Reply& out, uint8_t action, const VfsAttr& a, uint32_t attrs, const Open& o, const Bytes& ctxs) {
    Writer w(out.body);
    w.u16(89);
    w.u8(kOplockNone);
    w.u8(0);
    w.u32(action);
    w.u64(a.creationTime);
    w.u64(a.lastAccessTime);
    w.u64(a.lastWriteTime);
    w.u64(a.changeTime);
    w.u64(a.directory ? 0 : a.allocationSize);
    w.u64(a.directory ? 0 : a.size);
    w.u32(attrs);
    w.u32(0);
    w.u64(o.id);
    w.u64(o.id);
    if (ctxs.empty()) {
        w.u32(0);
        w.u32(0);
        w.u8(0);
    } else {
        w.u32(kHeaderSize + 88);
        w.u32(uint32_t(ctxs.size()));
        w.bytes(ctxs);
    }
}

} // namespace

// ---------------------------------------------------------------------------
// CREATE

void handleCreate(Server& srv, Connection& c, Session& s, TreeConnect& t, const Request& r, Reply& out, Chain& chain) {
    const uint8_t* b = r.body();
    if (r.bodyLen() < 56) {
        errorBody(out, st::kInvalidParameter);
        return;
    }
    uint32_t desired = rd32(b + 24);
    uint32_t fileAttrs = rd32(b + 28);
    uint32_t shareAccess = rd32(b + 32) & 7;
    uint32_t disposition = rd32(b + 36);
    uint32_t options = rd32(b + 40);
    uint16_t nameOff = rd16(b + 44), nameLen = rd16(b + 46);
    uint32_t ctxOff = rd32(b + 48), ctxLen = rd32(b + 52);
    if (disposition > kDispOverwriteIf || (nameLen && (nameOff < kHeaderSize || size_t(nameOff) + nameLen > r.len)) ||
        (ctxLen && (ctxOff < kHeaderSize || size_t(ctxOff) + ctxLen > r.len)) ||
        ((options & kOptDirectory) && (options & kOptNonDirectory))) {
        errorBody(out, st::kInvalidParameter);
        return;
    }
    std::string name = nameLen ? utf16ToUtf8(r.msg + nameOff, nameLen) : std::string();
    Share& share = *t.share;

    // Create contexts.
    struct Ctx {
        std::string name;
        const uint8_t* data;
        size_t len;
    };
    std::vector<Ctx> ctxs;
    if (ctxLen) {
        size_t off = ctxOff, end = size_t(ctxOff) + ctxLen;
        for (;;) {
            if (off + 16 > end) break;
            const uint8_t* p = r.msg + off;
            uint32_t next = rd32(p);
            uint16_t no = rd16(p + 4), nl = rd16(p + 6), dof = rd16(p + 10);
            uint32_t dl = rd32(p + 12);
            if (off + no + nl > end || (dl && off + dof + dl > end)) {
                errorBody(out, st::kInvalidParameter);
                return;
            }
            ctxs.push_back({std::string(reinterpret_cast<const char*>(p + no), nl), p + dof, dl});
            if (!next) break;
            off += next;
        }
    }
    auto findCtx = [&](const char* n) -> const Ctx* {
        for (const Ctx& x : ctxs)
            if (x.name == n) return &x;
        return nullptr;
    };

    // Named pipes on IPC$.
    if (share.ipc) {
        std::string pipe = name;
        if (!RpcPipe::known(pipe)) {
            srv.log(1, c.peer + ": no such pipe '" + pipe + "'");
            errorBody(out, st::kObjectNameNotFound);
            return;
        }
        auto o = std::make_shared<Open>();
        o->id = srv.nextOpenId.fetch_add(1);
        o->session = &s;
        o->treeId = t.id;
        o->share = t.share;
        o->pipeName = pipe;
        Server* sp = &srv;
        o->pipe = std::make_shared<RpcPipe>(pipe, [sp] { return rpcInfo(*sp); });
        o->access = mapGeneric(desired, kFileAllAccess);
        {
            std::lock_guard<std::mutex> l(srv.state);
            s.opens[o->id] = o;
        }
        chain.fileIdPersistent = chain.fileIdVolatile = o->id;
        VfsAttr a;
        openAttr(*o, a);
        createResponse(out, kActionOpened, a, vfsattr::kNormal, *o, {});
        return;
    }

    if (desired & kAccessSystemSecurity) {
        errorBody(out, st::kPrivilegeNotHeld);
        return;
    }
    if (options & kOptOpenByFileId) {
        errorBody(out, st::kNotSupported);
        return;
    }
    if (findCtx("TWrp")) {  // previous versions: no snapshots are exposed
        errorBody(out, st::kObjectNameNotFound);
        return;
    }
    if (findCtx("DHnC") || findCtx("DH2C")) {  // durable reconnect: nothing is durable
        errorBody(out, st::kObjectNameNotFound);
        return;
    }

    std::string path, stream;
    bool streamIsData = true;
    uint32_t status = 0;
    if (!clientPathToVfs(name, path, stream, streamIsData, status)) {
        errorBody(out, status);
        return;
    }
    Vfs& vfs = *share.vfs;
    bool ro = share.spec.readOnly || vfs.readOnly();
    uint32_t maximal = ro ? 0x001200a9 : kFileAllAccess;
    uint32_t access = mapGeneric(desired, maximal);
    if (ro && (access & kWriteAccessMask)) {
        // MAXIMUM_ALLOWED already maps to read access here; explicit write
        // access to a read-only share is refused.
        errorBody(out, st::kAccessDenied);
        return;
    }
    if ((options & kOptDeleteOnClose) && !(access & kDelete)) {
        errorBody(out, st::kAccessDenied);
        return;
    }

    VfsAttr base;
    int e = vfs.getattr(path, base);
    bool exists = e == 0;
    if (e && e != ENOENT) {
        errorBody(out, e == ENOTDIR ? st::kObjectPathNotFound : ntStatusFromErrno(e));
        return;
    }
    if (!exists) {
        VfsAttr pa;
        int pe = path.empty() ? 0 : vfs.getattr(parentPath(path), pa);
        if (pe || !pa.directory) {
            errorBody(out, st::kObjectPathNotFound);
            return;
        }
    }
    if (!streamIsData && (!stream.empty() || (exists && !base.directory))) {
        errorBody(out, exists ? st::kNotADirectory : st::kObjectNameInvalid);
        return;
    }
    if (!stream.empty() && (options & kOptDirectory)) {
        errorBody(out, st::kNotADirectory);
        return;
    }

    uint32_t action = kActionOpened;
    std::shared_ptr<VfsFile> file;
    bool isDir = false;
    bool created = false;
    bool writeAccess = (access & kWriteAccessMask) != 0;
    const Ctx* secCtx = findCtx("SecD");
    VfsSecurity initialSec;
    bool haveSec = false;
    if (secCtx) {
        uint32_t present;
        if (!decodeSecurityDescriptor(secCtx->data, secCtx->len, initialSec, present)) {
            errorBody(out, st::kInvalidSecurityDescr);
            return;
        }
        haveSec = true;
    }

    auto createNew = [&](bool dir) -> bool {
        if (ro) {
            errorBody(out, st::kMediaWriteProtected);
            return false;
        }
        VfsCreateArgs args;
        args.directory = dir;
        args.attributes = fileAttrs & vfsattr::kSettable;
        if (haveSec) args.security = &initialSec;
        int ce = vfs.create(path, "", args, file);
        if (ce) {
            errorBody(out, ntStatusFromErrno(ce));
            return false;
        }
        created = true;
        srv.notifyChange(&share, path, kActionAdded, dir ? kNotifyDirName : kNotifyFileName);
        return true;
    };

    if (stream.empty()) {
        if (exists) {
            isDir = base.directory;
            if (disposition == kDispCreate) {
                errorBody(out, st::kObjectNameCollision);
                return;
            }
            if ((options & kOptDirectory) && !isDir) {
                errorBody(out, st::kNotADirectory);
                return;
            }
            if ((options & kOptNonDirectory) && isDir) {
                errorBody(out, st::kFileIsADirectory);
                return;
            }
            bool overwrite = disposition == kDispOverwrite || disposition == kDispOverwriteIf ||
                             disposition == kDispSupersede;
            if (overwrite && isDir) {
                errorBody(out, st::kInvalidParameter);
                return;
            }
            if (!isDir && (base.attributes & vfsattr::kReadOnly)) {
                if ((access & (kFileWriteData | kFileAppendData)) || overwrite) {
                    errorBody(out, st::kAccessDenied);
                    return;
                }
                if (options & kOptDeleteOnClose) {
                    errorBody(out, st::kCannotDelete);
                    return;
                }
            }
            if (overwrite) {
                if (ro) {
                    errorBody(out, st::kMediaWriteProtected);
                    return;
                }
                if (((base.attributes & vfsattr::kHidden) && !(fileAttrs & vfsattr::kHidden)) ||
                    ((base.attributes & vfsattr::kSystem) && !(fileAttrs & vfsattr::kSystem))) {
                    errorBody(out, st::kAccessDenied);
                    return;
                }
            }
            if ((options & kOptDeleteOnClose) && isDir && !dirEmpty(vfs, path)) {
                errorBody(out, st::kDirectoryNotEmpty);
                return;
            }
            if (overwrite) action = disposition == kDispSupersede ? kActionSuperseded : kActionOverwritten;
        } else {
            if (disposition == kDispOpen || disposition == kDispOverwrite) {
                errorBody(out, st::kObjectNameNotFound);
                return;
            }
            if (path.empty()) {
                errorBody(out, st::kObjectNameInvalid);
                return;
            }
            isDir = (options & kOptDirectory) != 0;
            if (!createNew(isDir)) return;
            action = kActionCreated;
            vfs.getattr(path, base);
        }
    } else {
        // Named stream.
        if (!exists) {
            if (disposition == kDispOpen || disposition == kDispOverwrite) {
                errorBody(out, st::kObjectNameNotFound);
                return;
            }
            if (!createNew(false)) return;
            file.reset();
            vfs.getattr(path, base);
        }
        if (!base.directory && (base.attributes & vfsattr::kReadOnly) && (access & (kFileWriteData | kFileAppendData))) {
            errorBody(out, st::kAccessDenied);
            return;
        }
        std::shared_ptr<VfsFile> sf;
        int oe = vfs.open(path, stream, writeAccess, sf);
        if (oe == ENOENT) {
            if (disposition == kDispOpen || disposition == kDispOverwrite) {
                errorBody(out, st::kObjectNameNotFound);
                return;
            }
            if (ro) {
                errorBody(out, st::kMediaWriteProtected);
                return;
            }
            VfsCreateArgs args;
            oe = vfs.create(path, stream, args, sf);
            if (!oe) {
                action = kActionCreated;
                srv.notifyChange(&share, path, kActionAddedStream, kNotifyStreamName);
            }
        } else if (!oe) {
            if (disposition == kDispCreate) {
                errorBody(out, st::kObjectNameCollision);
                return;
            }
            if (disposition == kDispOverwrite || disposition == kDispOverwriteIf || disposition == kDispSupersede) {
                if (ro) {
                    errorBody(out, st::kMediaWriteProtected);
                    return;
                }
                sf->setSize(0);
                action = disposition == kDispSupersede ? kActionSuperseded : kActionOverwritten;
            }
        }
        if (oe) {
            errorBody(out, ntStatusFromErrno(oe));
            return;
        }
        file = sf;
        isDir = false;
    }

    // Share modes and delete-pending.
    auto o = std::make_shared<Open>();
    o->id = srv.nextOpenId.fetch_add(1);
    o->session = &s;
    o->treeId = t.id;
    o->share = t.share;
    o->directory = isDir;
    o->fileId = base.fileId;
    o->access = access;
    o->shareAccess = shareAccess;
    o->options = options;
    crypto::randomBytes(o->resumeKey, 24);
    {
        std::lock_guard<std::mutex> l(srv.state);
        std::string key = stateKey(&share, base.fileId, stream);
        auto& fs = srv.files[key];
        if (!fs) {
            fs = std::make_shared<FileState>();
            fs->key = key;
            fs->path = path;
            fs->stream = stream;
            fs->directory = isDir;
        }
        if (fs->deletePending) {
            if (fs->opens.empty()) srv.files.erase(key);
            errorBody(out, st::kDeletePending);
            return;
        }
        for (Open* other : fs->opens)
            if (shareConflict(*other, access, shareAccess)) {
                if (fs->opens.empty()) srv.files.erase(key);
                errorBody(out, st::kSharingViolation);
                return;
            }
        o->state = fs;
        fs->opens.push_back(o.get());
        if (options & kOptDeleteOnClose) fs->deletePending = true;
        s.opens[o->id] = o;
    }

    // The VFS handle.
    if (!file) {
        int oe = vfs.open(path, "", writeAccess && !isDir, file);
        if (oe) {
            auto keep = o;
            {
                std::lock_guard<std::mutex> l(srv.state);
                s.opens.erase(o->id);
            }
            srv.closeOpen(keep);
            errorBody(out, ntStatusFromErrno(oe));
            return;
        }
    }
    o->file = file;
    if (stream.empty() && (action == kActionOverwritten || action == kActionSuperseded)) {
        file->setSize(0);
        std::vector<VfsStreamInfo> streams;
        if (!vfs.listStreams(path, streams))
            for (auto& si : streams) vfs.removeStream(path, si.name);
        VfsSetAttr sa;
        sa.attributes = (fileAttrs & vfsattr::kSettable) | vfsattr::kArchive;
        file->setattr(sa);
        o->wrote = true;
    }

    // Context-driven settings.
    if (const Ctx* ea = findCtx("ExtA")) {
        size_t off = 0;
        while (off + 8 <= ea->len) {
            const uint8_t* p = ea->data + off;
            uint32_t next = rd32(p);
            uint8_t nl = p[5];
            uint16_t vl = rd16(p + 6);
            if (off + 8 + nl + 1 + vl > ea->len) break;
            std::string en(reinterpret_cast<const char*>(p + 8), nl);
            std::vector<uint8_t> val(p + 9 + nl, p + 9 + nl + vl);
            if (vl) vfs.setXattr(path, en, val);
            if (!next) break;
            off += next;
        }
    }
    if (haveSec && !created) {
        // An existing file keeps its descriptor (SecD applies to new files).
    }
    if (const Ctx* al = findCtx("AlSi"); al && al->len >= 8 && created) file->setAllocation(rd64(al->data));

    VfsAttr a;
    file->getattr(a);
    if (isDir) a.directory = true;
    Bytes rctx;
    size_t lastNext = SIZE_MAX;
    if (findCtx("MxAc")) {
        Bytes d;
        Writer w(d);
        w.u32(0);
        uint32_t ma = maximal;
        if (!isDir && (a.attributes & vfsattr::kReadOnly)) ma &= ~(kFileWriteData | kFileAppendData);
        w.u32(ma);
        putContext(rctx, "MxAc", d, lastNext);
    }
    if (findCtx("QFid")) {
        Bytes d(32, 0);
        wr64(d.data(), a.fileId);
        VfsVolumeInfo vi;
        vfs.volumeInfo(vi);
        wr64(d.data() + 8, vi.serial);
        putContext(rctx, "QFid", d, lastNext);
    }
    if (const Ctx* ap = findCtx("AAPL"); ap && ap->len >= 16 && rd32(ap->data) == 1) {
        // Apple extension: server query. Reply with the capabilities this
        // server has: copyfile through server-side copy, full sync.
        uint64_t req = rd64(ap->data + 8);
        Bytes d;
        Writer w(d);
        w.u32(1);
        w.u32(0);
        uint64_t reply = req & 0x7;
        w.u64(reply);
        if (reply & 1) w.u64(0x2);   // server caps: supports OS X copyfile
        if (reply & 2) w.u64(0x4);   // volume caps: supports full sync
        if (reply & 4) {
            Bytes model = toUtf16("RackMac");
            w.u32(0);
            w.u32(uint32_t(model.size()));
            w.bytes(model);
        }
        putContext(rctx, "AAPL", d, lastNext);
    }
    chain.fileIdPersistent = chain.fileIdVolatile = o->id;
    srv.log(0, c.peer + ": open '" + path + (stream.empty() ? "" : ":" + stream) + "' id " + std::to_string(o->id) +
                   " access 0x" + [&] { char b2[16]; std::snprintf(b2, sizeof(b2), "%x", access); return std::string(b2); }());
    createResponse(out, uint8_t(action), a, fileAttributes(a), *o, rctx);
}

// ---------------------------------------------------------------------------
// CLOSE / FLUSH

void handleClose(Server& srv, Connection& c, Session& s, const Request& r, Reply& out, Chain& chain) {
    (void)c;
    if (r.bodyLen() < 24) {
        errorBody(out, st::kInvalidParameter);
        return;
    }
    uint16_t flags = rd16(r.body() + 2);
    uint32_t status;
    auto o = findOpen(srv, s, r.body() + 8, chain, status);
    if (!o) {
        errorBody(out, status);
        return;
    }
    VfsAttr a;
    bool post = (flags & kClosePostQueryAttrib) && openAttr(*o, a) == 0;
    {
        std::lock_guard<std::mutex> l(srv.state);
        s.opens.erase(o->id);
    }
    srv.closeOpen(o);
    Writer w(out.body);
    w.u16(60);
    w.u16(post ? kClosePostQueryAttrib : 0);
    w.u32(0);
    if (post) {
        w.u64(a.creationTime);
        w.u64(a.lastAccessTime);
        w.u64(a.lastWriteTime);
        w.u64(a.changeTime);
        w.u64(a.directory ? 0 : a.allocationSize);
        w.u64(a.directory ? 0 : a.size);
        w.u32(fileAttributes(a));
    } else {
        w.zeros(52);
    }
}

void handleFlush(Server& srv, Connection& c, Session& s, const Request& r, Reply& out, Chain& chain) {
    (void)c;
    if (r.bodyLen() < 24) {
        errorBody(out, st::kInvalidParameter);
        return;
    }
    uint32_t status;
    auto o = findOpen(srv, s, r.body() + 8, chain, status);
    if (!o) {
        errorBody(out, status);
        return;
    }
    if (o->file && !o->directory) {
        if (!(o->access & (kFileWriteData | kFileAppendData))) {
            errorBody(out, st::kAccessDenied);
            return;
        }
        if (int e = o->file->flush()) {
            errorBody(out, ntStatusFromErrno(e));
            return;
        }
    }
    out.body = {4, 0, 0, 0};
}

// ---------------------------------------------------------------------------
// byte-range locks

namespace {

bool overlaps(uint64_t a, uint64_t al, uint64_t b, uint64_t bl) {
    if (al == 0 || bl == 0) return false;
    uint64_t ae = a + al < a ? UINT64_MAX : a + al;
    uint64_t be = b + bl < b ? UINT64_MAX : b + bl;
    return a < be && b < ae;
}

// Caller holds srv.state.
bool lockConflicts(const FileState& fs, Open* owner, uint64_t off, uint64_t len, bool exclusive) {
    for (const ByteLock& l : fs.locks) {
        if (!overlaps(l.offset, l.length, off, len)) continue;
        if (exclusive || l.exclusive) {
            if (l.owner == owner && !exclusive) continue;  // shared over own exclusive
            return true;
        }
    }
    return false;
}

// Does I/O by `o` on [off, off+len) conflict with locks? Caller holds srv.state.
bool ioConflicts(const FileState& fs, Open* o, uint64_t off, uint64_t len, bool write) {
    for (const ByteLock& l : fs.locks) {
        if (!overlaps(l.offset, l.length, off, len)) continue;
        if (write) {
            if (l.owner != o || !l.exclusive) return true;
        } else if (l.exclusive && l.owner != o) {
            return true;
        }
    }
    return false;
}

} // namespace

void retryLockWaiters(Server& srv, const std::vector<std::shared_ptr<AsyncReq>>& waiters) {
    std::vector<std::shared_ptr<AsyncReq>> granted;
    {
        std::lock_guard<std::mutex> l(srv.state);
        for (auto& w : waiters) {
            if (w->done || !w->open || w->open->closed || !w->open->state) continue;
            FileState& fs = *w->open->state;
            auto it = std::find(fs.lockWaiters.begin(), fs.lockWaiters.end(), w);
            if (it == fs.lockWaiters.end()) continue;
            if (lockConflicts(fs, w->open, w->lockOffset, w->lockLength, w->lockExclusive)) continue;
            fs.locks.push_back({w->lockOffset, w->lockLength, w->lockExclusive, w->open});
            fs.lockWaiters.erase(it);
            granted.push_back(w);
        }
    }
    for (auto& w : granted) srv.completeAsync(w, st::kSuccess, Bytes{4, 0, 0, 0});
}

void handleLock(Server& srv, Connection& c, Session& s, const Request& r, Reply& out, Chain& chain,
                const std::shared_ptr<AsyncReq>& tmpl) {
    const uint8_t* b = r.body();
    if (r.bodyLen() < 48) {
        errorBody(out, st::kInvalidParameter);
        return;
    }
    uint16_t count = rd16(b + 2);
    if (count == 0 || 24 + size_t(count) * 24 > r.bodyLen()) {
        errorBody(out, st::kInvalidParameter);
        return;
    }
    uint32_t status;
    auto o = findOpen(srv, s, b + 8, chain, status);
    if (!o) {
        errorBody(out, status);
        return;
    }
    if (!o->state || o->directory || o->pipe) {
        errorBody(out, st::kInvalidParameter);
        return;
    }
    struct El {
        uint64_t off, len;
        uint32_t flags;
    };
    std::vector<El> els;
    for (uint16_t i = 0; i < count; ++i) {
        const uint8_t* p = b + 24 + 24 * i;
        els.push_back({rd64(p), rd64(p + 8), rd32(p + 16)});
    }
    bool unlock = els[0].flags & kLockUnlock;
    std::vector<std::shared_ptr<AsyncReq>> retry;
    {
        std::lock_guard<std::mutex> l(srv.state);
        FileState& fs = *o->state;
        if (unlock) {
            for (const El& e : els) {
                if (!(e.flags & kLockUnlock) || (e.flags & (kLockShared | kLockExclusive))) {
                    errorBody(out, st::kInvalidParameter);
                    return;
                }
                auto it = std::find_if(fs.locks.begin(), fs.locks.end(), [&](const ByteLock& bl) {
                    return bl.owner == o.get() && bl.offset == e.off && bl.length == e.len;
                });
                if (it == fs.locks.end()) {
                    errorBody(out, st::kRangeNotLocked);
                    return;
                }
                fs.locks.erase(it);
            }
            for (auto& w : fs.lockWaiters) retry.push_back(w);
        } else {
            for (const El& e : els) {
                uint32_t kind = e.flags & (kLockShared | kLockExclusive);
                if ((e.flags & kLockUnlock) || (kind != kLockShared && kind != kLockExclusive) ||
                    (e.len && e.off + e.len - 1 < e.off)) {
                    errorBody(out, (e.len && e.off + e.len - 1 < e.off) ? st::kInvalidLockRange : st::kInvalidParameter);
                    return;
                }
            }
            size_t acquired = 0;
            for (const El& e : els) {
                bool excl = e.flags & kLockExclusive;
                if (lockConflicts(fs, o.get(), e.off, e.len, excl)) {
                    bool canWait = !(e.flags & kLockFailImmediately) && count == 1;
                    if (canWait) {
                        auto req = std::make_shared<AsyncReq>(*tmpl);
                        req->asyncId = srv.nextAsyncId.fetch_add(1);
                        req->open = o.get();
                        req->lockOffset = e.off;
                        req->lockLength = e.len;
                        req->lockExclusive = excl;
                        fs.lockWaiters.push_back(req);
                        c.asyncs[req->asyncId] = req;
                        out.async = true;
                        out.asyncId = req->asyncId;
                        errorBody(out, st::kPending);
                        return;
                    }
                    // Roll back what this request took.
                    for (size_t k = 0; k < acquired; ++k) fs.locks.pop_back();
                    errorBody(out, st::kLockNotGranted);
                    return;
                }
                fs.locks.push_back({e.off, e.len, excl, o.get()});
                ++acquired;
            }
        }
    }
    if (!retry.empty()) retryLockWaiters(srv, retry);
    out.body = {4, 0, 0, 0};
}

// ---------------------------------------------------------------------------
// READ / WRITE

void handleRead(Server& srv, Connection& c, Session& s, const Request& r, Reply& out, Chain& chain) {
    const uint8_t* b = r.body();
    if (r.bodyLen() < 48) {
        errorBody(out, st::kInvalidParameter);
        return;
    }
    uint32_t length = rd32(b + 4);
    uint64_t offset = rd64(b + 8);
    uint32_t minCount = rd32(b + 32);
    uint32_t status;
    auto o = findOpen(srv, s, b + 16, chain, status);
    if (!o) {
        errorBody(out, status);
        return;
    }
    if (length > c.maxRead) {
        errorBody(out, st::kInvalidParameter);
        return;
    }
    out.body.resize(16);
    Writer w(out.body);
    if (o->pipe) {
        size_t avail = o->pipe->available();
        if (avail == 0) {
            errorBody(out, st::kPipeEmpty);
            return;
        }
        size_t n = std::min<size_t>(length, avail);
        out.body.resize(16 + n);
        o->pipe->read(out.body.data() + 16, n);
        wr16(out.body.data(), 17);
        out.body[2] = 0x50;
        wr32(out.body.data() + 4, uint32_t(n));
        wr32(out.body.data() + 8, uint32_t(o->pipe->available()));
        if (o->pipe->available()) out.status = st::kBufferOverflow;
        return;
    }
    if (o->directory) {
        errorBody(out, st::kInvalidDeviceRequest);
        return;
    }
    if (!(o->access & (kFileReadData | kFileExecute))) {
        errorBody(out, st::kAccessDenied);
        return;
    }
    {
        std::lock_guard<std::mutex> l(srv.state);
        if (ioConflicts(*o->state, o.get(), offset, length, false)) {
            errorBody(out, st::kFileLockConflict);
            return;
        }
    }
    out.body.resize(16 + size_t(length));
    size_t got = 0;
    if (int e = o->file->read(offset, out.body.data() + 16, length, got)) {
        errorBody(out, ntStatusFromErrno(e));
        return;
    }
    if (got == 0 && length > 0) {
        errorBody(out, st::kEndOfFile);
        return;
    }
    if (got < minCount) {
        errorBody(out, st::kEndOfFile);
        return;
    }
    out.body.resize(16 + got);
    wr16(out.body.data(), 17);
    out.body[2] = 0x50;
    out.body[3] = 0;
    wr32(out.body.data() + 4, uint32_t(got));
    wr32(out.body.data() + 8, 0);
    wr32(out.body.data() + 12, 0);
    if (got == 0) out.body.push_back(0);
    o->position = offset + got;
    o->share->bytesRead += got;
    o->share->readOps++;
    srv.bytesRead += got;
    srv.readOps++;
}

void handleWrite(Server& srv, Connection& c, Session& s, const Request& r, Reply& out, Chain& chain) {
    const uint8_t* b = r.body();
    if (r.bodyLen() < 48) {
        errorBody(out, st::kInvalidParameter);
        return;
    }
    uint16_t dataOff = rd16(b + 2);
    uint32_t length = rd32(b + 4);
    uint64_t offset = rd64(b + 8);
    uint32_t flags = rd32(b + 44);
    if (length && (dataOff < kHeaderSize || size_t(dataOff) + length > r.len)) {
        errorBody(out, st::kInvalidParameter);
        return;
    }
    if (length > c.maxWrite) {
        errorBody(out, st::kInvalidParameter);
        return;
    }
    uint32_t status;
    auto o = findOpen(srv, s, b + 16, chain, status);
    if (!o) {
        errorBody(out, status);
        return;
    }
    auto ok = [&](uint32_t n) {
        out.body.clear();
        Writer w(out.body);
        w.u16(17);
        w.u16(0);
        w.u32(n);
        w.u32(0);
        w.u16(0);
        w.u16(0);
        w.u8(0);
    };
    if (o->pipe) {
        o->pipe->write(r.msg + dataOff, length);
        ok(length);
        return;
    }
    if (o->directory) {
        errorBody(out, st::kInvalidDeviceRequest);
        return;
    }
    if (!(o->access & (kFileWriteData | kFileAppendData))) {
        errorBody(out, st::kAccessDenied);
        return;
    }
    if (o->share->spec.readOnly) {
        errorBody(out, st::kMediaWriteProtected);
        return;
    }
    if (offset == UINT64_MAX || ((o->access & kFileAppendData) && !(o->access & kFileWriteData))) {
        VfsAttr a;
        o->file->getattr(a);
        offset = a.size;
    }
    {
        std::lock_guard<std::mutex> l(srv.state);
        if (ioConflicts(*o->state, o.get(), offset, length, true)) {
            errorBody(out, st::kFileLockConflict);
            return;
        }
    }
    size_t written = 0;
    if (length) {
        if (int e = o->file->write(offset, r.msg + dataOff, length, written)) {
            errorBody(out, ntStatusFromErrno(e));
            return;
        }
    }
    if ((flags & kWriteThrough) || (o->options & kOptWriteThrough)) o->file->flush();
    o->wrote = true;
    o->position = offset + written;
    o->share->bytesWritten += written;
    o->share->writeOps++;
    srv.bytesWritten += written;
    srv.writeOps++;
    ok(uint32_t(written));
}

// ---------------------------------------------------------------------------
// IOCTL

void handleIoctl(Server& srv, Connection& c, Session& s, const Request& r, Reply& out, Chain& chain) {
    const uint8_t* b = r.body();
    if (r.bodyLen() < 56) {
        errorBody(out, st::kInvalidParameter);
        return;
    }
    uint32_t code = rd32(b + 4);
    uint32_t inOff = rd32(b + 24), inLen = rd32(b + 28);
    uint32_t maxOut = rd32(b + 44);
    uint32_t flags = rd32(b + 48);
    if (inLen && (inOff < kHeaderSize || size_t(inOff) + inLen > r.len)) {
        errorBody(out, st::kInvalidParameter);
        return;
    }
    const uint8_t* in = r.msg + inOff;
    Bytes data;
    uint32_t okStatus = st::kSuccess;
    bool needFile = code != kFsctlValidateNegotiateInfo && code != kFsctlQueryNetworkInterfaceInfo &&
                    code != kFsctlDfsGetReferrals && code != kFsctlDfsGetReferralsEx && code != kFsctlPipeWait;
    std::shared_ptr<Open> o;
    if (needFile) {
        uint32_t status;
        o = findOpen(srv, s, b + 8, chain, status);
        if (!o) {
            errorBody(out, status);
            return;
        }
    }
    if (!(flags & kIoctlIsFsctl)) {
        errorBody(out, st::kNotSupported);
        return;
    }
    switch (code) {
    case kFsctlValidateNegotiateInfo: {
        if (inLen < 24) {
            errorBody(out, st::kInvalidParameter);
            return;
        }
        uint32_t caps = rd32(in);
        uint16_t secMode = rd16(in + 20), dcount = rd16(in + 22);
        bool match = caps == c.clientCapabilities && std::memcmp(in + 4, c.clientGuid, 16) == 0 &&
                     secMode == c.clientSecurityMode && dcount == c.clientDialects.size() &&
                     24 + size_t(dcount) * 2 <= inLen;
        for (uint16_t i = 0; match && i < dcount; ++i)
            if (rd16(in + 24 + 2 * i) != c.clientDialects[i]) match = false;
        if (!match) {
            srv.log(3, c.peer + ": VALIDATE_NEGOTIATE_INFO mismatch; disconnecting");
            out.disconnect = true;
            errorBody(out, st::kAccessDenied);
            return;
        }
        Writer w(data);
        w.u32(c.serverCapabilities);
        w.bytes(srv.serverGuid, 16);
        w.u16(c.serverSecurityMode);
        w.u16(c.dialect);
        break;
    }
    case kFsctlQueryNetworkInterfaceInfo: {
        sockaddr_storage ss{};
        socklen_t sl = sizeof(ss);
        ::getsockname(c.fd, reinterpret_cast<sockaddr*>(&ss), &sl);
        Writer w(data);
        w.u32(0);       // next
        w.u32(1);       // interface index
        w.u32(0);       // capabilities
        w.u32(0);
        w.u64(1000000000ULL);  // 1 Gbit/s
        size_t at = data.size();
        data.resize(at + 128, 0);
        if (ss.ss_family == AF_INET) {
            auto* sin = reinterpret_cast<sockaddr_in*>(&ss);
            wr16(data.data() + at, 0x2);
            std::memcpy(data.data() + at + 4, &sin->sin_addr, 4);
        } else if (ss.ss_family == AF_INET6) {
            auto* sin6 = reinterpret_cast<sockaddr_in6*>(&ss);
            wr16(data.data() + at, 0x17);
            std::memcpy(data.data() + at + 8, &sin6->sin6_addr, 16);
        }
        break;
    }
    case kFsctlDfsGetReferrals:
    case kFsctlDfsGetReferralsEx:
        errorBody(out, st::kNotFound);
        return;
    case kFsctlPipeWait:
        break;
    case kFsctlPipeTransceive: {
        if (!o->pipe) {
            errorBody(out, st::kInvalidDeviceRequest);
            return;
        }
        o->pipe->write(in, inLen);
        size_t avail = o->pipe->available();
        size_t n = std::min<size_t>(avail, maxOut);
        data.resize(n);
        o->pipe->read(data.data(), n);
        if (o->pipe->available()) okStatus = st::kBufferOverflow;
        break;
    }
    case kFsctlPipePeek: {
        if (!o->pipe) {
            errorBody(out, st::kInvalidDeviceRequest);
            return;
        }
        Writer w(data);
        w.u32(3);  // connected
        w.u32(uint32_t(o->pipe->available()));
        w.u32(1);
        w.u32(uint32_t(o->pipe->available()));
        break;
    }
    case kFsctlSrvRequestResumeKey: {
        data.assign(o->resumeKey, o->resumeKey + 24);
        Writer w(data);
        w.u32(0);
        w.u32(0);
        break;
    }
    case kFsctlSrvCopychunk:
    case kFsctlSrvCopychunkWrite: {
        auto limits = [&](uint32_t status) {
            Bytes d;
            Writer w(d);
            w.u32(256);
            w.u32(1 << 20);
            w.u32(16 << 20);
            out.body.clear();
            Writer ow(out.body);
            ow.u16(49);
            ow.u16(0);
            ow.u32(code);
            ow.bytes(b + 8, 16);
            ow.u32(kHeaderSize + 48);
            ow.u32(0);
            ow.u32(kHeaderSize + 48);
            ow.u32(uint32_t(d.size()));
            ow.u32(0);
            ow.u32(0);
            ow.bytes(d);
            out.status = status;
        };
        if (inLen < 32) {
            errorBody(out, st::kInvalidParameter);
            return;
        }
        uint32_t n = rd32(in + 24);
        if (n > 256 || 32 + size_t(n) * 24 > inLen) {
            limits(st::kInvalidParameter);
            return;
        }
        uint64_t total = 0;
        for (uint32_t i = 0; i < n; ++i) {
            uint32_t len = rd32(in + 32 + 24 * i + 16);
            if (len == 0 || len > (1u << 20)) {
                limits(st::kInvalidParameter);
                return;
            }
            total += len;
        }
        if (total > (16u << 20)) {
            limits(st::kInvalidParameter);
            return;
        }
        std::shared_ptr<Open> src;
        {
            std::lock_guard<std::mutex> l(srv.state);
            std::lock_guard<std::mutex> l2(c.sessionMutex);
            for (auto& [sid, sess] : c.sessions)
                for (auto& [oid, so] : sess->opens)
                    if (std::memcmp(so->resumeKey, in, 24) == 0) src = so;
        }
        if (!src || !src->file || src->directory) {
            errorBody(out, st::kObjectNameNotFound);
            return;
        }
        if (!(src->access & kFileReadData) || !(o->access & kFileWriteData) ||
            (code == kFsctlSrvCopychunk && !(o->access & kFileReadData))) {
            errorBody(out, st::kAccessDenied);
            return;
        }
        if (o->share->spec.readOnly) {
            errorBody(out, st::kMediaWriteProtected);
            return;
        }
        uint32_t chunks = 0, totalWritten = 0;
        Bytes buf;
        for (uint32_t i = 0; i < n; ++i) {
            const uint8_t* ch = in + 32 + 24 * i;
            uint64_t so = rd64(ch), to = rd64(ch + 8);
            uint32_t len = rd32(ch + 16);
            buf.resize(len);
            size_t got = 0, wrote = 0;
            if (int e = src->file->read(so, buf.data(), len, got)) {
                errorBody(out, ntStatusFromErrno(e));
                return;
            }
            if (got < len) {
                errorBody(out, st::kInvalidViewSize);
                return;
            }
            if (int e = o->file->write(to, buf.data(), got, wrote)) {
                errorBody(out, ntStatusFromErrno(e));
                return;
            }
            ++chunks;
            totalWritten += uint32_t(wrote);
        }
        o->wrote = true;
        Writer w(data);
        w.u32(chunks);
        w.u32(0);
        w.u32(totalWritten);
        break;
    }
    case kFsctlGetReparsePoint:
        errorBody(out, st::kNotAReparsePoint);
        return;
    case kFsctlSetReparsePoint:
    case kFsctlDeleteReparsePoint:
        errorBody(out, st::kNotSupported);
        return;
    case kFsctlSetSparse: {
        if (!o->file) {
            errorBody(out, st::kInvalidParameter);
            return;
        }
        bool on = inLen == 0 || in[0] != 0;
        VfsAttr a;
        o->file->getattr(a);
        VfsSetAttr sa;
        sa.attributes = on ? (a.attributes | vfsattr::kSparse) : (a.attributes & ~vfsattr::kSparse);
        *sa.attributes &= vfsattr::kSettable | vfsattr::kSparse;
        o->file->setattr(sa);
        break;
    }
    case kFsctlSetZeroData: {
        if (inLen < 16 || !o->file) {
            errorBody(out, st::kInvalidParameter);
            return;
        }
        uint64_t from = rd64(in), to = rd64(in + 8);
        if (to < from) {
            errorBody(out, st::kInvalidParameter);
            return;
        }
        if (!(o->access & kFileWriteData)) {
            errorBody(out, st::kAccessDenied);
            return;
        }
        if (int e = o->file->zeroRange(from, to - from)) {
            errorBody(out, ntStatusFromErrno(e));
            return;
        }
        o->wrote = true;
        break;
    }
    case kFsctlQueryAllocatedRanges: {
        if (inLen < 16 || !o->file) {
            errorBody(out, st::kInvalidParameter);
            return;
        }
        std::vector<std::pair<uint64_t, uint64_t>> ranges;
        if (int e = o->file->allocatedRanges(rd64(in), rd64(in + 8), ranges)) {
            errorBody(out, ntStatusFromErrno(e));
            return;
        }
        Writer w(data);
        for (auto& [off, len] : ranges) {
            if (data.size() + 16 > maxOut) {
                okStatus = st::kBufferOverflow;
                break;
            }
            w.u64(off);
            w.u64(len);
        }
        break;
    }
    case kFsctlCreateOrGetObjectId:
    case kFsctlGetObjectId: {
        VfsAttr a;
        openAttr(*o, a);
        data.assign(64, 0);
        wr64(data.data(), a.fileId);
        std::memcpy(data.data() + 16, srv.serverGuid, 16);  // birth volume id
        wr64(data.data() + 32, a.fileId);                   // birth object id
        break;
    }
    case kFsctlSrvEnumerateSnapshots: {
        Writer w(data);
        w.u32(0);   // number of snapshots
        w.u32(0);   // returned
        w.u32(2);   // array size (empty multi-sz)
        w.u16(0);
        break;
    }
    case kFsctlDuplicateExtentsToFile: {
        if (inLen < 40) {
            errorBody(out, st::kInvalidParameter);
            return;
        }
        std::shared_ptr<Open> src;
        {
            std::lock_guard<std::mutex> l(srv.state);
            auto it = s.opens.find(rd64(in + 8));
            if (it != s.opens.end()) src = it->second;
        }
        if (!src || !src->file || !o->file) {
            errorBody(out, st::kInvalidHandle);
            return;
        }
        int e = o->file->cloneRange(*src->file, rd64(in + 16), rd64(in + 24), rd64(in + 32));
        if (e) {
            errorBody(out, st::kNotSupported);
            return;
        }
        o->wrote = true;
        break;
    }
    case kFsctlGetCompression: {
        Writer w(data);
        w.u16(0);
        break;
    }
    case kFsctlSetCompression:
        if (inLen >= 2 && rd16(in) != 0) {
            errorBody(out, st::kNotSupported);
            return;
        }
        break;
    case kFsctlIsVolumeDirty: {
        Writer w(data);
        w.u32(0);
        break;
    }
    default:
        errorBody(out, st::kNotSupported);
        return;
    }
    if (data.size() > maxOut) {
        if (code == kFsctlPipeTransceive) {
            data.resize(maxOut);
            okStatus = st::kBufferOverflow;
        } else {
            errorBody(out, st::kBufferTooSmall);
            return;
        }
    }
    out.status = okStatus;
    Writer w(out.body);
    w.u16(49);
    w.u16(0);
    w.u32(code);
    w.bytes(b + 8, 16);
    w.u32(kHeaderSize + 48);  // input offset
    w.u32(0);                 // input count
    w.u32(kHeaderSize + 48);  // output offset
    w.u32(uint32_t(data.size()));
    w.u32(0);
    w.u32(0);
    if (data.empty()) w.u8(0);
    else w.bytes(data);
}

} // namespace userzfs::smb
