// label.cpp — reading and choosing vdev labels (spec S05 §4, §8.2, §8.3).
#include "label.h"

#include "../codec/checksum.h"

#include <algorithm>

namespace userzfs::vdev {

using codec::NvList;

std::vector<int> DeviceLabels::ringLabels() const {
    if (trailingForeign) return {0, 1};
    return {0, 1, 2, 3};
}

Result<void> readDeviceBytes(platform::Device& dev, uint64_t offset, std::span<uint8_t> out) {
    if (out.empty()) return {};
    const uint64_t sector = std::max<uint32_t>(dev.info().logicalSector, 1);
    if (offset % sector == 0 && out.size() % sector == 0) return dev.read(offset, out);
    // Widen to whole sectors and copy the wanted part out.
    const uint64_t first = offset / sector * sector;
    const uint64_t end = (offset + out.size() + sector - 1) / sector * sector;
    std::vector<uint8_t> tmp(end - first);
    auto r = dev.read(first, tmp);
    if (!r) return r;
    std::copy_n(tmp.begin() + std::ptrdiff_t(offset - first), out.size(), out.begin());
    return {};
}

Result<void> writeDeviceBytes(platform::Device& dev, uint64_t offset, std::span<const uint8_t> data) {
    if (data.empty()) return {};
    const uint64_t sector = std::max<uint32_t>(dev.info().logicalSector, 1);
    if (offset % sector == 0 && data.size() % sector == 0) return dev.write(offset, data);
    // Widen to whole sectors: read them, overlay the new bytes, write back.
    const uint64_t first = offset / sector * sector;
    const uint64_t end = (offset + data.size() + sector - 1) / sector * sector;
    std::vector<uint8_t> tmp(end - first);
    if (auto r = dev.read(first, std::span<uint8_t>(tmp.data(), sector)); !r) return r;
    if (end - first > sector) {
        if (auto r = dev.read(end - sector, std::span<uint8_t>(tmp.data() + tmp.size() - sector, sector)); !r) return r;
    }
    std::copy(data.begin(), data.end(), tmp.begin() + std::ptrdiff_t(offset - first));
    return dev.write(first, tmp);
}

namespace {

// S05 §8.2 steps 1–4 for one label.  Returns the record or a reason.
Result<LabelRecord> readOneLabel(platform::Device& dev, int index, uint64_t aligned) {
    const uint64_t areaStart = labelOffset(index, aligned) + kLabelNvOffset;
    std::vector<uint8_t> area(kLabelNvSize);
    if (auto r = readDeviceBytes(dev, areaStart, area); !r)
        return makeError(UZFS_EIO, "label " + std::to_string(index) + ": " + r.error().message);
    // §4: the record sits in the last 40 bytes; the verifier is the absolute offset.
    if (auto r = codec::embeddedChecksumVerify(codec::EmbeddedKind::Label, area, codec::labelVerifier(areaStart)); !r)
        return makeError(UZFS_ECKSUM, "label " + std::to_string(index) + ": checksum: " + r.error().message);
    // §3.3: the nvlist occupies the area minus its checksum record.
    auto nv = codec::nvUnpack(std::span<const uint8_t>(area.data(), kLabelNvSize - codec::kEmbeddedRecordSize));
    if (!nv) return makeError(UZFS_ECORRUPT, "label " + std::to_string(index) + ": nvlist: " + nv.error().message);

    LabelRecord rec;
    rec.index = index;
    rec.config = std::move(nv.value());
    const auto guid = rec.config.getUint64("guid");
    const auto state = rec.config.getUint64("state");
    if (!guid || *guid == 0) return makeError(UZFS_ECORRUPT, "label " + std::to_string(index) + ": no guid");
    if (!state || *state > 4) return makeError(UZFS_ECORRUPT, "label " + std::to_string(index) + ": bad state");
    const auto txg = rec.config.getUint64("txg");
    if (!txg && *state != 3 && *state != 4)
        return makeError(UZFS_ECORRUPT, "label " + std::to_string(index) + ": no txg");
    rec.hasTxg = txg.has_value();
    rec.txg = txg.value_or(0);
    return rec;
}

} // namespace

Result<DeviceLabels> readDeviceLabels(platform::Device& dev) {
    DeviceLabels out;
    out.alignedSize = alignedDeviceSize(dev.info().size);
    if (out.alignedSize < kMinAlignedSize)
        return makeError(UZFS_EINVAL, "device too small for a pool member (S05 §2.5)");

    std::vector<LabelRecord> front, back;
    for (int l = 0; l < kLabelCount; ++l) {
        auto rec = readOneLabel(dev, l, out.alignedSize);
        if (!rec) {
            out.notes.push_back(rec.error().message);
            continue;
        }
        (l < 2 ? front : back).push_back(std::move(rec.value()));
    }

    // §8.3: identity comes from labels 0/1.  Labels 2/3 that name another pool
    // (left over from an earlier use of a grown device) are ignored with their rings.
    if (const LabelRecord* id = chooseLabel(front)) {
        const auto poolGuid = id->config.getUint64("pool_guid");
        std::vector<LabelRecord> kept;
        for (auto& rec : back) {
            if (rec.config.getUint64("pool_guid") == poolGuid) {
                kept.push_back(std::move(rec));
            } else {
                out.trailingForeign = true;
                out.notes.push_back("label " + std::to_string(rec.index) + ": belongs to another pool, ignored");
            }
        }
        back = std::move(kept);
    }
    out.labels = std::move(front);
    for (auto& rec : back) out.labels.push_back(std::move(rec));
    return out;
}

const LabelRecord* chooseLabel(const std::vector<LabelRecord>& labels, uint64_t txgLimit) {
    const LabelRecord* best = nullptr;
    const LabelRecord* unsynced = nullptr;   // auxiliary or txg-0 label (§5.3)
    for (const auto& rec : labels) {
        if (rec.hasTxg && rec.txg != 0) {
            if (rec.txg <= txgLimit && (!best || rec.txg > best->txg)) best = &rec;
        } else if (!unsynced) {
            unsynced = &rec;
        }
    }
    return best ? best : unsynced;
}

} // namespace userzfs::vdev
