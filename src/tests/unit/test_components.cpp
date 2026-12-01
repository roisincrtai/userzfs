// test_components.cpp — control protocol, digests, config loader, C ABI.

#include "test.h"

#include "config.h"
#include "control_protocol.h"
#include "iscsi/digest.h"
#include "json.h"
#include "userzfs.h"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

using namespace userzfs;
namespace fs = std::filesystem;

namespace {

std::string hex(const uint8_t* p, size_t n) {
    static const char* d = "0123456789abcdef";
    std::string s;
    for (size_t i = 0; i < n; ++i) {
        s += d[p[i] >> 4];
        s += d[p[i] & 15];
    }
    return s;
}

std::string md5hex(const std::string& s) {
    uint8_t out[16];
    uzfs_iscsi::md5(s.data(), s.size(), out);
    return hex(out, 16);
}

std::string sha256hex(const std::string& s) {
    uint8_t out[32];
    uzfs_iscsi::sha256(s.data(), s.size(), out);
    return hex(out, 32);
}

fs::path tempDir() {
    fs::path base = fs::temp_directory_path() / ("uzt-" + std::to_string(::getpid()));
    fs::create_directories(base);
    return base;
}

fs::path writeFile(const fs::path& p, const std::string& text) {
    std::ofstream(p) << text;
    return p;
}

} // namespace

// RFC 1321 appendix A.5 test suite.
TEST(md5_rfc1321_vectors) {
    CHECK_EQ(md5hex(""), std::string("d41d8cd98f00b204e9800998ecf8427e"));
    CHECK_EQ(md5hex("a"), std::string("0cc175b9c0f1b6a831c399e269772661"));
    CHECK_EQ(md5hex("abc"), std::string("900150983cd24fb0d6963f7d28e17f72"));
    CHECK_EQ(md5hex("message digest"), std::string("f96b697d7cb7938d525a2f31aaf161d0"));
    CHECK_EQ(md5hex("abcdefghijklmnopqrstuvwxyz"), std::string("c3fcd3d76192e4007dfb496cca67e13b"));
    CHECK_EQ(md5hex("12345678901234567890123456789012345678901234567890123456789012345678901234567890"),
             std::string("57edf4a22be3c955ac49da2e2107b67a"));
}

// FIPS 180-4 / NIST example values.
TEST(sha256_fips_vectors) {
    CHECK_EQ(sha256hex(""), std::string("e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"));
    CHECK_EQ(sha256hex("abc"), std::string("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
    CHECK_EQ(sha256hex("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq"),
             std::string("248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1"));
    CHECK_EQ(sha256hex(std::string(1000000, 'a')),
             std::string("cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0"));
}

TEST(secure_random_uniform_range) {
    for (int i = 0; i < 1000; ++i) CHECK(uzfs_iscsi::secureRandomUniform(7) < 7);
    CHECK_EQ(uzfs_iscsi::secureRandomUniform(1), 0u);
}

TEST(control_framing_roundtrip) {
    int sv[2];
    CHECK_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, sv), 0);
    json::Value req = control::makeRequest("daemon.ping");
    std::string big(1 << 20, 'x');
    json::Value args = json::Value::object();
    args.set("blob", big);
    json::Value req2 = control::makeRequest("x", args);
    std::thread writer([&] {
        control::sendMessage(sv[0], req);
        control::sendMessage(sv[0], req2);
        ::close(sv[0]);
    });
    json::Value got, got2, got3;
    CHECK(control::recvMessage(sv[1], got));
    CHECK(control::recvMessage(sv[1], got2));
    CHECK(!control::recvMessage(sv[1], got3));  // EOF
    writer.join();
    ::close(sv[1]);
    CHECK_EQ(got.get("cmd").asString(), std::string("daemon.ping"));
    CHECK_EQ(got2.get("args").get("blob").asString().size(), big.size());
}

TEST(control_rejects_bad_frames) {
    int sv[2];
    CHECK_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, sv), 0);
    const unsigned char huge[4] = {0x7f, 0xff, 0xff, 0xff};
    CHECK_EQ(::write(sv[0], huge, 4), 4);
    json::Value v;
    std::string err;
    CHECK(!control::recvMessage(sv[1], v, &err));
    CHECK(err.find("bad frame length") != std::string::npos);
    const unsigned char hdr[4] = {0, 0, 0, 3};
    CHECK_EQ(::write(sv[0], hdr, 4), 4);
    CHECK_EQ(::write(sv[0], "{x}", 3), 3);
    CHECK(!control::recvMessage(sv[1], v, &err));
    ::close(sv[0]);
    ::close(sv[1]);
}

TEST(control_unix_socket_long_path) {
    fs::path dir = tempDir() / std::string(120, 'd');
    fs::create_directories(dir);
    std::string path = (dir / "s.sock").string();
    std::string err;
    int lfd = control::listenUnix(path, err);
    CHECK(lfd >= 0);
    int lfd2 = control::listenUnix(path, err);  // second daemon must be refused
    CHECK(lfd2 < 0);
    CHECK(err.find("another userzfsd") != std::string::npos);
    int cfd = control::connectUnix(path, err);
    CHECK(cfd >= 0);
    ::close(cfd);
    ::close(lfd);
    // A stale socket file (no listener) is replaced.
    lfd = control::listenUnix(path, err);
    CHECK(lfd >= 0);
    ::close(lfd);
    fs::remove_all(dir);
}

TEST(config_shipped_example_is_valid) {
    daemon::Config c = daemon::loadConfig(USERZFS_SOURCE_DIR "/share/etc/userzfs.yaml");
    CHECK_EQ(c.daemon.controlSocket, std::string("/var/run/userzfs/userzfsd.sock"));
    CHECK(!c.iscsi.enabled);
    CHECK(!c.smb.enabled);
    CHECK(c.pools.empty());
    CHECK_EQ(c.iscsi.maxRecvDataSegmentLength, 256u * 1024);
}

TEST(config_full_example) {
    fs::path p = writeFile(tempDir() / "full.yaml",
        "daemon:\n  control_socket: /tmp/x.sock\n  log_level: debug\n"
        "pools:\n  - name: tank\n    devices: [/a, /b]\n    readonly: yes\n"
        "iscsi:\n  enabled: true\n  portal: {address: 127.0.0.1, port: 13260}\n"
        "  negotiation:\n    header_digest: crc32c\n"
        "  targets:\n    - iqn: iqn.2026-11.io.userzfs:t0\n      auth:\n        method: chap\n"
        "        user: bob\n        secret: secret-of-12ch\n"
        "      luns:\n        - lun: 0\n          backend: ram\n          size: 64M\n"
        "        - lun: 3\n          backend: file\n          path: /var/x.img\n          size: 1G\n          block_size: 4096\n"
        "smb:\n  enabled: true\n  min_dialect: \"1.0\"\n  shares:\n    - name: data\n      dataset: tank/data\n");
    daemon::Config c = daemon::loadConfig(p.string());
    CHECK_EQ(c.pools[0].devices.size(), size_t(2));
    CHECK(c.pools[0].readOnly);
    CHECK(c.iscsi.headerDigest);
    CHECK(!c.iscsi.dataDigest);
    CHECK_EQ(c.iscsi.port, 13260);
    CHECK(c.iscsi.targets[0].chapRequired);
    CHECK_EQ(c.iscsi.targets[0].luns[1].lun, 3ULL);
    CHECK_EQ(c.iscsi.targets[0].luns[1].blockSize, 4096u);
    CHECK_EQ(c.smb.shares[0].dataset, std::string("tank/data"));
}

TEST(config_rejects_mistakes) {
    auto expectBad = [](const std::string& text, const std::string& needle) {
        fs::path p = writeFile(tempDir() / "bad.yaml", text);
        try {
            daemon::loadConfig(p.string());
            uzt::fail(__FILE__, __LINE__, "config accepted: " + text);
        } catch (const std::runtime_error& e) {
            std::string m = e.what();
            if (m.find(needle) == std::string::npos)
                uzt::fail(__FILE__, __LINE__, "message '" + m + "' lacks '" + needle + "'");
        }
    };
    expectBad("daemon:\n  colour: blue\n", "unknown key 'colour'");
    expectBad("daemon:\n  log_level: loud\n", "unknown level");
    expectBad("pools:\n  - name: tank\n", "devices are required");
    expectBad("pools:\n  - name: a\n    devices: [/x]\n  - name: a\n    devices: [/y]\n", "duplicate pool");
    expectBad("iscsi:\n  targets:\n    - iqn: i\n      luns:\n        - backend: ram\n", "needs a size");
    expectBad("iscsi:\n  targets:\n    - iqn: i\n      luns:\n        - backend: tape\n          size: 1M\n", "backend must be");
    expectBad("iscsi:\n  targets:\n    - iqn: i\n      auth: {method: chap, user: u, secret: short}\n", "12 characters");
    expectBad("iscsi:\n  targets:\n    - iqn: i\n      luns:\n        - {backend: ram, size: 1000}\n", "multiple of block_size");
    expectBad("smb:\n  max_dialect: \"4.0\"\n", "unknown dialect");
    expectBad("bogus: 1\n", "unknown key 'bogus'");
}

TEST(library_abi_lifecycle) {
    CHECK(!uzfs_is_initialized());
    uzfs_pool_t* pool = reinterpret_cast<uzfs_pool_t*>(0x1);
    const char* dev = "/nonexistent";
    CHECK_EQ(uzfs_pool_import_paths("tank", &dev, 1, 1, &pool), int(UZFS_ESTATE));
    CHECK(pool == nullptr);
    uzfs_init_opts_t opts{};
    opts.size = sizeof(opts);
    CHECK_EQ(uzfs_init(&opts), int(UZFS_OK));
    CHECK(uzfs_is_initialized());
    CHECK_EQ(uzfs_init(&opts), int(UZFS_ESTATE));
    // No pool on the device: not found, by name or as "the only pool".
    CHECK_EQ(uzfs_pool_import_paths("tank", &dev, 1, 1, &pool), int(UZFS_ENOENT));
    CHECK(std::string(uzfs_last_error()).find("tank") != std::string::npos);
    CHECK_EQ(uzfs_pool_import_paths(nullptr, &dev, 1, 1, &pool), int(UZFS_ENOENT));
    // Read-write imports look for the pool the same way.
    CHECK_EQ(uzfs_pool_import_paths("tank", &dev, 1, 0, &pool), int(UZFS_ENOENT));
    CHECK_EQ(uzfs_pool_version(), 5000ULL);
    CHECK_EQ(std::string(uzfs_strerror(UZFS_ECKSUM)), std::string("checksum mismatch"));
    uzfs_fini();
    CHECK(!uzfs_is_initialized());
    opts.size = 4;
    CHECK_EQ(uzfs_init(&opts), int(UZFS_EINVAL));
}
