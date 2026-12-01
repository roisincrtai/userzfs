// text_prep.cpp — the text preparation of ZAP names with normalisation flags
// (S35 §5.2, referred to by S11 §5.2): Unicode 5.0.0 simple case folding,
// full canonical or compatibility decomposition, canonical ordering and
// composition, with the stream-safe joiner and the raw look-ahead of the
// reference transform.
#include "zap.h"
#include "zap_format.h"

#include <algorithm>
#include <cstdint>
#include <span>
#include <vector>

namespace userzfs::zap {
namespace {

#include "unicode_tables.inc"

template <size_t N, size_t W>
const uint32_t* findRow(const uint32_t (&t)[N][W], uint32_t cp) {
    size_t lo = 0, hi = N;
    while (lo < hi) {
        const size_t mid = (lo + hi) / 2;
        if (t[mid][0] < cp) lo = mid + 1;
        else hi = mid;
    }
    return lo < N && t[lo][0] == cp ? t[lo] : nullptr;
}

uint32_t combiningClass(uint32_t cp) {
    const uint32_t* r = findRow(kCcc, cp);
    return r ? r[1] : 0;
}

uint32_t foldCase(uint32_t cp, uint64_t flags) {
    if (flags & kNormUpper) {
        const uint32_t* r = findRow(kUpper, cp);
        return r ? r[1] : cp;
    }
    if (flags & kNormLower) {
        const uint32_t* r = findRow(kLower, cp);
        return r ? r[1] : cp;
    }
    return cp;
}

// Hangul (S35 §5.2 intro).
constexpr uint32_t kSBase = 0xAC00, kLBase = 0x1100, kVBase = 0x1161, kTBase = 0x11A7;
constexpr uint32_t kLCount = 19, kVCount = 21, kTCount = 28, kSCount = kLCount * kVCount * kTCount;
bool isL(uint32_t c) { return c >= kLBase && c < kLBase + kLCount; }
bool isV(uint32_t c) { return c >= kVBase && c < kVBase + kVCount; }
bool isT(uint32_t c) { return c > kTBase && c < kTBase + kTCount; }
bool isLV(uint32_t c) { return c >= kSBase && c < kSBase + kSCount && (c - kSBase) % kTCount == 0; }

void decompose(uint32_t cp, bool compat, std::vector<uint32_t>& out) {
    if (cp >= kSBase && cp < kSBase + kSCount) {
        const uint32_t s = cp - kSBase;
        out.push_back(kLBase + s / (kVCount * kTCount));
        out.push_back(kVBase + (s % (kVCount * kTCount)) / kTCount);
        if (s % kTCount) out.push_back(kTBase + s % kTCount);
        return;
    }
    const uint32_t* r = compat ? findRow(kCompatIndex, cp) : nullptr;
    if (!r) r = findRow(kCanonIndex, cp);
    if (!r) {
        out.push_back(cp);
        return;
    }
    const uint32_t* pool = (compat && findRow(kCompatIndex, cp)) ? kCompatPool : kCanonPool;
    for (uint32_t i = 0; i < r[2]; ++i) out.push_back(pool[r[1] + i]);
}

// Primary composite of a pair, 0 when none (Hangul included).
uint32_t compose(uint32_t a, uint32_t b) {
    if (isL(a) && isV(b)) return kSBase + ((a - kLBase) * kVCount + (b - kVBase)) * kTCount;
    if (isLV(a) && isT(b)) return a + (b - kTBase);
    size_t lo = 0, hi = std::size(kCompose);
    while (lo < hi) {
        const size_t mid = (lo + hi) / 2;
        const uint32_t ma = kCompose[mid][0], mb = kCompose[mid][1];
        if (ma < a || (ma == a && mb < b)) lo = mid + 1;
        else hi = mid;
    }
    return lo < std::size(kCompose) && kCompose[lo][0] == a && kCompose[lo][1] == b ? kCompose[lo][2] : 0;
}

void putUtf8(uint32_t c, std::string& out) {
    if (c < 0x80) {
        out.push_back(char(c));
    } else if (c < 0x800) {
        out.push_back(char(0xC0 | (c >> 6)));
        out.push_back(char(0x80 | (c & 0x3F)));
    } else if (c < 0x10000) {
        out.push_back(char(0xE0 | (c >> 12)));
        out.push_back(char(0x80 | ((c >> 6) & 0x3F)));
        out.push_back(char(0x80 | (c & 0x3F)));
    } else {
        out.push_back(char(0xF0 | (c >> 18)));
        out.push_back(char(0x80 | ((c >> 12) & 0x3F)));
        out.push_back(char(0x80 | ((c >> 6) & 0x3F)));
        out.push_back(char(0x80 | (c & 0x3F)));
    }
}

// One unit of S35 §5.2.1: a character, or an invalid/incomplete unit.
struct Unit {
    size_t len = 1;
    bool valid = false;
    uint32_t cp = 0;
};

Unit unitAt(std::string_view s, size_t i) {
    Unit u;
    const auto b = static_cast<uint8_t>(s[i]);
    size_t n;
    if (b < 0x80) n = 1;
    else if (b >= 0xC2 && b <= 0xDF) n = 2;
    else if (b >= 0xE0 && b <= 0xEF) n = 3;
    else if (b >= 0xF0 && b <= 0xF4) n = 4;
    else return u;   // invalid: a 1-byte unit
    if (i + n > s.size()) {   // incomplete: the rest as one unit
        u.len = s.size() - i;
        return u;
    }
    u.len = n;
    // Well-formedness of the bytes (only well-formed characters are in the tables).
    auto cont = [&](size_t k, uint8_t lo = 0x80, uint8_t hi = 0xBF) {
        const auto c = static_cast<uint8_t>(s[i + k]);
        return c >= lo && c <= hi;
    };
    uint32_t cp = 0;
    bool ok = true;
    switch (n) {
    case 1: cp = b; break;
    case 2: ok = cont(1); cp = ((b & 0x1F) << 6) | (uint8_t(s[i + 1]) & 0x3F); break;
    case 3:
        ok = (b == 0xE0 ? cont(1, 0xA0, 0xBF) : b == 0xED ? cont(1, 0x80, 0x9F) : cont(1)) && cont(2);
        cp = ((b & 0x0F) << 12) | ((uint8_t(s[i + 1]) & 0x3F) << 6) | (uint8_t(s[i + 2]) & 0x3F);
        break;
    default:
        ok = (b == 0xF0 ? cont(1, 0x90, 0xBF) : b == 0xF4 ? cont(1, 0x80, 0x8F) : cont(1)) && cont(2) && cont(3);
        cp = ((b & 0x07) << 18) | ((uint8_t(s[i + 1]) & 0x3F) << 12) | ((uint8_t(s[i + 2]) & 0x3F) << 6) |
             (uint8_t(s[i + 3]) & 0x3F);
        break;
    }
    u.valid = ok;
    u.cp = cp;
    return u;
}

} // namespace

// The longest run of characters with a non-zero combining class (S35 Q1 (a)).
size_t longestNonStarterRun(std::string_view name) {
    size_t run = 0, best = 0;
    for (size_t i = 0; i < name.size();) {
        Unit u = unitAt(name, i);
        if (u.valid && combiningClass(u.cp) != 0) best = std::max(best, ++run);
        else run = 0;
        i += u.len;
    }
    return best;
}

// S35 §5.2.  Never fails for valid flags: invalid units are copied unchanged.
std::string textPrepare(std::string_view name, uint64_t flags) {
    if (auto z = name.find('\0'); z != std::string_view::npos) name = name.substr(0, z);
    const uint64_t form = flags & (kNormNFD | kNormNFKD | kNormNFC | kNormNFKC);
    const bool compat = form == kNormNFKD || form == kNormNFKC;
    const bool composeIt = form == kNormNFC || form == kNormNFKC;
    std::string out;
    out.reserve(name.size() + 8);
    size_t i = 0;
    if (form == 0) {   // §5.2.2: case folding only
        while (i < name.size()) {
            Unit u = unitAt(name, i);
            if (u.valid) putUtf8(foldCase(u.cp, flags), out);
            else out.append(name.substr(i, u.len));
            i += u.len;
        }
        return out;
    }
    while (i < name.size()) {
        const auto b = static_cast<uint8_t>(name[i]);
        // Step 1: an ASCII byte followed by ASCII or the end.
        if (b < 0x80 && (i + 1 >= name.size() || static_cast<uint8_t>(name[i + 1]) < 0x80)) {
            putUtf8(foldCase(b, flags), out);
            ++i;
            continue;
        }
        // Step 2.1: one character.
        Unit u = unitAt(name, i);
        if (!u.valid) {
            out.append(name.substr(i, u.len));
            i += u.len;
            continue;
        }
        i += u.len;
        // Step 2.2: fold, then decompose fully.
        std::vector<uint32_t> seq;
        decompose(foldCase(u.cp, flags), compat, seq);
        uint32_t lastJamo = u.cp;
        // Step 2.3: following combining characters and conjoining jamo.
        while (i < name.size()) {
            const auto nb = static_cast<uint8_t>(name[i]);
            if (nb < 0x80) break;
            Unit v = unitAt(name, i);
            if (!v.valid) break;
            const bool jamo = (isV(v.cp) && isL(lastJamo)) || (isT(v.cp) && (isLV(lastJamo) || (isV(lastJamo))));
            if (combiningClass(v.cp) == 0 && !jamo) break;
            // Step 2.4: the stream-safe limit.
            if (seq.size() >= 30) {
                seq.push_back(0x034F);
                break;
            }
            uint32_t c = v.cp;
            if (c == 0x0345 && (flags & kNormUpper)) c = 0x0399;
            decompose(c, compat, seq);
            lastJamo = v.cp;
            i += v.len;
        }
        // Step 2.5: canonical ordering (stable, never across a starter).
        for (size_t a = 1; a < seq.size(); ++a) {
            const uint32_t ca = combiningClass(seq[a]);
            if (ca == 0) continue;
            size_t k = a;
            while (k > 0) {
                const uint32_t cb = combiningClass(seq[k - 1]);
                if (cb == 0 || cb <= ca) break;
                std::swap(seq[k], seq[k - 1]);
                --k;
            }
        }
        // Step 2.6: composition.
        if (composeIt && !seq.empty()) {
            std::vector<uint32_t> res;
            size_t starter = SIZE_MAX;
            uint32_t lastCcc = 0;
            for (uint32_t c : seq) {
                const uint32_t cc = combiningClass(c);
                if (starter != SIZE_MAX) {
                    const bool blocked = res.size() - 1 > starter && (lastCcc == 0 || lastCcc >= cc);
                    if (!blocked) {
                        const uint32_t p = compose(res[starter], c);
                        if (p) {
                            res[starter] = p;
                            continue;
                        }
                    }
                }
                if (cc == 0) {
                    starter = res.size();
                    lastCcc = 0;
                } else {
                    lastCcc = cc;
                }
                res.push_back(c);
            }
            // A sequence ending in a starter combines with the raw input that follows.
            if (!res.empty() && combiningClass(res.back()) == 0 && starter == res.size() - 1) {
                while (i < name.size()) {
                    Unit v = unitAt(name, i);
                    if (!v.valid) break;
                    const uint32_t p = compose(res.back(), v.cp);
                    if (!p) break;
                    res.back() = p;
                    i += v.len;
                }
            }
            seq = std::move(res);
        }
        for (uint32_t c : seq) putUtf8(c, out);
    }
    return out;
}

} // namespace userzfs::zap
