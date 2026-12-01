// fuzz_label — label parsing and configuration assembly (S05 §8): the input
// is a label nvlist area; its embedded checksum is made valid so the parser
// behind it is reached.  The label is read from a RAM device, grouped into a
// pool (findPools) and its vdev tree built (no device can be opened).
#include "codec/checksum.h"
#include "codec/nvlist.h"
#include "platform/device.h"
#include "pool/pool_reader.h"
#include "vdev/label.h"
#include "vdev/vdev.h"

#include <cstring>

using namespace userzfs;

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    if (size < 1) return 0;
    const int index = data[0] & 3;     // which of the four labels carries the input
    const bool both = data[0] & 4;     // and a second copy in label (index ^ 1)
    data++, size--;
    auto dev = platform::makeMemoryDevice("fz-label", vdev::kMinAlignedSize, 512);
    const uint64_t aligned = vdev::alignedDeviceSize(dev->info().size);
    std::vector<uint8_t> area(vdev::kLabelNvSize, 0);
    std::memcpy(area.data(), data, std::min(size, area.size() - codec::kEmbeddedRecordSize));
    for (int l : {index, both ? index ^ 1 : -1}) {
        if (l < 0) continue;
        const uint64_t at = vdev::labelOffset(l, aligned) + vdev::kLabelNvOffset;
        if (!codec::embeddedChecksumWrite(codec::EmbeddedKind::Label, area, codec::labelVerifier(at))) return 0;
        if (!dev->write(at, area)) return 0;
    }
    auto labels = vdev::readDeviceLabels(*dev);
    if (!labels) return 0;
    (void)labels->ringLabels();
    (void)vdev::chooseLabel(labels->labels);
    (void)vdev::chooseLabel(labels->labels, 5);

    pool::DeviceLabelInfo info;
    info.path = "ram:fz-label";
    info.readable = true;
    for (auto& rec : labels->labels) info.labels.push_back(pool::Label{rec.index, rec.txg, rec.config});
    // Two devices claiming the same labels exercise the duplicate rules.
    std::vector<pool::DeviceLabelInfo> devices = {info, info};
    devices[1].path = "ram:fz-label-2";
    for (const auto& cand : pool::findPools(devices)) {
        (void)pool::checkLabelFeatures(cand.config, cand.config.getUint64("version").value_or(0));
        const auto* tree = cand.config.getNvList("vdev_tree");
        if (!tree) continue;
        auto refuse = [](const std::string&) -> Result<std::shared_ptr<platform::Device>> {
            return makeError(UZFS_ENOENT, "no devices while fuzzing");
        };
        for (bool verify : {true, false}) {
            vdev::VdevTreeBuilder::Options o;
            o.verifyLabels = verify;
            o.poolVersion = cand.config.getUint64("version").value_or(0);
            auto root = vdev::VdevTreeBuilder::build(*tree, refuse, o);
            if (root) {
                (void)pool::vdevGuidSum(**root);
                (void)(*root)->allocatedSize(4096);
            }
        }
    }
    return 0;
}
