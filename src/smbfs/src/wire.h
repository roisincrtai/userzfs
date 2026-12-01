// wire.h — little-endian encoding helpers and UTF-16LE conversion.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace userzfs::smb {

using Bytes = std::vector<uint8_t>;

inline uint16_t rd16(const uint8_t* p) { return uint16_t(p[0] | (p[1] << 8)); }
inline uint32_t rd32(const uint8_t* p) {
    return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
}
inline uint64_t rd64(const uint8_t* p) { return uint64_t(rd32(p)) | uint64_t(rd32(p + 4)) << 32; }
inline void wr16(uint8_t* p, uint16_t v) { p[0] = uint8_t(v); p[1] = uint8_t(v >> 8); }
inline void wr32(uint8_t* p, uint32_t v) {
    p[0] = uint8_t(v); p[1] = uint8_t(v >> 8); p[2] = uint8_t(v >> 16); p[3] = uint8_t(v >> 24);
}
inline void wr64(uint8_t* p, uint64_t v) { wr32(p, uint32_t(v)); wr32(p + 4, uint32_t(v >> 32)); }

// Appends little-endian values to a byte vector.
class Writer {
public:
    explicit Writer(Bytes& b) : m_b(b) {}
    size_t size() const { return m_b.size(); }
    uint8_t* at(size_t off) { return m_b.data() + off; }
    void u8(uint8_t v) { m_b.push_back(v); }
    void u16(uint16_t v) { uint8_t t[2]; wr16(t, v); m_b.insert(m_b.end(), t, t + 2); }
    void u32(uint32_t v) { uint8_t t[4]; wr32(t, v); m_b.insert(m_b.end(), t, t + 4); }
    void u64(uint64_t v) { uint8_t t[8]; wr64(t, v); m_b.insert(m_b.end(), t, t + 8); }
    void bytes(const void* p, size_t n) {
        const uint8_t* s = static_cast<const uint8_t*>(p);
        m_b.insert(m_b.end(), s, s + n);
    }
    void bytes(const Bytes& v) { m_b.insert(m_b.end(), v.begin(), v.end()); }
    void zeros(size_t n) { m_b.insert(m_b.end(), n, 0); }
    void align(size_t a, size_t base = 0) {
        while ((m_b.size() - base) % a) m_b.push_back(0);
    }
    void put16(size_t off, uint16_t v) { wr16(m_b.data() + off, v); }
    void put32(size_t off, uint32_t v) { wr32(m_b.data() + off, v); }
    void put64(size_t off, uint64_t v) { wr64(m_b.data() + off, v); }
    Bytes& buf() { return m_b; }

private:
    Bytes& m_b;
};

// UTF-16LE <-> UTF-8. Unpaired surrogates and invalid UTF-8 become U+FFFD.
std::string utf16ToUtf8(const uint8_t* p, size_t bytes);
void appendUtf16(Bytes& out, const std::string& utf8);
Bytes toUtf16(const std::string& utf8);
size_t utf16Bytes(const std::string& utf8);

// ASCII-only case folding used for user names and share names.
std::string asciiUpper(const std::string& s);
std::string asciiLower(const std::string& s);
bool iequals(const std::string& a, const std::string& b);

// NT time (100 ns since 1601) from Unix time.
uint64_t ntTimeNow();
uint64_t ntTimeFromUnix(int64_t sec, int64_t nsec);

} // namespace userzfs::smb
