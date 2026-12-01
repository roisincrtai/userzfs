// wire.cpp — UTF-16 conversion and small helpers.

#include "wire.h"

#include <chrono>

namespace userzfs::smb {

namespace {

void putUtf8(std::string& s, uint32_t cp) {
    if (cp < 0x80) {
        s.push_back(char(cp));
    } else if (cp < 0x800) {
        s.push_back(char(0xc0 | (cp >> 6)));
        s.push_back(char(0x80 | (cp & 0x3f)));
    } else if (cp < 0x10000) {
        s.push_back(char(0xe0 | (cp >> 12)));
        s.push_back(char(0x80 | ((cp >> 6) & 0x3f)));
        s.push_back(char(0x80 | (cp & 0x3f)));
    } else {
        s.push_back(char(0xf0 | (cp >> 18)));
        s.push_back(char(0x80 | ((cp >> 12) & 0x3f)));
        s.push_back(char(0x80 | ((cp >> 6) & 0x3f)));
        s.push_back(char(0x80 | (cp & 0x3f)));
    }
}

// Decodes one code point; advances i. Invalid input yields U+FFFD.
uint32_t nextUtf8(const std::string& s, size_t& i) {
    unsigned char c = static_cast<unsigned char>(s[i++]);
    if (c < 0x80) return c;
    int extra;
    uint32_t cp;
    if ((c & 0xe0) == 0xc0) { extra = 1; cp = c & 0x1f; }
    else if ((c & 0xf0) == 0xe0) { extra = 2; cp = c & 0x0f; }
    else if ((c & 0xf8) == 0xf0) { extra = 3; cp = c & 0x07; }
    else return 0xfffd;
    for (int k = 0; k < extra; ++k) {
        if (i >= s.size()) return 0xfffd;
        unsigned char d = static_cast<unsigned char>(s[i]);
        if ((d & 0xc0) != 0x80) return 0xfffd;
        cp = (cp << 6) | (d & 0x3f);
        ++i;
    }
    if (cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff)) return 0xfffd;
    return cp;
}

} // namespace

std::string utf16ToUtf8(const uint8_t* p, size_t bytes) {
    std::string s;
    s.reserve(bytes / 2);
    size_t n = bytes / 2;
    for (size_t i = 0; i < n; ++i) {
        uint32_t u = rd16(p + 2 * i);
        if (u >= 0xd800 && u <= 0xdbff && i + 1 < n) {
            uint32_t lo = rd16(p + 2 * (i + 1));
            if (lo >= 0xdc00 && lo <= 0xdfff) {
                putUtf8(s, 0x10000 + ((u - 0xd800) << 10) + (lo - 0xdc00));
                ++i;
                continue;
            }
        }
        if (u >= 0xd800 && u <= 0xdfff) u = 0xfffd;
        putUtf8(s, u);
    }
    return s;
}

void appendUtf16(Bytes& out, const std::string& utf8) {
    size_t i = 0;
    while (i < utf8.size()) {
        uint32_t cp = nextUtf8(utf8, i);
        if (cp >= 0x10000) {
            cp -= 0x10000;
            uint16_t hi = uint16_t(0xd800 + (cp >> 10)), lo = uint16_t(0xdc00 + (cp & 0x3ff));
            out.push_back(uint8_t(hi));
            out.push_back(uint8_t(hi >> 8));
            out.push_back(uint8_t(lo));
            out.push_back(uint8_t(lo >> 8));
        } else {
            out.push_back(uint8_t(cp));
            out.push_back(uint8_t(cp >> 8));
        }
    }
}

Bytes toUtf16(const std::string& utf8) {
    Bytes b;
    appendUtf16(b, utf8);
    return b;
}

size_t utf16Bytes(const std::string& utf8) {
    size_t n = 0, i = 0;
    while (i < utf8.size()) n += nextUtf8(utf8, i) >= 0x10000 ? 4 : 2;
    return n;
}

std::string asciiUpper(const std::string& s) {
    std::string r = s;
    for (char& c : r)
        if (c >= 'a' && c <= 'z') c = char(c - 32);
    return r;
}

std::string asciiLower(const std::string& s) {
    std::string r = s;
    for (char& c : r)
        if (c >= 'A' && c <= 'Z') c = char(c + 32);
    return r;
}

bool iequals(const std::string& a, const std::string& b) { return asciiUpper(a) == asciiUpper(b); }

uint64_t ntTimeFromUnix(int64_t sec, int64_t nsec) {
    return uint64_t((sec + 11644473600LL) * 10000000LL + nsec / 100);
}

uint64_t ntTimeNow() {
    auto now = std::chrono::system_clock::now().time_since_epoch();
    auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(now).count();
    return ntTimeFromUnix(ns / 1000000000LL, ns % 1000000000LL);
}

} // namespace userzfs::smb
