// compress.cpp — compression dispatch, lzjb, zle, LZ4 block, gzip, zstd framing.
//
// lzjb and zle follow S04 §4 and §7. The LZ4 block codec follows the public
// LZ4 block format description. gzip uses the system zlib (a zlib stream,
// RFC 1950). Encoders are original; any encoder producing valid streams is
// conforming (S04 §3).

#include "compress.h"

#include "byteorder.h"

#include <algorithm>
#include <cstring>
#include <string>
#include <vector>
#include <zlib.h>
#if USERZFS_HAVE_ZSTD
#define ZSTD_STATIC_LINKING_ONLY   // ZSTD_d_format (magicless frames), static libzstd only
#include <zstd.h>
#include <zstd_errors.h>
#endif

namespace userzfs::codec {

namespace {

constexpr CompressInfo kTable[kCompressAlgoCount] = {
    {"inherit", false, false, false},
    {"on", false, false, false},
    {"off", true, true, true},
    {"lzjb", true, true, true},
    {"empty", false, false, false},
    {"gzip-1", true, true, true},
    {"gzip-2", true, true, true},
    {"gzip-3", true, true, true},
    {"gzip-4", true, true, true},
    {"gzip-5", true, true, true},
    {"gzip-6", true, true, true},
    {"gzip-7", true, true, true},
    {"gzip-8", true, true, true},
    {"gzip-9", true, true, true},
    {"zle", true, true, true},
    {"lz4", true, true, true},
#if USERZFS_HAVE_ZSTD
    {"zstd", true, true, true},
#else
    {"zstd", true, false, false},
#endif
};

Error bad(const std::string& what) { return makeError(UZFS_ECKSUM, what); }

constexpr int kZleN = 64;

} // namespace

const CompressInfo* compressInfo(uint8_t algo) { return algo < kCompressAlgoCount ? &kTable[algo] : nullptr; }

// ---------------------------------------------------------------------------
// lzjb (S04 §4)

Result<void> lzjbDecompress(std::span<const uint8_t> src, std::span<uint8_t> dst) {
    size_t ip = 0, op = 0;
    const size_t in = src.size(), out = dst.size();
    unsigned control = 0;
    int bit = 8;
    while (op < out) {
        if (bit == 8) {
            if (ip >= in) return bad("lzjb: input ended early");
            control = src[ip++];
            bit = 0;
        }
        bool isMatch = (control >> bit) & 1;
        ++bit;
        if (!isMatch) {
            if (ip >= in) return bad("lzjb: input ended early");
            dst[op++] = src[ip++];
            continue;
        }
        if (ip + 2 > in) return bad("lzjb: input ended in a match");
        size_t length = size_t(src[ip] >> 2) + 3;
        size_t offset = (size_t(src[ip] & 0x03) << 8) | src[ip + 1];
        ip += 2;
        if (offset == 0 || offset > op) return bad("lzjb: bad match offset");
        for (size_t i = 0; i < length && op < out; ++i, ++op) dst[op] = dst[op - offset];
    }
    return {};
}

size_t lzjbCompress(std::span<const uint8_t> src, std::span<uint8_t> dst) {
    constexpr size_t kMinMatch = 3, kMaxMatch = 66, kMaxOffset = 1023, kTable = 1024;
    std::vector<int32_t> table(kTable, -1);
    const size_t n = src.size(), cap = dst.size();
    size_t ip = 0, op = 0;
    while (ip < n) {
        if (op + 1 + 16 > cap) return 0;  // room for a full group
        size_t controlPos = op++;
        uint8_t control = 0;
        for (int bit = 0; bit < 8 && ip < n; ++bit) {
            if (ip + kMinMatch <= n) {
                uint32_t h = (uint32_t(src[ip]) << 16) | (uint32_t(src[ip + 1]) << 8) | src[ip + 2];
                h = (h * 2654435761u) >> 22;  // 10 bits
                int32_t cand = table[h];
                table[h] = int32_t(ip);
                if (cand >= 0 && ip - size_t(cand) <= kMaxOffset && src[cand] == src[ip] &&
                    src[cand + 1] == src[ip + 1] && src[cand + 2] == src[ip + 2]) {
                    size_t len = kMinMatch;
                    while (len < kMaxMatch && ip + len < n && src[size_t(cand) + len] == src[ip + len]) ++len;
                    size_t off = ip - size_t(cand);
                    dst[op++] = uint8_t(((len - kMinMatch) << 2) | (off >> 8));
                    dst[op++] = uint8_t(off & 0xff);
                    control |= uint8_t(1u << bit);
                    ip += len;
                    continue;
                }
            }
            dst[op++] = src[ip++];
        }
        dst[controlPos] = control;
    }
    return op <= cap ? op : 0;
}

// ---------------------------------------------------------------------------
// zle (S04 §7), n = 64

Result<void> zleDecompress(std::span<const uint8_t> src, std::span<uint8_t> dst) {
    size_t ip = 0, op = 0;
    while (ip < src.size() && op < dst.size()) {
        size_t len = size_t(src[ip++]) + 1;
        if (len <= size_t(kZleN)) {
            if (ip + len > src.size()) return bad("zle: literal run past input");
            if (op + len > dst.size()) return bad("zle: literal run past output");
            std::memcpy(dst.data() + op, src.data() + ip, len);
            ip += len;
            op += len;
        } else {
            size_t zeros = len - size_t(kZleN);
            if (op + zeros > dst.size()) return bad("zle: zero run past output");
            std::memset(dst.data() + op, 0, zeros);
            op += zeros;
        }
    }
    if (op != dst.size()) return bad("zle: output size mismatch");
    return {};
}

size_t zleCompress(std::span<const uint8_t> src, std::span<uint8_t> dst) {
    const size_t n = src.size(), cap = dst.size();
    size_t ip = 0, op = 0;
    while (ip < n) {
        if (src[ip] == 0) {
            size_t run = 0;
            while (ip + run < n && src[ip + run] == 0 && run < 256 - kZleN) ++run;
            if (op + 1 > cap) return 0;
            dst[op++] = uint8_t(run + kZleN - 1);
            ip += run;
        } else {
            // Literal run: stop before a pair of zeros or at 64 bytes.
            size_t run = 0;
            while (ip + run < n && run < size_t(kZleN)) {
                if (src[ip + run] == 0 && (ip + run + 1 >= n || src[ip + run + 1] == 0)) break;
                ++run;
            }
            if (op + 1 + run > cap) return 0;
            dst[op++] = uint8_t(run - 1);
            std::memcpy(dst.data() + op, src.data() + ip, run);
            op += run;
            ip += run;
        }
    }
    return op;
}

// ---------------------------------------------------------------------------
// LZ4 block format

Result<void> lz4BlockDecompress(std::span<const uint8_t> src, std::span<uint8_t> dst) {
    size_t ip = 0, op = 0;
    const size_t in = src.size(), out = dst.size();
    auto readLength = [&](size_t base, size_t& len) -> bool {
        len = base;
        if (base != 15) return true;
        for (;;) {
            if (ip >= in) return false;
            uint8_t b = src[ip++];
            len += b;
            if (b != 255) return true;
        }
    };
    for (;;) {
        if (ip >= in) return bad("lz4: missing token");
        uint8_t token = src[ip++];
        size_t lit;
        if (!readLength(token >> 4, lit)) return bad("lz4: truncated literal length");
        if (lit > in - ip || lit > out - op) return bad("lz4: literals out of bounds");
        std::memcpy(dst.data() + op, src.data() + ip, lit);
        ip += lit;
        op += lit;
        if (ip == in) break;  // last sequence has literals only
        if (ip + 2 > in) return bad("lz4: truncated offset");
        size_t offset = size_t(src[ip]) | (size_t(src[ip + 1]) << 8);
        ip += 2;
        if (offset == 0 || offset > op) return bad("lz4: bad match offset");
        size_t mlen;
        if (!readLength(token & 0x0f, mlen)) return bad("lz4: truncated match length");
        mlen += 4;
        if (mlen > out - op) return bad("lz4: match past output");
        for (size_t i = 0; i < mlen; ++i, ++op) dst[op] = dst[op - offset];
    }
    if (op != out) return bad("lz4: output size mismatch");
    return {};
}

size_t lz4BlockCompress(std::span<const uint8_t> src, std::span<uint8_t> dst) {
    constexpr size_t kMinMatch = 4, kLastLiterals = 5, kMatchStartLimit = 12, kMaxOffset = 65535;
    constexpr unsigned kHashBits = 12;
    const size_t n = src.size(), cap = dst.size();
    size_t op = 0;
    auto putLength = [&](size_t len) -> bool {
        while (len >= 255) {
            if (op >= cap) return false;
            dst[op++] = 255;
            len -= 255;
        }
        if (op >= cap) return false;
        dst[op++] = uint8_t(len);
        return true;
    };
    auto emit = [&](size_t anchor, size_t litLen, size_t offset, size_t matchLen, bool last) -> bool {
        if (op >= cap) return false;
        size_t tokenPos = op++;
        uint8_t token = uint8_t((litLen >= 15 ? 15 : litLen) << 4);
        if (litLen >= 15 && !putLength(litLen - 15)) return false;
        if (litLen > cap - op) return false;
        std::memcpy(dst.data() + op, src.data() + anchor, litLen);
        op += litLen;
        if (!last) {
            if (op + 2 > cap) return false;
            dst[op++] = uint8_t(offset & 0xff);
            dst[op++] = uint8_t(offset >> 8);
            size_t ml = matchLen - kMinMatch;
            token |= uint8_t(ml >= 15 ? 15 : ml);
            if (ml >= 15 && !putLength(ml - 15)) return false;
        }
        dst[tokenPos] = token;
        return true;
    };

    size_t anchor = 0, ip = 0;
    if (n > kMatchStartLimit) {
        std::vector<int32_t> table(size_t(1) << kHashBits, -1);
        const size_t matchStartEnd = n - kMatchStartLimit;   // matches start before this
        const size_t matchEndLimit = n - kLastLiterals;      // and end at or before this
        while (ip < matchStartEnd) {
            uint32_t seq = loadRaw<uint32_t>(src.data() + ip);
            uint32_t h = (seq * 2654435761u) >> (32 - kHashBits);
            int32_t cand = table[h];
            table[h] = int32_t(ip);
            if (cand >= 0 && ip - size_t(cand) <= kMaxOffset && loadRaw<uint32_t>(src.data() + cand) == seq) {
                size_t len = kMinMatch;
                while (ip + len < matchEndLimit && src[size_t(cand) + len] == src[ip + len]) ++len;
                if (!emit(anchor, ip - anchor, ip - size_t(cand), len, false)) return 0;
                ip += len;
                anchor = ip;
                continue;
            }
            ++ip;
        }
    }
    if (!emit(anchor, n - anchor, 0, 0, true)) return 0;
    return op;
}

// ---------------------------------------------------------------------------
// zstd framing (S04 §9)

Result<ZstdHeader> parseZstdHeader(std::span<const uint8_t> block) {
    if (block.size() < kZstdHeaderSize) return bad("zstd: block shorter than header");
    ZstdHeader h;
    h.compressedLength = loadBE32(block.data());
    if (uint64_t(h.compressedLength) + kZstdHeaderSize > block.size()) return bad("zstd: length past block");
    const uint8_t b4 = block[4], b5 = block[5], b6 = block[6], b7 = block[7];
    auto v = [](uint8_t hi, uint8_t mid, uint8_t lo) { return (uint32_t(hi) << 16) | (uint32_t(mid) << 8) | lo; };
    if (b7 == 0) { h.level = b4; h.version = v(b7, b6, b5); }
    else if (b6 == 0) { h.level = b7; h.version = v(b6, b5, b4); }
    else if (b5 == 0) { h.level = b4; h.version = v(b5, b6, b7); }
    else if (b4 == 0) { h.level = b7; h.version = v(b4, b5, b6); }
    return h;
}

void writeZstdHeader(std::span<uint8_t, kZstdHeaderSize> out, uint32_t compressedLength, uint8_t level,
                     uint32_t version) {
    storeBE32(out.data(), compressedLength);
    storeBE32(out.data() + 4, (uint32_t(level) << 24) | (version & 0xffffff));
}

std::optional<int> zstdLibraryLevel(uint8_t code) {
    if (code >= 1 && code <= 19) return int(code);
    if (code >= 103 && code <= 112) return -int(code - 102);
    if (code >= 113 && code <= 121) return -10 * int(code - 111);
    if (code == 122) return -500;
    if (code == 123) return -1000;
    return std::nullopt;
}

// ---------------------------------------------------------------------------
// Dispatch

Result<void> decompress(uint8_t algo, std::span<const uint8_t> src, std::span<uint8_t> dst) {
    const CompressInfo* info = compressInfo(algo);
    if (!info || !info->storedInBlockPointer)
        return makeError(UZFS_EINVAL, "compression value " + std::to_string(algo) + " cannot appear in a block");
    switch (CompressAlgo(algo)) {
    case CompressAlgo::Off:
        if (src.size() < dst.size()) return bad("uncompressed block shorter than its logical size");
        std::memcpy(dst.data(), src.data(), dst.size());
        return {};
    case CompressAlgo::Lzjb: return lzjbDecompress(src, dst);
    case CompressAlgo::Zle: return zleDecompress(src, dst);
    case CompressAlgo::Lz4: {
        if (src.size() < 4) return bad("lz4: block shorter than its length prefix");
        uint32_t clen = loadBE32(src.data());
        if (uint64_t(clen) + 4 > src.size()) return bad("lz4: length past block");
        return lz4BlockDecompress(src.subspan(4, clen), dst);
    }
    case CompressAlgo::Zstd: {
        auto h = parseZstdHeader(src);
        if (!h) return h.error();
#if USERZFS_HAVE_ZSTD
        // S04 §9: the payload after the 8-byte header is one zstd frame; the
        // block decompresses to exactly lsize bytes (dst.size()).
        size_t n = ZSTD_decompress(dst.data(), dst.size(), src.data() + kZstdHeaderSize, h->compressedLength);
        if (ZSTD_isError(n)) {
            // S04 §9 describes the frame without its magic number: accept
            // that form too.
            ZSTD_DCtx* dctx = ZSTD_createDCtx();
            if (!dctx) return makeError(UZFS_ENOMEM, "zstd: out of memory");
            size_t m = ZSTD_DCtx_setParameter(dctx, ZSTD_d_format, ZSTD_f_zstd1_magicless);
            if (!ZSTD_isError(m))
                m = ZSTD_decompressDCtx(dctx, dst.data(), dst.size(), src.data() + kZstdHeaderSize, h->compressedLength);
            ZSTD_freeDCtx(dctx);
            if (ZSTD_isError(m)) return bad(std::string("zstd: ") + ZSTD_getErrorName(n));
            n = m;
        }
        if (n < dst.size()) std::fill(dst.begin() + n, dst.end(), 0);
        return {};
#else
        return makeError(UZFS_ENOTSUP, "zstd decompression is not available (built without libzstd)");
#endif
    }
    default: {  // gzip-1 .. gzip-9: zlib stream
        uLongf outLen = dst.size();
        int rc = ::uncompress(dst.data(), &outLen, src.data(), src.size());
        if (rc != Z_OK || outLen != dst.size()) return bad("gzip: stream invalid or wrong size");
        return {};
    }
    }
}

Result<size_t> compress(uint8_t algo, std::span<const uint8_t> src, std::span<uint8_t> dst, uint8_t level) {
    const CompressInfo* info = compressInfo(algo);
    if (!info || !info->storedInBlockPointer)
        return makeError(UZFS_EINVAL, "compression value " + std::to_string(algo) + " cannot be used to write");
    switch (CompressAlgo(algo)) {
    case CompressAlgo::Off:
        if (src.size() > dst.size()) return size_t(0);
        std::memcpy(dst.data(), src.data(), src.size());
        return src.size();
    case CompressAlgo::Lzjb: return lzjbCompress(src, dst);
    case CompressAlgo::Zle: return zleCompress(src, dst);
    case CompressAlgo::Lz4: {
        if (dst.size() < 5) return size_t(0);
        size_t clen = lz4BlockCompress(src, dst.subspan(4));
        if (clen == 0) return size_t(0);
        storeBE32(dst.data(), uint32_t(clen));
        return clen + 4;
    }
    case CompressAlgo::Zstd: {
#if USERZFS_HAVE_ZSTD
        // S04 §9: header (clen, version_level) then one zstd frame with no
        // checksum, content size or dictionary ID.  The frame keeps its
        // magic number, as in the zstd blocks of pools made by OpenZFS
        // (golden pools decode as standard frames; spec question on S04 §9).
        const uint8_t code = level == 0 ? 3 : level;
        auto lib = zstdLibraryLevel(code);
        if (!lib) return makeError(UZFS_EINVAL, "zstd level code " + std::to_string(level) + " is not valid");
        if (dst.size() <= kZstdHeaderSize) return size_t(0);
        ZSTD_CCtx* cctx = ZSTD_createCCtx();
        if (!cctx) return makeError(UZFS_ENOMEM, "zstd: out of memory");
        ZSTD_CCtx_setParameter(cctx, ZSTD_c_compressionLevel, *lib);
        ZSTD_CCtx_setParameter(cctx, ZSTD_c_checksumFlag, 0);
        ZSTD_CCtx_setParameter(cctx, ZSTD_c_contentSizeFlag, 0);
        ZSTD_CCtx_setParameter(cctx, ZSTD_c_dictIDFlag, 0);
        size_t n = ZSTD_compress2(cctx, dst.data() + kZstdHeaderSize, dst.size() - kZstdHeaderSize, src.data(), src.size());
        ZSTD_freeCCtx(cctx);
        if (ZSTD_isError(n)) {
            if (ZSTD_getErrorCode(n) == ZSTD_error_dstSize_tooSmall) return size_t(0);
            return makeError(UZFS_EIO, std::string("zstd: ") + ZSTD_getErrorName(n));
        }
        writeZstdHeader(std::span<uint8_t, kZstdHeaderSize>(dst.data(), kZstdHeaderSize), uint32_t(n), code,
                        uint32_t(ZSTD_versionNumber()));
        return n + kZstdHeaderSize;
#else
        return makeError(UZFS_ENOTSUP, "zstd compression is not available (built without libzstd)");
#endif
    }
    default: {
        int zlevel = int(algo) - 4;
        uLongf outLen = dst.size();
        int rc = ::compress2(dst.data(), &outLen, src.data(), src.size(), zlevel);
        if (rc == Z_BUF_ERROR) return size_t(0);
        if (rc != Z_OK) return makeError(UZFS_EIO, "gzip: compression failed");
        return size_t(outLen);
    }
    }
}

} // namespace userzfs::codec
