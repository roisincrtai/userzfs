// test_golden_import.cpp — M1 acceptance: every golden pool (made by stock
// OpenZFS, the gold reference) imports read-only, its datasets match what
// native `zfs list` recorded, and every volume reads back with the SHA-256
// native ZFS recorded.  Every block read is verified on the way.

#include "golden.h"
#include "test.h"

#include "dsl/pool_view.h"
#include "pool/pool_reader.h"

#include <map>

using namespace userzfs;

namespace {

std::unique_ptr<dsl::PoolView> importGolden(const std::string& name) {
    const auto& g = uzt::loadGolden(name);
    auto labels = pool::readLabels(g.devices);
    auto pools = pool::findPools(labels);
    CHECK_EQ(pools.size(), size_t(1));
    auto reader = pool::PoolReader::open(pools[0]);
    if (!reader) uzt::fail(__FILE__, __LINE__, name + ": open: " + reader.error().message);
    auto view = dsl::PoolView::open(std::move(*reader));
    if (!view) uzt::fail(__FILE__, __LINE__, name + ": import: " + view.error().message);
    return std::move(*view);
}

// zfs-list.tsv columns (make-golden.sh): name type used avail refer volsize volblocksize recordsize compression origin
struct Row {
    std::string name, type, origin;
    uint64_t used = 0, refer = 0, volsize = 0, volblocksize = 0;
};

uint64_t num(const std::string& s) { return s == "-" ? 0 : std::stoull(s); }

std::map<std::string, Row> nativeList(const uzt::GoldenPool& g) {
    std::map<std::string, Row> out;
    for (const auto& c : g.zfsList) {
        if (c.size() < 10) continue;
        Row r{c[0], c[1], c[9] == "-" ? "" : c[9], num(c[2]), num(c[4]), num(c[5]), num(c[6])};
        out[r.name] = r;
    }
    return out;
}

} // namespace

TEST(golden_import_matches_native_zfs) {
    auto names = uzt::goldenPools();
    CHECK(!names.empty());
    for (const auto& name : names) {
        const auto& g = uzt::loadGolden(name);
        auto view = importGolden(name);
        CHECK_EQ(view->name(), name);
        auto ours = view->datasets();
        if (!ours) uzt::fail(__FILE__, __LINE__, name + ": datasets: " + ours.error().message);
        auto native = nativeList(g);
        CHECK_EQ(ours->size(), native.size());
        for (const auto& d : *ours) {
            auto it = native.find(d.name);
            if (it == native.end()) uzt::fail(__FILE__, __LINE__, name + ": unexpected dataset " + d.name);
            const Row& n = it->second;
            if (n.type != dsl::datasetKindName(d.kind)) uzt::fail(__FILE__, __LINE__, d.name + ": type " + dsl::datasetKindName(d.kind) + " != " + n.type);
            CHECK_EQ(d.referenced, n.refer);
            if (d.used != n.used)
                uzt::fail(__FILE__, __LINE__, d.name + ": used " + std::to_string(d.used) + " != native " + std::to_string(n.used));
            CHECK_EQ(d.origin, n.origin);
            if (d.kind == dsl::DatasetKind::Volume) {
                CHECK_EQ(d.volsize, n.volsize);
                CHECK_EQ(d.volblocksize, n.volblocksize);
            }
        }
        // The read-path statistics: no block failed verification.
        CHECK_EQ(view->blocks().stats().checksumErrors, uint64_t(0));
    }
}

TEST(golden_volumes_match_native_checksums) {
    for (const auto& name : uzt::goldenPools()) {
        const auto& g = uzt::loadGolden(name);
        if (g.volumeSha256.empty()) continue;
        auto view = importGolden(name);
        for (const auto& [vol, expected] : g.volumeSha256) {
            auto v = view->openVolume(vol);
            if (!v) uzt::fail(__FILE__, __LINE__, vol + ": " + v.error().message);
            std::vector<uint8_t> all((*v)->size());
            auto r = (*v)->read(0, all);
            if (!r) uzt::fail(__FILE__, __LINE__, vol + ": read: " + r.error().message);
            std::string got = uzt::sha256Hex(all.data(), all.size());
            if (got != expected) uzt::fail(__FILE__, __LINE__, vol + ": sha256 " + got + " != native " + expected);
        }
        CHECK_EQ(view->blocks().stats().checksumErrors, uint64_t(0));
    }
}
