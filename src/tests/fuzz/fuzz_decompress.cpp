// fuzz_decompress — the decompressors (S04): lzjb, gzip, zle, lz4, zstd, at
// any logical size; corrupt input fails, never writes past the output.
#include "codec/compress.h"

#include <cstring>
#include <vector>

using namespace userzfs;

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    if (size < 4) return 0;
    const uint8_t algo = data[0] % codec::kCompressAlgoCount;
    const size_t lsize = 1 + ((size_t(data[1]) | size_t(data[2]) << 8 | size_t(data[3] & 0x1f) << 16));   // ≤ 2 MiB
    std::span<const uint8_t> src(data + 4, size - 4);
    std::vector<uint8_t> out(lsize + 64, 0xa5);   // a guard band after the output
    auto r = codec::decompress(algo, src, std::span<uint8_t>(out.data(), lsize));
    for (size_t i = lsize; i < out.size(); ++i)
        if (out[i] != 0xa5) __builtin_trap();
    (void)r;
    (void)codec::lzjbDecompress(src, std::span<uint8_t>(out.data(), lsize));
    (void)codec::zleDecompress(src, std::span<uint8_t>(out.data(), lsize));
    (void)codec::lz4BlockDecompress(src, std::span<uint8_t>(out.data(), lsize));
    (void)codec::parseZstdHeader(src);
    for (size_t i = lsize; i < out.size(); ++i)
        if (out[i] != 0xa5) __builtin_trap();
    // What compresses must decompress to itself.
    if (algo == uint8_t(codec::CompressAlgo::Lz4) || algo == uint8_t(codec::CompressAlgo::Lzjb) ||
        algo == uint8_t(codec::CompressAlgo::Zle)) {
        std::vector<uint8_t> packed(src.size());
        auto n = codec::compress(algo, src, packed);
        if (n && *n) {
            std::vector<uint8_t> back(src.size());
            if (!codec::decompress(algo, std::span<const uint8_t>(packed.data(), *n), back) ||
                std::memcmp(back.data(), src.data(), src.size()) != 0)
                __builtin_trap();
        }
    }
    return 0;
}
