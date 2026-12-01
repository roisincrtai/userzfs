// dsl_records.h — the DSL directory and dataset records (bonus buffers,
// spec S18 §3.2–3.3), decoded and encoded in full.
#pragma once

#include "../codec/byteorder.h"
#include "../format/blkptr.h"
#include "../util/result.h"

#include <array>
#include <cstdint>
#include <span>
#include <vector>

namespace userzfs::dsl {

constexpr uint8_t kTypeDslDir = 12;          // S18 §3.1 (object and bonus type)
constexpr uint8_t kTypeDslDataset = 16;
constexpr uint8_t kTypeChildMap = 13;
constexpr uint8_t kTypeSnapMap = 14;
constexpr uint8_t kTypeProps = 15;
constexpr uint8_t kTypeNextClones = 37;
constexpr uint8_t kTypeDirClones = 52;
constexpr uint8_t kTypeDeadlist = 50;
constexpr uint8_t kTypeDeadlistHeader = 51;
constexpr uint16_t kDirRecordSize = 256;
constexpr uint16_t kDatasetRecordSize = 320;
constexpr uint16_t kDeadlistHeaderSize = 320;  // S19 §3.1

constexpr uint64_t kDirFlagUsedBreakdown = 0x1;       // S18 §3.2 flags bit 0
constexpr uint64_t kDsFlagInconsistent = 0x1;         // S18 §3.3
constexpr uint64_t kDsFlagUniqueAccurate = 0x4;
constexpr uint64_t kDsFlagDeferDestroy = 0x8;
constexpr uint8_t kTypeUserHolds = 41;
constexpr uint64_t kDsFlagCaseInsensitive = 0x10000;

// Used-breakdown indices (S18 §3.2).
enum : int { kUsedByDataset = 0, kUsedBySnapshots = 1, kUsedByChildren = 2, kUsedByChildReserv = 3, kUsedByRefreserv = 4 };

struct DirRecord {
    uint64_t creationTime = 0, headDataset = 0, parent = 0, origin = 0, childMap = 0;
    uint64_t used = 0, compressed = 0, uncompressed = 0, quota = 0, reservation = 0;
    uint64_t props = 0, delegations = 0, flags = 0;
    std::array<uint64_t, 5> breakdown{};
    uint64_t clones = 0;

    static Result<DirRecord> decode(std::span<const uint8_t> bonus, ByteOrder order);
    std::vector<uint8_t> encode(ByteOrder order) const;
};

struct DatasetRecord {
    uint64_t directory = 0, prevSnap = 0, prevSnapTxg = 0, nextSnap = 0, snapMap = 0, children = 0;
    uint64_t creationTime = 0, creationTxg = 0, deadlist = 0;
    uint64_t referenced = 0, compressed = 0, uncompressed = 0, unique = 0;
    uint64_t fsid = 0, guid = 0, flags = 0;
    format::BlockPointer rootBp;          // hole when all zero
    uint64_t nextClones = 0, snapProps = 0, userHolds = 0;

    static Result<DatasetRecord> decode(std::span<const uint8_t> bonus, ByteOrder order);
    Result<std::vector<uint8_t>> encode(ByteOrder order) const;
};

// Hex key of S18 §2: lowercase hexadecimal, no prefix, no leading zeros.
std::string hexKey(uint64_t v);

} // namespace userzfs::dsl
