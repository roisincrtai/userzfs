// zap_format.h — on-disk constants of ZAP objects (spec S11 §3, §4).
#pragma once

#include <cstdint>

namespace userzfs::zap {

// S11 §4.1: first 64-bit word of a block.
inline constexpr uint64_t kBlockTypeLeaf = 0x8000000000000000ULL;
inline constexpr uint64_t kBlockTypeHeader = 0x8000000000000001ULL;
inline constexpr uint64_t kBlockTypeMicro = 0x8000000000000003ULL;

// S11 §4.2.
inline constexpr uint64_t kFatMagic = 0x00000002F52AB2ABULL;
inline constexpr uint32_t kLeafMagic = 0x02AB1EAFu;

// S11 §4.3.
inline constexpr uint32_t kMicroSlotSize = 64;
inline constexpr uint32_t kMicroNameField = 50;
inline constexpr uint32_t kMicroNameOffset = 14;
inline constexpr uint32_t kMicroMaxBlock = 1048576;     // S11 §5.7 (large micro ZAP limit)
inline constexpr uint32_t kMicroMaxBlockPlain = 131072; // S11 §5.7 without large_microzap; MOS (§8 q6)
inline constexpr uint32_t kMicroBlockStep = 512;        // S11 §3.2: micro sizes are multiples of 512
inline constexpr uint32_t kMicroMaxNameLen = 49;        // S11 §3.1: name bytes before the NUL
inline constexpr uint32_t kMicroEntryValue = 0, kMicroEntryCd = 8, kMicroEntryReserved = 12;   // S11 §3.2.2
inline constexpr uint32_t kMicroMaxCd = 65535;          // S11 §5.3
inline constexpr uint32_t kFatMaxBlock = 1048576;       // S11 §4.7: largest fat ZAP block
inline constexpr uint32_t kConvertedBlockSize = 16384;  // S11 §5.7.1: fat ZAPs converted from micro
inline constexpr uint32_t kMaxNameBytes = 256;          // S11 §3.1: string key incl. NUL, binary key bytes
inline constexpr uint32_t kMaxValueBytes = 8192;        // S11 §3.1: s * n
inline constexpr uint32_t kChunkSize = 24;
inline constexpr uint32_t kChunkPayload = 21;
inline constexpr uint32_t kLeafHeaderSize = 48;
inline constexpr uint16_t kChainEnd = 0xFFFF;

// S11 §3.6: chunk type bytes.
inline constexpr uint8_t kChunkEntry = 252;
inline constexpr uint8_t kChunkArray = 251;
inline constexpr uint8_t kChunkFree = 253;

// S11 §4.4: ZAP flags.
inline constexpr uint64_t kZapFlagHash64 = 1;
inline constexpr uint64_t kZapFlagBinaryKeys = 2;
inline constexpr uint64_t kZapFlagPreHashed = 4;
inline constexpr uint64_t kZapFlagsKnown = kZapFlagHash64 | kZapFlagBinaryKeys | kZapFlagPreHashed;

// S11 §4.5: normalisation flags.
inline constexpr uint64_t kNormUpper = 0x02;
inline constexpr uint64_t kNormLower = 0x04;
inline constexpr uint64_t kNormNFD = 0x10;
inline constexpr uint64_t kNormNFC = 0x50;
inline constexpr uint64_t kNormNFKD = 0x20;
inline constexpr uint64_t kNormNFKC = 0x60;

// S11 §4.6: leaf flags.
inline constexpr uint8_t kLeafFlagCdSorted = 1;

// S11 §5.1.1.
inline constexpr uint64_t kCrc64Poly = 0xC96C5795D7870F42ULL;

// Fat header field offsets (S11 §3.3).
namespace fathdr {
inline constexpr uint32_t blockType = 0, magic = 8, tableBlock = 16, tableBlocks = 24, tableShift = 32,
                          nextTableBlock = 40, blocksCopied = 48, freeBlock = 56, leafCount = 64,
                          entryCount = 72, salt = 80, normFlags = 88, flags = 96;
}

// Leaf header field offsets (S11 §3.5.1).
namespace leafhdr {
inline constexpr uint32_t blockType = 0, reserved = 8, prefix = 16, magic = 24, freeChunks = 28,
                          entries = 30, prefixLen = 32, freeList = 34, flags = 36;
}

// Internal helpers shared by the ZAP sources (zap_hash.cpp).
uint64_t crc64Step(uint64_t h, uint8_t x);
uint64_t crc64TableEntry(unsigned i);
bool validNormFlags(uint64_t normFlags);

} // namespace userzfs::zap
