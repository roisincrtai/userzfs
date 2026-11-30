// sha2.h — SHA-256 and SHA-512/256 (FIPS 180-4), incremental.
#pragma once

#include <cstddef>
#include <cstdint>

namespace userzfs::codec {

class Sha256 {
public:
    static constexpr size_t kDigestSize = 32;
    Sha256();
    void update(const void* data, size_t len);
    void finish(uint8_t out[kDigestSize]);

private:
    void block(const uint8_t* p);
    uint32_t m_h[8];
    uint8_t m_buf[64];
    size_t m_bufLen = 0;
    uint64_t m_total = 0;
};

// SHA-512 with the SHA-512/256 initial values, truncated to 256 bits.
class Sha512_256 {
public:
    static constexpr size_t kDigestSize = 32;
    Sha512_256();
    void update(const void* data, size_t len);
    void finish(uint8_t out[kDigestSize]);

private:
    void block(const uint8_t* p);
    uint64_t m_h[8];
    uint8_t m_buf[128];
    size_t m_bufLen = 0;
    uint64_t m_total = 0;  // bytes; messages beyond 2^61 bytes are not supported
};

} // namespace userzfs::codec
