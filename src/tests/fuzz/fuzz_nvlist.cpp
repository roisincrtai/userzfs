// fuzz_nvlist — packed nvlist decoding (S01): any input decodes or fails;
// what decodes packs again in both encodings and decodes to the same list.
#include "codec/nvlist.h"

#include <cstdint>
#include <cstdlib>

using namespace userzfs;

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    auto nv = codec::nvUnpack(std::span<const uint8_t>(data, size));
    if (!nv) return 0;
    (void)nv->getUint64("guid");
    (void)nv->getString("name");
    (void)nv->getNvList("vdev_tree");
    (void)nv->getNvListArray("children");
    (void)nv->getUint64Array("hole_array");
    for (auto enc : {codec::NvEncoding::Native, codec::NvEncoding::Xdr}) {
        auto packed = codec::nvPack(*nv, enc);
        if (!packed) continue;   // e.g. a list too deep to encode again
        auto again = codec::nvUnpack(*packed);
        if (!again || !(*again == *nv)) std::abort();   // a round trip must be lossless
    }
    return 0;
}
