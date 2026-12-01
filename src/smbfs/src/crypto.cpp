// crypto.cpp — hashes, HMAC, RC4, AES and its modes, KDF (see crypto.h).

#include "crypto.h"

#include <cstring>
#include <fcntl.h>
#include <mutex>
#include <unistd.h>

#if defined(__aarch64__) && defined(__ARM_FEATURE_AES)
#include <arm_neon.h>
#define SMB_ARM_AES 1
#endif
#if defined(__APPLE__)
#include <stdlib.h>  // arc4random_buf
#elif defined(__linux__)
#include <sys/random.h>
#endif

namespace userzfs::smb::crypto {

namespace {

inline uint32_t rol32(uint32_t x, int n) { return (x << n) | (x >> (32 - n)); }
inline uint32_t ror32(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }
inline uint64_t ror64(uint64_t x, int n) { return (x >> n) | (x << (64 - n)); }
inline uint32_t le32(const uint8_t* p) { return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24; }
inline uint32_t be32(const uint8_t* p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }
inline uint64_t be64(const uint8_t* p) { return uint64_t(be32(p)) << 32 | be32(p + 4); }
inline void putBe32(uint8_t* p, uint32_t v) { p[0] = uint8_t(v >> 24); p[1] = uint8_t(v >> 16); p[2] = uint8_t(v >> 8); p[3] = uint8_t(v); }
inline void putBe64(uint8_t* p, uint64_t v) { putBe32(p, uint32_t(v >> 32)); putBe32(p + 4, uint32_t(v)); }
inline void putLe32(uint8_t* p, uint32_t v) { p[0] = uint8_t(v); p[1] = uint8_t(v >> 8); p[2] = uint8_t(v >> 16); p[3] = uint8_t(v >> 24); }

// Generic Merkle–Damgård buffering for 64-byte block hashes.
template <class F>
void mdUpdate(uint8_t* buf, size_t& used, uint64_t& total, const void* data, size_t len, size_t bs, F&& blockFn) {
    const uint8_t* p = static_cast<const uint8_t*>(data);
    total += len;
    if (used) {
        size_t take = std::min(bs - used, len);
        std::memcpy(buf + used, p, take);
        used += take;
        p += take;
        len -= take;
        if (used == bs) {
            blockFn(buf, 1);
            used = 0;
        }
    }
    if (len >= bs) {
        size_t n = len / bs;
        blockFn(p, n);
        p += n * bs;
        len -= n * bs;
    }
    if (len) {
        std::memcpy(buf, p, len);
        used = len;
    }
}

} // namespace

// ---------------------------------------------------------------------------
// MD4 (RFC 1320)

Md4::Md4() : m_h{0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476} {}

void Md4::block(const uint8_t* p) {
    uint32_t x[16];
    for (int i = 0; i < 16; ++i) x[i] = le32(p + 4 * i);
    uint32_t a = m_h[0], b = m_h[1], c = m_h[2], d = m_h[3];
    auto F = [](uint32_t x, uint32_t y, uint32_t z) { return (x & y) | (~x & z); };
    auto G = [](uint32_t x, uint32_t y, uint32_t z) { return (x & y) | (x & z) | (y & z); };
    auto H = [](uint32_t x, uint32_t y, uint32_t z) { return x ^ y ^ z; };
    static const int s1[4] = {3, 7, 11, 19}, s2[4] = {3, 5, 9, 13}, s3[4] = {3, 9, 11, 15};
    for (int i = 0; i < 16; ++i) {
        uint32_t t = a + F(b, c, d) + x[i];
        a = d; d = c; c = b; b = rol32(t, s1[i % 4]);
    }
    static const int o2[16] = {0, 4, 8, 12, 1, 5, 9, 13, 2, 6, 10, 14, 3, 7, 11, 15};
    for (int i = 0; i < 16; ++i) {
        uint32_t t = a + G(b, c, d) + x[o2[i]] + 0x5a827999;
        a = d; d = c; c = b; b = rol32(t, s2[i % 4]);
    }
    static const int o3[16] = {0, 8, 4, 12, 2, 10, 6, 14, 1, 9, 5, 13, 3, 11, 7, 15};
    for (int i = 0; i < 16; ++i) {
        uint32_t t = a + H(b, c, d) + x[o3[i]] + 0x6ed9eba1;
        a = d; d = c; c = b; b = rol32(t, s3[i % 4]);
    }
    m_h[0] += a; m_h[1] += b; m_h[2] += c; m_h[3] += d;
}

void Md4::update(const void* data, size_t len) {
    mdUpdate(m_buf, m_used, m_len, data, len, 64, [this](const uint8_t* p, size_t n) {
        for (size_t i = 0; i < n; ++i) block(p + 64 * i);
    });
}

void Md4::final(uint8_t out[16]) {
    uint64_t bits = m_len * 8;
    uint8_t pad[72] = {0x80};
    size_t padLen = (m_used < 56) ? 56 - m_used : 120 - m_used;
    uint8_t lenb[8];
    for (int i = 0; i < 8; ++i) lenb[i] = uint8_t(bits >> (8 * i));
    update(pad, padLen);
    update(lenb, 8);
    for (int i = 0; i < 4; ++i) putLe32(out + 4 * i, m_h[i]);
}

// ---------------------------------------------------------------------------
// MD5 (RFC 1321)

Md5::Md5() : m_h{0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476} {}

void Md5::block(const uint8_t* p) {
    static uint32_t K[64];
    static std::once_flag once;
    std::call_once(once, [] {
        // K[i] = floor(abs(sin(i + 1)) * 2^32), tabulated to avoid libm differences.
        static const uint32_t k[64] = {
            0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
            0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
            0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
            0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
            0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
            0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
            0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
            0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391};
        std::memcpy(K, k, sizeof(k));
    });
    static const int S[64] = {7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
                              5, 9,  14, 20, 5, 9,  14, 20, 5, 9,  14, 20, 5, 9,  14, 20,
                              4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
                              6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21};
    uint32_t m[16];
    for (int i = 0; i < 16; ++i) m[i] = le32(p + 4 * i);
    uint32_t a = m_h[0], b = m_h[1], c = m_h[2], d = m_h[3];
    for (int i = 0; i < 64; ++i) {
        uint32_t f;
        int g;
        if (i < 16) { f = (b & c) | (~b & d); g = i; }
        else if (i < 32) { f = (d & b) | (~d & c); g = (5 * i + 1) % 16; }
        else if (i < 48) { f = b ^ c ^ d; g = (3 * i + 5) % 16; }
        else { f = c ^ (b | ~d); g = (7 * i) % 16; }
        uint32_t t = d;
        d = c;
        c = b;
        b = b + rol32(a + f + K[i] + m[g], S[i]);
        a = t;
    }
    m_h[0] += a; m_h[1] += b; m_h[2] += c; m_h[3] += d;
}

void Md5::update(const void* data, size_t len) {
    mdUpdate(m_buf, m_used, m_len, data, len, 64, [this](const uint8_t* p, size_t n) {
        for (size_t i = 0; i < n; ++i) block(p + 64 * i);
    });
}

void Md5::final(uint8_t out[16]) {
    uint64_t bits = m_len * 8;
    uint8_t pad[72] = {0x80};
    size_t padLen = (m_used < 56) ? 56 - m_used : 120 - m_used;
    uint8_t lenb[8];
    for (int i = 0; i < 8; ++i) lenb[i] = uint8_t(bits >> (8 * i));
    update(pad, padLen);
    update(lenb, 8);
    for (int i = 0; i < 4; ++i) putLe32(out + 4 * i, m_h[i]);
}

// ---------------------------------------------------------------------------
// SHA-256 / SHA-512 (FIPS 180-4)

namespace {
const uint32_t kSha256K[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};

const uint64_t kSha512K[80] = {
    0x428a2f98d728ae22ULL, 0x7137449123ef65cdULL, 0xb5c0fbcfec4d3b2fULL, 0xe9b5dba58189dbbcULL,
    0x3956c25bf348b538ULL, 0x59f111f1b605d019ULL, 0x923f82a4af194f9bULL, 0xab1c5ed5da6d8118ULL,
    0xd807aa98a3030242ULL, 0x12835b0145706fbeULL, 0x243185be4ee4b28cULL, 0x550c7dc3d5ffb4e2ULL,
    0x72be5d74f27b896fULL, 0x80deb1fe3b1696b1ULL, 0x9bdc06a725c71235ULL, 0xc19bf174cf692694ULL,
    0xe49b69c19ef14ad2ULL, 0xefbe4786384f25e3ULL, 0x0fc19dc68b8cd5b5ULL, 0x240ca1cc77ac9c65ULL,
    0x2de92c6f592b0275ULL, 0x4a7484aa6ea6e483ULL, 0x5cb0a9dcbd41fbd4ULL, 0x76f988da831153b5ULL,
    0x983e5152ee66dfabULL, 0xa831c66d2db43210ULL, 0xb00327c898fb213fULL, 0xbf597fc7beef0ee4ULL,
    0xc6e00bf33da88fc2ULL, 0xd5a79147930aa725ULL, 0x06ca6351e003826fULL, 0x142929670a0e6e70ULL,
    0x27b70a8546d22ffcULL, 0x2e1b21385c26c926ULL, 0x4d2c6dfc5ac42aedULL, 0x53380d139d95b3dfULL,
    0x650a73548baf63deULL, 0x766a0abb3c77b2a8ULL, 0x81c2c92e47edaee6ULL, 0x92722c851482353bULL,
    0xa2bfe8a14cf10364ULL, 0xa81a664bbc423001ULL, 0xc24b8b70d0f89791ULL, 0xc76c51a30654be30ULL,
    0xd192e819d6ef5218ULL, 0xd69906245565a910ULL, 0xf40e35855771202aULL, 0x106aa07032bbd1b8ULL,
    0x19a4c116b8d2d0c8ULL, 0x1e376c085141ab53ULL, 0x2748774cdf8eeb99ULL, 0x34b0bcb5e19b48a8ULL,
    0x391c0cb3c5c95a63ULL, 0x4ed8aa4ae3418acbULL, 0x5b9cca4f7763e373ULL, 0x682e6ff3d6b2b8a3ULL,
    0x748f82ee5defb2fcULL, 0x78a5636f43172f60ULL, 0x84c87814a1f0ab72ULL, 0x8cc702081a6439ecULL,
    0x90befffa23631e28ULL, 0xa4506cebde82bde9ULL, 0xbef9a3f7b2c67915ULL, 0xc67178f2e372532bULL,
    0xca273eceea26619cULL, 0xd186b8c721c0c207ULL, 0xeada7dd6cde0eb1eULL, 0xf57d4f7fee6ed178ULL,
    0x06f067aa72176fbaULL, 0x0a637dc5a2c898a6ULL, 0x113f9804bef90daeULL, 0x1b710b35131c471bULL,
    0x28db77f523047d84ULL, 0x32caab7b40c72493ULL, 0x3c9ebe0a15c9bebcULL, 0x431d67c49c100d4cULL,
    0x4cc5d4becb3e42b6ULL, 0x597f299cfc657e2aULL, 0x5fcb6fab3ad6faecULL, 0x6c44198c4a475817ULL};
} // namespace

Sha256::Sha256() : m_h{0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19} {}

void Sha256::blocks(const uint8_t* p, size_t n) {
    for (size_t blk = 0; blk < n; ++blk, p += 64) {
        uint32_t w[64];
        for (int i = 0; i < 16; ++i) w[i] = be32(p + 4 * i);
        for (int i = 16; i < 64; ++i) {
            uint32_t s0 = ror32(w[i - 15], 7) ^ ror32(w[i - 15], 18) ^ (w[i - 15] >> 3);
            uint32_t s1 = ror32(w[i - 2], 17) ^ ror32(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t a = m_h[0], b = m_h[1], c = m_h[2], d = m_h[3], e = m_h[4], f = m_h[5], g = m_h[6], h = m_h[7];
        for (int i = 0; i < 64; ++i) {
            uint32_t S1 = ror32(e, 6) ^ ror32(e, 11) ^ ror32(e, 25);
            uint32_t ch = (e & f) ^ (~e & g);
            uint32_t t1 = h + S1 + ch + kSha256K[i] + w[i];
            uint32_t S0 = ror32(a, 2) ^ ror32(a, 13) ^ ror32(a, 22);
            uint32_t mj = (a & b) ^ (a & c) ^ (b & c);
            uint32_t t2 = S0 + mj;
            h = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
        }
        m_h[0] += a; m_h[1] += b; m_h[2] += c; m_h[3] += d; m_h[4] += e; m_h[5] += f; m_h[6] += g; m_h[7] += h;
    }
}

void Sha256::update(const void* data, size_t len) {
    mdUpdate(m_buf, m_used, m_len, data, len, 64, [this](const uint8_t* p, size_t n) { blocks(p, n); });
}

void Sha256::final(uint8_t out[32]) {
    uint64_t bits = m_len * 8;
    uint8_t pad[72] = {0x80};
    size_t padLen = (m_used < 56) ? 56 - m_used : 120 - m_used;
    uint8_t lenb[8];
    putBe64(lenb, bits);
    update(pad, padLen);
    update(lenb, 8);
    for (int i = 0; i < 8; ++i) putBe32(out + 4 * i, m_h[i]);
}

Sha512::Sha512()
    : m_h{0x6a09e667f3bcc908ULL, 0xbb67ae8584caa73bULL, 0x3c6ef372fe94f82bULL, 0xa54ff53a5f1d36f1ULL,
          0x510e527fade682d1ULL, 0x9b05688c2b3e6c1fULL, 0x1f83d9abfb41bd6bULL, 0x5be0cd19137e2179ULL} {}

void Sha512::block(const uint8_t* p) {
    uint64_t w[80];
    for (int i = 0; i < 16; ++i) w[i] = be64(p + 8 * i);
    for (int i = 16; i < 80; ++i) {
        uint64_t s0 = ror64(w[i - 15], 1) ^ ror64(w[i - 15], 8) ^ (w[i - 15] >> 7);
        uint64_t s1 = ror64(w[i - 2], 19) ^ ror64(w[i - 2], 61) ^ (w[i - 2] >> 6);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint64_t a = m_h[0], b = m_h[1], c = m_h[2], d = m_h[3], e = m_h[4], f = m_h[5], g = m_h[6], h = m_h[7];
    for (int i = 0; i < 80; ++i) {
        uint64_t S1 = ror64(e, 14) ^ ror64(e, 18) ^ ror64(e, 41);
        uint64_t ch = (e & f) ^ (~e & g);
        uint64_t t1 = h + S1 + ch + kSha512K[i] + w[i];
        uint64_t S0 = ror64(a, 28) ^ ror64(a, 34) ^ ror64(a, 39);
        uint64_t mj = (a & b) ^ (a & c) ^ (b & c);
        uint64_t t2 = S0 + mj;
        h = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
    }
    m_h[0] += a; m_h[1] += b; m_h[2] += c; m_h[3] += d; m_h[4] += e; m_h[5] += f; m_h[6] += g; m_h[7] += h;
}

void Sha512::update(const void* data, size_t len) {
    mdUpdate(m_buf, m_used, m_len, data, len, 128, [this](const uint8_t* p, size_t n) {
        for (size_t i = 0; i < n; ++i) block(p + 128 * i);
    });
}

void Sha512::final(uint8_t out[64]) {
    uint64_t bits = m_len * 8;
    uint8_t pad[144] = {0x80};
    size_t padLen = (m_used < 112) ? 112 - m_used : 240 - m_used;
    uint8_t lenb[16] = {};
    putBe64(lenb + 8, bits);
    update(pad, padLen);
    update(lenb, 16);
    for (int i = 0; i < 8; ++i) putBe64(out + 8 * i, m_h[i]);
}

void md4(const void* d, size_t n, uint8_t out[16]) { Md4 h; h.update(d, n); h.final(out); }
void md5(const void* d, size_t n, uint8_t out[16]) { Md5 h; h.update(d, n); h.final(out); }
void sha256(const void* d, size_t n, uint8_t out[32]) { Sha256 h; h.update(d, n); h.final(out); }
void sha512(const void* d, size_t n, uint8_t out[64]) { Sha512 h; h.update(d, n); h.final(out); }

// ---------------------------------------------------------------------------
// HMAC (RFC 2104)

HmacMd5::HmacMd5(const void* key, size_t keyLen) {
    uint8_t k[64] = {};
    if (keyLen > 64) md5(key, keyLen, k);
    else std::memcpy(k, key, keyLen);
    uint8_t ipad[64], opad[64];
    for (int i = 0; i < 64; ++i) { ipad[i] = k[i] ^ 0x36; opad[i] = k[i] ^ 0x5c; }
    m_inner.update(ipad, 64);
    m_outer.update(opad, 64);
}

void HmacMd5::final(uint8_t out[16]) {
    uint8_t ih[16];
    m_inner.final(ih);
    m_outer.update(ih, 16);
    m_outer.final(out);
}

HmacSha256::HmacSha256(const void* key, size_t keyLen) {
    uint8_t k[64] = {};
    if (keyLen > 64) sha256(key, keyLen, k);
    else std::memcpy(k, key, keyLen);
    uint8_t ipad[64], opad[64];
    for (int i = 0; i < 64; ++i) { ipad[i] = k[i] ^ 0x36; opad[i] = k[i] ^ 0x5c; }
    m_inner.update(ipad, 64);
    m_outer.update(opad, 64);
}

void HmacSha256::final(uint8_t out[32]) {
    uint8_t ih[32];
    m_inner.final(ih);
    m_outer.update(ih, 32);
    m_outer.final(out);
}

void hmacMd5(const void* key, size_t keyLen, const void* data, size_t len, uint8_t out[16]) {
    HmacMd5 h(key, keyLen);
    h.update(data, len);
    h.final(out);
}

void hmacSha256(const void* key, size_t keyLen, const void* data, size_t len, uint8_t out[32]) {
    HmacSha256 h(key, keyLen);
    h.update(data, len);
    h.final(out);
}

// ---------------------------------------------------------------------------
// RC4

Rc4::Rc4(const void* key, size_t keyLen) {
    const uint8_t* k = static_cast<const uint8_t*>(key);
    for (int i = 0; i < 256; ++i) m_s[i] = uint8_t(i);
    uint8_t j = 0;
    for (int i = 0; i < 256; ++i) {
        j = uint8_t(j + m_s[i] + k[i % keyLen]);
        std::swap(m_s[i], m_s[j]);
    }
}

void Rc4::process(uint8_t* data, size_t len) {
    for (size_t n = 0; n < len; ++n) {
        m_i = uint8_t(m_i + 1);
        m_j = uint8_t(m_j + m_s[m_i]);
        std::swap(m_s[m_i], m_s[m_j]);
        data[n] ^= m_s[uint8_t(m_s[m_i] + m_s[m_j])];
    }
}

// ---------------------------------------------------------------------------
// AES (FIPS 197)

namespace {

struct AesTables {
    uint8_t sbox[256];
    uint32_t te[4][256];
    AesTables() {
        // S-box from the multiplicative inverse in GF(2^8) and the affine map.
        uint8_t p = 1, q = 1;
        do {
            p = uint8_t(p ^ (p << 1) ^ ((p & 0x80) ? 0x1b : 0));
            q ^= uint8_t(q << 1);
            q ^= uint8_t(q << 2);
            q ^= uint8_t(q << 4);
            if (q & 0x80) q ^= 0x09;
            uint8_t x = uint8_t(q ^ rol8(q, 1) ^ rol8(q, 2) ^ rol8(q, 3) ^ rol8(q, 4));
            sbox[p] = uint8_t(x ^ 0x63);
        } while (p != 1);
        sbox[0] = 0x63;
        for (int i = 0; i < 256; ++i) {
            uint8_t s = sbox[i];
            uint8_t s2 = xt(s), s3 = uint8_t(s2 ^ s);
            uint32_t w = uint32_t(s2) << 24 | uint32_t(s) << 16 | uint32_t(s) << 8 | s3;
            te[0][i] = w;
            te[1][i] = ror32(w, 8);
            te[2][i] = ror32(w, 16);
            te[3][i] = ror32(w, 24);
        }
    }
    static uint8_t rol8(uint8_t x, int n) { return uint8_t((x << n) | (x >> (8 - n))); }
    static uint8_t xt(uint8_t x) { return uint8_t((x << 1) ^ ((x & 0x80) ? 0x1b : 0)); }
};

const AesTables& aesTables() {
    static const AesTables t;
    return t;
}

} // namespace

bool Aes::hardwareAccelerated() {
#ifdef SMB_ARM_AES
    return true;
#else
    return false;
#endif
}

bool Aes::setKey(const uint8_t* key, size_t len) {
    const AesTables& T = aesTables();
    int nk;
    if (len == 16) { nk = 4; m_rounds = 10; }
    else if (len == 24) { nk = 6; m_rounds = 12; }
    else if (len == 32) { nk = 8; m_rounds = 14; }
    else { m_rounds = 0; return false; }
    int total = 4 * (m_rounds + 1);
    for (int i = 0; i < nk; ++i) m_rk[i] = be32(key + 4 * i);
    uint8_t rcon = 1;
    for (int i = nk; i < total; ++i) {
        uint32_t t = m_rk[i - 1];
        if (i % nk == 0) {
            t = rol32(t, 8);
            t = uint32_t(T.sbox[t >> 24]) << 24 | uint32_t(T.sbox[(t >> 16) & 0xff]) << 16 |
                uint32_t(T.sbox[(t >> 8) & 0xff]) << 8 | T.sbox[t & 0xff];
            t ^= uint32_t(rcon) << 24;
            rcon = AesTables::xt(rcon);
        } else if (nk > 6 && i % nk == 4) {
            t = uint32_t(T.sbox[t >> 24]) << 24 | uint32_t(T.sbox[(t >> 16) & 0xff]) << 16 |
                uint32_t(T.sbox[(t >> 8) & 0xff]) << 8 | T.sbox[t & 0xff];
        }
        m_rk[i] = m_rk[i - nk] ^ t;
    }
    for (int i = 0; i < total; ++i) putBe32(m_rkBytes + 4 * i, m_rk[i]);
    return true;
}

void Aes::encryptBlockPortable(const uint8_t in[16], uint8_t out[16]) const {
    const AesTables& T = aesTables();
    uint32_t s0 = be32(in) ^ m_rk[0], s1 = be32(in + 4) ^ m_rk[1], s2 = be32(in + 8) ^ m_rk[2],
             s3 = be32(in + 12) ^ m_rk[3];
    const uint32_t* rk = m_rk + 4;
    for (int r = 1; r < m_rounds; ++r, rk += 4) {
        uint32_t t0 = T.te[0][s0 >> 24] ^ T.te[1][(s1 >> 16) & 0xff] ^ T.te[2][(s2 >> 8) & 0xff] ^ T.te[3][s3 & 0xff] ^ rk[0];
        uint32_t t1 = T.te[0][s1 >> 24] ^ T.te[1][(s2 >> 16) & 0xff] ^ T.te[2][(s3 >> 8) & 0xff] ^ T.te[3][s0 & 0xff] ^ rk[1];
        uint32_t t2 = T.te[0][s2 >> 24] ^ T.te[1][(s3 >> 16) & 0xff] ^ T.te[2][(s0 >> 8) & 0xff] ^ T.te[3][s1 & 0xff] ^ rk[2];
        uint32_t t3 = T.te[0][s3 >> 24] ^ T.te[1][(s0 >> 16) & 0xff] ^ T.te[2][(s1 >> 8) & 0xff] ^ T.te[3][s2 & 0xff] ^ rk[3];
        s0 = t0; s1 = t1; s2 = t2; s3 = t3;
    }
    auto last = [&](uint32_t a, uint32_t b, uint32_t c, uint32_t d, uint32_t k) {
        return (uint32_t(T.sbox[a >> 24]) << 24 | uint32_t(T.sbox[(b >> 16) & 0xff]) << 16 |
                uint32_t(T.sbox[(c >> 8) & 0xff]) << 8 | T.sbox[d & 0xff]) ^ k;
    };
    putBe32(out, last(s0, s1, s2, s3, rk[0]));
    putBe32(out + 4, last(s1, s2, s3, s0, rk[1]));
    putBe32(out + 8, last(s2, s3, s0, s1, rk[2]));
    putBe32(out + 12, last(s3, s0, s1, s2, rk[3]));
}

void Aes::encryptBlock(const uint8_t in[16], uint8_t out[16]) const {
#ifdef SMB_ARM_AES
    uint8x16_t b = vld1q_u8(in);
    for (int r = 0; r < m_rounds - 1; ++r) b = vaesmcq_u8(vaeseq_u8(b, vld1q_u8(m_rkBytes + 16 * r)));
    b = vaeseq_u8(b, vld1q_u8(m_rkBytes + 16 * (m_rounds - 1)));
    b = veorq_u8(b, vld1q_u8(m_rkBytes + 16 * m_rounds));
    vst1q_u8(out, b);
#else
    encryptBlockPortable(in, out);
#endif
}

void Aes::encryptBlocks(const uint8_t* in, uint8_t* out, size_t n) const {
#ifdef SMB_ARM_AES
    uint8x16_t rk[15];
    for (int r = 0; r <= m_rounds; ++r) rk[r] = vld1q_u8(m_rkBytes + 16 * r);
    size_t i = 0;
    for (; i + 4 <= n; i += 4) {
        uint8x16_t b0 = vld1q_u8(in + 16 * i), b1 = vld1q_u8(in + 16 * i + 16), b2 = vld1q_u8(in + 16 * i + 32),
                   b3 = vld1q_u8(in + 16 * i + 48);
        for (int r = 0; r < m_rounds - 1; ++r) {
            b0 = vaesmcq_u8(vaeseq_u8(b0, rk[r]));
            b1 = vaesmcq_u8(vaeseq_u8(b1, rk[r]));
            b2 = vaesmcq_u8(vaeseq_u8(b2, rk[r]));
            b3 = vaesmcq_u8(vaeseq_u8(b3, rk[r]));
        }
        b0 = veorq_u8(vaeseq_u8(b0, rk[m_rounds - 1]), rk[m_rounds]);
        b1 = veorq_u8(vaeseq_u8(b1, rk[m_rounds - 1]), rk[m_rounds]);
        b2 = veorq_u8(vaeseq_u8(b2, rk[m_rounds - 1]), rk[m_rounds]);
        b3 = veorq_u8(vaeseq_u8(b3, rk[m_rounds - 1]), rk[m_rounds]);
        vst1q_u8(out + 16 * i, b0);
        vst1q_u8(out + 16 * i + 16, b1);
        vst1q_u8(out + 16 * i + 32, b2);
        vst1q_u8(out + 16 * i + 48, b3);
    }
    for (; i < n; ++i) encryptBlock(in + 16 * i, out + 16 * i);
#else
    for (size_t i = 0; i < n; ++i) encryptBlockPortable(in + 16 * i, out + 16 * i);
#endif
}

// ---------------------------------------------------------------------------
// AES-CMAC (RFC 4493)

namespace {
void dbl(uint8_t b[16]) {
    uint8_t carry = b[0] & 0x80;
    for (int i = 0; i < 15; ++i) b[i] = uint8_t((b[i] << 1) | (b[i + 1] >> 7));
    b[15] = uint8_t(b[15] << 1);
    if (carry) b[15] ^= 0x87;
}
inline void xor16(uint8_t* a, const uint8_t* b) {
    for (int i = 0; i < 16; ++i) a[i] ^= b[i];
}
} // namespace

bool AesCmac::setKey(const uint8_t* key, size_t len) {
    if (!m_aes.setKey(key, len)) return false;
    uint8_t zero[16] = {}, l[16];
    m_aes.encryptBlock(zero, l);
    std::memcpy(m_k1, l, 16);
    dbl(m_k1);
    std::memcpy(m_k2, m_k1, 16);
    dbl(m_k2);
    return true;
}

void AesCmac::mac(const void* data, size_t len, uint8_t out[16]) const {
    const void* parts[1] = {data};
    size_t lens[1] = {len};
    mac(parts, lens, 1, out);
}

void AesCmac::mac(const void* const* parts, const size_t* lens, size_t n, uint8_t out[16]) const {
    size_t total = 0;
    for (size_t i = 0; i < n; ++i) total += lens[i];
    uint8_t x[16] = {}, blk[16];
    size_t have = 0;   // bytes in blk
    size_t seen = 0;   // bytes consumed so far
    for (size_t pi = 0; pi < n; ++pi) {
        const uint8_t* p = static_cast<const uint8_t*>(parts[pi]);
        size_t len = lens[pi];
        while (len > 0) {
            if (have == 16) {
                // A full block that is not the last one.
                xor16(x, blk);
                m_aes.encryptBlock(x, x);
                have = 0;
            }
            // Fast path: whole blocks strictly before the final block.
            if (have == 0) {
                while (len > 16 && seen + 16 < total) {
                    xor16(x, p);
                    m_aes.encryptBlock(x, x);
                    p += 16;
                    len -= 16;
                    seen += 16;
                }
            }
            size_t take = std::min<size_t>(16 - have, len);
            std::memcpy(blk + have, p, take);
            have += take;
            p += take;
            len -= take;
            seen += take;
        }
    }
    if (have == 16) {
        xor16(blk, m_k1);
    } else {
        blk[have] = 0x80;
        for (size_t i = have + 1; i < 16; ++i) blk[i] = 0;
        xor16(blk, m_k2);
    }
    xor16(x, blk);
    m_aes.encryptBlock(x, out);
}

// ---------------------------------------------------------------------------
// AES-GCM (SP 800-38D)

namespace {
inline void inc32(uint8_t ctr[16]) {
    uint32_t c = be32(ctr + 12) + 1;
    putBe32(ctr + 12, c);
}
} // namespace

bool AesGcm::setKey(const uint8_t* key, size_t len) {
    if (!m_aes.setKey(key, len)) return false;
    uint8_t zero[16] = {};
    m_aes.encryptBlock(zero, m_h);
    // 4-bit multiplication table: T[8] = H, T[4] = H·x, T[2] = H·x², T[1] = H·x³.
    uint64_t hh = be64(m_h), hl = be64(m_h + 8);
    m_tableHi[0] = m_tableLo[0] = 0;
    m_tableHi[8] = hh;
    m_tableLo[8] = hl;
    for (int i = 4; i > 0; i >>= 1) {
        uint64_t h = m_tableHi[i * 2], l = m_tableLo[i * 2];
        uint64_t carry = l & 1;
        l = (l >> 1) | (h << 63);
        h >>= 1;
        if (carry) h ^= 0xe100000000000000ULL;
        m_tableHi[i] = h;
        m_tableLo[i] = l;
    }
    for (int i = 2; i < 16; i <<= 1)
        for (int j = 1; j < i; ++j) {
            m_tableHi[i + j] = m_tableHi[i] ^ m_tableHi[j];
            m_tableLo[i + j] = m_tableLo[i] ^ m_tableLo[j];
        }
    return true;
}

void AesGcm::gmul(uint8_t x[16]) const {
    // Reduction of the four bits shifted out by a multiply by x^4.
    static const struct Rtab {
        uint64_t v[16];
        Rtab() {
            for (unsigned r = 0; r < 16; ++r) {
                uint64_t h = 0, l = r;
                for (int k = 0; k < 4; ++k) {
                    uint64_t carry = l & 1;
                    l = (l >> 1) | (h << 63);
                    h >>= 1;
                    if (carry) h ^= 0xe100000000000000ULL;
                }
                v[r] = h;
            }
        }
    } R;
    uint64_t zh = 0, zl = 0;
    for (int i = 15; i >= 0; --i) {
        for (int half = 0; half < 2; ++half) {
            unsigned nib = half == 0 ? (x[i] & 0x0f) : (x[i] >> 4);
            unsigned rem = unsigned(zl & 0x0f);
            zl = (zl >> 4) | (zh << 60);
            zh = (zh >> 4) ^ R.v[rem];
            zh ^= m_tableHi[nib];
            zl ^= m_tableLo[nib];
        }
    }
    putBe64(x, zh);
    putBe64(x + 8, zl);
}

void AesGcm::ghash(uint8_t y[16], const uint8_t* data, size_t len) const {
    while (len >= 16) {
        xor16(y, data);
        gmul(y);
        data += 16;
        len -= 16;
    }
    if (len) {
        uint8_t blk[16] = {};
        std::memcpy(blk, data, len);
        xor16(y, blk);
        gmul(y);
    }
}

void AesGcm::initJ0(const uint8_t* nonce, size_t nonceLen, uint8_t j0[16]) const {
    if (nonceLen == 12) {
        std::memcpy(j0, nonce, 12);
        j0[12] = j0[13] = j0[14] = 0;
        j0[15] = 1;
        return;
    }
    std::memset(j0, 0, 16);
    ghash(j0, nonce, nonceLen);
    uint8_t lenBlk[16] = {};
    putBe64(lenBlk + 8, uint64_t(nonceLen) * 8);
    ghash(j0, lenBlk, 16);
}

void AesGcm::ctr(const uint8_t j0[16], uint8_t* data, size_t len) const {
    uint8_t cb[16];
    std::memcpy(cb, j0, 16);
    constexpr size_t kBatch = 32;
    uint8_t ctrs[16 * kBatch], ks[16 * kBatch];
    while (len > 0) {
        size_t nb = std::min(kBatch, (len + 15) / 16);
        for (size_t i = 0; i < nb; ++i) {
            inc32(cb);
            std::memcpy(ctrs + 16 * i, cb, 16);
        }
        m_aes.encryptBlocks(ctrs, ks, nb);
        size_t take = std::min(len, nb * 16);
        for (size_t i = 0; i < take; ++i) data[i] ^= ks[i];
        data += take;
        len -= take;
    }
}

void AesGcm::computeTag(const uint8_t j0[16], const uint8_t* aad, size_t aadLen, const uint8_t* c, size_t len,
                        uint8_t tag[16]) const {
    uint8_t s[16] = {};
    ghash(s, aad, aadLen);
    ghash(s, c, len);
    uint8_t lenBlk[16];
    putBe64(lenBlk, uint64_t(aadLen) * 8);
    putBe64(lenBlk + 8, uint64_t(len) * 8);
    ghash(s, lenBlk, 16);
    uint8_t ej0[16];
    m_aes.encryptBlock(j0, ej0);
    for (int i = 0; i < 16; ++i) tag[i] = s[i] ^ ej0[i];
}

void AesGcm::encrypt(const uint8_t* nonce, size_t nonceLen, const uint8_t* aad, size_t aadLen, uint8_t* data,
                     size_t len, uint8_t tag[16]) const {
    uint8_t j0[16];
    initJ0(nonce, nonceLen, j0);
    ctr(j0, data, len);
    computeTag(j0, aad, aadLen, data, len, tag);
}

bool AesGcm::decrypt(const uint8_t* nonce, size_t nonceLen, const uint8_t* aad, size_t aadLen, uint8_t* data,
                     size_t len, const uint8_t tag[16]) const {
    uint8_t j0[16], t[16];
    initJ0(nonce, nonceLen, j0);
    computeTag(j0, aad, aadLen, data, len, t);
    if (!constantTimeEqual(t, tag, 16)) return false;
    ctr(j0, data, len);
    return true;
}

// ---------------------------------------------------------------------------
// AES-CCM (SP 800-38C), tag length 16

bool AesCcm::setKey(const uint8_t* key, size_t len) { return m_aes.setKey(key, len); }

void AesCcm::cbcMac(const uint8_t* nonce, size_t nonceLen, const uint8_t* aad, size_t aadLen, const uint8_t* data,
                    size_t len, uint8_t mac[16]) const {
    size_t q = 15 - nonceLen;
    uint8_t b[16] = {};
    b[0] = uint8_t((aadLen ? 0x40 : 0) | (((16 - 2) / 2) << 3) | (q - 1));
    std::memcpy(b + 1, nonce, nonceLen);
    uint64_t l = len;
    for (size_t i = 0; i < q; ++i) {
        b[15 - i] = uint8_t(l);
        l >>= 8;
    }
    uint8_t x[16];
    m_aes.encryptBlock(b, x);
    if (aadLen) {
        uint8_t blk[16] = {};
        size_t hdr;
        if (aadLen < 0xff00) {
            blk[0] = uint8_t(aadLen >> 8);
            blk[1] = uint8_t(aadLen);
            hdr = 2;
        } else {
            blk[0] = 0xff;
            blk[1] = 0xfe;
            putBe32(blk + 2, uint32_t(aadLen));
            hdr = 6;
        }
        size_t take = std::min(16 - hdr, aadLen);
        std::memcpy(blk + hdr, aad, take);
        xor16(x, blk);
        m_aes.encryptBlock(x, x);
        size_t off = take;
        while (off < aadLen) {
            uint8_t a[16] = {};
            size_t t = std::min<size_t>(16, aadLen - off);
            std::memcpy(a, aad + off, t);
            xor16(x, a);
            m_aes.encryptBlock(x, x);
            off += t;
        }
    }
    size_t off = 0;
    while (off + 16 <= len) {
        xor16(x, data + off);
        m_aes.encryptBlock(x, x);
        off += 16;
    }
    if (off < len) {
        uint8_t a[16] = {};
        std::memcpy(a, data + off, len - off);
        xor16(x, a);
        m_aes.encryptBlock(x, x);
    }
    std::memcpy(mac, x, 16);
}

void AesCcm::ctr(const uint8_t* nonce, size_t nonceLen, uint8_t* data, size_t len, uint8_t s0[16]) const {
    size_t q = 15 - nonceLen;
    uint8_t a[16] = {};
    a[0] = uint8_t(q - 1);
    std::memcpy(a + 1, nonce, nonceLen);
    m_aes.encryptBlock(a, s0);
    constexpr size_t kBatch = 32;
    uint8_t ctrs[16 * kBatch], ks[16 * kBatch];
    uint64_t counter = 1;
    while (len > 0) {
        size_t nb = std::min(kBatch, (len + 15) / 16);
        for (size_t i = 0; i < nb; ++i) {
            uint8_t* c = ctrs + 16 * i;
            std::memcpy(c, a, 16);
            uint64_t v = counter++;
            for (size_t k = 0; k < q; ++k) {
                c[15 - k] = uint8_t(v);
                v >>= 8;
            }
        }
        m_aes.encryptBlocks(ctrs, ks, nb);
        size_t take = std::min(len, nb * 16);
        for (size_t i = 0; i < take; ++i) data[i] ^= ks[i];
        data += take;
        len -= take;
    }
}

void AesCcm::encrypt(const uint8_t* nonce, size_t nonceLen, const uint8_t* aad, size_t aadLen, uint8_t* data,
                     size_t len, uint8_t tag[16]) const {
    uint8_t mac[16], s0[16];
    cbcMac(nonce, nonceLen, aad, aadLen, data, len, mac);
    ctr(nonce, nonceLen, data, len, s0);
    for (int i = 0; i < 16; ++i) tag[i] = mac[i] ^ s0[i];
}

bool AesCcm::decrypt(const uint8_t* nonce, size_t nonceLen, const uint8_t* aad, size_t aadLen, uint8_t* data,
                     size_t len, const uint8_t tag[16]) const {
    uint8_t mac[16], s0[16], t[16];
    ctr(nonce, nonceLen, data, len, s0);
    cbcMac(nonce, nonceLen, aad, aadLen, data, len, mac);
    for (int i = 0; i < 16; ++i) t[i] = mac[i] ^ s0[i];
    if (!constantTimeEqual(t, tag, 16)) {
        uint8_t dummy[16];
        ctr(nonce, nonceLen, data, len, dummy);  // restore the ciphertext
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// KDF, random, helpers

Bytes kdfCounterSha256(const uint8_t* key, size_t keyLen, const void* label, size_t labelLen, const void* context,
                       size_t contextLen, uint32_t lengthBits) {
    Bytes out;
    size_t want = lengthBits / 8;
    for (uint32_t i = 1; out.size() < want; ++i) {
        HmacSha256 h(key, keyLen);
        uint8_t ib[4], lb[4], zero = 0;
        putBe32(ib, i);
        putBe32(lb, lengthBits);
        h.update(ib, 4);
        h.update(label, labelLen);
        h.update(&zero, 1);
        h.update(context, contextLen);
        h.update(lb, 4);
        uint8_t blk[32];
        h.final(blk);
        size_t take = std::min<size_t>(32, want - out.size());
        out.insert(out.end(), blk, blk + take);
    }
    return out;
}

void randomBytes(void* out, size_t len) {
#if defined(__APPLE__)
    arc4random_buf(out, len);
#else
    uint8_t* p = static_cast<uint8_t*>(out);
    while (len > 0) {
#if defined(__linux__)
        ssize_t n = getrandom(p, len, 0);
#else
        ssize_t n = -1;
#endif
        if (n <= 0) {
            int fd = ::open("/dev/urandom", O_RDONLY | O_CLOEXEC);
            if (fd >= 0) {
                n = ::read(fd, p, len);
                ::close(fd);
            }
            if (n <= 0) break;
        }
        p += n;
        len -= size_t(n);
    }
#endif
}

bool constantTimeEqual(const void* a, const void* b, size_t len) {
    const uint8_t* x = static_cast<const uint8_t*>(a);
    const uint8_t* y = static_cast<const uint8_t*>(b);
    uint8_t d = 0;
    for (size_t i = 0; i < len; ++i) d |= uint8_t(x[i] ^ y[i]);
    return d == 0;
}

std::string toHex(const uint8_t* p, size_t n) {
    static const char* digits = "0123456789abcdef";
    std::string s;
    s.reserve(2 * n);
    for (size_t i = 0; i < n; ++i) {
        s.push_back(digits[p[i] >> 4]);
        s.push_back(digits[p[i] & 15]);
    }
    return s;
}

Bytes fromHex(const std::string& hex) {
    Bytes out;
    int hi = -1;
    for (char c : hex) {
        int v;
        if (c >= '0' && c <= '9') v = c - '0';
        else if (c >= 'a' && c <= 'f') v = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') v = c - 'A' + 10;
        else if (c == ' ' || c == '\n' || c == ':') continue;
        else return {};
        if (hi < 0) hi = v;
        else {
            out.push_back(uint8_t(hi << 4 | v));
            hi = -1;
        }
    }
    if (hi >= 0) return {};
    return out;
}

} // namespace userzfs::smb::crypto
