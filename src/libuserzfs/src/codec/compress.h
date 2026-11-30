// compress.h — block compression algorithms and framing (spec S04).
#pragma once

#include "../util/result.h"

#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

namespace userzfs::codec {

// Algorithm numbers (S04 §2).
enum class CompressAlgo : uint8_t {
    Inherit = 0,
    On = 1,
    Off = 2,
    Lzjb = 3,
    Empty = 4,
    Gzip1 = 5,
    Gzip9 = 13,
    Zle = 14,
    Lz4 = 15,
    Zstd = 16,
};
constexpr unsigned kCompressAlgoCount = 17;

struct CompressInfo {
    std::string_view name;
    bool storedInBlockPointer;
    bool canDecompress;  // implemented today
    bool canCompress;    // implemented today
};

const CompressInfo* compressInfo(uint8_t algo);

// Resolves the property value "on" (S04 §6).
inline CompressAlgo resolveCompressOn(bool lz4Enabled) {
    return lz4Enabled ? CompressAlgo::Lz4 : CompressAlgo::Lzjb;
}

// Decompresses a block's physical bytes (`src`, psize bytes including
// padding) into exactly dst.size() (= lsize) bytes.
Result<void> decompress(uint8_t algo, std::span<const uint8_t> src, std::span<uint8_t> dst);

// Compresses `src` into `dst` (its size is the most the caller will accept).
// Returns the length of the compressed stream including framing, or 0 if it
// does not fit (the block is then stored uncompressed). The caller pads the
// stream with zeros up to the allocated size. `level` is used by zstd (ZFS
// level code, S04 §9.1); gzip takes its level from the algorithm number.
Result<size_t> compress(uint8_t algo, std::span<const uint8_t> src, std::span<uint8_t> dst, uint8_t level = 0);

// --- zstd framing (S04 §9) ---

struct ZstdHeader {
    uint32_t compressedLength = 0;
    uint8_t level = 0;      // ZFS level code; 0 if unknown
    uint32_t version = 0;   // zstd library version of the writer; 0 if unknown
};

constexpr size_t kZstdHeaderSize = 8;

Result<ZstdHeader> parseZstdHeader(std::span<const uint8_t> block);
void writeZstdHeader(std::span<uint8_t, kZstdHeaderSize> out, uint32_t compressedLength, uint8_t level,
                     uint32_t version);
// Maps a ZFS zstd level code to the library level (S04 §9.1).
std::optional<int> zstdLibraryLevel(uint8_t code);

// --- raw codecs (exposed for tests) ---

Result<void> lzjbDecompress(std::span<const uint8_t> src, std::span<uint8_t> dst);
size_t lzjbCompress(std::span<const uint8_t> src, std::span<uint8_t> dst);  // 0 = did not fit
Result<void> zleDecompress(std::span<const uint8_t> src, std::span<uint8_t> dst);
size_t zleCompress(std::span<const uint8_t> src, std::span<uint8_t> dst);
Result<void> lz4BlockDecompress(std::span<const uint8_t> src, std::span<uint8_t> dst);
size_t lz4BlockCompress(std::span<const uint8_t> src, std::span<uint8_t> dst);

} // namespace userzfs::codec
