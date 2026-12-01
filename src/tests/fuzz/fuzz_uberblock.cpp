// fuzz_uberblock — uberblock slots and the selection order (S06 §5.2–5.5):
// the input is cut into ring slots whose checksums are made valid; every slot
// decodes or is refused, and the valid ones are ordered.
#include "codec/checksum.h"
#include "pool/pool_reader.h"

#include <algorithm>
#include <cstring>

using namespace userzfs;

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    if (size < 2) return 0;
    const uint32_t shift = 10 + (data[0] & 3);   // slot sizes of S06 §3.1
    const bool fix = !(data[0] & 0x80);          // leave some checksums as they are
    data++, size--;
    const size_t slot = size_t(1) << shift;
    std::vector<pool::Uberblock> found;
    for (size_t off = 0; off < size && found.size() < 128; off += slot) {
        std::vector<uint8_t> buf(slot, 0);
        std::memcpy(buf.data(), data + off, std::min(slot, size - off));
        const uint64_t at = 0x20000 + off;
        if (fix) (void)codec::embeddedChecksumWrite(codec::EmbeddedKind::Label, buf, codec::labelVerifier(at),
                                                    (buf[0] == 0) ? ByteOrder::Big : ByteOrder::Little);
        auto ub = pool::decodeUberblockSlot(buf, at);
        if (!ub) continue;
        (void)ub->mmpSequence();
        (void)ub->rootBp.describe();
        found.push_back(*ub);
    }
    std::stable_sort(found.begin(), found.end(),
                     [](const pool::Uberblock& a, const pool::Uberblock& b) { return pool::compareUberblocks(a, b) > 0; });
    for (size_t i = 1; i < found.size(); ++i)
        if (pool::compareUberblocks(found[i - 1], found[i]) < 0) __builtin_trap();   // the order is total
    codec::NvList tree;
    tree.addString("type", "root");
    tree.addUint64("guid", 1);
    for (const auto& ub : found) (void)pool::checkGuidSum(tree, ub);
    return 0;
}
