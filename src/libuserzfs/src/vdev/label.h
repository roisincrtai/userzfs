// label.h — leaf device geometry and the four vdev labels (spec S05).
//
// Used by the vdev layer (to check that an opened leaf is the device the
// configuration names) and by the pool layer (device scan, uberblock rings).
#pragma once

#include "../codec/nvlist.h"
#include "../platform/device.h"
#include "../util/result.h"

#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace userzfs::vdev {

// Sizes and offsets from S05 §2.2, §3 and §7.2.
constexpr uint64_t kLabelSize = 262144;            // one label, also the alignment unit for A
constexpr int kLabelCount = 4;
constexpr uint64_t kLabelNvOffset = 16384;         // configuration nvlist area, offset in a label
constexpr uint64_t kLabelNvSize = 114688;
constexpr uint64_t kLabelRingOffset = 131072;      // uberblock ring, offset in a label
constexpr uint64_t kLabelRingSize = 131072;
constexpr uint64_t kDataAreaStart = 4194304;       // two labels + boot region
constexpr uint64_t kBackReserved = 524288;         // two labels at the end
constexpr uint64_t kMinAlignedSize = 67108864;     // S05 §2.5

// S05 §2.1: the device size rounded down to a whole number of labels.
constexpr uint64_t alignedDeviceSize(uint64_t deviceSize) { return deviceSize / kLabelSize * kLabelSize; }

// S05 §2.2: device offset of label `index` (0..3) for aligned size `aligned`.
constexpr uint64_t labelOffset(int index, uint64_t aligned) {
    return index < 2 ? uint64_t(index) * kLabelSize : aligned - 4 * kLabelSize + uint64_t(index) * kLabelSize;
}

// S05 §2.3: end (exclusive) of the data area.
constexpr uint64_t dataAreaEnd(uint64_t aligned) { return aligned - kBackReserved; }

// S06 §3.1: log2 of the uberblock slot size for a top-level ashift.
constexpr uint32_t uberblockSlotShift(uint64_t ashift) {
    return ashift < 10 ? 10 : ashift > 13 ? 13 : uint32_t(ashift);
}

constexpr uint64_t kNoTxgLimit = std::numeric_limits<uint64_t>::max();

// One label whose nvlist area verified and unpacked (S05 §8.2).
struct LabelRecord {
    int index = 0;               // 0..3
    bool hasTxg = false;         // auxiliary labels have none
    uint64_t txg = 0;
    codec::NvList config;
};

struct DeviceLabels {
    uint64_t alignedSize = 0;
    std::vector<LabelRecord> labels;      // valid and trusted, in index order
    std::vector<std::string> notes;       // why other labels were not used
    bool trailingForeign = false;         // labels 2 and 3 belong to another pool (S05 §8.3)
    // Indices of the labels whose uberblock rings may be read (S06 §5.3).
    std::vector<int> ringLabels() const;
};

// Reads `out.size()` bytes at any device offset, going through a sector-aligned
// temporary when the request is not aligned to the device's logical sector.
Result<void> readDeviceBytes(platform::Device& dev, uint64_t offset, std::span<uint8_t> out);

// Writes `data` at any device offset.  Unaligned edges are merged with the
// sectors' current contents (read-modify-write of the first and last sector).
Result<void> writeDeviceBytes(platform::Device& dev, uint64_t offset, std::span<const uint8_t> data);

// Reads and validates all four labels and applies the trailing-label rule of
// S05 §8.3 (labels 2 and 3 of another pool are dropped).  Fails only when the
// device cannot be used at all (too small); a device without valid labels
// yields an empty list with notes.
Result<DeviceLabels> readDeviceLabels(platform::Device& dev);

// S05 §8.3: the label to use with txg limit `txgLimit`, or nullptr.
const LabelRecord* chooseLabel(const std::vector<LabelRecord>& labels, uint64_t txgLimit = kNoTxgLimit);

} // namespace userzfs::vdev
