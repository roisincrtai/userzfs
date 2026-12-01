// fuzz_spacemap — space map entry decoding (S14 §2.3–2.5, §4.1).
#include "space/space_manager.h"

using namespace userzfs;

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    if (size < 1) return 0;
    const ByteOrder order = data[0] & 1 ? ByteOrder::Big : ByteOrder::Little;
    const uint64_t blockSize = uint64_t(512) << ((data[0] >> 1) % 10);
    auto entries = space::smap::decode(std::span<const uint8_t>(data + 1, size - 1), order, blockSize);
    if (!entries) return 0;
    std::array<uint64_t, space::smap::kHistogramBuckets> hist{};
    for (const auto& e : *entries)
        if (e.isFree && e.run) space::smap::addHistogramSegment(hist, e.run << 9, 9);
    return 0;
}
