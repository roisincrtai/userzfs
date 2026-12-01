// history.h — the pool history object (spec S08 §3.6, §6.2): creation,
// appending records to the ring, reading every valid record.
//
// The WritablePool members logCommand / logInternal / history are defined in
// history.cpp on top of these functions.
#pragma once

#include "../codec/nvlist.h"
#include "../util/result.h"

#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <vector>

namespace userzfs::write { class ObjectWriter; }
namespace userzfs::dmu { class ObjectSet; }

namespace userzfs::dsl {

using codec::NvList;

namespace history {

constexpr uint8_t kTypeHistory = 29;           // S08 §3.2
constexpr uint8_t kTypeHistoryOffsets = 30;
constexpr uint32_t kBlockSize = 131072;        // S08 §5
constexpr uint16_t kBonusLength = 40;
constexpr uint64_t kMinPhysical = 131072;
constexpr uint64_t kMaxPhysical = 1073741824;

// Record keys (S08 §3.6).
inline constexpr const char* kTime = "history time";
inline constexpr const char* kWho = "history who";
inline constexpr const char* kHost = "history hostname";
inline constexpr const char* kCommand = "history command";
inline constexpr const char* kInternalName = "internal_name";
inline constexpr const char* kInternalStr = "history internal str";
inline constexpr const char* kInternalEvent = "history internal event";
inline constexpr const char* kTxg = "history txg";
inline constexpr const char* kDsName = "dsname";
inline constexpr const char* kDsId = "dsid";
inline constexpr const char* kIoctl = "ioctl";

// The 40-byte offsets record (bonus of the history object).
struct Offsets {
    uint64_t createLength = 0, physicalSize = 0, logicalStart = 0, logicalEnd = 0, recordsLost = 0;
};

// Initial physical size for a pool whose normal class has `usable` bytes:
// min(max(⌊usable / 1000⌋, 131072), 1 GiB).
uint64_t initialPhysicalSize(uint64_t usable);

// Creates the history object in `mos` (the caller stores its number as the
// object-directory entry `history`).
Result<uint64_t> create(write::ObjectWriter& mos, uint64_t usableSpace);

// Appends one record (packed in native encoding) in the open txg: evicts the
// oldest ring records when needed; the first command record closes the
// preserved region.  A record larger than the ring is dropped.
Result<void> append(write::ObjectWriter& mos, uint64_t object, const NvList& record);

// Every valid record, oldest first: the preserved region, then the ring.
Result<std::vector<NvList>> read(write::ObjectWriter& mos, uint64_t object);
Result<std::vector<NvList>> read(dmu::ObjectSet& mos, uint64_t object);

} // namespace history
} // namespace userzfs::dsl
