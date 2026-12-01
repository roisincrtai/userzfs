// info.cpp — QUERY_DIRECTORY, CHANGE_NOTIFY, QUERY_INFO and SET_INFO
// (file, filesystem and security information classes of MS-FSCC).

#include "fileops.h"

#include "security.h"

#include <algorithm>
#include <cerrno>
#include <cstring>

namespace userzfs::smb {

// ---------------------------------------------------------------------------
// wildcard matching (MS-FSA 2.1.4.4 semantics)

namespace {

std::vector<uint32_t> codepoints(const std::string& s, bool fold) {
    std::vector<uint32_t> out;
    for (size_t i = 0; i < s.size();) {
        unsigned char c = static_cast<unsigned char>(s[i]);
        uint32_t cp;
        int extra;
        if (c < 0x80) { cp = c; extra = 0; }
        else if ((c & 0xe0) == 0xc0) { cp = c & 0x1f; extra = 1; }
        else if ((c & 0xf0) == 0xe0) { cp = c & 0x0f; extra = 2; }
        else { cp = c & 0x07; extra = 3; }
        ++i;
        for (int k = 0; k < extra && i < s.size(); ++k, ++i) cp = (cp << 6) | (static_cast<unsigned char>(s[i]) & 0x3f);
        if (fold) {
            if (cp >= 'a' && cp <= 'z') cp -= 32;
            else if (cp >= 0xe0 && cp <= 0xfe && cp != 0xf7) cp -= 0x20;
            else if (cp >= 0x3b1 && cp <= 0x3c9 && cp != 0x3c2) cp -= 0x20;
            else if (cp >= 0x430 && cp <= 0x44f) cp -= 0x20;
            else if (cp >= 0x450 && cp <= 0x45f) cp -= 0x50;
        }
        out.push_back(cp);
    }
    return out;
}

bool matchAt(const std::vector<uint32_t>& e, size_t ei, const std::vector<uint32_t>& n, size_t ni) {
    while (ei < e.size()) {
        uint32_t c = e[ei];
        if (c == '*') {
            for (size_t k = ni; k <= n.size(); ++k)
                if (matchAt(e, ei + 1, n, k)) return true;
            return false;
        }
        if (c == '<') {  // DOS_STAR: any run not passing the last '.'
            size_t lastDot = SIZE_MAX;
            for (size_t k = ni; k < n.size(); ++k)
                if (n[k] == '.') lastDot = k;
            for (size_t k = ni; k <= n.size(); ++k) {
                if (lastDot != SIZE_MAX && k > lastDot) break;
                if (matchAt(e, ei + 1, n, k)) return true;
            }
            return false;
        }
        if (c == '>') {  // DOS_QM: one char, or nothing at a '.' / the end
            if (ni < n.size() && n[ni] != '.') {
                ++ei;
                ++ni;
                continue;
            }
            ++ei;
            continue;
        }
        if (c == '"') {  // DOS_DOT: '.' or nothing at the end
            if (ni < n.size() && n[ni] == '.') {
                ++ei;
                ++ni;
                continue;
            }
            if (ni == n.size()) {
                ++ei;
                continue;
            }
            return false;
        }
        if (ni >= n.size()) return false;
        if (c != '?' && c != n[ni]) return false;
        ++ei;
        ++ni;
    }
    return ni == n.size();
}

} // namespace

bool matchPattern(const std::string& pattern, const std::string& name, bool ignoreCase) {
    if (pattern.empty() || pattern == "*" || pattern == "*.*" || pattern == "<.*") return true;
    return matchAt(codepoints(pattern, ignoreCase), 0, codepoints(name, ignoreCase), 0);
}

// ---------------------------------------------------------------------------
// QUERY_DIRECTORY

namespace {

bool hasWildcards(const std::string& p) { return p.find_first_of("*?<>\"") != std::string::npos; }

// Appends one directory entry in information class `cls`; returns false if
// it does not fit in `max` bytes (`out` is left unchanged).
bool encodeEntry(Bytes& out, uint8_t cls, const std::string& name, const VfsAttr& a, size_t max, size_t& lastStart) {
    Bytes n16 = toUtf16(name);
    size_t fixed;
    switch (cls) {
    case kFileDirectoryInformation: fixed = 64; break;
    case kFileFullDirectoryInformation: fixed = 68; break;
    case kFileIdFullDirectoryInformation: fixed = 80; break;
    case kFileBothDirectoryInformation: fixed = 94; break;
    case kFileIdBothDirectoryInformation: fixed = 104; break;
    case kFileNamesInformation: fixed = 12; break;
    case kFileIdExtdDirectoryInformation: fixed = 88; break;
    default: return false;
    }
    size_t start = (out.size() + 7) & ~size_t(7);
    if (start + fixed + n16.size() > max) return false;
    out.resize(start, 0);
    if (lastStart != SIZE_MAX) wr32(out.data() + lastStart, uint32_t(start - lastStart));
    lastStart = start;
    Writer w(out);
    w.u32(0);  // NextEntryOffset
    w.u32(0);  // FileIndex
    if (cls == kFileNamesInformation) {
        w.u32(uint32_t(n16.size()));
        w.bytes(n16);
        return true;
    }
    w.u64(a.creationTime);
    w.u64(a.lastAccessTime);
    w.u64(a.lastWriteTime);
    w.u64(a.changeTime);
    w.u64(a.directory ? 0 : a.size);
    w.u64(a.directory ? 0 : a.allocationSize);
    w.u32(fileAttributes(a));
    w.u32(uint32_t(n16.size()));
    switch (cls) {
    case kFileDirectoryInformation: break;
    case kFileFullDirectoryInformation: w.u32(0); break;
    case kFileIdFullDirectoryInformation:
        w.u32(0);
        w.u32(0);
        w.u64(a.fileId);
        break;
    case kFileBothDirectoryInformation:
        w.u32(0);
        w.u8(0);
        w.u8(0);
        w.zeros(24);
        break;
    case kFileIdBothDirectoryInformation:
        w.u32(0);
        w.u8(0);
        w.u8(0);
        w.zeros(24);
        w.u16(0);
        w.u64(a.fileId);
        break;
    case kFileIdExtdDirectoryInformation:
        w.u32(0);  // EaSize
        w.u32(0);  // ReparsePointTag
        w.u64(a.fileId);
        w.u64(0);
        break;
    }
    w.bytes(n16);
    return true;
}

} // namespace

void handleQueryDirectory(Server& srv, Connection& c, Session& s, const Request& r, Reply& out, Chain& chain) {
    const uint8_t* b = r.body();
    if (r.bodyLen() < 32) {
        errorBody(out, st::kInvalidParameter);
        return;
    }
    uint8_t cls = b[2], flags = b[3];
    uint16_t nameOff = rd16(b + 24), nameLen = rd16(b + 26);
    uint32_t maxOut = rd32(b + 28);
    if (nameLen && (nameOff < kHeaderSize || size_t(nameOff) + nameLen > r.len)) {
        errorBody(out, st::kInvalidParameter);
        return;
    }
    uint32_t status;
    auto o = findOpen(srv, s, b + 8, chain, status);
    if (!o) {
        errorBody(out, status);
        return;
    }
    if (!o->directory || !o->file) {
        errorBody(out, st::kInvalidParameter);
        return;
    }
    if (maxOut > c.maxTransact) {
        errorBody(out, st::kInvalidParameter);
        return;
    }
    switch (cls) {
    case kFileDirectoryInformation: case kFileFullDirectoryInformation: case kFileIdFullDirectoryInformation:
    case kFileBothDirectoryInformation: case kFileIdBothDirectoryInformation: case kFileNamesInformation:
    case kFileIdExtdDirectoryInformation:
        break;
    default:
        errorBody(out, st::kInvalidInfoClass);
        return;
    }
    DirEnum& d = o->dir;
    std::string pattern = nameLen ? utf16ToUtf8(r.msg + nameOff, nameLen) : std::string("*");
    if (!d.started || (flags & (kRestartScans | kReopen))) {
        d = DirEnum();
        d.started = true;
        d.pattern = pattern.empty() ? "*" : pattern;
        d.exactName = !hasWildcards(d.pattern);
    }
    Vfs& vfs = *o->share->vfs;
    const std::string& dirPath = o->state->path;
    size_t lastStart = SIZE_MAX;
    Bytes buf;
    bool single = flags & kReturnSingleEntry;
    size_t count = 0;
    auto emit = [&](const std::string& name, const VfsAttr& a) -> bool {
        if (!encodeEntry(buf, cls, name, a, maxOut, lastStart)) return false;
        ++count;
        d.returnedAny = true;
        return true;
    };
    bool full = false;
    if (d.exactName) {
        if (d.phase == 0) {
            VfsAttr a;
            std::string p = dirPath.empty() ? d.pattern : dirPath + "/" + d.pattern;
            if (d.pattern == ".") p = dirPath;
            if (d.pattern == "..") p = parentPath(dirPath);
            if (vfs.getattr(p, a) == 0) {
                std::string shown = d.pattern;
                // Report the stored name (case as created).
                if (d.pattern != "." && d.pattern != "..") vfs.storedName(p, shown);
                if (!emit(shown, a)) full = true;
            }
            if (!full) d.phase = 3;
        }
    } else {
        while (!full && d.phase < 3 && !(single && count)) {
            if (d.phase == 0 || d.phase == 1) {
                const char* nm = d.phase == 0 ? "." : "..";
                if (matchPattern(d.pattern, nm)) {
                    VfsAttr a;
                    std::string p = d.phase == 0 ? dirPath : parentPath(dirPath);
                    if (vfs.getattr(p, a)) vfs.getattr(dirPath, a);
                    if (!emit(nm, a)) {
                        full = true;
                        break;
                    }
                }
                ++d.phase;
                continue;
            }
            if (d.pending.empty()) {
                if (d.vfsEof) {
                    d.phase = 3;
                    break;
                }
                std::vector<VfsDirEntry> es;
                bool eof = false;
                if (int e = o->file->readdir(d.cookie, 256, es, eof)) {
                    errorBody(out, ntStatusFromErrno(e));
                    return;
                }
                d.vfsEof = eof || es.empty();
                if (!es.empty()) d.cookie = es.back().cookie;
                for (auto& e : es)
                    if (matchPattern(d.pattern, e.name)) d.pending.push_back(std::move(e));
                continue;
            }
            VfsDirEntry& e = d.pending.front();
            if (!emit(e.name, e.attr)) {
                full = true;
                break;
            }
            d.pending.pop_front();
        }
    }
    if (count == 0) {
        if (full) errorBody(out, st::kInfoLengthMismatch);
        else errorBody(out, d.returnedAny ? st::kNoMoreFiles : st::kNoSuchFile);
        return;
    }
    Writer w(out.body);
    w.u16(9);
    w.u16(kHeaderSize + 8);
    w.u32(uint32_t(buf.size()));
    w.bytes(buf);
}

// ---------------------------------------------------------------------------
// CHANGE_NOTIFY

void handleChangeNotify(Server& srv, Connection& c, Session& s, const Request& r, Reply& out, Chain& chain,
                        const std::shared_ptr<AsyncReq>& tmpl) {
    const uint8_t* b = r.body();
    if (r.bodyLen() < 32) {
        errorBody(out, st::kInvalidParameter);
        return;
    }
    uint16_t flags = rd16(b + 2);
    uint32_t outLen = rd32(b + 4);
    uint32_t filter = rd32(b + 24);
    uint32_t status;
    auto o = findOpen(srv, s, b + 8, chain, status);
    if (!o) {
        srv.log(0, c.peer + ": change notify on unknown id " + std::to_string(rd64(b + 8)) + "/" + std::to_string(rd64(b + 16)));
        errorBody(out, status);
        return;
    }
    if (!o->directory) {
        errorBody(out, st::kInvalidParameter);
        return;
    }
    std::lock_guard<std::mutex> l(srv.state);
    if (o->pendingNotify) {
        errorBody(out, st::kInsufficientResources);
        return;
    }
    if (!o->watching) {
        o->watching = true;
        srv.watchers[o->share.get()].push_back(o.get());
    }
    o->notifyFilter = filter;
    o->notifyTree = flags & kWatchTree;
    o->notifyBufferLength = std::min(outLen, c.maxTransact);
    if (o->overflow || !o->events.empty()) {
        Bytes buf;
        Writer bw(buf);
        size_t prev = SIZE_MAX;
        for (const NotifyEvent& ev : o->events) {
            bw.align(4);
            if (prev != SIZE_MAX) bw.put32(prev, uint32_t(buf.size() - prev));
            prev = buf.size();
            Bytes n16 = toUtf16(ev.name);
            bw.u32(0);
            bw.u32(ev.action);
            bw.u32(uint32_t(n16.size()));
            bw.bytes(n16);
        }
        bool overflow = o->overflow || buf.size() > o->notifyBufferLength;
        o->events.clear();
        o->overflow = false;
        if (overflow) {
            errorBody(out, st::kNotifyEnumDir);
            return;
        }
        Writer w(out.body);
        w.u16(9);
        w.u16(kHeaderSize + 8);
        w.u32(uint32_t(buf.size()));
        w.bytes(buf);
        return;
    }
    auto req = std::make_shared<AsyncReq>(*tmpl);
    req->asyncId = srv.nextAsyncId.fetch_add(1);
    req->open = o.get();
    o->pendingNotify = req;
    c.asyncs[req->asyncId] = req;
    out.async = true;
    out.asyncId = req->asyncId;
    errorBody(out, st::kPending);
}

// ---------------------------------------------------------------------------
// QUERY_INFO

namespace {

void basicInfo(Writer& w, const VfsAttr& a) {
    w.u64(a.creationTime);
    w.u64(a.lastAccessTime);
    w.u64(a.lastWriteTime);
    w.u64(a.changeTime);
    w.u32(fileAttributes(a));
    w.u32(0);
}

void standardInfo(Writer& w, const VfsAttr& a, bool deletePending) {
    w.u64(a.directory ? 0 : a.allocationSize);
    w.u64(a.directory ? 0 : a.size);
    w.u32(a.nlink ? a.nlink : 1);
    w.u8(deletePending ? 1 : 0);
    w.u8(a.directory ? 1 : 0);
    w.u16(0);
}

bool is83(const std::string& n) {
    if (n.empty() || n.size() > 12) return false;
    size_t dot = n.find('.');
    std::string base = dot == std::string::npos ? n : n.substr(0, dot);
    std::string ext = dot == std::string::npos ? "" : n.substr(dot + 1);
    if (base.empty() || base.size() > 8 || ext.size() > 3 || ext.find('.') != std::string::npos) return false;
    for (char ch : n)
        if (static_cast<unsigned char>(ch) >= 0x80 || ch == ' ' || ch == '+' || ch == ',' || ch == ';' || ch == '=' ||
            ch == '[' || ch == ']')
            return false;
    return true;
}

Bytes encodeEas(Vfs& vfs, const std::string& path, const std::vector<std::string>* only, uint32_t& status) {
    std::vector<std::string> names;
    status = st::kSuccess;
    if (only) {
        names = *only;
    } else if (int e = vfs.listXattrs(path, names)) {
        status = ntStatusFromErrno(e);
        return {};
    }
    Bytes buf;
    size_t prev = SIZE_MAX;
    for (const std::string& n : names) {
        std::vector<uint8_t> v;
        int e = vfs.getXattr(path, n, v);
        if (e && !only) continue;
        while (buf.size() % 4) buf.push_back(0);
        if (prev != SIZE_MAX) wr32(buf.data() + prev, uint32_t(buf.size() - prev));
        prev = buf.size();
        Writer w(buf);
        w.u32(0);
        w.u8(0);
        w.u8(uint8_t(n.size()));
        w.u16(uint16_t(e ? 0 : v.size()));
        w.bytes(n.data(), n.size());
        w.u8(0);
        if (!e) w.bytes(v);
    }
    if (names.empty() && !only) status = st::kNoEasOnFile;
    return buf;
}

} // namespace

void handleQueryInfo(Server& srv, Connection& c, Session& s, const Request& r, Reply& out, Chain& chain) {
    const uint8_t* b = r.body();
    if (r.bodyLen() < 40) {
        errorBody(out, st::kInvalidParameter);
        return;
    }
    uint8_t type = b[2], cls = b[3];
    uint32_t maxOut = rd32(b + 4);
    uint16_t inOff = rd16(b + 8);
    uint32_t inLen = rd32(b + 12);
    uint32_t addl = rd32(b + 16);
    uint32_t qflags = rd32(b + 20);
    (void)qflags;
    if (inLen && (inOff < kHeaderSize || size_t(inOff) + inLen > r.len)) {
        errorBody(out, st::kInvalidParameter);
        return;
    }
    uint32_t status;
    auto o = findOpen(srv, s, b + 24, chain, status);
    if (!o) {
        errorBody(out, status);
        return;
    }
    if (maxOut > c.maxTransact) maxOut = c.maxTransact;
    Bytes data;
    Writer w(data);
    uint32_t okStatus = st::kSuccess;
    bool variable = false;  // truncation gives BUFFER_OVERFLOW instead of INFO_LENGTH_MISMATCH
    VfsAttr a;
    if (int e = openAttr(*o, a)) {
        errorBody(out, ntStatusFromErrno(e));
        return;
    }
    if (o->directory) a.directory = true;
    bool deletePending;
    std::string path;
    {
        std::lock_guard<std::mutex> l(srv.state);
        deletePending = o->state && o->state->deletePending;
        path = o->state ? o->state->path : std::string();
    }
    Vfs* vfs = o->share->vfs.get();

    if (type == kInfoFile) {
        switch (cls) {
        case kFileBasicInformation: basicInfo(w, a); break;
        case kFileStandardInformation: standardInfo(w, a, deletePending); break;
        case kFileInternalInformation: w.u64(a.fileId); break;
        case kFileEaInformation: w.u32(vfs ? eaSizeOf(*vfs, path) : 0); break;
        case kFileAccessInformation: w.u32(o->access); break;
        case kFilePositionInformation: w.u64(o->position); break;
        case kFileModeInformation: w.u32(o->mode); break;
        case kFileAlignmentInformation: w.u32(0); break;
        case kFileAllInformation: {
            basicInfo(w, a);
            standardInfo(w, a, deletePending);
            w.u64(a.fileId);
            w.u32(vfs ? eaSizeOf(*vfs, path) : 0);
            w.u32(o->access);
            w.u64(o->position);
            w.u32(o->mode);
            w.u32(0);
            Bytes n16 = toUtf16("\\" + vfsPathToClient(path));
            w.u32(uint32_t(n16.size()));
            w.bytes(n16);
            variable = true;
            break;
        }
        case kFileNameInformation:
        case kFileNormalizedNameInformation: {
            Bytes n16 = toUtf16(cls == kFileNameInformation ? "\\" + vfsPathToClient(path) : vfsPathToClient(path));
            w.u32(uint32_t(n16.size()));
            w.bytes(n16);
            variable = true;
            break;
        }
        case kFileAlternateNameInformation: {
            std::string bn = baseName(path);
            if (!is83(bn)) {
                errorBody(out, st::kObjectNameNotFound);
                return;
            }
            Bytes n16 = toUtf16(asciiUpper(bn));
            w.u32(uint32_t(n16.size()));
            w.bytes(n16);
            variable = true;
            break;
        }
        case kFileStreamInformation: {
            if (!vfs) {
                errorBody(out, st::kInvalidParameter);
                return;
            }
            std::vector<VfsStreamInfo> streams;
            VfsAttr baseAttr;
            vfs->getattr(path, baseAttr);
            if (!baseAttr.directory) streams.push_back({"", baseAttr.size, baseAttr.allocationSize});
            std::vector<VfsStreamInfo> named;
            if (int e = vfs->listStreams(path, named)) {
                errorBody(out, ntStatusFromErrno(e));
                return;
            }
            streams.insert(streams.end(), named.begin(), named.end());
            size_t prev = SIZE_MAX;
            for (const VfsStreamInfo& si : streams) {
                while (data.size() % 8) data.push_back(0);
                if (prev != SIZE_MAX) wr32(data.data() + prev, uint32_t(data.size() - prev));
                prev = data.size();
                Bytes n16 = toUtf16(":" + si.name + ":$DATA");
                w.u32(0);
                w.u32(uint32_t(n16.size()));
                w.u64(si.size);
                w.u64(si.allocationSize);
                w.bytes(n16);
            }
            variable = true;
            break;
        }
        case kFileCompressionInformation:
            w.u64(a.size);
            w.u16(0);
            w.u8(0);
            w.u8(0);
            w.u8(0);
            w.zeros(3);
            break;
        case kFileNetworkOpenInformation:
            w.u64(a.creationTime);
            w.u64(a.lastAccessTime);
            w.u64(a.lastWriteTime);
            w.u64(a.changeTime);
            w.u64(a.directory ? 0 : a.allocationSize);
            w.u64(a.directory ? 0 : a.size);
            w.u32(fileAttributes(a));
            w.u32(0);
            break;
        case kFileAttributeTagInformation:
            w.u32(fileAttributes(a));
            w.u32(0);
            break;
        case kFileIdInformation: {
            VfsVolumeInfo vi;
            if (vfs) vfs->volumeInfo(vi);
            w.u64(vi.serial);
            w.u64(a.fileId);
            w.u64(0);
            break;
        }
        case kFileFullEaInformation: {
            if (!vfs) {
                errorBody(out, st::kInvalidParameter);
                return;
            }
            std::vector<std::string> only;
            if (inLen) {
                size_t off = 0;
                while (off + 5 <= inLen) {
                    const uint8_t* p = r.msg + inOff + off;
                    uint32_t next = rd32(p);
                    uint8_t nl = p[4];
                    if (off + 5 + nl > inLen) break;
                    only.emplace_back(reinterpret_cast<const char*>(p + 5), nl);
                    if (!next) break;
                    off += next;
                }
            }
            uint32_t es;
            data = encodeEas(*vfs, path, inLen ? &only : nullptr, es);
            if (es != st::kSuccess) {
                errorBody(out, es);
                return;
            }
            if (data.size() > maxOut) {
                errorBody(out, st::kBufferTooSmall);
                return;
            }
            break;
        }
        case kFilePipeLocalInformation:
            if (!o->pipe) {
                errorBody(out, st::kInvalidParameter);
                return;
            }
            w.u32(1);
            w.u32(2);
            w.u32(0xffffffff);
            w.u32(1);
            w.u32(4096);
            w.u32(0);
            w.u32(4096);
            w.u32(4096);
            w.u32(3);
            w.u32(1);
            break;
        default:
            errorBody(out, st::kInvalidInfoClass);
            return;
        }
    } else if (type == kInfoFilesystem) {
        if (!vfs) {
            errorBody(out, st::kInvalidParameter);
            return;
        }
        VfsVolumeInfo vi;
        if (int e = vfs->volumeInfo(vi)) {
            errorBody(out, ntStatusFromErrno(e));
            return;
        }
        uint32_t bs = vi.blockSize ? vi.blockSize : 4096, ss = vi.sectorSize ? vi.sectorSize : 512;
        switch (cls) {
        case kFsVolumeInformation: {
            Bytes l16 = toUtf16(vi.label);
            w.u64(vi.creationTime);
            w.u32(vi.serial);
            w.u32(uint32_t(l16.size()));
            w.u8(0);
            w.u8(0);
            w.bytes(l16);
            variable = true;
            break;
        }
        case kFsSizeInformation:
            w.u64(vi.totalBytes / bs);
            w.u64(vi.availableBytes / bs);
            w.u32(bs / ss);
            w.u32(ss);
            break;
        case kFsFullSizeInformation:
            w.u64(vi.totalBytes / bs);
            w.u64(vi.availableBytes / bs);
            w.u64(vi.freeBytes / bs);
            w.u32(bs / ss);
            w.u32(ss);
            break;
        case kFsDeviceInformation:
            w.u32(7);     // FILE_DEVICE_DISK
            w.u32(0x20);  // FILE_DEVICE_IS_MOUNTED
            break;
        case kFsAttributeInformation: {
            uint32_t f = kFsUnicodeOnDisk | kFsSupportsObjectIds;
            if (vi.caseSensitive) f |= kFsCaseSensitiveSearch;
            if (vi.casePreserving) f |= kFsCasePreservedNames;
            if (vi.acls) f |= kFsPersistentAcls;
            if (vi.sparseFiles) f |= kFsSupportsSparseFiles;
            if (vi.namedStreams) f |= kFsNamedStreams;
            if (vi.hardLinks) f |= kFsSupportsHardLinks;
            if (vi.extendedAttributes) f |= kFsSupportsExtendedAttributes;
            if (vi.readOnly || o->share->spec.readOnly) f |= kFsReadOnlyVolume;
            Bytes n16 = toUtf16(vi.fsName);
            w.u32(f);
            w.u32(vi.maxNameLength);
            w.u32(uint32_t(n16.size()));
            w.bytes(n16);
            variable = true;
            break;
        }
        case kFsControlInformation:
            w.u64(0);
            w.u64(0);
            w.u64(0);
            w.u64(UINT64_MAX);
            w.u64(UINT64_MAX);
            w.u32(0);
            w.u32(0);
            break;
        case kFsObjectIdInformation:
            w.bytes(srv.serverGuid, 16);
            w.zeros(48);
            break;
        case kFsSectorSizeInformation:
            w.u32(ss);
            w.u32(bs);
            w.u32(bs);
            w.u32(bs);
            w.u32(0x3);  // aligned device, partition aligned
            w.u32(0);
            w.u32(0);
            break;
        default:
            errorBody(out, st::kInvalidInfoClass);
            return;
        }
    } else if (type == kInfoSecurity) {
        if (!vfs) {
            errorBody(out, st::kInvalidParameter);
            return;
        }
        VfsSecurity sec;
        if (int e = vfs->getSecurity(path, sec)) {
            errorBody(out, ntStatusFromErrno(e));
            return;
        }
        data = encodeSecurityDescriptor(sec, addl & 0xf);
        if (data.size() > maxOut) {
            Bytes need(4);
            wr32(need.data(), uint32_t(data.size()));
            errorBody(out, st::kBufferTooSmall, need);
            return;
        }
    } else if (type == kInfoQuota) {
        errorBody(out, st::kNotSupported);
        return;
    } else {
        errorBody(out, st::kInvalidParameter);
        return;
    }
    if (data.size() > maxOut) {
        if (!variable) {
            errorBody(out, st::kInfoLengthMismatch);
            return;
        }
        data.resize(maxOut);
        okStatus = st::kBufferOverflow;
    }
    out.status = okStatus;
    Writer ow(out.body);
    ow.u16(9);
    ow.u16(kHeaderSize + 8);
    ow.u32(uint32_t(data.size()));
    if (data.empty()) ow.u8(0);
    else ow.bytes(data);
}

// ---------------------------------------------------------------------------
// SET_INFO

namespace {

uint32_t doRename(Server& srv, Open& o, const uint8_t* p, size_t len, bool ex) {
    if (len < 20) return st::kInvalidParameter;
    bool replace = ex ? (rd32(p) & 0x1) : p[0] != 0;
    uint32_t nameLen = rd32(p + 16);
    if (20 + size_t(nameLen) > len) return st::kInvalidParameter;
    std::string name = utf16ToUtf8(p + 20, nameLen);
    if (!(o.access & kDelete)) return st::kAccessDenied;
    Vfs& vfs = *o.share->vfs;
    std::string from = o.state->path;
    if (!name.empty() && name[0] == ':') {
        // Stream rename.
        std::string to = name.substr(1);
        size_t c2 = to.find(':');
        if (c2 != std::string::npos) to = to.substr(0, c2);
        if (o.state->stream.empty()) return st::kInvalidParameter;
        int e = vfs.renameStream(from, o.state->stream, to, replace);
        if (e) return ntStatusFromErrno(e);
        std::lock_guard<std::mutex> l(srv.state);
        o.state->stream = to;
        return st::kSuccess;
    }
    std::string to, stream;
    bool isData;
    uint32_t status = 0;
    if (!clientPathToVfs(name, to, stream, isData, status)) return status;
    if (!stream.empty() || to.empty()) return st::kInvalidParameter;
    if (from.empty()) return st::kAccessDenied;
    VfsAttr ta;
    if (vfs.getattr(to, ta) == 0) {
        VfsAttr fa;
        vfs.getattr(from, fa);
        if (ta.fileId != fa.fileId) {
            if (!replace) return st::kObjectNameCollision;
            if (ta.directory) return st::kAccessDenied;
            std::lock_guard<std::mutex> l(srv.state);
            for (auto& [k, fs] : srv.files)
                if (fs->path == to && !fs->opens.empty() && fs->opens[0]->share == o.share) return st::kAccessDenied;
        }
    } else {
        VfsAttr pa;
        if (vfs.getattr(parentPath(to), pa) || !pa.directory) return st::kObjectPathNotFound;
    }
    int e = vfs.rename(from, to, replace);
    if (e) return e == EEXIST ? st::kObjectNameCollision : ntStatusFromErrno(e);
    renameFileStates(srv, o.share.get(), from, to);
    srv.notifyRename(o.share.get(), from, to, o.directory);
    return st::kSuccess;
}

} // namespace

void handleSetInfo(Server& srv, Connection& c, Session& s, const Request& r, Reply& out, Chain& chain) {
    (void)c;
    const uint8_t* b = r.body();
    if (r.bodyLen() < 32) {
        errorBody(out, st::kInvalidParameter);
        return;
    }
    uint8_t type = b[2], cls = b[3];
    uint32_t len = rd32(b + 4);
    uint16_t off = rd16(b + 8);
    uint32_t addl = rd32(b + 12);
    if (len && (off < kHeaderSize || size_t(off) + len > r.len)) {
        errorBody(out, st::kInvalidParameter);
        return;
    }
    const uint8_t* p = r.msg + off;
    uint32_t status;
    auto o = findOpen(srv, s, b + 16, chain, status);
    if (!o) {
        errorBody(out, status);
        return;
    }
    if (o->pipe) {
        out.body = {2, 0};
        return;
    }
    Vfs& vfs = *o->share->vfs;
    bool ro = o->share->spec.readOnly || vfs.readOnly();
    std::string path;
    {
        std::lock_guard<std::mutex> l(srv.state);
        path = o->state->path;
    }
    uint32_t result = st::kSuccess;
    auto need = [&](size_t n) {
        if (len < n) {
            result = st::kInfoLengthMismatch;
            return false;
        }
        return true;
    };
    if (ro && !(type == kInfoFile && (cls == kFilePositionInformation || cls == kFileModeInformation))) {
        errorBody(out, st::kMediaWriteProtected);
        return;
    }
    if (type == kInfoFile) {
        switch (cls) {
        case kFileBasicInformation: {
            if (!need(36)) break;
            if (!(o->access & kFileWriteAttributes)) {
                result = st::kAccessDenied;
                break;
            }
            VfsSetAttr sa;
            auto t = [&](size_t at) -> std::optional<uint64_t> {
                uint64_t v = rd64(p + at);
                if (v == 0 || v == UINT64_MAX || v == UINT64_MAX - 1) return std::nullopt;
                return v;
            };
            sa.creationTime = t(0);
            sa.lastAccessTime = t(8);
            sa.lastWriteTime = t(16);
            sa.changeTime = t(24);
            uint32_t attrs = rd32(p + 32);
            if (attrs) {
                if ((attrs & vfsattr::kDirectory) && !o->directory) {
                    result = st::kInvalidParameter;
                    break;
                }
                if (o->directory && (attrs & vfsattr::kTemporary)) {
                    result = st::kInvalidParameter;
                    break;
                }
                VfsAttr cur;
                o->file->getattr(cur);
                sa.attributes = (attrs & vfsattr::kSettable) | (cur.attributes & vfsattr::kSparse);
            }
            if (int e = o->file->setattr(sa)) result = ntStatusFromErrno(e);
            else srv.notifyChange(o->share.get(), path, kActionModified,
                                  (attrs ? kNotifyAttributes : 0) | kNotifyLastWrite | kNotifyCreation);
            break;
        }
        case kFileRenameInformation:
        case kFileRenameInformationEx:
            result = doRename(srv, *o, p, len, cls == kFileRenameInformationEx);
            break;
        case kFileLinkInformation: {
            if (!need(20)) break;
            bool replace = p[0] != 0;
            uint32_t nl = rd32(p + 16);
            if (20 + size_t(nl) > len) {
                result = st::kInvalidParameter;
                break;
            }
            std::string to, stream;
            bool isData;
            uint32_t st2 = 0;
            if (!clientPathToVfs(utf16ToUtf8(p + 20, nl), to, stream, isData, st2)) {
                result = st2;
                break;
            }
            if (o->directory) {
                result = st::kFileIsADirectory;
                break;
            }
            VfsAttr ta;
            if (vfs.getattr(to, ta) == 0) {
                if (!replace) {
                    result = st::kObjectNameCollision;
                    break;
                }
                vfs.unlink(to);
            }
            if (int e = vfs.link(path, to)) result = ntStatusFromErrno(e);
            else srv.notifyChange(o->share.get(), to, kActionAdded, kNotifyFileName);
            break;
        }
        case kFileDispositionInformation:
        case kFileDispositionInformationEx: {
            if (!need(1)) break;
            bool del = cls == kFileDispositionInformation ? p[0] != 0 : (len >= 4 && (rd32(p) & 0x1));
            bool ignoreRo = cls == kFileDispositionInformationEx && len >= 4 && (rd32(p) & 0x10);
            if (!(o->access & kDelete)) {
                result = st::kAccessDenied;
                break;
            }
            if (del) {
                if (path.empty() && o->state->stream.empty()) {
                    result = st::kCannotDelete;
                    break;
                }
                VfsAttr a;
                vfs.getattr(path, a);
                if (!ignoreRo && (a.attributes & vfsattr::kReadOnly) && o->state->stream.empty()) {
                    result = st::kCannotDelete;
                    break;
                }
                if (o->directory && !dirEmpty(vfs, path)) {
                    result = st::kDirectoryNotEmpty;
                    break;
                }
            }
            std::lock_guard<std::mutex> l(srv.state);
            o->state->deletePending = del;
            break;
        }
        case kFilePositionInformation:
            if (need(8)) o->position = rd64(p);
            break;
        case kFileModeInformation:
            if (need(4)) o->mode = rd32(p);
            break;
        case kFileFullEaInformation: {
            if (!(o->access & kFileWriteEa)) {
                result = st::kAccessDenied;
                break;
            }
            size_t at = 0;
            while (at + 8 <= len) {
                const uint8_t* q = p + at;
                uint32_t next = rd32(q);
                uint8_t nl = q[5];
                uint16_t vl = rd16(q + 6);
                if (at + 8 + nl + 1 + vl > len) {
                    result = st::kEaListInconsistent;
                    break;
                }
                std::string en(reinterpret_cast<const char*>(q + 8), nl);
                if (vl == 0) {
                    vfs.removeXattr(path, en);
                } else if (int e = vfs.setXattr(path, en, std::vector<uint8_t>(q + 9 + nl, q + 9 + nl + vl))) {
                    result = ntStatusFromErrno(e);
                    break;
                }
                if (!next) break;
                at += next;
            }
            if (result == st::kSuccess) srv.notifyChange(o->share.get(), path, kActionModified, kNotifyEa);
            break;
        }
        case kFileAllocationInformation: {
            if (!need(8)) break;
            if (o->directory) {
                result = st::kInvalidParameter;
                break;
            }
            if (!(o->access & kFileWriteData)) {
                result = st::kAccessDenied;
                break;
            }
            uint64_t alloc = rd64(p);
            VfsAttr a;
            o->file->getattr(a);
            int e = alloc < a.size ? o->file->setSize(alloc) : o->file->setAllocation(alloc);
            if (e) result = ntStatusFromErrno(e);
            break;
        }
        case kFileEndOfFileInformation: {
            if (!need(8)) break;
            if (o->directory) {
                result = st::kInvalidParameter;
                break;
            }
            if (!(o->access & kFileWriteData)) {
                result = st::kAccessDenied;
                break;
            }
            if (int e = o->file->setSize(rd64(p))) result = ntStatusFromErrno(e);
            else {
                o->wrote = true;
                srv.notifyChange(o->share.get(), path, kActionModified, kNotifySize);
            }
            break;
        }
        case kFileValidDataLengthInformation:
            break;
        case kFileShortNameInformation:
            result = st::kNotSupported;
            break;
        default:
            result = st::kInvalidInfoClass;
            break;
        }
    } else if (type == kInfoSecurity) {
        VfsSecurity sec;
        uint32_t present;
        if (!decodeSecurityDescriptor(p, len, sec, present)) {
            result = st::kInvalidSecurityDescr;
        } else {
            uint32_t which = addl & 0xf & present;
            if (((which & (kOwnerSecurity | kGroupSecurity)) && !(o->access & kWriteOwner)) ||
                ((which & kDaclSecurity) && !(o->access & kWriteDac))) {
                result = st::kAccessDenied;
            } else if (which & kSaclSecurity) {
                result = st::kPrivilegeNotHeld;
            } else if (int e = vfs.setSecurity(path, sec, which)) {
                result = ntStatusFromErrno(e);
            } else {
                srv.notifyChange(o->share.get(), path, kActionModified, kNotifySecurity);
            }
        }
    } else if (type == kInfoFilesystem) {
        result = st::kNotSupported;
    } else {
        result = st::kInvalidParameter;
    }
    if (result != st::kSuccess) {
        errorBody(out, result);
        return;
    }
    out.body = {2, 0};
}

} // namespace userzfs::smb
