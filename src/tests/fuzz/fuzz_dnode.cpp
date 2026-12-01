// fuzz_dnode — dnode blocks (S09 §4.5, S10) and the DSL records carried in
// bonus buffers (S18 §3).
#include "dmu/objset.h"
#include "dsl/dsl_records.h"

#include <vector>

using namespace userzfs;

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    if (size < 1) return 0;
    const ByteOrder order = data[0] & 1 ? ByteOrder::Big : ByteOrder::Little;
    std::span<const uint8_t> b(data + 1, size - 1);
    auto slots = dmu::dnodeSlotMap(b);
    if (slots) {
        for (size_t i = 0; i < slots->size(); ++i) {
            const int n = (*slots)[i];
            if (n <= 0) continue;
            auto d = dmu::decodeDnode(b.subspan(i * dmu::kDnodeSlotSize, size_t(n) * dmu::kDnodeSlotSize), order, i);
            if (!d) continue;
            (void)d->logicalSize();
            (void)d->usedBytes();
            (void)dsl::DatasetRecord::decode(d->bonus, order);
            (void)dsl::DirRecord::decode(d->bonus, order);
        }
    }
    (void)dsl::DatasetRecord::decode(b, order);
    (void)dsl::DirRecord::decode(b, order);
    return 0;
}
