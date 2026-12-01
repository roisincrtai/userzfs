// test_smb_crypto.cpp — known-answer tests for the SMB server's crypto
// (FIPS 180-4, RFC 1320/1321/2104/4231/4493, FIPS 197, GCM spec test cases).

#include "test.h"

#include "../../smbfs/src/crypto.h"

#include <cstring>
#include <string>

using namespace userzfs::smb::crypto;

namespace {

std::string hx(const uint8_t* p, size_t n) { return toHex(p, n); }
Bytes B(const char* hex) { return fromHex(hex); }
Bytes S(const char* s) { return Bytes(s, s + std::strlen(s)); }

} // namespace

TEST(smb_crypto_md4_md5) {
    uint8_t d[16];
    md4("", 0, d);
    CHECK_EQ(hx(d, 16), std::string("31d6cfe0d16ae931b73c59d7e0c089c0"));
    md4("abc", 3, d);
    CHECK_EQ(hx(d, 16), std::string("a448017aaf21d8525fc10ae87aa6729d"));
    const char* alpha = "12345678901234567890123456789012345678901234567890123456789012345678901234567890";
    md4(alpha, std::strlen(alpha), d);
    CHECK_EQ(hx(d, 16), std::string("e33b4ddc9c38f2199c3e7b164fcc0536"));
    md5("", 0, d);
    CHECK_EQ(hx(d, 16), std::string("d41d8cd98f00b204e9800998ecf8427e"));
    md5("abc", 3, d);
    CHECK_EQ(hx(d, 16), std::string("900150983cd24fb0d6963f7d28e17f72"));
    md5(alpha, std::strlen(alpha), d);
    CHECK_EQ(hx(d, 16), std::string("57edf4a22be3c955ac49da2e2107b67a"));
}

TEST(smb_crypto_sha2) {
    uint8_t d[64];
    sha256("abc", 3, d);
    CHECK_EQ(hx(d, 32), std::string("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
    const char* m2 = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    sha256(m2, std::strlen(m2), d);
    CHECK_EQ(hx(d, 32), std::string("248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1"));
    sha512("abc", 3, d);
    CHECK_EQ(hx(d, 64), std::string("ddaf35a193617abacc417349ae20413112e6fa4e89a97ea20a9eeee64b55d39a"
                                    "2192992a274fc1a836ba3c23a3feebbd454d4423643ce80e2a9ac94fa54ca49f"));
    sha512("", 0, d);
    CHECK_EQ(hx(d, 64), std::string("cf83e1357eefb8bdf1542850d66d8007d620e4050b5715dc83f4a921d36ce9ce"
                                    "47d0d13c5d85f2b0ff8318d2877eec2f63b931bd47417a81a538327af927da3e"));
    // One million 'a' through the incremental interface, in uneven pieces.
    Sha256 h;
    std::string chunk(997, 'a');
    size_t left = 1000000;
    while (left) {
        size_t n = std::min(left, chunk.size());
        h.update(chunk.data(), n);
        left -= n;
    }
    h.final(d);
    CHECK_EQ(hx(d, 32), std::string("cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0"));
}

TEST(smb_crypto_hmac) {
    uint8_t d[32];
    Bytes k1(20, 0x0b);
    hmacSha256(k1.data(), k1.size(), "Hi There", 8, d);
    CHECK_EQ(hx(d, 32), std::string("b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7"));
    const char* m2 = "what do ya want for nothing?";
    hmacSha256("Jefe", 4, m2, std::strlen(m2), d);
    CHECK_EQ(hx(d, 32), std::string("5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843"));
    // RFC 4231 test 6: key longer than the block size.
    Bytes k6(131, 0xaa);
    const char* m6 = "Test Using Larger Than Block-Size Key - Hash Key First";
    hmacSha256(k6.data(), k6.size(), m6, std::strlen(m6), d);
    CHECK_EQ(hx(d, 32), std::string("60e431591ee0b67f0d8a26aacbf5b77f8e0bc6213728c5140546040f0ee37f54"));
    Bytes k16(16, 0x0b);
    hmacMd5(k16.data(), 16, "Hi There", 8, d);
    CHECK_EQ(hx(d, 16), std::string("9294727a3638bb1c13f48ef8158bfc9d"));
    hmacMd5("Jefe", 4, m2, std::strlen(m2), d);
    CHECK_EQ(hx(d, 16), std::string("750c783e6ab0b503eaa86e310a5db738"));
}

TEST(smb_crypto_rc4) {
    Bytes p = S("Plaintext");
    Rc4("Key", 3).process(p.data(), p.size());
    CHECK_EQ(hx(p.data(), p.size()), std::string("bbf316e8d940af0ad3"));
    Bytes q = S("pedia");
    Rc4("Wiki", 4).process(q.data(), q.size());
    CHECK_EQ(hx(q.data(), q.size()), std::string("1021bf0420"));
}

TEST(smb_crypto_aes_block) {
    Bytes pt = B("00112233445566778899aabbccddeeff");
    struct { size_t len; const char* ct; } v[] = {
        {16, "69c4e0d86a7b0430d8cdb78070b4c55a"},
        {24, "dda97ca4864cdfe06eaf70a0ec0d7191"},
        {32, "8ea2b7ca516745bfeafc49904b496089"},
    };
    for (auto& t : v) {
        Bytes key(t.len);
        for (size_t i = 0; i < t.len; ++i) key[i] = uint8_t(i);
        Aes aes;
        CHECK(aes.setKey(key.data(), key.size()));
        uint8_t out[16];
        aes.encryptBlock(pt.data(), out);
        CHECK_EQ(hx(out, 16), std::string(t.ct));
        aes.encryptBlockPortable(pt.data(), out);
        CHECK_EQ(hx(out, 16), std::string(t.ct));
        uint8_t many[16 * 9], outs[16 * 9];
        for (int i = 0; i < 9; ++i) std::memcpy(many + 16 * i, pt.data(), 16);
        aes.encryptBlocks(many, outs, 9);
        for (int i = 0; i < 9; ++i) CHECK_EQ(hx(outs + 16 * i, 16), std::string(t.ct));
    }
    Aes bad;
    CHECK(!bad.setKey(pt.data(), 15));
}

TEST(smb_crypto_aes_cmac) {
    AesCmac c;
    Bytes key = B("2b7e151628aed2a6abf7158809cf4f3c");
    CHECK(c.setKey(key.data(), key.size()));
    Bytes m = B("6bc1bee22e409f96e93d7e117393172aae2d8a571e03ac9c9eb76fac45af8e51"
                "30c81c46a35ce411e5fbc1191a0a52eff69f2445df4f9b17ad2b417be66c3710");
    uint8_t t[16];
    c.mac(m.data(), 0, t);
    CHECK_EQ(hx(t, 16), std::string("bb1d6929e95937287fa37d129b756746"));
    c.mac(m.data(), 16, t);
    CHECK_EQ(hx(t, 16), std::string("070a16b46b4d4144f79bdd9dd04a287c"));
    c.mac(m.data(), 40, t);
    CHECK_EQ(hx(t, 16), std::string("dfa66747de9ae63030ca32611497c827"));
    c.mac(m.data(), 64, t);
    CHECK_EQ(hx(t, 16), std::string("51f0bebf7e3b9d92fc49741779363cfe"));
    // Pieces give the same result as the whole.
    const void* parts[3] = {m.data(), m.data() + 7, m.data() + 33};
    size_t lens[3] = {7, 26, 31};
    c.mac(parts, lens, 3, t);
    CHECK_EQ(hx(t, 16), std::string("51f0bebf7e3b9d92fc49741779363cfe"));
}

TEST(smb_crypto_aes_gcm) {
    AesGcm g;
    Bytes zero(16, 0), iv0(12, 0);
    CHECK(g.setKey(zero.data(), 16));
    uint8_t tag[16];
    g.encrypt(iv0.data(), 12, nullptr, 0, nullptr, 0, tag);
    CHECK_EQ(hx(tag, 16), std::string("58e2fccefa7e3061367f1d57a4e7455a"));
    Bytes p(16, 0);
    g.encrypt(iv0.data(), 12, nullptr, 0, p.data(), p.size(), tag);
    CHECK_EQ(hx(p.data(), 16), std::string("0388dace60b6a392f328c2b971b2fe78"));
    CHECK_EQ(hx(tag, 16), std::string("ab6e47d42cec13bdf53a67b21257bddf"));

    Bytes pt = B("d9313225f88406e5a55909c5aff5269a86a7a9531534f7da2e4c303d8a318a72"
                 "1c3c0c95956809532fcf0e2449a6b525b16aedf5aa0de657ba637b39");
    Bytes aad = B("feedfacedeadbeeffeedfacedeadbeefabaddad2");
    Bytes iv = B("cafebabefacedbaddecaf888");
    Bytes k4 = B("feffe9928665731c6d6a8f9467308308");
    CHECK(g.setKey(k4.data(), k4.size()));
    Bytes c = pt;
    g.encrypt(iv.data(), 12, aad.data(), aad.size(), c.data(), c.size(), tag);
    CHECK_EQ(hx(c.data(), c.size()), std::string("42831ec2217774244b7221b784d0d49ce3aa212f2c02a4e035c17e2329aca12e"
                                                 "21d514b25466931c7d8f6a5aac84aa051ba30b396a0aac973d58e091"));
    CHECK_EQ(hx(tag, 16), std::string("5bc94fbc3221a5db94fae95ae7121a47"));
    CHECK(g.decrypt(iv.data(), 12, aad.data(), aad.size(), c.data(), c.size(), tag));
    CHECK(c == pt);
    tag[0] ^= 1;
    Bytes c2 = pt;
    CHECK(!g.decrypt(iv.data(), 12, aad.data(), aad.size(), c2.data(), c2.size(), tag));

    Bytes k16 = B("feffe9928665731c6d6a8f9467308308feffe9928665731c6d6a8f9467308308");
    CHECK(g.setKey(k16.data(), k16.size()));
    c = pt;
    g.encrypt(iv.data(), 12, aad.data(), aad.size(), c.data(), c.size(), tag);
    CHECK_EQ(hx(c.data(), c.size()), std::string("522dc1f099567d07f47f37a32a84427d643a8cdcbfe5c0c97598a2bd2555d1aa"
                                                 "8cb08e48590dbb3da7b08b1056828838c5f61e6393ba7a0abcc9f662"));
    CHECK_EQ(hx(tag, 16), std::string("76fc6ece0f4e1768cddf8853bb2d551b"));

    // GMAC: authenticate-only (as SMB 3.1.1 AES-GMAC signing uses it).
    Bytes k = B("000102030405060708090a0b0c0d0e0f");
    Bytes n12 = B("101112131415161718191a1b");
    Bytes msg(77);
    for (size_t i = 0; i < msg.size(); ++i) msg[i] = uint8_t(i * 7);
    CHECK(g.setKey(k.data(), k.size()));
    g.encrypt(n12.data(), 12, msg.data(), msg.size(), nullptr, 0, tag);
    CHECK_EQ(hx(tag, 16), std::string("5f306a384a186855bc1b5658c237a9c2"));
}

TEST(smb_crypto_aes_ccm) {
    // Reference values produced with an independent AES-CCM implementation
    // (16-byte tag, 11-byte nonce as SMB 3 uses).
    Bytes n = B("101112131415161718191a");
    Bytes aad(32);
    for (size_t i = 0; i < 32; ++i) aad[i] = uint8_t(0x20 + i);
    Bytes pt(77);
    for (size_t i = 0; i < pt.size(); ++i) pt[i] = uint8_t(i * 7);
    struct { size_t keyLen; const char* out; } v[] = {
        {16, "4c6873cedc9e7b9ab633af2e7638fcc7511fa6dcc34ee04e42ef30be59330033e92d9a4fbf416571806ce7aed370182e"
             "24a925376484225cc5b3a0dff8b200f809806291593a5b7d481a42ad02431777cc19e61c8dd6125bc318c91036"},
        {32, "2759e18d53e5373b574634e8b625b7f553a4b1f4f004378209fd3aac9f09416d47f073dd761d287164e1ff27f600905f"
             "cdfc40cb9216741b314a2d9d8d9aa7d9c6abe7a523f914e39600833ffa0566a12560b25ca74cc64508b69727a4"},
    };
    for (auto& t : v) {
        Bytes key(t.keyLen);
        for (size_t i = 0; i < key.size(); ++i) key[i] = uint8_t(i);
        AesCcm c;
        CHECK(c.setKey(key.data(), key.size()));
        Bytes ct = pt;
        uint8_t tag[16];
        c.encrypt(n.data(), n.size(), aad.data(), aad.size(), ct.data(), ct.size(), tag);
        std::string got = hx(ct.data(), ct.size()) + hx(tag, 16);
        CHECK_EQ(got, std::string(t.out));
        CHECK(c.decrypt(n.data(), n.size(), aad.data(), aad.size(), ct.data(), ct.size(), tag));
        CHECK(ct == pt);
        Bytes again = pt;
        c.encrypt(n.data(), n.size(), aad.data(), aad.size(), again.data(), again.size(), tag);
        aad[0] ^= 1;
        CHECK(!c.decrypt(n.data(), n.size(), aad.data(), aad.size(), again.data(), again.size(), tag));
        aad[0] ^= 1;
    }
    AesCcm c;
    Bytes key(16);
    for (size_t i = 0; i < 16; ++i) key[i] = uint8_t(i);
    c.setKey(key.data(), 16);
    uint8_t tag[16];
    c.encrypt(n.data(), n.size(), aad.data(), aad.size(), nullptr, 0, tag);
    CHECK_EQ(hx(tag, 16), std::string("9d87ba17e61320c833a70c92217c4c80"));
}

TEST(smb_crypto_kdf) {
    // SP 800-108 counter mode: two output blocks must be distinct and the
    // first 16 bytes of a 256-bit derivation differ from a 128-bit one (L is
    // part of the input).
    Bytes key(16, 0x11);
    Bytes a = kdfCounterSha256(key.data(), key.size(), "SMB2AESCMAC", 12, "SmbSign", 8, 128);
    Bytes b = kdfCounterSha256(key.data(), key.size(), "SMB2AESCMAC", 12, "SmbSign", 8, 256);
    CHECK_EQ(a.size(), size_t(16));
    CHECK_EQ(b.size(), size_t(32));
    CHECK(!std::equal(a.begin(), a.end(), b.begin()));
    // Same computation spelled out: HMAC-SHA256(K, 1 || label || 0 || ctx || L).
    Bytes in = {0, 0, 0, 1};
    const char lab[] = "SMB2AESCMAC";
    in.insert(in.end(), lab, lab + 12);
    in.push_back(0);
    const char ctx[] = "SmbSign";
    in.insert(in.end(), ctx, ctx + 8);
    in.insert(in.end(), {0, 0, 0, 128});
    uint8_t d[32];
    hmacSha256(key.data(), key.size(), in.data(), in.size(), d);
    CHECK_EQ(hx(a.data(), 16), hx(d, 16));
}

TEST(smb_crypto_hex_random) {
    CHECK_EQ(hx(fromHex("00 ff:1A").data(), 3), std::string("00ff1a"));
    CHECK(fromHex("abc").empty());
    uint8_t r1[32] = {}, r2[32] = {};
    randomBytes(r1, 32);
    randomBytes(r2, 32);
    CHECK(std::memcmp(r1, r2, 32) != 0);
}
