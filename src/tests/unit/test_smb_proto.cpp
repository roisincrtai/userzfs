// test_smb_proto.cpp — SMB server codecs: NTLMv2 (MS-NLMP 4.2.4 example),
// SPNEGO, key derivation, signing and encryption transforms, security
// descriptors, wildcard matching, client path parsing, DCE/RPC share
// enumeration, UTF-16 conversion and the in-memory filesystem.

#include "test.h"

#include "../../smbfs/src/auth.h"
#include "../../smbfs/src/crypto.h"
#include "../../smbfs/src/fileops.h"
#include "../../smbfs/src/rpc.h"
#include "../../smbfs/src/security.h"
#include "../../smbfs/src/smb2.h"
#include "../../smbfs/src/transform.h"

#include "smbfs/vfs.h"

#include <cerrno>
#include <cstring>

using namespace userzfs::smb;
using userzfs::smb::crypto::fromHex;
using userzfs::smb::crypto::toHex;

namespace {
std::string hx(const Bytes& b) { return toHex(b.data(), b.size()); }
} // namespace

TEST(smb_ntlm_v2_spec_example) {
    // MS-NLMP 4.2.4: User "User", domain "Domain", password "Password",
    // server challenge 0123456789abcdef, random session key 0x55 * 16.
    AuthConfig cfg;
    cfg.netbiosName = "Server";
    cfg.domain = "Domain";
    cfg.lookup = [](const std::string& user, uint8_t hash[16]) {
        if (!iequals(user, "User")) return false;
        ntHash("Password", hash);
        return true;
    };
    NtlmServer srv(cfg);
    const uint8_t challenge[8] = {0x01, 0x23, 0x45, 0x67, 0x89, 0xab, 0xcd, 0xef};
    srv.setChallengeForTest(challenge);
    Bytes neg = {'N', 'T', 'L', 'M', 'S', 'S', 'P', 0, 1, 0, 0, 0, 0x35, 0x82, 0x88, 0xe2};
    Bytes chal;
    CHECK(srv.negotiate(neg.data(), neg.size(), chal));
    CHECK_EQ(rd32(chal.data() + 8), 2u);
    CHECK(std::memcmp(chal.data() + 24, challenge, 8) == 0);
    Bytes auth = fromHex(
        "4e544c4d5353500003000000180018006c00000054005400840000000c000c00"
        "480000000800080054000000100010005c00000010001000d8000000358288e2"
        "0501280a0000000f44006f006d00610069006e00550073006500720043004f00"
        "4d005000550054004500520086c35097ac9cec102554764a57cccc19aaaaaaaa"
        "aaaaaaaa68cd0ab851e51c96aabc927bebef6a1c010100000000000000000000"
        "00000000aaaaaaaaaaaaaaaa0000000002000c0044006f006d00610069006e00"
        "01000c005300650072007600650072000000000000000000c5dad2544fc97990"
        "94ce1ce90bc9d03e");
    CHECK_EQ(auth.size(), size_t(0xe8));
    CHECK(srv.authenticate(auth.data(), auth.size()) == AuthResult::User);
    CHECK_EQ(srv.user(), std::string("User"));
    CHECK_EQ(srv.domain(), std::string("Domain"));
    CHECK_EQ(toHex(srv.sessionKey(), 16), std::string("55555555555555555555555555555555"));

    // Wrong password fails; unknown user fails without guest access.
    AuthConfig bad = cfg;
    bad.lookup = [](const std::string&, uint8_t hash[16]) {
        ntHash("Passw0rd", hash);
        return true;
    };
    NtlmServer s2(bad);
    s2.setChallengeForTest(challenge);
    s2.negotiate(neg.data(), neg.size(), chal);
    CHECK(s2.authenticate(auth.data(), auth.size()) == AuthResult::Failed);
    AuthConfig none = cfg;
    none.lookup = [](const std::string&, uint8_t*) { return false; };
    NtlmServer s3(none);
    s3.negotiate(neg.data(), neg.size(), chal);
    CHECK(s3.authenticate(auth.data(), auth.size()) == AuthResult::Failed);
    none.guestOk = true;
    NtlmServer s4(none);
    s4.negotiate(neg.data(), neg.size(), chal);
    CHECK(s4.authenticate(auth.data(), auth.size()) == AuthResult::Guest);
}

TEST(smb_ntlm_hash_and_anonymous) {
    uint8_t h[16];
    ntHash("Password", h);
    CHECK_EQ(toHex(h, 16), std::string("a4f49c406510bdcab6824ee7c30fd852"));
    AuthConfig cfg;
    cfg.guestOk = true;
    NtlmServer srv(cfg);
    Bytes neg = {'N', 'T', 'L', 'M', 'S', 'S', 'P', 0, 1, 0, 0, 0, 0x15, 0x82, 0x08, 0x60};
    Bytes chal;
    CHECK(srv.negotiate(neg.data(), neg.size(), chal));
    // AUTHENTICATE with empty user, empty NT response, one-byte LM response.
    Bytes a(73, 0);
    std::memcpy(a.data(), "NTLMSSP\0", 8);
    wr32(a.data() + 8, 3);
    wr16(a.data() + 12, 1);
    wr16(a.data() + 14, 1);
    wr32(a.data() + 16, 72);
    for (int f = 20; f < 60; f += 8) wr32(a.data() + f + 4, 72);
    wr32(a.data() + 60, 0x00000801);
    CHECK(srv.authenticate(a.data(), a.size()) == AuthResult::Anonymous);
    cfg.guestOk = false;
    NtlmServer strict(cfg);
    strict.negotiate(neg.data(), neg.size(), chal);
    CHECK(strict.authenticate(a.data(), a.size()) == AuthResult::Failed);
}

TEST(smb_spnego_tokens) {
    Bytes init = SpnegoServer::initialToken();
    // [APPLICATION 0] { OID 1.3.6.1.5.5.2, [0] NegTokenInit { [0] mechTypes { NTLMSSP } } }
    CHECK_EQ(init[0], uint8_t(0x60));
    CHECK(hx(init).find("2b0601050502") != std::string::npos);
    CHECK(hx(init).find("2b06010401823702020a") != std::string::npos);
    // Client NegTokenInit carrying an NTLM NEGOTIATE gets a NegTokenResp
    // (accept-incomplete, supportedMech NTLM, CHALLENGE).
    Bytes ntlmNeg = {'N', 'T', 'L', 'M', 'S', 'S', 'P', 0, 1, 0, 0, 0, 0x35, 0x82, 0x88, 0xe2};
    Bytes mech = fromHex("300c060a2b06010401823702020a");
    Bytes tok;
    tok.push_back(0x04);
    tok.push_back(uint8_t(ntlmNeg.size()));
    tok.insert(tok.end(), ntlmNeg.begin(), ntlmNeg.end());
    Bytes body;
    body.push_back(0xa0);
    body.push_back(uint8_t(mech.size()));
    body.insert(body.end(), mech.begin(), mech.end());
    body.push_back(0xa2);
    body.push_back(uint8_t(tok.size()));
    body.insert(body.end(), tok.begin(), tok.end());
    Bytes seq = {0x30, uint8_t(body.size())};
    seq.insert(seq.end(), body.begin(), body.end());
    Bytes nti = {0xa0, uint8_t(seq.size())};
    nti.insert(nti.end(), seq.begin(), seq.end());
    Bytes oid = fromHex("06062b0601050502");
    Bytes inner = oid;
    inner.insert(inner.end(), nti.begin(), nti.end());
    Bytes client = {0x60, uint8_t(inner.size())};
    client.insert(client.end(), inner.begin(), inner.end());
    AuthConfig cfg;
    SpnegoServer sp(cfg);
    Bytes out;
    CHECK(sp.step(client.data(), client.size(), out) == AuthResult::Continue);
    CHECK_EQ(out[0], uint8_t(0xa1));
    std::string h = hx(out);
    CHECK(h.find("a0030a0101") != std::string::npos);                      // accept-incomplete
    CHECK(h.find("4e544c4d5353500002000000") != std::string::npos);        // CHALLENGE message
    // Raw NTLMSSP (no SPNEGO) is accepted too.
    SpnegoServer raw(cfg);
    CHECK(raw.step(ntlmNeg.data(), ntlmNeg.size(), out) == AuthResult::Continue);
    CHECK_EQ(rd32(out.data() + 8), 2u);
    // Garbage is refused.
    Bytes junk = {0x30, 0x03, 0x01, 0x02, 0x03};
    SpnegoServer j(cfg);
    CHECK(j.step(junk.data(), junk.size(), out) == AuthResult::Failed);
}

TEST(smb_key_derivation) {
    // Expected values computed with an independent SP 800-108 implementation.
    uint8_t sk[16], pre[64];
    for (int i = 0; i < 16; ++i) sk[i] = uint8_t(0x10 + i);
    for (int i = 0; i < 64; ++i) pre[i] = uint8_t(i * 3);
    SmbKeys k30 = deriveSmbKeys(kDialect300, kCipherAes128Ccm, sk, pre);
    CHECK_EQ(hx(k30.signing), std::string("24f1f0fdb269db9836d70efbbb97413f"));
    CHECK_EQ(hx(k30.encryption), std::string("fa192f82747e0174f720cdaea0e2f537"));
    CHECK_EQ(hx(k30.decryption), std::string("fe85e20ea4633a2437828b14d1833584"));
    SmbKeys k311 = deriveSmbKeys(kDialect311, kCipherAes256Gcm, sk, pre);
    CHECK_EQ(hx(k311.signing), std::string("11497b9985f077da26b81d11fecd7852"));
    CHECK_EQ(hx(k311.encryption), std::string("f6a9977a78844e422ae9587f301014a4128d828ed2d019379cff2923bf6fdc32"));
    SmbKeys k311b = deriveSmbKeys(kDialect311, kCipherAes128Gcm, sk, pre);
    CHECK_EQ(hx(k311b.decryption), std::string("e5257b735117bd3188a9833dfe1c5f72"));
    SmbKeys k21 = deriveSmbKeys(kDialect210, 0, sk, pre);
    CHECK_EQ(k21.signing.size(), size_t(16));
    CHECK(std::memcmp(k21.signing.data(), sk, 16) == 0);
}

namespace {
Bytes sampleMessage() {
    Bytes m(88, 0);
    wr32(m.data(), kSmb2Magic);
    m[4] = 64;
    m[12] = kRead;
    m[16] = 1;
    wr64(m.data() + 24, 0x1234);
    for (int i = 64; i < 88; ++i) m[i] = uint8_t(i);
    return m;
}
} // namespace

TEST(smb_signing_algorithms) {
    uint8_t sk[16], pre[64];
    for (int i = 0; i < 16; ++i) sk[i] = uint8_t(0x10 + i);
    for (int i = 0; i < 64; ++i) pre[i] = uint8_t(i * 3);
    SmbKeys k = deriveSmbKeys(kDialect311, kCipherAes128Gcm, sk, pre);
    Bytes m = sampleMessage();
    uint8_t sig[16];
    Signer cm;
    cm.init(kDialect311, kSignAesCmac, k.signing);
    cm.sign(m.data(), m.size(), true, sig);
    CHECK_EQ(toHex(sig, 16), std::string("7e3a66b0eab66926083324a8bb4e67a4"));
    Signer gm;
    gm.init(kDialect311, kSignAesGmac, k.signing);
    gm.sign(m.data(), m.size(), true, sig);
    CHECK_EQ(toHex(sig, 16), std::string("d667707ca911a5c4391e4474def3586f"));
    // The signature field itself does not take part.
    Bytes m2 = m;
    std::memset(m2.data() + 48, 0xee, 16);
    uint8_t sig2[16];
    gm.sign(m2.data(), m2.size(), true, sig2);
    CHECK(std::memcmp(sig, sig2, 16) == 0);
    // Client and server nonces differ for GMAC.
    gm.sign(m.data(), m.size(), false, sig2);
    CHECK(std::memcmp(sig, sig2, 16) != 0);
    Signer hm;
    hm.init(kDialect210, 0, Bytes(sk, sk + 16));
    hm.sign(m.data(), m.size(), true, sig);
    CHECK_EQ(toHex(sig, 16), std::string("de9a4b20ddebfc38929a8fb8a5e1ef0f"));
    Signer c30;
    c30.init(kDialect300, kSignAesGmac, k.signing);  // 3.0 always uses CMAC
    c30.sign(m.data(), m.size(), true, sig);
    CHECK_EQ(toHex(sig, 16), std::string("7e3a66b0eab66926083324a8bb4e67a4"));
}

TEST(smb_transform_encryption) {
    struct V {
        uint16_t cipher;
        size_t keyLen;
        const char* out;
    } vs[] = {
        {kCipherAes128Gcm, 16, "6a8a10745e3836bdc03a0f6ae2f8445a54d575f93e89330a8a78b5004e12b06052ee230883173daf1102719b428d8fa89aa345310feaec6d7fdee2c4afdb09d0bc544c49338196ed82368ecae565047db170f1912f33d785985ac5f915640bcf1ce8087d2bb4ddf6"},
        {kCipherAes128Ccm, 16, "356a67c3db327174bc338dcefa8d8ad61ae90934aeabaaa6dca66b98e306afe7447180e1aa7b90335e26cfef4991b2fb56ef26eeba6a134e96e85683f7604958b456e168f951b56eb896dec90132b34e137f19d3507bdb2d7fb68ceca476dc6b0bc301c907f649ec"},
        {kCipherAes256Gcm, 32, "5eb664a84820238950e8d041f393427a184b316f05cb02bf626587d30f7ac0de71ac591092b7426ca81c26867fab7501d27647ffaf22533d5f9c04c8097a83f9471b464862d01a7e415e0b5ea47085b0f4fdc72c74e0a2a7bcabb553c38382f59d5af9f79194cf2d"},
        {kCipherAes256Ccm, 32, "c6ab3373c5345aeba5a00e4f340ceeaf66f20ecdb152f44ee8fb35f23ee5b4e9cbcc5ed999319250c6994d2d4139257451372e1e603a71cf57e0d1b36919b2b08280a253feacde4b86d02556318c70031a0ba3df32a83dace97b8ed7a7b4f490da302500c9a7d298"},
    };
    Bytes m = sampleMessage();
    for (const V& v : vs) {
        Bytes key(v.keyLen);
        for (size_t i = 0; i < key.size(); ++i) key[i] = uint8_t(i);
        Cipher c;
        c.init(v.cipher, key);
        uint8_t nonce[16] = {};
        for (size_t i = 0; i < c.nonceLen(); ++i) nonce[i] = uint8_t(0xa0 + i);
        Bytes t = c.encrypt(nonce, 0x1122334455667788ULL, m.data(), m.size());
        CHECK_EQ(t.size(), size_t(52 + 88));
        CHECK_EQ(rd32(t.data()), kTransformMagic);
        CHECK_EQ(rd64(t.data() + 44), 0x1122334455667788ULL);
        CHECK_EQ(toHex(t.data() + 4, 16) + toHex(t.data() + 52, 88), std::string(v.out));
        Bytes plain;
        CHECK(c.decrypt(t.data(), t.size(), plain));
        CHECK(plain == m);
        t[60] ^= 1;
        CHECK(!c.decrypt(t.data(), t.size(), plain));
        t[60] ^= 1;
        t[45] ^= 1;  // session id is authenticated
        CHECK(!c.decrypt(t.data(), t.size(), plain));
    }
}

TEST(smb_security_descriptor) {
    Bytes sid;
    CHECK(appendSid(sid, "S-1-5-21-1004336348-1177238915-682003330-512"));
    CHECK_EQ(hx(sid), std::string("010500000000000515000000dcf4dc3b833d2b46828ba62800020000"));
    std::string back;
    size_t used;
    CHECK(parseSid(sid.data(), sid.size(), back, used));
    CHECK_EQ(back, std::string("S-1-5-21-1004336348-1177238915-682003330-512"));
    CHECK_EQ(used, sid.size());
    Bytes junk;
    CHECK(!appendSid(junk, "S-2-5"));
    CHECK(!appendSid(junk, "X-1-5"));

    VfsSecurity sec;
    sec.owner = "S-1-5-32-544";
    sec.group = "S-1-5-32-545";
    sec.hasDacl = true;
    sec.dacl.push_back({0, 0x3, 0x001f01ff, "S-1-1-0"});
    sec.dacl.push_back({1, 0x0, 0x00000002, "S-1-5-21-1-2-3-1001"});
    Bytes sd = encodeSecurityDescriptor(sec, vfssec::kOwner | vfssec::kGroup | vfssec::kDacl);
    CHECK_EQ(sd[0], uint8_t(1));
    CHECK_EQ(rd16(sd.data() + 2) & 0x8004, 0x8004);  // self-relative, DACL present
    VfsSecurity out;
    uint32_t present;
    CHECK(decodeSecurityDescriptor(sd.data(), sd.size(), out, present));
    CHECK_EQ(present, vfssec::kOwner | vfssec::kGroup | vfssec::kDacl);
    CHECK_EQ(out.owner, sec.owner);
    CHECK_EQ(out.group, sec.group);
    CHECK_EQ(out.dacl.size(), size_t(2));
    CHECK_EQ(out.dacl[1].sid, std::string("S-1-5-21-1-2-3-1001"));
    CHECK_EQ(out.dacl[1].type, uint8_t(1));
    CHECK_EQ(out.dacl[0].mask, 0x001f01ffu);
    // Owner only.
    Bytes o = encodeSecurityDescriptor(sec, vfssec::kOwner);
    CHECK(decodeSecurityDescriptor(o.data(), o.size(), out, present));
    CHECK_EQ(present, vfssec::kOwner);
    // Truncated input is rejected.
    CHECK(!decodeSecurityDescriptor(sd.data(), 10, out, present));
}

TEST(smb_wildcards) {
    CHECK(matchPattern("*", "anything"));
    CHECK(matchPattern("*.txt", "notes.TXT"));
    CHECK(!matchPattern("*.txt", "notes.txt.bak"));
    CHECK(matchPattern("f??.dat", "f01.dat"));
    CHECK(!matchPattern("f??.dat", "f1.dat"));
    CHECK(matchPattern("ABC", "abc"));
    CHECK(!matchPattern("ABC", "abc", false));
    CHECK(matchPattern("<.TXT", "readme.txt"));     // DOS_STAR
    CHECK(matchPattern("abc\"*", "abc"));            // DOS_DOT
    CHECK(matchPattern("a>>>", "ab"));               // DOS_QM at end
    CHECK(matchPattern("*a*b*c*", "xxaxxbxxcxx"));
    CHECK(!matchPattern("*a*b*c*", "xxcxxbxxaxx"));
    CHECK(matchPattern("Ä*", "äpfel"));             // Latin-1 folding
}

TEST(smb_client_paths) {
    std::string path, stream;
    bool data;
    uint32_t st = 0;
    CHECK(clientPathToVfs("dir\\sub\\file.txt", path, stream, data, st));
    CHECK_EQ(path, std::string("dir/sub/file.txt"));
    CHECK(stream.empty());
    CHECK(clientPathToVfs("\\file.txt:meta:$DATA", path, stream, data, st));
    CHECK_EQ(path, std::string("file.txt"));
    CHECK_EQ(stream, std::string("meta"));
    CHECK(clientPathToVfs("file.txt::$DATA", path, stream, data, st));
    CHECK(stream.empty());
    CHECK(clientPathToVfs("", path, stream, data, st));
    CHECK(path.empty());
    CHECK(!clientPathToVfs("a\\..\\b", path, stream, data, st));
    CHECK_EQ(st, st::kObjectNameInvalid);
    CHECK(!clientPathToVfs("a*b", path, stream, data, st));
    CHECK(!clientPathToVfs("a\\\\b", path, stream, data, st));
    CHECK(!clientPathToVfs("f:s:$BOGUS", path, stream, data, st));
    CHECK_EQ(parentPath("a/b/c"), std::string("a/b"));
    CHECK_EQ(baseName("a/b/c"), std::string("c"));
    CHECK_EQ(parentPath("c"), std::string());
}

TEST(smb_utf16) {
    std::string s = "h\xc3\xa9llo \xf0\x9f\x98\x80";  // héllo + U+1F600
    Bytes u = toUtf16(s);
    CHECK_EQ(u.size(), size_t(2 * 6 + 4));
    CHECK_EQ(utf16Bytes(s), u.size());
    CHECK_EQ(utf16ToUtf8(u.data(), u.size()), s);
    Bytes lone = {0x00, 0xd8, 'a', 0};  // unpaired high surrogate
    CHECK_EQ(utf16ToUtf8(lone.data(), lone.size()), std::string("\xef\xbf\xbd" "a"));
}

TEST(smb_rpc_share_enum) {
    RpcServerInfo info;
    info.serverName = "SRV";
    info.workgroup = "WG";
    info.shares = {{"data", 0, "Data share", "C:\\data"}, {"IPC$", 0x80000003, "IPC", ""}};
    RpcPipe pipe("srvsvc", [&] { return info; });
    CHECK(RpcPipe::known("\\PIPE\\srvsvc"));
    CHECK(!RpcPipe::known("lsarpc"));
    // BIND to srvsvc 3.0 with NDR.
    Bytes ndr = fromHex("045d888aeb1cc9119fe808002b10486002000000");
    Bytes srvsvc = fromHex("c84f324b7016d30112785a47bf6ee18803000000");
    Bytes bind = {5, 0, 11, 3, 0x10, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0};
    Bytes body = {0xb8, 0x10, 0xb8, 0x10, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 1, 0};
    body.insert(body.end(), srvsvc.begin(), srvsvc.end());
    body.insert(body.end(), ndr.begin(), ndr.end());
    bind.insert(bind.end(), body.begin(), body.end());
    wr16(bind.data() + 8, uint16_t(bind.size()));
    pipe.write(bind.data(), bind.size());
    Bytes ack(4096);
    size_t n = pipe.read(ack.data(), ack.size());
    CHECK(n > 24);
    CHECK_EQ(ack[2], uint8_t(12));
    // Request NetrShareEnum level 1 (opnum 15).
    Bytes stub = fromHex("0000020004000000000000000400000053005200560000000100000001000000040002000000000000000000ffffffff00000000");
    Bytes req = {5, 0, 0, 3, 0x10, 0, 0, 0, 0, 0, 0, 0, 2, 0, 0, 0};
    Bytes rb(8);
    wr32(rb.data(), uint32_t(stub.size()));
    wr16(rb.data() + 6, 15);
    req.insert(req.end(), rb.begin(), rb.end());
    req.insert(req.end(), stub.begin(), stub.end());
    wr16(req.data() + 8, uint16_t(req.size()));
    pipe.write(req.data(), req.size());
    Bytes resp(8192);
    n = pipe.read(resp.data(), resp.size());
    resp.resize(n);
    CHECK_EQ(resp[2], uint8_t(2));
    const uint8_t* s = resp.data() + 24;
    CHECK_EQ(rd32(s), 1u);       // level
    CHECK_EQ(rd32(s + 12), 2u);  // entries read
    std::string text = utf16ToUtf8(resp.data() + 24, (resp.size() - 24) & ~size_t(1));
    CHECK(text.find("data") != std::string::npos);
    CHECK(text.find("Data share") != std::string::npos);
    CHECK(text.find("IPC$") != std::string::npos);
    CHECK_EQ(rd32(resp.data() + resp.size() - 4), 0u);  // WERROR_OK
    // Unknown opnum gives a fault PDU.
    wr16(req.data() + 22, 99);
    pipe.write(req.data(), req.size());
    n = pipe.read(resp.data(), resp.size());
    CHECK_EQ(resp[2], uint8_t(3));
}

TEST(smb_memory_vfs) {
    auto fs = makeMemoryVfs("t", 1 << 20);
    VfsCreateArgs dir;
    dir.directory = true;
    std::shared_ptr<VfsFile> f;
    CHECK_EQ(fs->create("Docs", "", dir, f), 0);
    VfsCreateArgs file;
    CHECK_EQ(fs->create("Docs/Note.txt", "", file, f), 0);
    size_t w = 0, got = 0;
    CHECK_EQ(f->write(0, "hello", 5, w), 0);
    VfsAttr a;
    CHECK_EQ(fs->getattr("docs/NOTE.TXT", a), 0);  // case-insensitive
    CHECK_EQ(a.size, uint64_t(5));
    CHECK_EQ(fs->create("docs/note.txt", "", file, f), EEXIST);
    CHECK_EQ(fs->getattr("Docs/missing", a), ENOENT);
    CHECK_EQ(fs->getattr("Docs/Note.txt/x", a), ENOTDIR);
    // Streams and xattrs.
    std::shared_ptr<VfsFile> st;
    CHECK_EQ(fs->create("Docs/Note.txt", "meta", file, st), 0);
    CHECK_EQ(st->write(0, "abc", 3, w), 0);
    std::vector<VfsStreamInfo> streams;
    CHECK_EQ(fs->listStreams("Docs/Note.txt", streams), 0);
    CHECK_EQ(streams.size(), size_t(1));
    CHECK_EQ(streams[0].size, uint64_t(3));
    CHECK_EQ(fs->setXattr("Docs/Note.txt", "user.a", {1, 2, 3}), 0);
    std::vector<uint8_t> v;
    CHECK_EQ(fs->getXattr("Docs/Note.txt", "USER.A", v), 0);
    CHECK_EQ(v.size(), size_t(3));
    // Hard link, rename with and without replace.
    CHECK_EQ(fs->link("Docs/Note.txt", "Docs/Link.txt"), 0);
    CHECK_EQ(fs->getattr("Docs/Link.txt", a), 0);
    CHECK_EQ(a.nlink, 2u);
    CHECK_EQ(fs->create("Other.txt", "", file, f), 0);
    CHECK_EQ(fs->rename("Other.txt", "Docs/Note.txt", false), EEXIST);
    CHECK_EQ(fs->rename("Other.txt", "Docs/Note.txt", true), 0);
    CHECK_EQ(fs->getattr("Docs/Link.txt", a), 0);
    CHECK_EQ(a.nlink, 1u);
    CHECK_EQ(fs->rename("Docs", "Docs/inside", false), EINVAL);
    CHECK_EQ(fs->rename("Docs/Link.txt", "Docs/LINK.txt", false), 0);  // case-only rename
    // Enumeration with resume cookies.
    std::shared_ptr<VfsFile> d;
    CHECK_EQ(fs->open("Docs", "", false, d), 0);
    std::vector<VfsDirEntry> es;
    bool eof = false;
    CHECK_EQ(d->readdir(0, 1, es, eof), 0);
    CHECK_EQ(es.size(), size_t(1));
    CHECK(!eof);
    uint64_t cookie = es[0].cookie;
    std::string first = es[0].name;
    CHECK_EQ(d->readdir(cookie, 10, es, eof), 0);
    CHECK_EQ(es.size(), size_t(1));
    CHECK(eof);
    CHECK(es[0].name != first);
    // rmdir of a non-empty directory; unlink; capacity.
    CHECK_EQ(fs->rmdir("Docs"), ENOTEMPTY);
    CHECK_EQ(fs->unlink("Docs/LINK.txt"), 0);
    CHECK_EQ(fs->unlink("Docs/Note.txt"), 0);
    CHECK_EQ(fs->rmdir("Docs"), 0);
    CHECK_EQ(fs->create("big", "", file, f), 0);
    std::vector<uint8_t> big(2 << 20);
    CHECK_EQ(f->write(0, big.data(), big.size(), w), ENOSPC);
    CHECK_EQ(f->read(0, big.data(), 10, got), 0);
    CHECK_EQ(got, size_t(0));
    VfsSecurity sec;
    CHECK_EQ(fs->getSecurity("big", sec), 0);
    CHECK(sec.hasDacl);
    sec.owner = "S-1-5-21-9";
    CHECK_EQ(fs->setSecurity("big", sec, vfssec::kOwner), 0);
    VfsSecurity sec2;
    fs->getSecurity("big", sec2);
    CHECK_EQ(sec2.owner, std::string("S-1-5-21-9"));
    VfsVolumeInfo vi;
    CHECK_EQ(fs->volumeInfo(vi), 0);
    CHECK_EQ(vi.totalBytes, uint64_t(1 << 20));
}
