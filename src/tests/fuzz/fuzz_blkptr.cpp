// fuzz_blkptr — block pointer decoding (S07) and the verified read path
// behind it: the first 128 bytes are a block pointer, the rest is what every
// DVA reads.  Gang headers, embedded payloads, holes and decompression of
// whatever passes the checksum are reached.
#include "dmu/block_reader.h"
#include "format/blkptr.h"

#include <cstring>

using namespace userzfs;

namespace {
struct Source : dmu::DvaSource {
    std::span<const uint8_t> bytes;
    dmu::TopLevelInfo topLevel(uint32_t vdev) override {
        dmu::TopLevelInfo t;
        t.exists = vdev < 3;
        t.hole = vdev == 2;
        t.sizeKnown = true;
        t.ashift = vdev == 1 ? 12 : 9;
        t.asize = 1ull << 34;
        t.nparity = vdev == 1 ? 1 : 0;
        return t;
    }
    Result<void> readDva(const format::Dva& dva, std::span<uint8_t> out, int variant) override {
        if (variant > 1) return makeError(UZFS_ENOENT, "no more variants");
        if (bytes.empty()) return makeError(UZFS_EIO, "nothing");
        // Each DVA and variant sees the input from a different start.
        size_t pos = size_t(dva.offset + uint64_t(variant) * 7) % bytes.size();
        for (auto& b : out) {
            b = bytes[pos];
            pos = (pos + 1) % bytes.size();
        }
        return {};
    }
};
} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    if (size < format::kBlockPointerSize + 1) return 0;
    const ByteOrder order = data[0] & 1 ? ByteOrder::Big : ByteOrder::Little;
    std::array<uint8_t, format::kBlockPointerSize> raw;
    std::memcpy(raw.data(), data + 1, raw.size());
    auto bp = format::decodeBlockPointer(raw, order);
    if (!bp) return 0;
    (void)bp->describe();
    (void)bp->totalAsize();
    (void)bp->isGang();
    (void)bp->copies();
    if (bp->embedded) (void)format::embeddedPayload(*bp);
    auto enc = format::encodeBlockPointer(*bp, order);
    if (enc) {
        auto again = format::decodeBlockPointer(*enc, order);
        if (!again) __builtin_trap();   // what was decoded must encode to something decodable
    }
    // Keep allocations of the read path modest.
    if (bp->lsize > (4u << 20) || bp->psize > (4u << 20)) return 0;
    Source src;
    src.bytes = std::span<const uint8_t>(data + 1 + raw.size(), size - 1 - raw.size());
    dmu::ReadStats stats;
    for (auto trust : {dmu::ConfigTrust::Trusted, dmu::ConfigTrust::Untrusted}) {
        auto r = dmu::readVerifiedBlock(src, *bp, stats, trust);
        if (r && r->size() != bp->lsize && !bp->embedded) __builtin_trap();
    }
    return 0;
}
