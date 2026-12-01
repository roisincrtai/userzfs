// rpc.cpp — DCE/RPC over named pipes: bind/alter context, request/response
// with fragmentation, and the srvsvc/wkssvc operations used for browsing.

#include "rpc.h"

#include <algorithm>
#include <cstring>

namespace userzfs::smb {

namespace {

enum : uint8_t { kRequest = 0, kResponse = 2, kFault = 3, kBind = 11, kBindAck = 12, kBindNak = 13,
                 kAlterContext = 14, kAlterContextResp = 15 };
constexpr uint8_t kFirstFrag = 0x01, kLastFrag = 0x02, kObjectUuid = 0x80;
constexpr uint32_t kNcaOpRangeError = 0x1c010002, kNcaProtoError = 0x1c01000b;
constexpr uint32_t kErrorInvalidLevel = 124, kNerrNetNameNotFound = 2310;

struct Uuid {
    uint8_t b[16];
};

Uuid makeUuid(uint32_t a, uint16_t b, uint16_t c, const uint8_t d[8]) {
    Uuid u;
    wr32(u.b, a);
    wr16(u.b + 4, b);
    wr16(u.b + 6, c);
    std::memcpy(u.b + 8, d, 8);
    return u;
}

const uint8_t kSrvsvcTail[8] = {0x12, 0x78, 0x5a, 0x47, 0xbf, 0x6e, 0xe1, 0x88};
const uint8_t kWkssvcTail[8] = {0x98, 0x33, 0x46, 0xc3, 0xf8, 0x7e, 0x34, 0x5a};
const uint8_t kNdrTail[8] = {0x9f, 0xe8, 0x08, 0x00, 0x2b, 0x10, 0x48, 0x60};
const Uuid kSrvsvc = makeUuid(0x4b324fc8, 0x1670, 0x01d3, kSrvsvcTail);
const Uuid kWkssvc = makeUuid(0x6bffd098, 0xa112, 0x3610, kWkssvcTail);
const Uuid kNdr = makeUuid(0x8a885d04, 0x1ceb, 0x11c9, kNdrTail);
// Bind time feature negotiation: 6cb71c2c-9812-4540-xxxx (feature bits follow).
const uint8_t kBtfnPrefix[8] = {0x2c, 0x1c, 0xb7, 0x6c, 0x12, 0x98, 0x40, 0x45};

std::string bareName(const std::string& n) {
    std::string s = n;
    while (!s.empty() && (s[0] == '\\' || s[0] == '/')) s.erase(0, 1);
    std::string low = asciiLower(s);
    if (low.compare(0, 5, "pipe\\") == 0) s = s.substr(5);
    return asciiLower(s);
}

// NDR writer (little-endian, alignment relative to the stub start).
struct Ndr {
    Bytes& b;
    uint32_t ref = 0x00020000;
    explicit Ndr(Bytes& out) : b(out) {}
    void align(size_t n) {
        while (b.size() % n) b.push_back(0);
    }
    void u32(uint32_t v) {
        align(4);
        uint8_t t[4];
        wr32(t, v);
        b.insert(b.end(), t, t + 4);
    }
    uint32_t ptr() {
        ref += 4;
        u32(ref);
        return ref;
    }
    void string(const std::string& s) {  // conformant varying string, NUL-terminated
        Bytes u = toUtf16(s);
        u.push_back(0);
        u.push_back(0);
        uint32_t n = uint32_t(u.size() / 2);
        u32(n);
        u32(0);
        u32(n);
        b.insert(b.end(), u.begin(), u.end());
        align(4);
    }
};

// NDR reader.
struct NdrIn {
    const uint8_t* p;
    size_t n, off = 0;
    bool ok = true;
    NdrIn(const uint8_t* d, size_t len) : p(d), n(len) {}
    void align(size_t a) { off = (off + a - 1) / a * a; }
    uint32_t u32() {
        align(4);
        if (off + 4 > n) {
            ok = false;
            return 0;
        }
        uint32_t v = rd32(p + off);
        off += 4;
        return v;
    }
    std::string string() {
        uint32_t max = u32();
        (void)max;
        u32();
        uint32_t actual = u32();
        if (!ok || off + size_t(actual) * 2 > n) {
            ok = false;
            return {};
        }
        std::string s = utf16ToUtf8(p + off, size_t(actual) * 2);
        off += size_t(actual) * 2;
        while (!s.empty() && s.back() == 0) s.pop_back();
        return s;
    }
    std::string uniqueString() {
        uint32_t ref = u32();
        return ref ? string() : std::string();
    }
};

void header(Bytes& b, uint8_t type, uint8_t flags, uint32_t callId) {
    Writer w(b);
    w.u8(5);
    w.u8(0);
    w.u8(type);
    w.u8(flags);
    w.u32(0x00000010);  // little-endian, ASCII, IEEE float
    w.u16(0);           // frag length (patched)
    w.u16(0);           // auth length
    w.u32(callId);
}

void writeShareInfo(Ndr& o, const RpcShareInfo& s, uint32_t level, std::vector<const std::string*>& deferred) {
    // Fixed part; pointers' strings are deferred to after the array.
    switch (level) {
    case 0:
        o.ptr();
        deferred.push_back(&s.name);
        break;
    case 1:
        o.ptr();
        o.u32(s.type);
        o.ptr();
        deferred.push_back(&s.name);
        deferred.push_back(&s.comment);
        break;
    case 2:
    case 502:
        o.ptr();
        o.u32(s.type);
        o.ptr();
        o.u32(0);           // permissions
        o.u32(0xffffffff);  // max uses
        o.u32(0);           // current uses
        o.ptr();
        o.u32(0);           // password: null
        deferred.push_back(&s.name);
        deferred.push_back(&s.comment);
        deferred.push_back(&s.path);
        if (level == 502) {
            o.u32(0);  // reserved
            o.u32(0);  // security descriptor: null
        }
        break;
    case 501:
        o.ptr();
        o.u32(s.type);
        o.ptr();
        o.u32(0);  // flags
        deferred.push_back(&s.name);
        deferred.push_back(&s.comment);
        break;
    case 1005:
        o.u32(0);  // shi1005_flags
        break;
    }
}

bool levelOk(uint32_t level) {
    return level == 0 || level == 1 || level == 2 || level == 501 || level == 502 || level == 1005;
}

} // namespace

RpcPipe::RpcPipe(std::string pipeName, std::function<RpcServerInfo()> info)
    : m_name(bareName(pipeName)), m_info(std::move(info)) {}

bool RpcPipe::known(const std::string& pipeName) {
    std::string n = bareName(pipeName);
    return n == "srvsvc" || n == "wkssvc";
}

size_t RpcPipe::available() const {
    std::lock_guard<std::mutex> l(m_mutex);
    return m_out.size();
}

size_t RpcPipe::read(uint8_t* out, size_t max) {
    std::lock_guard<std::mutex> l(m_mutex);
    size_t n = std::min(max, m_out.size());
    std::memcpy(out, m_out.data(), n);
    m_out.erase(m_out.begin(), m_out.begin() + long(n));
    return n;
}

void RpcPipe::write(const uint8_t* p, size_t n) {
    std::lock_guard<std::mutex> l(m_mutex);
    m_in.insert(m_in.end(), p, p + n);
    while (m_in.size() >= 16) {
        size_t frag = rd16(m_in.data() + 8);
        if (frag < 16) {
            m_in.clear();
            break;
        }
        if (m_in.size() < frag) break;
        processPdu(m_in.data(), frag);
        m_in.erase(m_in.begin(), m_in.begin() + long(frag));
    }
}

void RpcPipe::processPdu(const uint8_t* p, size_t n) {
    if (p[0] != 5) return;
    switch (p[2]) {
    case kBind: bind(p, n, kBindAck); break;
    case kAlterContext: bind(p, n, kAlterContextResp); break;
    case kRequest: request(p, n); break;
    default: break;
    }
}

void RpcPipe::bind(const uint8_t* p, size_t n, uint8_t replyType) {
    uint32_t callId = rd32(p + 12);
    if (n < 28) return;
    uint16_t maxRecv = rd16(p + 18);
    uint32_t assoc = rd32(p + 20);
    m_maxXmit = std::max<uint16_t>(1024, std::min<uint16_t>(4280, maxRecv));
    if (assoc) m_assocGroup = assoc;
    uint8_t nctx = p[24];
    size_t off = 28;
    struct Result {
        uint16_t result, reason;
        bool ndr;
    };
    std::vector<Result> results;
    const Uuid& want = m_name == "srvsvc" ? kSrvsvc : kWkssvc;
    uint16_t wantMajor = m_name == "srvsvc" ? 3 : 1;
    for (uint8_t i = 0; i < nctx; ++i) {
        if (off + 24 > n) return;
        uint16_t ctxId = rd16(p + off);
        uint8_t ntrans = p[off + 2];
        const uint8_t* abs = p + off + 4;
        uint16_t major = rd16(abs + 16);
        off += 24;
        bool absOk = std::memcmp(abs, want.b, 16) == 0 && major == wantMajor;
        bool ndr = false, btfn = false;
        for (uint8_t t = 0; t < ntrans; ++t) {
            if (off + 20 > n) return;
            const uint8_t* ts = p + off;
            if (std::memcmp(ts, kNdr.b, 16) == 0 && rd16(ts + 16) == 2) ndr = true;
            if (std::memcmp(ts, kBtfnPrefix, 8) == 0) btfn = true;
            off += 20;
        }
        if (btfn && !ndr) {
            results.push_back({3, 0, false});  // negotiate_ack: no optional features
        } else if (!absOk) {
            results.push_back({2, 1, false});  // abstract syntax not supported
        } else if (!ndr) {
            results.push_back({2, 2, false});  // transfer syntaxes not supported
        } else {
            results.push_back({0, 0, true});
            m_bound = true;
            m_ctxId = ctxId;
        }
    }
    Bytes b;
    header(b, replyType, kFirstFrag | kLastFrag, callId);
    Writer w(b);
    w.u16(m_maxXmit);
    w.u16(m_maxXmit);
    w.u32(m_assocGroup);
    std::string port = replyType == kBindAck ? "\\PIPE\\" + m_name : "";
    if (port.empty()) {
        w.u16(0);
    } else {
        w.u16(uint16_t(port.size() + 1));
        w.bytes(port.data(), port.size());
        w.u8(0);
    }
    while (b.size() % 4) b.push_back(0);
    w.u8(uint8_t(results.size()));
    w.u8(0);
    w.u16(0);
    for (const Result& r : results) {
        w.u16(r.result);
        w.u16(r.reason);
        if (r.ndr) w.bytes(kNdr.b, 16), w.u32(2);
        else w.zeros(20);
    }
    wr16(b.data() + 8, uint16_t(b.size()));
    m_out.insert(m_out.end(), b.begin(), b.end());
}

void RpcPipe::request(const uint8_t* p, size_t n) {
    if (n < 24) return;
    uint8_t flags = p[3];
    uint32_t callId = rd32(p + 12);
    uint16_t authLen = rd16(p + 10);
    uint16_t ctxId = rd16(p + 20);
    uint16_t opnum = rd16(p + 22);
    size_t off = 24 + ((flags & kObjectUuid) ? 16 : 0);
    size_t end = n - (authLen ? authLen + 8 : 0);
    if (off > end) return;
    if (flags & kFirstFrag) m_reqStub.clear();
    m_reqStub.insert(m_reqStub.end(), p + off, p + end);
    if (!(flags & kLastFrag)) return;
    if (!m_bound) {
        fault(callId, ctxId, kNcaProtoError);
        return;
    }
    Bytes out;
    if (!call(opnum, m_reqStub.data(), m_reqStub.size(), out)) {
        fault(callId, ctxId, kNcaOpRangeError);
        return;
    }
    respond(callId, ctxId, out);
}

void RpcPipe::respond(uint32_t callId, uint16_t ctxId, const Bytes& stub) {
    size_t maxStub = m_maxXmit - 24;
    size_t off = 0;
    do {
        size_t chunk = std::min(maxStub, stub.size() - off);
        uint8_t flags = (off == 0 ? kFirstFrag : 0) | (off + chunk == stub.size() ? kLastFrag : 0);
        Bytes b;
        header(b, kResponse, flags, callId);
        Writer w(b);
        w.u32(uint32_t(stub.size() - off));  // alloc hint
        w.u16(ctxId);
        w.u8(0);
        w.u8(0);
        w.bytes(stub.data() + off, chunk);
        wr16(b.data() + 8, uint16_t(b.size()));
        m_out.insert(m_out.end(), b.begin(), b.end());
        off += chunk;
    } while (off < stub.size());
}

void RpcPipe::fault(uint32_t callId, uint16_t ctxId, uint32_t status) {
    Bytes b;
    header(b, kFault, kFirstFrag | kLastFrag, callId);
    Writer w(b);
    w.u32(0);
    w.u16(ctxId);
    w.u8(0);
    w.u8(0);
    w.u32(status);
    w.u32(0);
    wr16(b.data() + 8, uint16_t(b.size()));
    m_out.insert(m_out.end(), b.begin(), b.end());
}

bool RpcPipe::call(uint16_t opnum, const uint8_t* stub, size_t n, Bytes& out) {
    RpcServerInfo info = m_info();
    NdrIn in(stub, n);
    Ndr o(out);
    if (m_name == "wkssvc") {
        if (opnum != 0) return false;  // NetrWkstaGetInfo
        in.uniqueString();
        uint32_t level = in.u32();
        o.u32(level);
        if (level != 100 && level != 101) {
            o.u32(0);
            o.u32(kErrorInvalidLevel);
            return true;
        }
        o.ptr();
        o.u32(500);  // PLATFORM_ID_NT
        o.ptr();
        o.ptr();
        o.u32(10);
        o.u32(0);
        if (level == 101) o.u32(0);  // lanroot: null
        o.string(info.serverName);
        o.string(info.workgroup);
        o.u32(0);
        return true;
    }
    switch (opnum) {
    case 15: {  // NetrShareEnum
        in.uniqueString();
        uint32_t level = in.u32();
        in.u32();  // union switch
        uint32_t cref = in.u32();
        if (cref) {
            in.u32();
            in.u32();
        }
        in.u32();  // preferred maximum length
        uint32_t resumeRef = in.u32();
        if (resumeRef) in.u32();
        o.u32(level);
        o.u32(level);
        if (!levelOk(level) || level == 1005) {
            o.u32(0);
            o.u32(0);  // total entries
            o.u32(0);  // resume handle: null
            o.u32(kErrorInvalidLevel);
            return true;
        }
        o.ptr();
        o.u32(uint32_t(info.shares.size()));
        o.ptr();
        o.u32(uint32_t(info.shares.size()));  // conformant array max count
        std::vector<const std::string*> deferred;
        for (const RpcShareInfo& s : info.shares) writeShareInfo(o, s, level, deferred);
        for (const std::string* s : deferred) o.string(*s);
        o.u32(uint32_t(info.shares.size()));
        if (resumeRef) {
            o.ptr();
            o.u32(0);
        } else {
            o.u32(0);
        }
        o.u32(0);
        return true;
    }
    case 16: {  // NetrShareGetInfo
        in.uniqueString();
        std::string name = in.string();
        uint32_t level = in.u32();
        o.u32(level);
        const RpcShareInfo* found = nullptr;
        for (const RpcShareInfo& s : info.shares)
            if (iequals(s.name, name)) found = &s;
        if (!levelOk(level)) {
            o.u32(0);
            o.u32(kErrorInvalidLevel);
            return true;
        }
        if (!found) {
            o.u32(0);
            o.u32(kNerrNetNameNotFound);
            return true;
        }
        o.ptr();
        std::vector<const std::string*> deferred;
        writeShareInfo(o, *found, level, deferred);
        for (const std::string* s : deferred) o.string(*s);
        o.u32(0);
        return true;
    }
    case 21: {  // NetrServerGetInfo
        in.uniqueString();
        uint32_t level = in.u32();
        o.u32(level);
        if (level != 100 && level != 101) {
            o.u32(0);
            o.u32(kErrorInvalidLevel);
            return true;
        }
        o.ptr();
        o.u32(500);
        o.ptr();
        if (level == 101) {
            o.u32(10);
            o.u32(0);
            o.u32(0x00009003);  // workstation | server | NT | server NT
            o.ptr();
        }
        o.string(info.serverName);
        if (level == 101) o.string(info.comment);
        o.u32(0);
        return true;
    }
    default:
        return false;
    }
}

} // namespace userzfs::smb
