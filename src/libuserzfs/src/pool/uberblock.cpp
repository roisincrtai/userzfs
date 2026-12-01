// uberblock.cpp — decoding and ordering of uberblocks (spec S06).
#include "pool_reader.h"

#include "../codec/checksum.h"
#include "../codec/features.h"
#include "pool_writer.h"

#include <cstring>

namespace userzfs::pool {

namespace {

constexpr uint64_t kUberblockMagic = 0x00bab10c;   // S06 §2
constexpr size_t kUberblockWords = 27;
constexpr size_t kRootBpOffset = 40;

} // namespace

uint16_t Uberblock::mmpSequence() const {
    // mmp_config bit 1 marks bits 32–47 (the sequence) as valid (S06 §2.2).
    if (!mmpValid() || !(mmpConfig & 0x2)) return 0;
    return uint16_t(mmpConfig >> 32);
}

int compareUberblocks(const Uberblock& a, const Uberblock& b) {
    if (a.txg != b.txg) return a.txg > b.txg ? 1 : -1;
    if (a.timestamp != b.timestamp) return a.timestamp > b.timestamp ? 1 : -1;
    const uint16_t sa = a.mmpSequence(), sb = b.mmpSequence();
    if (sa != sb) return sa > sb ? 1 : -1;
    return 0;
}

Result<Uberblock> decodeUberblockSlot(std::span<const uint8_t> slot, uint64_t slotOffset) {
    if (slot.size() < kUberblockWords * 8 + codec::kEmbeddedRecordSize)
        return makeError(UZFS_EINVAL, "uberblock slot too small");

    // §2.1: the magic tells the writer's byte order.
    Uberblock ub;
    if (codec::load64(slot.data(), ByteOrder::Little) == kUberblockMagic) {
        ub.order = ByteOrder::Little;
    } else if (codec::load64(slot.data(), ByteOrder::Big) == kUberblockMagic) {
        ub.order = ByteOrder::Big;
    } else {
        return makeError(UZFS_ENOENT, "no uberblock in slot");
    }
    // §3.2: label checksum over the whole slot, verifier = the slot's offset.
    if (auto r = codec::embeddedChecksumVerify(codec::EmbeddedKind::Label, slot, codec::labelVerifier(slotOffset)); !r)
        return makeError(UZFS_ECKSUM, "uberblock slot checksum: " + r.error().message);

    auto word = [&](size_t i) { return codec::load64(slot.data() + i * 8, ub.order); };
    ub.magic = word(0);
    ub.version = word(1);
    ub.txg = word(2);
    ub.guidSum = word(3);
    ub.timestamp = word(4);
    ub.softwareVersion = word(21);
    ub.mmpMagic = word(22);
    ub.mmpDelay = word(23);
    ub.mmpConfig = word(24);
    ub.checkpointTxg = word(25);
    ub.reflowInfo = word(26);
    // §2.2: the multihost words mean nothing without the multihost magic.
    if (!ub.mmpValid()) ub.mmpDelay = ub.mmpConfig = 0;

    std::span<const uint8_t, format::kBlockPointerSize> raw(slot.data() + kRootBpOffset, format::kBlockPointerSize);
    auto bp = format::decodeBlockPointer(raw, ub.order);
    if (bp) {
        ub.rootBp = std::move(bp.value());
    } else if (bp.error().code == UZFS_ENOTSUP) {
        // Decoder not available: keep the stored bytes for the layers above.
        std::memcpy(ub.rootBp.raw.data(), raw.data(), raw.size());
    } else {
        return makeError(UZFS_ECORRUPT, "uberblock root block pointer: " + bp.error().message);
    }
    return ub;
}

uint64_t vdevGuidSum(const vdev::Vdev& v) {
    uint64_t sum = v.guid();   // unsigned wraparound is the rule (S06 §5.1)
    for (const auto& child : v.children()) sum += vdevGuidSum(*child);
    return sum;
}

Result<void> checkGuidSum(const NvList& trustedVdevTree, const Uberblock& ub) {
    const uint64_t sum = guidSumOf(trustedVdevTree);
    if (sum != ub.guidSum)
        return makeError(UZFS_ECORRUPT, "vdev guid sum " + std::to_string(sum) + " of the trusted configuration differs from " +
                                            std::to_string(ub.guidSum) + " in the uberblock of txg " + std::to_string(ub.txg));
    return {};
}

Result<void> checkLabelFeatures(const NvList& labelConfig, uint64_t version) {
    if (!((version >= 1 && version <= 28) || version == 5000))
        return makeError(UZFS_ENOTSUP, "pool version " + std::to_string(version) + " is not supported");
    if (version < 5000) return {};
    const NvList* features = labelConfig.getNvList("features_for_read");
    if (!features) return makeError(UZFS_ECORRUPT, "label has no features_for_read");
    std::string unsupported;
    for (const auto& p : features->pairs()) {
        const codec::FeatureInfo* info = codec::featureByGuid(p.name);
        if (!info || !info->supportedRead) unsupported += (unsupported.empty() ? "" : ", ") + p.name;
    }
    if (!unsupported.empty())
        return makeError(UZFS_EFEATURE, "pool needs features this library cannot read: " + unsupported);
    return {};
}

} // namespace userzfs::pool
