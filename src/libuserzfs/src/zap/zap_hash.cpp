// zap_hash.cpp — the ZAP name hash and the hashed form of names (S11 §5.1, §5.2).
#include "zap.h"
#include "zap_format.h"

#include <array>

namespace userzfs::zap {

namespace {

// S11 §5.1.1: the reflected CRC-64 table for P = 0xC96C5795D7870F42.
constexpr std::array<uint64_t, 256> makeCrcTable() {
    std::array<uint64_t, 256> t{};
    for (uint64_t i = 0; i < 256; ++i) {
        uint64_t c = i;
        for (int k = 0; k < 8; ++k) c = (c & 1) ? (c >> 1) ^ kCrc64Poly : (c >> 1);
        t[i] = c;
    }
    return t;
}

constexpr std::array<uint64_t, 256> kCrcTable = makeCrcTable();

constexpr uint64_t step(uint64_t h, uint8_t x) { return (h >> 8) ^ kCrcTable[(h ^ x) & 0xff]; }

} // namespace

uint64_t crc64Step(uint64_t h, uint8_t x) { return step(h, x); }
uint64_t crc64TableEntry(unsigned i) { return kCrcTable[i & 0xff]; }

bool validNormFlags(uint64_t normFlags) {
    // S11 §4.5: 0, or a normalisation form, each optionally with one case bit.
    const uint64_t form = normFlags & ~uint64_t(kNormUpper | kNormLower);
    const uint64_t casing = normFlags & (kNormUpper | kNormLower);
    const bool formOk = form == 0 || form == kNormNFD || form == kNormNFC || form == kNormNFKD || form == kNormNFKC;
    return formOk && casing != (kNormUpper | kNormLower);
}

Result<std::string> zapPrepareName(std::string_view name, uint64_t normFlags) {
    if (normFlags == 0) return std::string(name);
    if (!validNormFlags(normFlags)) return makeError(UZFS_EINVAL, "invalid ZAP normalisation flags");
    // S11 §4.5 names the lower-case bit but §5.2 gives no transform for it.
    if (normFlags & kNormLower) return makeError(UZFS_ENOTSUP, "ZAP lower-case folding (0x04) is not supported");
    std::string out;
    out.reserve(name.size());
    for (char ch : name) {
        const auto c = static_cast<uint8_t>(ch);
        // S11 §5.2: the hashed form ends at the first NUL.
        if (c == 0) break;
        // Non-ASCII characters need the Unicode case and normalisation tables
        // (S35), which are not implemented yet.
        if (c >= 0x80) return makeError(UZFS_ENOTSUP, "ZAP name normalisation of non-ASCII names is not supported");
        // ASCII: step 2 maps a-z to A-Z (S11 §5.2).  Every Unicode
        // normalisation form leaves ASCII text unchanged (Unicode UAX #15), so
        // step 3 is the identity here.
        out.push_back((normFlags & kNormUpper) && c >= 'a' && c <= 'z' ? char(c - 'a' + 'A') : char(c));
    }
    return out;
}

Result<uint64_t> zapHashChecked(std::string_view name, uint64_t salt, uint64_t normFlags) {
    auto form = zapPrepareName(name, normFlags);
    if (!form) return form.error();
    // S11 §5.1.2: h_0 = salt, one step per byte of the hashed form, no NUL.
    uint64_t h = salt;
    for (char ch : *form) h = step(h, static_cast<uint8_t>(ch));
    return h;
}

uint64_t zapHash(const std::string& name, uint64_t salt, uint64_t normFlags) {
    auto h = zapHashChecked(name, salt, normFlags);
    return h ? *h : 0;
}

uint64_t zapHashKey(std::span<const uint64_t> key, uint64_t salt, uint64_t zapFlags) {
    // S11 §5.1.4: pre-hashed keys use the first word directly.
    if ((zapFlags & kZapFlagBinaryKeys) && (zapFlags & kZapFlagPreHashed)) return key.empty() ? 0 : key[0];
    // S11 §5.1.3: each word as 8 bytes, least significant first.
    uint64_t h = salt;
    for (uint64_t w : key)
        for (int r = 0; r < 8; ++r) h = step(h, static_cast<uint8_t>(w >> (8 * r)));
    return h;
}

} // namespace userzfs::zap
