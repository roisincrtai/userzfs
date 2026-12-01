// crypto.h — the cryptographic primitives SMB2/3 and NTLM need.
//
// Hashes (MD4, MD5, SHA-256, SHA-512), HMAC (MD5, SHA-256), RC4, AES (block
// cipher) and the modes built on it (CMAC [RFC 4493], GCM/GMAC [SP 800-38D],
// CCM [SP 800-38C / RFC 3610]), and the SP 800-108 counter-mode KDF with
// HMAC-SHA256. Written from the cited standards. The AES block function uses
// the ARMv8 cryptographic extensions when the compiler targets them and
// portable table-driven code otherwise; GHASH uses 4-bit tables.
//
// Objects are not thread-safe; callers serialise use of one key object.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace userzfs::smb::crypto {

using Bytes = std::vector<uint8_t>;

// --- hashes ---

class Md4 {
public:
    Md4();
    void update(const void* data, size_t len);
    void final(uint8_t out[16]);
private:
    void block(const uint8_t* p);
    uint32_t m_h[4];
    uint64_t m_len = 0;
    uint8_t m_buf[64];
    size_t m_used = 0;
};

class Md5 {
public:
    Md5();
    void update(const void* data, size_t len);
    void final(uint8_t out[16]);
private:
    void block(const uint8_t* p);
    uint32_t m_h[4];
    uint64_t m_len = 0;
    uint8_t m_buf[64];
    size_t m_used = 0;
};

class Sha256 {
public:
    static constexpr size_t kBlock = 64, kDigest = 32;
    Sha256();
    void update(const void* data, size_t len);
    void final(uint8_t out[32]);
private:
    void blocks(const uint8_t* p, size_t n);
    uint32_t m_h[8];
    uint64_t m_len = 0;
    uint8_t m_buf[64];
    size_t m_used = 0;
};

class Sha512 {
public:
    static constexpr size_t kBlock = 128, kDigest = 64;
    Sha512();
    void update(const void* data, size_t len);
    void final(uint8_t out[64]);
private:
    void block(const uint8_t* p);
    uint64_t m_h[8];
    uint64_t m_len = 0;
    uint8_t m_buf[128];
    size_t m_used = 0;
};

void md4(const void* data, size_t len, uint8_t out[16]);
void md5(const void* data, size_t len, uint8_t out[16]);
void sha256(const void* data, size_t len, uint8_t out[32]);
void sha512(const void* data, size_t len, uint8_t out[64]);

// --- HMAC ---

class HmacMd5 {
public:
    HmacMd5(const void* key, size_t keyLen);
    void update(const void* data, size_t len) { m_inner.update(data, len); }
    void final(uint8_t out[16]);
private:
    Md5 m_inner, m_outer;
};

class HmacSha256 {
public:
    HmacSha256(const void* key, size_t keyLen);
    void update(const void* data, size_t len) { m_inner.update(data, len); }
    void final(uint8_t out[32]);
private:
    Sha256 m_inner, m_outer;
};

void hmacMd5(const void* key, size_t keyLen, const void* data, size_t len, uint8_t out[16]);
void hmacSha256(const void* key, size_t keyLen, const void* data, size_t len, uint8_t out[32]);

// --- RC4 ---

class Rc4 {
public:
    Rc4(const void* key, size_t keyLen);
    void process(uint8_t* data, size_t len);
private:
    uint8_t m_s[256];
    uint8_t m_i = 0, m_j = 0;
};

// --- AES ---

class Aes {
public:
    Aes() = default;
    // 16, 24 or 32 byte key; returns false for other lengths.
    bool setKey(const uint8_t* key, size_t len);
    bool valid() const { return m_rounds != 0; }
    void encryptBlock(const uint8_t in[16], uint8_t out[16]) const;
    void encryptBlocks(const uint8_t* in, uint8_t* out, size_t nblocks) const;
    // Software implementation regardless of hardware (for tests).
    void encryptBlockPortable(const uint8_t in[16], uint8_t out[16]) const;
    static bool hardwareAccelerated();
private:
    uint32_t m_rk[60] = {};
    uint8_t m_rkBytes[240] = {};  // round keys as bytes (hardware path)
    int m_rounds = 0;
};

// CMAC [RFC 4493] with any AES key size.
class AesCmac {
public:
    bool setKey(const uint8_t* key, size_t len);
    void mac(const void* data, size_t len, uint8_t out[16]) const;
    // Incremental form over several pieces.
    void mac(const void* const* parts, const size_t* lens, size_t n, uint8_t out[16]) const;
private:
    Aes m_aes;
    uint8_t m_k1[16] = {}, m_k2[16] = {};
};

// GCM [SP 800-38D] with 16-byte tags. GMAC = encrypt with no data.
class AesGcm {
public:
    bool setKey(const uint8_t* key, size_t len);
    void encrypt(const uint8_t* nonce, size_t nonceLen, const uint8_t* aad, size_t aadLen,
                 uint8_t* data, size_t len, uint8_t tag[16]) const;
    bool decrypt(const uint8_t* nonce, size_t nonceLen, const uint8_t* aad, size_t aadLen,
                 uint8_t* data, size_t len, const uint8_t tag[16]) const;
private:
    void ghash(uint8_t y[16], const uint8_t* data, size_t len) const;
    void gmul(uint8_t x[16]) const;
    void ctr(const uint8_t j0[16], uint8_t* data, size_t len) const;
    void computeTag(const uint8_t j0[16], const uint8_t* aad, size_t aadLen, const uint8_t* c, size_t len,
                    uint8_t tag[16]) const;
    void initJ0(const uint8_t* nonce, size_t nonceLen, uint8_t j0[16]) const;
    Aes m_aes;
    uint8_t m_h[16] = {};
    uint64_t m_tableHi[16] = {}, m_tableLo[16] = {};
};

// CCM [SP 800-38C] with 16-byte tags; nonce 7..13 bytes (SMB uses 11).
class AesCcm {
public:
    bool setKey(const uint8_t* key, size_t len);
    void encrypt(const uint8_t* nonce, size_t nonceLen, const uint8_t* aad, size_t aadLen,
                 uint8_t* data, size_t len, uint8_t tag[16]) const;
    bool decrypt(const uint8_t* nonce, size_t nonceLen, const uint8_t* aad, size_t aadLen,
                 uint8_t* data, size_t len, const uint8_t tag[16]) const;
private:
    void cbcMac(const uint8_t* nonce, size_t nonceLen, const uint8_t* aad, size_t aadLen,
                const uint8_t* data, size_t len, uint8_t mac[16]) const;
    void ctr(const uint8_t* nonce, size_t nonceLen, uint8_t* data, size_t len, uint8_t s0[16]) const;
    Aes m_aes;
};

// SP 800-108 KDF in counter mode, PRF HMAC-SHA256, r = 32. `label` and
// `context` are used exactly as given (include any terminating NUL).
Bytes kdfCounterSha256(const uint8_t* key, size_t keyLen, const void* label, size_t labelLen,
                       const void* context, size_t contextLen, uint32_t lengthBits);

void randomBytes(void* out, size_t len);
bool constantTimeEqual(const void* a, const void* b, size_t len);

std::string toHex(const uint8_t* p, size_t n);
Bytes fromHex(const std::string& hex);  // ignores spaces; empty on error

} // namespace userzfs::smb::crypto
