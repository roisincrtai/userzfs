// fuzz_zap — ZAP parsing (S11): micro and fat ZAPs (header, pointer table,
// leaves, chains) from blocks cut out of the input.
#include "zap/zap.h"

#include <cstring>

using namespace userzfs;

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    if (size < 2) return 0;
    const uint32_t blockSize = 512u << (data[0] % 9);   // 512 B … 128 KiB
    const ByteOrder order = data[1] & 1 ? ByteOrder::Big : ByteOrder::Little;
    const bool mos = data[1] & 2;
    data += 2, size -= 2;
    const uint64_t blocks = (size + blockSize - 1) / blockSize;
    uint64_t fetches = 0;
    zap::BlockFetcher fetch = [&](uint64_t id) -> Result<dmu::BlockData> {
        if (++fetches > 4096) return makeError(UZFS_EIO, "too many fetches");
        auto buf = std::make_shared<std::vector<uint8_t>>(blockSize, 0);
        if (id < blocks) std::memcpy(buf->data(), data + id * blockSize, std::min<uint64_t>(blockSize, size - id * blockSize));
        else if (id > (1u << 20)) return makeError(UZFS_EIO, "beyond the object");
        dmu::BlockData d;
        d.bytes = buf;
        d.order = order;
        return d;
    };
    zap::ZapOpenOptions opts;
    if (mos) opts.maxMicroBlock = zap::kMosMicroMaxBlock;
    auto z = zap::Zap::open(fetch, blockSize, opts);
    if (!z) return 0;
    std::string firstName;
    uint64_t n = 0;
    (void)z->forEach([&](const zap::ZapEntry& e) {
        if (firstName.empty()) firstName = e.name;
        return ++n < 10000;
    });
    (void)z->count();
    (void)z->lookup("root_dataset");
    (void)z->lookupUint64("config");
    if (!firstName.empty()) {
        (void)z->lookup(firstName);
        (void)z->lookup(firstName, zap::MatchMode::Normalised);
    }
    const uint64_t key[2] = {1, 2};
    (void)z->lookupKey(key);
    (void)z->verify();
    return 0;
}
