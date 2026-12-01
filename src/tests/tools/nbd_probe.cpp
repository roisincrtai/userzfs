// nbd_probe.cpp — NBD client used by the product tests.
//
//   nbd_probe (-t host:port | -u unix-socket) list
//   nbd_probe ... info EXPORT
//   nbd_probe ... selftest EXPORT [--simple] [--extended] [--export-name] [--readonly]
//   nbd_probe ... expect-unknown EXPORT
//   nbd_probe ... expect-no-tls
//   nbd_probe ... put EXPORT FILE        write FILE at offset 0, then flush
//   nbd_probe ... get EXPORT FILE        read the whole export into FILE
//   nbd_probe ... fill EXPORT OFF LEN BYTE   write LEN bytes of BYTE at OFF, flush
//   nbd_probe ... zero EXPORT OFF LEN    WRITE_ZEROES at OFF, flush
//
// selftest exercises every transmission command against an export that is
// initially empty, and prints one "ok"/"FAIL" line per check.

#include "nbd/protocol.h"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <string>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <vector>

using namespace userzfs::nbd;

namespace {

int g_fail = 0;
void check(bool ok, const std::string& what) {
    std::printf("%s - %s\n", ok ? "ok  " : "FAIL", what.c_str());
    if (!ok) ++g_fail;
}

void put16(uint8_t* p, uint16_t v) { p[0] = uint8_t(v >> 8); p[1] = uint8_t(v); }
void put32(uint8_t* p, uint32_t v) { for (int i = 0; i < 4; ++i) p[i] = uint8_t(v >> (24 - 8 * i)); }
void put64(uint8_t* p, uint64_t v) { for (int i = 0; i < 8; ++i) p[i] = uint8_t(v >> (56 - 8 * i)); }
uint16_t get16(const uint8_t* p) { return uint16_t((p[0] << 8) | p[1]); }
uint32_t get32(const uint8_t* p) { return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3]; }
uint64_t get64(const uint8_t* p) { return (uint64_t(get32(p)) << 32) | get32(p + 4); }

struct Client {
    int fd = -1;
    bool structured = false;
    bool extended = false;
    uint64_t size = 0;
    uint16_t txflags = 0;
    uint64_t cookie = 1;

    [[noreturn]] void die(const std::string& m) {
        std::fprintf(stderr, "nbd_probe: %s\n", m.c_str());
        std::exit(2);
    }
    void sendAll(const void* b, size_t n) {
        const uint8_t* p = static_cast<const uint8_t*>(b);
        while (n) {
            ssize_t r = ::send(fd, p, n, 0);
            if (r <= 0) die("send failed");
            p += r;
            n -= size_t(r);
        }
    }
    void recvAll(void* b, size_t n) {
        uint8_t* p = static_cast<uint8_t*>(b);
        while (n) {
            ssize_t r = ::recv(fd, p, n, 0);
            if (r <= 0) die("connection closed by server");
            p += r;
            n -= size_t(r);
        }
    }

    void connectTo(const std::string& tcp, const std::string& unixPath) {
        if (!unixPath.empty()) {
            fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
            sockaddr_un a{};
            a.sun_family = AF_UNIX;
            std::strncpy(a.sun_path, unixPath.c_str(), sizeof(a.sun_path) - 1);
            if (::connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0) die("connect " + unixPath);
        } else {
            size_t colon = tcp.rfind(':');
            std::string host = tcp.substr(0, colon), port = tcp.substr(colon + 1);
            addrinfo hints{}, *res = nullptr;
            hints.ai_socktype = SOCK_STREAM;
            if (::getaddrinfo(host.c_str(), port.c_str(), &hints, &res) != 0) die("resolve " + tcp);
            fd = ::socket(res->ai_family, res->ai_socktype, res->ai_protocol);
            if (::connect(fd, res->ai_addr, res->ai_addrlen) != 0) die("connect " + tcp);
            ::freeaddrinfo(res);
            int one = 1;
            ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        }
        uint8_t hello[18];
        recvAll(hello, sizeof(hello));
        if (get64(hello) != kNbdMagic || get64(hello + 8) != kOptMagic) die("bad server greeting");
        uint16_t flags = get16(hello + 16);
        if (!(flags & kFlagFixedNewstyle)) die("server lacks fixed newstyle");
        uint8_t cf[4];
        put32(cf, kClientFlagFixedNewstyle | kClientFlagNoZeroes);
        sendAll(cf, 4);
    }

    void option(uint32_t opt, const std::vector<uint8_t>& data) {
        std::vector<uint8_t> h(16 + data.size());
        put64(h.data(), kOptMagic);
        put32(h.data() + 8, opt);
        put32(h.data() + 12, uint32_t(data.size()));
        std::memcpy(h.data() + 16, data.data(), data.size());
        sendAll(h.data(), h.size());
    }

    struct OptReply {
        uint32_t opt, type;
        std::vector<uint8_t> data;
    };
    OptReply reply() {
        uint8_t h[20];
        recvAll(h, sizeof(h));
        if (get64(h) != kOptReplyMagic) die("bad option reply magic");
        OptReply r{get32(h + 8), get32(h + 12), std::vector<uint8_t>(get32(h + 16))};
        if (!r.data.empty()) recvAll(r.data.data(), r.data.size());
        return r;
    }

    static std::vector<uint8_t> nameAndInfos(const std::string& name, std::vector<uint16_t> infos) {
        std::vector<uint8_t> d(4 + name.size() + 2 + 2 * infos.size());
        put32(d.data(), uint32_t(name.size()));
        std::memcpy(d.data() + 4, name.data(), name.size());
        put16(d.data() + 4 + name.size(), uint16_t(infos.size()));
        for (size_t i = 0; i < infos.size(); ++i) put16(d.data() + 6 + name.size() + 2 * i, infos[i]);
        return d;
    }

    bool simpleOption(uint32_t opt) {
        option(opt, {});
        return reply().type == kRepAck;
    }

    bool setMeta(const std::string& exportName) {
        std::string q = kMetaBaseAllocation;
        std::vector<uint8_t> d(4 + exportName.size() + 4 + 4 + q.size());
        put32(d.data(), uint32_t(exportName.size()));
        std::memcpy(d.data() + 4, exportName.data(), exportName.size());
        size_t p = 4 + exportName.size();
        put32(d.data() + p, 1);
        put32(d.data() + p + 4, uint32_t(q.size()));
        std::memcpy(d.data() + p + 8, q.data(), q.size());
        option(kOptSetMetaContext, d);
        bool gotCtx = false;
        for (;;) {
            OptReply r = reply();
            if (r.type == kRepMetaContext) gotCtx = r.data.size() > 4 && get32(r.data.data()) == 1;
            else return gotCtx && r.type == kRepAck;
        }
    }

    // Returns the final reply type of GO (kRepAck on success).
    uint32_t go(const std::string& name, uint32_t opt = kOptGo) {
        option(opt, nameAndInfos(name, {kInfoName, kInfoDescription, kInfoBlockSize}));
        for (;;) {
            OptReply r = reply();
            if (r.type == kRepInfo && r.data.size() >= 2 && get16(r.data.data()) == kInfoExport && r.data.size() == 12) {
                size = get64(r.data.data() + 2);
                txflags = get16(r.data.data() + 10);
            } else if (r.type != kRepInfo) {
                return r.type;
            }
        }
    }

    void exportName(const std::string& name) {
        option(kOptExportName, std::vector<uint8_t>(name.begin(), name.end()));
        uint8_t r[10];
        recvAll(r, sizeof(r));  // no zero padding: NO_ZEROES was negotiated
        size = get64(r);
        txflags = get16(r + 8);
    }

    // --- transmission ---

    void request(uint16_t type, uint16_t flags, uint64_t off, uint64_t len, const void* payload = nullptr,
                 size_t plen = 0) {
        uint8_t h[32];
        size_t hl;
        if (extended) {
            put32(h, kExtendedRequestMagic);
            put16(h + 4, flags);
            put16(h + 6, type);
            put64(h + 8, cookie);
            put64(h + 16, off);
            put64(h + 24, len);
            hl = 32;
        } else {
            put32(h, kRequestMagic);
            put16(h + 4, flags);
            put16(h + 6, type);
            put64(h + 8, cookie);
            put64(h + 16, off);
            put32(h + 24, uint32_t(len));
            hl = 28;
        }
        sendAll(h, hl);
        if (plen) sendAll(payload, plen);
    }

    struct Reply {
        uint32_t error = 0;
        std::vector<uint8_t> data;   // READ data (reassembled), zeros for holes
        std::vector<std::pair<uint64_t, uint32_t>> extents;
    };

    Reply finish(uint16_t type, uint64_t off, uint64_t len) {
        Reply out;
        uint64_t myCookie = cookie++;
        if (!structured) {
            uint8_t h[16];
            recvAll(h, sizeof(h));
            if (get32(h) != kSimpleReplyMagic || get64(h + 8) != myCookie) die("bad simple reply");
            out.error = get32(h + 4);
            if (type == kCmdRead && out.error == 0) {
                out.data.resize(size_t(len));
                recvAll(out.data.data(), out.data.size());
            }
            return out;
        }
        if (type == kCmdRead) out.data.assign(size_t(len), 0xee);
        for (;;) {
            uint16_t flags, rtype;
            uint64_t plen;
            if (extended) {
                uint8_t h[32];
                recvAll(h, sizeof(h));
                if (get32(h) != kExtendedReplyMagic || get64(h + 8) != myCookie) die("bad extended reply");
                flags = get16(h + 4);
                rtype = get16(h + 6);
                plen = get64(h + 24);
            } else {
                uint8_t h[20];
                recvAll(h, sizeof(h));
                if (get32(h) != kStructuredReplyMagic || get64(h + 8) != myCookie) die("bad structured reply");
                flags = get16(h + 4);
                rtype = get16(h + 6);
                plen = get32(h + 16);
            }
            std::vector<uint8_t> p(static_cast<size_t>(plen));
            if (plen) recvAll(p.data(), p.size());
            if (rtype == kReplyOffsetData) {
                uint64_t o = get64(p.data());
                std::memcpy(out.data.data() + (o - off), p.data() + 8, p.size() - 8);
            } else if (rtype == kReplyOffsetHole) {
                uint64_t o = get64(p.data());
                std::memset(out.data.data() + (o - off), 0, get32(p.data() + 8));
            } else if (rtype == kReplyBlockStatus) {
                for (size_t i = 4; i + 8 <= p.size(); i += 8) out.extents.push_back({get32(p.data() + i), get32(p.data() + i + 4)});
            } else if (rtype == kReplyBlockStatusExt) {
                for (size_t i = 8; i + 16 <= p.size(); i += 16)
                    out.extents.push_back({get64(p.data() + i), uint32_t(get64(p.data() + i + 8))});
            } else if (rtype & 0x8000) {
                out.error = get32(p.data());
            }
            if (flags & kReplyFlagDone) return out;
        }
    }

    Reply cmd(uint16_t type, uint16_t flags, uint64_t off, uint64_t len, const void* payload = nullptr) {
        request(type, flags, off, len, payload, payload ? size_t(len) : 0);
        return finish(type, off, len);
    }
};

int usage() {
    std::fprintf(stderr, "usage: nbd_probe (-t host:port | -u socket) list | info EXPORT | selftest EXPORT "
                         "[--simple] [--extended] [--export-name] [--readonly] | expect-unknown EXPORT | expect-no-tls\n");
    return 2;
}

} // namespace

int main(int argc, char** argv) {
    std::string tcp, unixPath;
    std::vector<std::string> args;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "-t" && i + 1 < argc) tcp = argv[++i];
        else if (a == "-u" && i + 1 < argc) unixPath = argv[++i];
        else args.push_back(a);
    }
    if ((tcp.empty() && unixPath.empty()) || args.empty()) return usage();
    Client c;
    c.connectTo(tcp, unixPath);
    const std::string& cmd = args[0];

    if (cmd == "list") {
        c.option(kOptList, {});
        for (;;) {
            auto r = c.reply();
            if (r.type == kRepServer) std::printf("%.*s\n", int(get32(r.data.data())), reinterpret_cast<char*>(r.data.data() + 4));
            else return r.type == kRepAck ? 0 : 1;
        }
    }
    if (cmd == "expect-no-tls") {
        c.option(kOptStartTls, {});
        auto r = c.reply();
        check(r.type == kRepErrUnsup, "STARTTLS refused with ERR_UNSUP");
        c.option(kOptAbort, {});
        return g_fail ? 1 : 0;
    }
    if (args.size() < 2) return usage();
    const std::string& name = args[1];
    if (cmd == "expect-unknown") {
        check(c.go(name) == kRepErrUnknown, "GO on unknown export answers ERR_UNKNOWN");
        c.option(kOptAbort, {});
        return g_fail ? 1 : 0;
    }
    if (cmd == "info") {
        uint32_t t = c.go(name, kOptInfo);
        if (t != kRepAck) return 1;
        std::printf("size %llu flags 0x%04x\n", static_cast<unsigned long long>(c.size), c.txflags);
        c.option(kOptAbort, {});
        return 0;
    }
    if (cmd == "put" || cmd == "get" || cmd == "fill" || cmd == "zero") {
        if (c.go(name) != kRepAck) return 1;
        const uint64_t chunk = 1 << 20;
        auto flush = [&] { return c.cmd(kCmdFlush, 0, 0, 0).error == 0; };
        if (cmd == "put" && args.size() == 3) {
            FILE* f = std::fopen(args[2].c_str(), "rb");
            if (!f) return 1;
            std::vector<uint8_t> buf(chunk);
            uint64_t off = 0;
            size_t n;
            while ((n = std::fread(buf.data(), 1, buf.size(), f)) > 0) {
                if (c.cmd(kCmdWrite, 0, off, n, buf.data()).error) { std::fclose(f); return 1; }
                off += n;
            }
            std::fclose(f);
            return flush() ? 0 : 1;
        }
        if (cmd == "get" && args.size() == 3) {
            FILE* f = std::fopen(args[2].c_str(), "wb");
            if (!f) return 1;
            for (uint64_t off = 0; off < c.size; off += chunk) {
                uint64_t len = std::min<uint64_t>(chunk, c.size - off);
                auto r = c.cmd(kCmdRead, 0, off, len);
                if (r.error || std::fwrite(r.data.data(), 1, r.data.size(), f) != r.data.size()) { std::fclose(f); return 1; }
            }
            return std::fclose(f) == 0 ? 0 : 1;
        }
        if (cmd == "fill" && args.size() == 5) {
            uint64_t off = std::strtoull(args[2].c_str(), nullptr, 0), len = std::strtoull(args[3].c_str(), nullptr, 0);
            std::vector<uint8_t> buf(chunk, uint8_t(std::strtoul(args[4].c_str(), nullptr, 0)));
            for (uint64_t done = 0; done < len; done += chunk) {
                uint64_t n = std::min<uint64_t>(chunk, len - done);
                if (c.cmd(kCmdWrite, 0, off + done, n, buf.data()).error) return 1;
            }
            return flush() ? 0 : 1;
        }
        if (cmd == "zero" && args.size() == 4) {
            uint64_t off = std::strtoull(args[2].c_str(), nullptr, 0), len = std::strtoull(args[3].c_str(), nullptr, 0);
            if (c.cmd(kCmdWriteZeroes, 0, off, len).error) return 1;
            return flush() ? 0 : 1;
        }
        return usage();
    }
    if (cmd != "selftest") return usage();

    bool simple = false, extended = false, useExportName = false, readOnly = false;
    for (size_t i = 2; i < args.size(); ++i) {
        simple |= args[i] == "--simple";
        extended |= args[i] == "--extended";
        useExportName |= args[i] == "--export-name";
        readOnly |= args[i] == "--readonly";
    }
    std::string mode = extended ? "extended" : simple ? "simple" : "structured";
    if (extended) {
        check(c.simpleOption(kOptExtendedHeaders), "[" + mode + "] EXTENDED_HEADERS acknowledged");
        c.extended = c.structured = true;
    } else if (!simple) {
        check(c.simpleOption(kOptStructuredReply), "[" + mode + "] STRUCTURED_REPLY acknowledged");
        c.structured = true;
    }
    if (c.structured) check(c.setMeta(name), "[" + mode + "] SET_META_CONTEXT base:allocation");
    if (useExportName) c.exportName(name);
    else check(c.go(name) == kRepAck, "[" + mode + "] GO " + name);
    check(c.size > 0 && c.size % 512 == 0, "[" + mode + "] export size " + std::to_string(c.size));
    check(c.txflags & kTxHasFlags, "[" + mode + "] transmission flags present");
    check(bool(c.txflags & kTxReadOnly) == readOnly, "[" + mode + "] read-only flag matches");

    const uint64_t blk = 65536;
    std::vector<uint8_t> pattern(blk);
    for (size_t i = 0; i < pattern.size(); ++i) pattern[i] = uint8_t(i * 31 + 7);

    if (c.structured && !readOnly) {
        auto st = c.cmd(kCmdBlockStatus, 0, 0, c.size);
        check(st.error == 0 && !st.extents.empty() && (st.extents[0].second & kStateHole),
              "[" + mode + "] BLOCK_STATUS: fresh export is a hole");
    }
    auto rd = c.cmd(kCmdRead, 0, 0, 4096);
    check(rd.error == 0 && rd.data.size() == 4096, "[" + mode + "] READ 4 KiB");

    if (readOnly) {
        auto w = c.cmd(kCmdWrite, 0, 0, 4096, pattern.data());
        check(w.error == kErrPerm, "[" + mode + "] WRITE on read-only export fails with EPERM");
        auto z = c.cmd(kCmdWriteZeroes, 0, 0, 4096);
        check(z.error == kErrPerm, "[" + mode + "] WRITE_ZEROES on read-only export fails with EPERM");
    } else {
        auto w = c.cmd(kCmdWrite, kCmdFlagFua, 0, blk, pattern.data());
        check(w.error == 0, "[" + mode + "] WRITE 64 KiB with FUA");
        auto r = c.cmd(kCmdRead, c.structured ? kCmdFlagDf : 0, 0, blk);
        check(r.error == 0 && r.data == pattern, "[" + mode + "] READ returns the written data");
        auto tail = c.cmd(kCmdWrite, 0, c.size - 4096, 4096, pattern.data());
        check(tail.error == 0, "[" + mode + "] WRITE the last 4 KiB");
        auto rt = c.cmd(kCmdRead, 0, c.size - 4096, 4096);
        check(rt.error == 0 && std::equal(rt.data.begin(), rt.data.end(), pattern.begin()), "[" + mode + "] READ the last 4 KiB");
        auto past = c.cmd(kCmdWrite, 0, c.size - 512, 4096, pattern.data());
        check(past.error == kErrNoSpc || past.error == kErrInval, "[" + mode + "] WRITE past the end is rejected");
        if (c.structured) {
            auto st = c.cmd(kCmdBlockStatus, 0, 0, c.size);
            check(st.error == 0 && !st.extents.empty() && st.extents[0].second == 0,
                  "[" + mode + "] BLOCK_STATUS: written range is data");
            auto one = c.cmd(kCmdBlockStatus, kCmdFlagReqOne, 0, c.size);
            check(one.error == 0 && one.extents.size() == 1, "[" + mode + "] BLOCK_STATUS with REQ_ONE");
        }
        auto t = c.cmd(kCmdTrim, 0, 0, blk);
        check(t.error == 0, "[" + mode + "] TRIM 64 KiB");
        auto z = c.cmd(kCmdWriteZeroes, kCmdFlagNoHole, blk, blk);
        check(z.error == 0, "[" + mode + "] WRITE_ZEROES with NO_HOLE");
        auto wz = c.cmd(kCmdWrite, 0, blk, 4096, pattern.data());
        auto z2 = c.cmd(kCmdWriteZeroes, kCmdFlagFua, blk, 4096);
        auto rz = c.cmd(kCmdRead, 0, blk, 4096);
        check(wz.error == 0 && z2.error == 0 && rz.error == 0 &&
                  std::all_of(rz.data.begin(), rz.data.end(), [](uint8_t b) { return b == 0; }),
              "[" + mode + "] WRITE_ZEROES makes data read as zeros");
        if (c.txflags & kTxSendFastZero) {
            auto fz = c.cmd(kCmdWriteZeroes, kCmdFlagFastZero, 0, blk);
            check(fz.error == 0 || fz.error == kErrNotSup, "[" + mode + "] WRITE_ZEROES with FAST_ZERO");
        }
        auto f = c.cmd(kCmdFlush, 0, 0, 0);
        check(f.error == 0, "[" + mode + "] FLUSH");
    }
    auto ca = c.cmd(kCmdCache, 0, 0, 4096);
    check(ca.error == 0, "[" + mode + "] CACHE");
    auto oob = c.cmd(kCmdRead, 0, c.size, 4096);
    check(oob.error == kErrInval, "[" + mode + "] READ past the end fails with EINVAL");
    auto bad = c.cmd(99, 0, 0, 0);
    check(bad.error == kErrInval, "[" + mode + "] unknown command fails with EINVAL");
    c.request(kCmdDisc, 0, 0, 0);
    ::close(c.fd);
    return g_fail ? 1 : 0;
}
