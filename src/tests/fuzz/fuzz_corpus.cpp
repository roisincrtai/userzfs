// fuzz_corpus — seeds the fuzz corpora from pool images (the golden pools
// made by stock ZFS, and pools written by libuserzfs).
//
//   fuzz_corpus OUTDIR IMAGE...       (the images of one pool)
//
// Writes OUTDIR/<target>/<name> for the targets nvlist, label, uberblock,
// blkptr, zap, spacemap, decompress and dnode.
#include "codec/compress.h"
#include "dmu/block_reader.h"
#include "dmu/objset.h"
#include "dsl/dsl_records.h"
#include "format/objtype.h"
#include "platform/device.h"
#include "pool/pool_reader.h"
#include "vdev/label.h"
#include "vdev/vdev.h"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>

using namespace userzfs;
namespace fs = std::filesystem;

namespace {

std::string g_out, g_tag;
std::map<std::string, int> g_count;

void emit(const std::string& target, const std::vector<uint8_t>& bytes, int limit = 400) {
    int& n = g_count[target];
    if (n >= limit || bytes.empty()) return;
    fs::create_directories(g_out + "/" + target);
    std::ofstream f(g_out + "/" + target + "/" + g_tag + "-" + std::to_string(n++), std::ios::binary);
    f.write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size()));
}

std::vector<uint8_t> cat(std::initializer_list<uint8_t> head, std::span<const uint8_t> body, size_t max = 1 << 20) {
    std::vector<uint8_t> v(head);
    v.insert(v.end(), body.begin(), body.begin() + std::ptrdiff_t(std::min(body.size(), max)));
    return v;
}

uint8_t log2code(uint64_t v, uint64_t base) {
    uint8_t c = 0;
    while ((base << c) < v && c < 31) ++c;
    return c;
}

struct Walker {
    pool::PoolReader& pool;
    dmu::BlockReader& reader;
    std::set<std::pair<uint32_t, uint64_t>> seen;

    std::vector<uint8_t> physical(const format::BlockPointer& bp) {
        vdev::Vdev* top = pool.topLevel(bp.dva[0].vdev);
        if (!top || bp.psize == 0 || bp.psize > (1u << 20)) return {};
        const uint64_t unit = uint64_t(1) << top->ashift();
        std::vector<uint8_t> buf((bp.psize + unit - 1) / unit * unit);
        if (!top->readDva(bp.dva[0], buf, 0)) return {};
        buf.resize(bp.psize);
        return buf;
    }

    void block(const format::BlockPointer& bp, ByteOrder container) {
        if (bp.isHole()) return;
        auto raw = format::encodeBlockPointer(bp, container);
        if (raw) {
            std::vector<uint8_t> v = cat({uint8_t(container == ByteOrder::Big)}, *raw);
            if (!bp.embedded) {
                auto phys = physical(bp);
                v.insert(v.end(), phys.begin(), phys.begin() + std::ptrdiff_t(std::min<size_t>(phys.size(), 8192)));
                if (bp.compression != uint8_t(codec::CompressAlgo::Off) && !phys.empty()) {
                    const uint64_t l = bp.lsize - 1;
                    emit("decompress", cat({bp.compression, uint8_t(l), uint8_t(l >> 8), uint8_t((l >> 16) & 0x1f)}, phys), 300);
                }
            }
            emit("blkptr", v, 600);
        }
    }

    void objset(const format::BlockPointer& root, bool mos) {
        if (root.isHole() || root.embedded) return;
        block(root, ByteOrder::Little);
        auto os = dmu::ObjectSet::open(reader, root);
        if (!os) return;
        (void)(*os)->forEachObject([&](const dmu::DnodeInfo& d) {
            for (const auto& bp : d.blkptr) {
                if (bp.isHole() || !seen.insert({bp.dva[0].vdev, bp.dva[0].offset}).second) continue;
                block(bp, d.order);
            }
            auto dn = (*os)->dnode(d.object);
            if (!dn) return true;
            const auto info = format::objectTypeInfo(d.type);
            if (info.byteswap == format::ByteswapClass::Zap) {
                for (uint64_t b = 0; b <= std::min<uint64_t>(d.maxBlockId, 3); ++b) {
                    auto blk = dn->block(0, b);
                    if (blk) emit("zap", cat({log2code(d.dataBlockSize, 512), uint8_t((d.order == ByteOrder::Big) | (mos ? 2 : 0))},
                                             std::span<const uint8_t>(blk->data(), blk->size())), 500);
                }
            }
            if (mos && (d.type == 8 || d.type == 7)) {
                const uint64_t len = std::min<uint64_t>(d.logicalSize(), 1 << 18);
                auto bytes = dn->read(0, len);
                if (bytes) emit("spacemap", cat({uint8_t((d.order == ByteOrder::Big) | (log2code(d.dataBlockSize, 512) << 1))}, *bytes), 200);
            }
            if (mos && (d.type == 3 || d.type == 4)) {   // packed nvlists
                auto bytes = dn->read(0, std::min<uint64_t>(d.logicalSize(), 1 << 18));
                if (bytes) emit("nvlist", *bytes, 100);
            }
            if (mos && d.type == 16 && !d.bonus.empty()) {
                auto rec = dsl::DatasetRecord::decode(d.bonus, d.order);
                if (rec && !rec->rootBp.isHole()) objsets.push_back(rec->rootBp);
            }
            if (!d.bonus.empty()) emit("dnode", cat({uint8_t(d.order == ByteOrder::Big)}, d.bonus), 100);
            return true;
        });
        // Dnode blocks of the object set (the first level-0 blocks of the meta-dnode).
        for (const auto& bp : (*os)->metaDnode().blkptr) dnodeBlocks(bp, 4);
    }

    void dnodeBlocks(const format::BlockPointer& bp, int budget) {
        if (bp.isHole() || budget <= 0) return;
        auto b = reader.read(bp);
        if (!b) return;
        if (bp.level == 0) {
            emit("dnode", cat({uint8_t(b->order == ByteOrder::Big)}, std::span<const uint8_t>(b->data(), b->size())));
            return;
        }
        for (size_t i = 0; i + format::kBlockPointerSize <= b->size() && budget > 0; i += format::kBlockPointerSize, --budget) {
            auto c = format::decodeBlockPointer(
                std::span<const uint8_t, format::kBlockPointerSize>(b->data() + i, format::kBlockPointerSize), b->order);
            if (c) dnodeBlocks(*c, 1);
        }
    }
    std::vector<format::BlockPointer> objsets;
};

} // namespace

int main(int argc, char** argv) {
    if (argc < 3) {
        std::fprintf(stderr, "usage: fuzz_corpus OUTDIR IMAGE...\n");
        return 2;
    }
    g_out = argv[1];
    std::vector<std::string> images(argv + 2, argv + argc);
    g_tag = fs::path(images[0]).parent_path().filename().string() + "-" + fs::path(images[0]).stem().string();

    // Labels, rings and the label nvlists of every image.
    for (const auto& img : images) {
        auto dev = platform::openFileDevice(img, 0, true);
        if (!dev) continue;
        const uint64_t aligned = vdev::alignedDeviceSize((*dev)->info().size);
        for (int l = 0; l < 4; ++l) {
            std::vector<uint8_t> area(vdev::kLabelNvSize);
            if (!vdev::readDeviceBytes(**dev, vdev::labelOffset(l, aligned) + vdev::kLabelNvOffset, area)) continue;
            size_t used = area.size() - 40;
            while (used > 0 && area[used - 1] == 0) --used;
            emit("nvlist", std::vector<uint8_t>(area.begin(), area.begin() + std::ptrdiff_t(used + 8)));
            emit("label", cat({uint8_t(l | 4)}, std::span<const uint8_t>(area.data(), used + 8)));
            std::vector<uint8_t> ring(vdev::kLabelRingSize);
            if (!vdev::readDeviceBytes(**dev, vdev::labelOffset(l, aligned) + vdev::kLabelRingOffset, ring)) continue;
            for (uint32_t shift = 10; shift <= 13; ++shift)
                emit("uberblock", cat({uint8_t(shift - 10)}, std::span<const uint8_t>(ring.data(), size_t(16) << shift)));
        }
    }
    // The block tree.
    auto pools = pool::findPools(pool::readLabels(images));
    if (pools.size() != 1) {
        std::fprintf(stderr, "fuzz_corpus: %zu pools found\n", pools.size());
        return 1;
    }
    auto reader = pool::PoolReader::open(pools[0]);
    if (!reader) {
        std::fprintf(stderr, "fuzz_corpus: %s\n", reader.error().message.c_str());
        return 1;
    }
    dmu::BlockReader blocks(**reader);
    Walker w{**reader, blocks, {}, {}};
    w.objset((*reader)->uberblock().rootBp, true);
    for (size_t i = 0; i < w.objsets.size() && i < 64; ++i) w.objset(w.objsets[i], false);
    for (const auto& [t, n] : g_count) std::printf("%s: %d\n", t.c_str(), n);
    return 0;
}
