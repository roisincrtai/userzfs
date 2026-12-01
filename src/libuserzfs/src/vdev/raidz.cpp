// raidz.cpp — see raidz.h.  Spec S21.
#include "raidz.h"

#include <algorithm>
#include <array>
#include <string>

namespace userzfs::vdev {

namespace gf {
namespace {

// exp[e] = 2^e for e in 0..509 (doubled so that log a + log b needs no
// reduction), log[a] for a != 0.  Built from the "multiply by 2" rule of §5.
struct Tables {
    std::array<uint8_t, 510> exp{};
    std::array<uint8_t, 256> log{};
    constexpr Tables() {
        unsigned x = 1;
        for (unsigned e = 0; e < 255; ++e) {
            exp[e] = uint8_t(x);
            exp[e + 255] = uint8_t(x);
            log[x] = uint8_t(e);
            x <<= 1;
            if (x & 0x100) x ^= 0x11d;
        }
    }
};
constexpr Tables kTables;

} // namespace

uint8_t mul(uint8_t a, uint8_t b) {
    if (a == 0 || b == 0) return 0;
    return kTables.exp[kTables.log[a] + kTables.log[b]];
}

uint8_t inv(uint8_t a) { return a == 0 ? 0 : kTables.exp[255 - kTables.log[a]]; }

uint8_t pow2(unsigned e) { return kTables.exp[e % 255]; }

uint8_t parityCoefficient(unsigned row, unsigned m, unsigned j) {
    return pow2((row * (m - 1 - j)) % 255);
}

} // namespace gf

Result<RaidzMap> raidzMapBlock(uint32_t n, uint32_t p, uint32_t ashift, uint64_t offset, uint64_t psize) {
    if (p < 1 || p > 3 || n < p + 1) return makeError(UZFS_EINVAL, "raidz: bad geometry");
    if (ashift < 9 || ashift > 16) return makeError(UZFS_EINVAL, "raidz: bad ashift");
    if (psize == 0) return makeError(UZFS_EINVAL, "raidz: empty block");
    const uint64_t S = uint64_t(1) << ashift;
    if (offset % S != 0) return makeError(UZFS_ECORRUPT, "raidz: offset not sector aligned");

    // §4.2 derived quantities.
    const uint64_t d = n - p;
    const uint64_t b = offset / S;
    const uint64_t s = (psize + S - 1) / S;
    const uint64_t f = b % n;
    const uint64_t o = (b / n) * S;
    const uint64_t q = s / d;
    const uint64_t r = s - q * d;
    const uint64_t bc = r == 0 ? 0 : r + p;
    const uint64_t tot = s + p * (q + (r > 0 ? 1 : 0));
    const uint64_t acols = q >= 1 ? n : bc;

    RaidzMap map;
    map.parity = p;
    map.sectorSize = S;
    map.dataSectors = s;
    map.totalSectors = tot;
    map.allocatedSectors = (tot + p) / (p + 1) * (p + 1);   // §4.5
    map.columns.resize(acols);

    // §4.3: column c is on child (f + c) mod n, one row later once it wraps.
    for (uint64_t c = 0; c < acols; ++c) {
        RaidzColumn& col = map.columns[c];
        col.child = uint32_t((f + c) % n);
        col.offset = f + c < n ? o : o + S;
        col.size = (c < bc ? q + 1 : q) * S;
    }
    // §4.6: raidz1 exchanges the positions of P and the first data column
    // when bit 20 of the offset is set.
    if (p == 1 && (offset & (uint64_t(1) << 20))) {
        std::swap(map.columns[0].child, map.columns[1].child);
        std::swap(map.columns[0].offset, map.columns[1].offset);
    }
    return map;
}

namespace {

// Inverts an e×e matrix over GF(2^8) in place (Gauss–Jordan).  The systems
// built from distinct columns and parity rows are always invertible (§7.6).
bool invertMatrix(std::vector<std::vector<uint8_t>>& a) {
    const size_t e = a.size();
    std::vector<std::vector<uint8_t>> inv(e, std::vector<uint8_t>(e, 0));
    for (size_t i = 0; i < e; ++i) inv[i][i] = 1;
    for (size_t col = 0; col < e; ++col) {
        size_t pivot = col;
        while (pivot < e && a[pivot][col] == 0) ++pivot;
        if (pivot == e) return false;
        std::swap(a[pivot], a[col]);
        std::swap(inv[pivot], inv[col]);
        const uint8_t scale = gf::inv(a[col][col]);
        for (size_t k = 0; k < e; ++k) {
            a[col][k] = gf::mul(a[col][k], scale);
            inv[col][k] = gf::mul(inv[col][k], scale);
        }
        for (size_t row = 0; row < e; ++row) {
            if (row == col || a[row][col] == 0) continue;
            const uint8_t factor = a[row][col];
            for (size_t k = 0; k < e; ++k) {
                a[row][k] ^= gf::mul(factor, a[col][k]);
                inv[row][k] ^= gf::mul(factor, inv[col][k]);
            }
        }
    }
    a = std::move(inv);
    return true;
}

// dst[t] ^= c · src[t] for t < src.size().
void addScaled(std::vector<uint8_t>& dst, const std::vector<uint8_t>& src, uint8_t c) {
    if (c == 0) return;
    if (c == 1) {
        for (size_t t = 0; t < src.size(); ++t) dst[t] ^= src[t];
        return;
    }
    std::array<uint8_t, 256> table;
    for (unsigned x = 0; x < 256; ++x) table[x] = gf::mul(c, uint8_t(x));
    for (size_t t = 0; t < src.size(); ++t) dst[t] ^= table[src[t]];
}

} // namespace

uint64_t raidzAllocatedSize(uint32_t n, uint32_t p, uint32_t ashift, uint64_t psize) {
    const uint64_t S = uint64_t(1) << ashift;
    if (n <= p || p == 0) return (psize + S - 1) / S * S;
    const uint64_t d = n - p;
    const uint64_t s = (psize + S - 1) / S;
    const uint64_t tot = s + p * ((s + d - 1) / d);
    return (tot + p) / (p + 1) * (p + 1) * S;
}

void raidzComputeParity(uint32_t p, std::vector<std::vector<uint8_t>>& columns, uint64_t L) {
    const unsigned m = unsigned(columns.size() - p);
    for (uint32_t i = 0; i < p; ++i) {
        columns[i].assign(size_t(L), 0);
        for (unsigned j = 0; j < m; ++j) {
            const auto& data = columns[p + j];
            if (data.size() > L) continue;   // never: data columns are at most L long
            addScaled(columns[i], data, gf::parityCoefficient(i, m, j));
        }
    }
}

Result<void> raidzRebuild(uint32_t p, std::vector<std::vector<uint8_t>>& columns, const std::vector<bool>& usable,
                          const std::vector<uint32_t>& rebuild) {
    if (columns.size() <= p || usable.size() != columns.size())
        return makeError(UZFS_EINVAL, "raidz rebuild: bad column set");
    if (rebuild.empty()) return {};
    const unsigned m = unsigned(columns.size() - p);   // data columns
    const size_t L = columns[0].size();                // parity length (§6)

    std::vector<bool> unknown(columns.size(), false);
    for (uint32_t c : rebuild) {
        if (c < p || c >= columns.size()) return makeError(UZFS_EINVAL, "raidz rebuild: not a data column");
        unknown[c] = true;
    }
    std::vector<uint32_t> targets;
    for (uint32_t c = p; c < columns.size(); ++c)
        if (unknown[c]) targets.push_back(c);
    const size_t e = targets.size();

    // Parity rows to solve with: the first e usable ones (§7.2–7.4; §7.5 for
    // data and parity missing together).
    std::vector<unsigned> rows;
    for (unsigned i = 0; i < p && rows.size() < e; ++i)
        if (usable[i]) rows.push_back(i);
    if (rows.size() < e) return makeError(UZFS_EIO, "raidz rebuild: not enough parity");
    for (uint32_t c = p; c < columns.size(); ++c)
        if (!unknown[c] && !usable[c]) return makeError(UZFS_EIO, "raidz rebuild: a needed data column is unavailable");

    // Right-hand sides: each parity row with the known data columns removed.
    // Short columns count as zero past their end (§6, §7.5).
    std::vector<std::vector<uint8_t>> rhs(e);
    for (size_t a = 0; a < e; ++a) {
        rhs[a] = columns[rows[a]];
        rhs[a].resize(L, 0);
        for (uint32_t c = p; c < columns.size(); ++c)
            if (!unknown[c]) addScaled(rhs[a], columns[c], gf::parityCoefficient(rows[a], m, c - p));
    }

    // Solve the e×e system once for its coefficients, then apply per byte.
    // Unknown short columns need no special case: the unique solution is zero
    // past their real end, and those bytes are dropped below.
    std::vector<std::vector<uint8_t>> coef(e, std::vector<uint8_t>(e));
    for (size_t a = 0; a < e; ++a)
        for (size_t k = 0; k < e; ++k) coef[a][k] = gf::parityCoefficient(rows[a], m, targets[k] - p);
    if (!invertMatrix(coef)) return makeError(UZFS_ECORRUPT, "raidz rebuild: singular system");

    for (size_t k = 0; k < e; ++k) {
        std::vector<uint8_t> value(L, 0);
        for (size_t a = 0; a < e; ++a) addScaled(value, rhs[a], coef[k][a]);
        auto& out = columns[targets[k]];
        std::copy_n(value.begin(), std::min(out.size(), L), out.begin());
    }
    return {};
}

} // namespace userzfs::vdev
