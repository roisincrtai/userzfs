// test_properties.cpp — properties (S20): catalogue and encodings, zfs get
// against the golden pools, zfs set / inherit with their accounting, volume
// size and automatic reservation, writer policy (compression, checksum,
// copies), pool properties, feature enable and upgrade, per-dataset feature
// activation.  All test names start with "props_".

#include "test.h"

#include "golden.h"

#include "codec/compress.h"
#include "codec/features.h"
#include "dsl/pool_view.h"
#include "dsl/properties.h"
#include "dsl/writable_pool.h"
#include "platform/device.h"
#include "pool/pool_reader.h"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <map>
#include <random>
#include <sstream>

using namespace userzfs;
namespace P = userzfs::dsl::props;

namespace {

platform::DeviceRegistry& registry() { return platform::DeviceRegistry::instance(); }

std::vector<std::string> ramDisks(const std::string& tag, size_t count, uint64_t size = 256ULL << 20) {
    std::vector<std::string> specs;
    for (size_t i = 0; i < count; ++i) {
        const std::string name = "pr-" + tag + "-" + std::to_string(i);
        (void)registry().destroyRamDisk(name);
        CHECK(registry().createRamDisk(name, size, 512).ok());
        specs.push_back("ram:" + name);
    }
    return specs;
}

void dropRamDisks(const std::vector<std::string>& specs) {
    for (const auto& s : specs) (void)registry().destroyRamDisk(s.substr(4));
}

std::unique_ptr<dsl::WritablePool> makePool(const std::string& name, const std::vector<std::string>& disks,
                                            const std::string& kind = "stripe") {
    dsl::CreateOptions o;
    o.name = name;
    if (kind == "stripe")
        for (const auto& d : disks) o.tops.push_back({"disk", {d}});
    else
        o.tops.push_back({kind, disks});
    auto p = dsl::WritablePool::create(o);
    if (!p) {
        uzt::fail(__FILE__, __LINE__, "create: " + p.error().message);
        return nullptr;
    }
    return std::move(*p);
}

std::unique_ptr<dsl::WritablePool> reopen(const std::vector<std::string>& disks, const std::string& name) {
    for (const auto& c : pool::findPools(pool::readLabels(disks)))
        if (c.name == name) {
            auto p = dsl::WritablePool::open(c);
            if (!p) {
                uzt::fail(__FILE__, __LINE__, "open: " + p.error().message);
                return nullptr;
            }
            return std::move(*p);
        }
    uzt::fail(__FILE__, __LINE__, "pool not found");
    return nullptr;
}

std::unique_ptr<dsl::PoolView> openView(const std::vector<std::string>& disks, const std::string& name) {
    for (const auto& c : pool::findPools(pool::readLabels(disks)))
        if (c.name == name) {
            auto r = pool::PoolReader::open(c);
            if (!r) {
                uzt::fail(__FILE__, __LINE__, r.error().message);
                return nullptr;
            }
            auto v = dsl::PoolView::open(std::move(*r));
            if (!v) {
                uzt::fail(__FILE__, __LINE__, v.error().message);
                return nullptr;
            }
            return std::move(*v);
        }
    uzt::fail(__FILE__, __LINE__, "pool not found");
    return nullptr;
}

void invariants(dsl::WritablePool& p, const char* file, int line) {
    auto bad = p.checkInvariants();
    if (!bad) {
        uzt::fail(file, line, "checkInvariants: " + bad.error().message);
        return;
    }
    for (const auto& b : *bad) uzt::fail(file, line, "invariant: " + b);
}
#define INVARIANTS(p) invariants(p, __FILE__, __LINE__)

struct Got {
    std::string value, parsable, source;
};
std::map<std::string, Got> props(dsl::WritablePool& p, const std::string& ds, const std::vector<std::string>& names = {}) {
    std::map<std::string, Got> m;
    auto r = p.getProperties(ds, names);
    if (!r) {
        uzt::fail(__FILE__, __LINE__, ds + ": get: " + r.error().message);
        return m;
    }
    for (const auto& v : *r) m[v.property] = {v.value, v.parsable, v.source};
    return m;
}
std::string val(dsl::WritablePool& p, const std::string& ds, const std::string& n) { return props(p, ds, {n})[n].parsable; }
std::string src(dsl::WritablePool& p, const std::string& ds, const std::string& n) { return props(p, ds, {n})[n].source; }
uint64_t num(dsl::WritablePool& p, const std::string& ds, const std::string& n) { return std::stoull(val(p, ds, n)); }

std::map<std::string, Got> poolProps(dsl::WritablePool& p) {
    std::map<std::string, Got> m;
    auto r = p.poolProperties({}, "ONLINE");
    if (!r) {
        uzt::fail(__FILE__, __LINE__, "zpool get: " + r.error().message);
        return m;
    }
    for (const auto& v : *r) m[v.property] = {v.value, v.parsable, v.source};
    return m;
}

#define SET_OK(p, ds, k, v)                                                                                \
    do {                                                                                                   \
        auto _r = (p).setProperties(ds, {{k, v}});                                                         \
        if (!_r) uzt::fail(__FILE__, __LINE__, std::string("set ") + k + "=" + v + ": " + _r.error().message); \
    } while (0)
#define SET_FAILS(p, ds, k, v, want)                                                                        \
    do {                                                                                                    \
        auto _r = (p).setProperties(ds, {{k, v}});                                                          \
        if (_r) uzt::fail(__FILE__, __LINE__, std::string("set ") + k + "=" + v + " should fail");           \
        else CHECK_EQ(_r.error().code, int(want));                                                               \
    } while (0)

std::vector<uint8_t> compressible(size_t n, uint32_t seed) {
    // Text-like data: a few words repeated with variation.
    static const char* words[] = {"alpha ", "beta ", "gamma ", "delta ", "zfs ", "block ", "pointer ", "\n"};
    std::mt19937 rng(seed);
    std::vector<uint8_t> v;
    v.reserve(n);
    while (v.size() < n) {
        const char* w = words[rng() % 8];
        for (const char* c = w; *c && v.size() < n; ++c) v.push_back(uint8_t(*c));
    }
    return v;
}

std::vector<uint8_t> randomBytes(size_t n, uint32_t seed) {
    std::mt19937 rng(seed);
    std::vector<uint8_t> v(n);
    for (auto& b : v) b = uint8_t(rng());
    return v;
}

void writeVolume(dsl::WritablePool& p, const std::string& name, uint64_t off, const std::vector<uint8_t>& data) {
    auto v = p.openVolume(name, false);
    if (!v) {
        uzt::fail(__FILE__, __LINE__, "openVolume: " + v.error().message);
        return;
    }
    if (auto r = (*v)->write(off, data); !r) uzt::fail(__FILE__, __LINE__, "write: " + r.error().message);
    if (auto r = (*v)->flush(); !r) uzt::fail(__FILE__, __LINE__, "flush: " + r.error().message);
}

std::vector<uint8_t> readVolume(dsl::WritablePool& p, const std::string& name, uint64_t off, size_t n) {
    std::vector<uint8_t> out(n);
    auto v = p.openVolume(name, true);
    if (!v) {
        uzt::fail(__FILE__, __LINE__, "openVolume: " + v.error().message);
        return out;
    }
    if (auto r = (*v)->read(off, out); !r) uzt::fail(__FILE__, __LINE__, "read: " + r.error().message);
    return out;
}

// The level-0 block pointer of data block 0 of volume `name` (read-only view).
format::BlockPointer firstDataBp(dsl::PoolView& v, const std::string& name) {
    auto info = v.dataset(name);
    if (!info) {
        uzt::fail(__FILE__, __LINE__, info.error().message);
        return {};
    }
    auto mos = P::readerFor(v);
    auto rec = mos->ds(info->object);
    if (!rec) {
        uzt::fail(__FILE__, __LINE__, rec.error().message);
        return {};
    }
    auto os = dmu::ObjectSet::open(v.blocks(), rec->rootBp);
    if (!os) {
        uzt::fail(__FILE__, __LINE__, os.error().message);
        return {};
    }
    auto dn = (*os)->dnode(1);
    if (!dn) {
        uzt::fail(__FILE__, __LINE__, dn.error().message);
        return {};
    }
    if (dn->info().levels <= 1) return dn->info().blkptr[0];
    auto blk = dn->block(1, 0);
    if (!blk) {
        uzt::fail(__FILE__, __LINE__, blk.error().message);
        return {};
    }
    auto bp = format::decodeBlockPointer(std::span<const uint8_t, format::kBlockPointerSize>(blk->data(), format::kBlockPointerSize), blk->order);
    if (!bp) {
        uzt::fail(__FILE__, __LINE__, bp.error().message);
        return {};
    }
    return *bp;
}

std::string featureState(dsl::WritablePool& p, const std::string& f) {
    for (const auto& [n, st] : p.featureStates())
        if (n == f) return st;
    return "?";
}

} // namespace

// ---------------------------------------------------------------------------
// Catalogue, encodings, formatting (S20 §4, §8 example 1)

TEST(props_encodings) {
    auto enc = [](const char* prop, const char* text) -> uint64_t {
        auto v = P::parseValue(*P::find(prop), text);
        if (!v) {
            uzt::fail(__FILE__, __LINE__, std::string(prop) + "=" + text + ": " + v.error().message);
            return 0;
        }
        return v->num;
    };
    CHECK_EQ(enc("compression", "zstd-3"), uint64_t(400));
    CHECK_EQ(enc("compression", "zstd-fast-20"), uint64_t(14480));
    CHECK_EQ(enc("compression", "zstd-fast"), uint64_t(13200));
    CHECK_EQ(enc("compression", "zstd-fast-1000"), uint64_t(15760));
    CHECK_EQ(enc("compression", "zstd-19"), uint64_t(2448));
    CHECK_EQ(enc("compression", "gzip"), uint64_t(10));
    CHECK_EQ(enc("compression", "gzip-6"), uint64_t(10));
    CHECK_EQ(enc("compression", "gzip-1"), uint64_t(5));
    CHECK_EQ(enc("compression", "gzip-9"), uint64_t(13));
    CHECK_EQ(enc("compression", "lz4"), uint64_t(15));
    CHECK_EQ(enc("compression", "on"), uint64_t(1));
    CHECK_EQ(enc("compress", "zle"), uint64_t(14));   // alias
    CHECK_EQ(enc("dedup", "sha512,verify"), uint64_t(267));
    CHECK_EQ(enc("checksum", "blake3"), uint64_t(14));
    CHECK_EQ(enc("redundant_metadata", "some"), uint64_t(2));
    CHECK_EQ(enc("aclinherit", "secure"), uint64_t(4));
    CHECK_EQ(enc("quota", "none"), uint64_t(0));
    CHECK_EQ(enc("quota", "1G"), uint64_t(1) << 30);
    CHECK_EQ(enc("refreservation", "1.5M"), uint64_t(1572864));
    CHECK_EQ(enc("filesystem_limit", "none"), UINT64_MAX);
    CHECK_EQ(enc("recsize", "128K"), uint64_t(131072));
    CHECK(!P::parseValue(*P::find("compression"), "zstd-20"));
    CHECK(!P::parseValue(*P::find("compression"), "gzip-10"));
    CHECK(!P::parseValue(*P::find("compression"), "zstd-fast-11"));
    CHECK(!P::parseValue(*P::find("checksum"), "md5"));
    CHECK(!P::parseValue(*P::find("dedup"), "edonr"));
    CHECK(!P::parseValue(*P::find("quota"), "12Q"));
    CHECK(!P::parseValue(*P::find("quota"), "1.5"));
    // Names of values.
    const auto& c = *P::find("compression");
    CHECK_EQ(P::indexName(c, 400), std::string("zstd-3"));
    CHECK_EQ(P::indexName(c, 13200), std::string("zstd-fast-1"));
    CHECK_EQ(P::indexName(c, 10), std::string("gzip"));
    CHECK_EQ(P::indexName(c, 9), std::string("gzip-5"));
    CHECK_EQ(P::indexName(*P::find("xattr"), 1), std::string("on"));
    CHECK_EQ(P::indexName(*P::find("volmode"), 1), std::string("full"));
    // Formatting.
    CHECK_EQ(P::niceNumber(0), std::string("0B"));
    CHECK_EQ(P::niceNumber(1536), std::string("1.50K"));
    CHECK_EQ(P::niceNumber(uint64_t(107) << 30), std::string("107G"));
    CHECK_EQ(P::ratioText(185, false), std::string("1.85x"));
    CHECK_EQ(P::ratioText(185, true), std::string("1.85"));
    CHECK_EQ(P::formatNumber(*P::find("quota"), 0, false), std::string("none"));
    CHECK_EQ(P::formatNumber(*P::find("quota"), 0, true), std::string("0"));
    CHECK_EQ(P::formatNumber(*P::find("snapshot_limit"), UINT64_MAX, true), std::string("none"));
    // User property names (S20 §6.4).
    CHECK(P::isUserPropertyName("org.example:owner"));
    CHECK(P::isUserPropertyName("a:b_c-d.e"));
    CHECK(!P::isUserPropertyName("owner"));
    CHECK(!P::isUserPropertyName("Org:x"));
    CHECK(!P::isUserPropertyName("-a:b"));
    CHECK(!P::isUserPropertyName("a:b$c"));
    CHECK(P::isReservedQueryName("userquota@bob"));
    CHECK(P::isReservedQueryName("written@snap"));
    // Every catalogue entry of "all" exists.
    for (auto n : P::allOrder()) CHECK(P::find(n) != nullptr);
}

TEST(props_auto_refreservation) {
    // S20 §8 example 4: a 1G volume on plain disks, then 2G.
    std::vector<P::TopLevelShape> plain(1);
    CHECK_EQ(P::autoRefreservation(1073741824, 16384, plain), uint64_t(1092616192));
    CHECK_EQ(P::autoRefreservation(2147483648ULL, 16384, plain), uint64_t(2183135232ULL));
    // raidz: the data part is scaled by the parity overhead of B against 128K.
    std::vector<P::TopLevelShape> rz(1);
    rz[0].raidz = true;
    rz[0].children = 4;
    rz[0].parity = 2;
    rz[0].ashift = 12;
    const uint64_t r = P::autoRefreservation(1073741824, 16384, rz);
    CHECK(r > P::autoRefreservation(1073741824, 131072, rz));   // small blocks cost more parity
    CHECK(r > 1073741824);
    // Two copies.
    CHECK_EQ(P::autoRefreservation(1073741824, 16384, plain, 2), uint64_t(2 * 1073741824ULL + 3 * 72 * 131072ULL));
}

// ---------------------------------------------------------------------------
// Encoders (S04)

TEST(props_compression_round_trips) {
    std::vector<std::vector<uint8_t>> inputs = {compressible(131072, 1), compressible(16384, 2), std::vector<uint8_t>(65536, 0),
                                                randomBytes(32768, 3)};
    std::vector<uint8_t> zle(32768, 0);
    for (size_t i = 0; i < zle.size(); i += 97) zle[i] = uint8_t(i);
    inputs.push_back(zle);
    struct Algo {
        uint8_t algo, level;
    };
    std::vector<Algo> algos = {{3, 0}, {14, 0}, {15, 0}};
    for (uint8_t g = 5; g <= 13; ++g) algos.push_back({g, 0});
    if (codec::compressInfo(16)->canCompress)
        for (uint8_t l : {uint8_t(0), uint8_t(1), uint8_t(3), uint8_t(19), uint8_t(103), uint8_t(112), uint8_t(121), uint8_t(123)})
            algos.push_back({16, l});
    for (const auto& a : algos)
        for (size_t i = 0; i < inputs.size(); ++i) {
            const auto& in = inputs[i];
            std::vector<uint8_t> dst(in.size());
            auto n = codec::compress(a.algo, in, dst, a.level);
            if (!n) {
                uzt::fail(__FILE__, __LINE__, "compress " + std::to_string(a.algo) + ": " + n.error().message);
                continue;
            }
            const bool fast = a.algo == 16 && a.level >= 103;   // zstd-fast trades ratio for speed
            if (*n == 0) {   // did not fit: random data, zle on data without zero runs, or zstd-fast
                if (i != 3 && !(a.algo == 14 && (i == 0 || i == 1)) && !fast) uzt::fail(__FILE__, __LINE__, "algorithm " + std::to_string(a.algo) + " did not compress input " + std::to_string(i));
                continue;
            }
            if (((i == 0 && a.algo != 14 && !fast) || i == 2) && *n >= in.size() / 2)
                uzt::fail(__FILE__, __LINE__, "algorithm " + std::to_string(a.algo) + " input " + std::to_string(i) + ": " +
                                                  std::to_string(*n) + " bytes");
            std::vector<uint8_t> padded(dst.begin(), dst.begin() + std::ptrdiff_t((*n + 511) / 512 * 512 <= dst.size() ? (*n + 511) / 512 * 512 : *n));
            std::fill(padded.begin() + std::ptrdiff_t(*n), padded.end(), 0);   // S04 §3 padding
            std::vector<uint8_t> back(in.size());
            auto d = codec::decompress(a.algo, padded, back);
            if (!d) uzt::fail(__FILE__, __LINE__, "decompress " + std::to_string(a.algo) + "/" + std::to_string(a.level) + ": " + d.error().message);
            else if (back != in) uzt::fail(__FILE__, __LINE__, "round trip mismatch for algorithm " + std::to_string(a.algo));
            if (a.algo == 16) {
                auto h = codec::parseZstdHeader(padded);
                CHECK(h.ok());
                if (h) CHECK_EQ(int(h->level), int(a.level == 0 ? 3 : a.level));
            }
        }
}

// ---------------------------------------------------------------------------
// zfs get against the golden pools (read-only engine)

TEST(props_golden_get_matches_native) {
    // Properties our engine does not report the native way: mount state and
    // paths, the master-node values (S33), available space of a read-only
    // import, and the run-time keylocation/encryption of unencrypted pools
    // are compared where reported.
    // readonly: the golden pools were recorded under different imports.
    static const std::set<std::string> skip = {"mountpoint", "mounted", "available", "version", "utf8only",
                                               "normalization", "casesensitivity", "readonly"};
    for (const auto& name : uzt::goldenPools()) {
        const auto& g = uzt::loadGolden(name);
        std::ifstream f(g.dir + "/zfs-get.tsv");
        if (!f) continue;
        auto labels = pool::readLabels(g.devices);
        auto cands = pool::findPools(labels);
        if (cands.size() != 1) continue;
        auto reader = pool::PoolReader::open(cands[0]);
        if (!reader) continue;
        auto view = dsl::PoolView::open(std::move(*reader));
        if (!view) continue;
        auto mos = P::readerFor(**view);
        auto pc = P::contextFor(**view, *mos);
        if (!pc) {
            uzt::fail(__FILE__, __LINE__, name + ": context: " + pc.error().message);
            continue;
        }
        std::map<std::string, std::map<std::string, std::pair<std::string, std::string>>> native;   // ds -> prop -> (value, source)
        std::string line;
        while (std::getline(f, line)) {
            std::vector<std::string> c;
            std::stringstream ss(line);
            std::string x;
            while (std::getline(ss, x, '\t')) c.push_back(x);
            if (c.size() >= 4) native[c[0]][c[1]] = {c[2], c[3]};
        }
        size_t compared = 0;
        for (const auto& [ds, rows] : native) {
            auto info = (*view)->dataset(ds);
            if (!info) {
                uzt::fail(__FILE__, __LINE__, ds + ": " + info.error().message);
                continue;
            }
            P::DatasetRef ref;
            ref.name = ds;
            ref.dirObj = info->directory;
            ref.dsObj = info->object;
            ref.snapshot = info->kind == dsl::DatasetKind::Snapshot;
            ref.volume = info->kind == dsl::DatasetKind::Volume || info->volumeSnapshot;
            ref.volsize = info->volsize;
            ref.volblocksize = info->volblocksize;
            auto ours = P::getDatasetProperties(*mos, *pc, ref, {"all"});
            if (!ours) {
                uzt::fail(__FILE__, __LINE__, ds + ": get: " + ours.error().message);
                continue;
            }
            std::map<std::string, std::pair<std::string, std::string>> mine;
            for (const auto& v : *ours) mine[v.property] = {v.parsable, v.source};
            for (const auto& [prop, vs] : rows) {
                if (skip.count(prop)) continue;
                auto it = mine.find(prop);
                if (it == mine.end()) {
                    uzt::fail(__FILE__, __LINE__, ds + ": property " + prop + " not reported");
                    continue;
                }
                ++compared;
                if (it->second.first != vs.first)
                    uzt::fail(__FILE__, __LINE__, ds + " " + prop + ": value " + it->second.first + " != native " + vs.first);
                if (it->second.second != vs.second)
                    uzt::fail(__FILE__, __LINE__, ds + " " + prop + ": source " + it->second.second + " != native " + vs.second);
            }
        }
        CHECK(compared > 0);
    }
}

TEST(props_golden_pool_get) {
    for (const auto& name : uzt::goldenPools()) {
        const auto& g = uzt::loadGolden(name);
        std::ifstream f(g.dir + "/zpool-get.tsv");
        if (!f) continue;
        auto cands = pool::findPools(pool::readLabels(g.devices));
        if (cands.size() != 1) continue;
        auto reader = pool::PoolReader::open(cands[0]);
        if (!reader) continue;
        auto view = dsl::PoolView::open(std::move(*reader));
        if (!view) continue;
        auto mos = P::readerFor(**view);
        auto in = P::poolInputFor(**view, *mos);
        if (!in) {
            uzt::fail(__FILE__, __LINE__, in.error().message);
            continue;
        }
        auto ours = P::getPoolProperties(*in, {"all"});
        if (!ours) {
            uzt::fail(__FILE__, __LINE__, ours.error().message);
            continue;
        }
        std::map<std::string, std::pair<std::string, std::string>> mine;
        for (const auto& v : *ours) mine[v.property] = {v.parsable, v.source};
        // Stored and feature properties must agree with the native tool.
        static const std::set<std::string> compare = {"guid", "version", "bootfs", "delegation", "autoreplace", "failmode",
                                                      "listsnapshots", "autoexpand", "ashift", "comment", "multihost",
                                                      "autotrim", "compatibility"};
        std::string line;
        while (std::getline(f, line)) {
            std::vector<std::string> c;
            std::stringstream ss(line);
            std::string x;
            while (std::getline(ss, x, '\t')) c.push_back(x);
            if (c.size() < 4) continue;
            if (!compare.count(c[1]) && c[1].rfind("feature@", 0) != 0) continue;
            auto it = mine.find(c[1]);
            if (it == mine.end()) {
                uzt::fail(__FILE__, __LINE__, name + ": " + c[1] + " not reported");
                continue;
            }
            if (it->second.first != c[2]) uzt::fail(__FILE__, __LINE__, name + " " + c[1] + ": " + it->second.first + " != native " + c[2]);
            if (it->second.second != c[3]) uzt::fail(__FILE__, __LINE__, name + " " + c[1] + ": source " + it->second.second + " != native " + c[3]);
        }
    }
}

// ---------------------------------------------------------------------------
// zfs set / get / inherit on a writable pool

TEST(props_volume_thick_and_sparse) {
    auto disks = ramDisks("thick", 1);
    auto p = makePool("prthick", disks);
    if (!p) return;
    dsl::WritablePool::VolumeOptions thick;
    thick.sparse = false;
    CHECK(p->createVolume("prthick/v", 32ULL << 20, 16384, thick).ok());
    const uint64_t autoR = P::autoRefreservation(32ULL << 20, 16384, std::vector<P::TopLevelShape>(1));
    CHECK_EQ(num(*p, "prthick/v", "refreservation"), autoR);
    CHECK_EQ(src(*p, "prthick/v", "refreservation"), std::string("local"));
    const uint64_t unique = num(*p, "prthick/v", "usedbydataset");
    CHECK_EQ(num(*p, "prthick/v", "usedbyrefreservation"), autoR - unique);
    CHECK_EQ(num(*p, "prthick/v", "used"), autoR);
    INVARIANTS(*p);
    // The root's used includes the reservation; the volume's available adds
    // its unused reservation.
    CHECK(num(*p, "prthick", "used") >= autoR);
    CHECK(num(*p, "prthick/v", "available") == num(*p, "prthick", "available") + autoR - unique);
    // Sparse: nothing reserved; properties given at creation are local.
    dsl::WritablePool::VolumeOptions sparse;
    sparse.props = {{"compression", "gzip-1"}, {"org.test:tag", "x"}, {"checksum", "sha256"}};
    CHECK(p->createVolume("prthick/s", 64ULL << 20, 8192, sparse).ok());
    CHECK_EQ(val(*p, "prthick/s", "refreservation"), std::string("0"));
    CHECK_EQ(src(*p, "prthick/s", "refreservation"), std::string("default"));
    CHECK_EQ(props(*p, "prthick/s", {"compression"})["compression"].value, std::string("gzip-1"));
    CHECK_EQ(src(*p, "prthick/s", "org.test:tag"), std::string("local"));
    CHECK_EQ(val(*p, "prthick/s", "volblocksize"), std::string("8192"));
    // A thick volume that does not fit is refused, and nothing is left.
    CHECK_EQ(p->createVolume("prthick/big", 1ULL << 30, 16384, thick).error().code, UZFS_ENOSPC);
    CHECK(!p->getProperties("prthick/big", {}).ok());
    // Writes into the reserved space are allowed even when the pool is
    // nearly full: fill the pool with a sparse volume first.
    INVARIANTS(*p);
    CHECK(p->exportPool().ok());
    dropRamDisks(disks);
}

TEST(props_get_sources_and_inherit) {
    auto disks = ramDisks("inh", 1);
    auto p = makePool("prinh", disks);
    if (!p) return;
    CHECK(p->createVolume("prinh/v", 16ULL << 20, 16384).ok());
    auto all = props(*p, "prinh/v");
    CHECK_EQ(all["type"].value, std::string("volume"));
    CHECK_EQ(all["compression"].source, std::string("default"));
    CHECK_EQ(all["compression"].value, std::string("on"));
    CHECK_EQ(all["volsize"].parsable, std::to_string(16ULL << 20));
    CHECK_EQ(all["volsize"].source, std::string("local"));
    CHECK(all.count("usedbyrefreservation"));
    CHECK(!all.count("quota"));        // filesystems only
    CHECK(!all.count("mountpoint"));
    auto root = props(*p, "prinh");
    CHECK_EQ(root["mountpoint"].value, std::string("/prinh"));
    CHECK_EQ(root["mountpoint"].source, std::string("default"));
    CHECK_EQ(root["quota"].value, std::string("none"));
    CHECK_EQ(root["type"].value, std::string("filesystem"));
    // Inheritable value set on the root is inherited by the volume.
    SET_OK(*p, "prinh", "compression", "gzip-9");
    CHECK_EQ(src(*p, "prinh/v", "compression"), std::string("inherited from prinh"));
    CHECK_EQ(props(*p, "prinh/v", {"compression"})["compression"].value, std::string("gzip-9"));
    SET_OK(*p, "prinh/v", "compression", "zle");
    CHECK_EQ(src(*p, "prinh/v", "compression"), std::string("local"));
    CHECK(p->inheritProperty("prinh/v", "compression", false, false).ok());
    CHECK_EQ(src(*p, "prinh/v", "compression"), std::string("inherited from prinh"));
    CHECK(p->inheritProperty("prinh", "compression", true, false).ok());
    CHECK_EQ(src(*p, "prinh/v", "compression"), std::string("default"));
    CHECK_EQ(src(*p, "prinh", "compression"), std::string("default"));
    // $iuv (S20 §3.2, §8 example 2).
    SET_OK(*p, "prinh/v", "redundant_metadata", "some");
    CHECK_EQ(props(*p, "prinh/v", {"redundant_metadata"})["redundant_metadata"].value, std::string("some"));
    SET_OK(*p, "prinh/v", "redundant_metadata", "most");
    CHECK_EQ(props(*p, "prinh/v", {"redundant_metadata"})["redundant_metadata"].value, std::string("most"));
    SET_OK(*p, "prinh/v", "redundant_metadata", "none");
    INVARIANTS(*p);
    CHECK(p->inheritProperty("prinh/v", "redundant_metadata", false, false).ok());
    CHECK_EQ(props(*p, "prinh/v", {"redundant_metadata"})["redundant_metadata"].value, std::string("all"));
    // User properties: inherited, removed, multi-set in one request.
    CHECK(p->setProperties("prinh", {{"org.test:owner", "ops"}, {"org.test:site", "lab"}, {"atime", "off"}}).ok());
    CHECK_EQ(val(*p, "prinh/v", "org.test:owner"), std::string("ops"));
    CHECK_EQ(src(*p, "prinh/v", "org.test:owner"), std::string("inherited from prinh"));
    CHECK_EQ(val(*p, "prinh", "atime"), std::string("off"));
    auto u = props(*p, "prinh/v");
    CHECK(u.count("org.test:site"));
    CHECK(p->inheritProperty("prinh", "org.test:owner", true, false).ok());
    CHECK_EQ(val(*p, "prinh/v", "org.test:owner"), std::string("-"));
    // Refusals (S20 §6.6).
    SET_FAILS(*p, "prinh/v", "quota", "1G", UZFS_EINVAL);              // filesystems only
    SET_FAILS(*p, "prinh/v", "used", "1", UZFS_EINVAL);                // read-only
    SET_FAILS(*p, "prinh/v", "volblocksize", "8K", UZFS_EINVAL);       // set once
    SET_FAILS(*p, "prinh/v", "compression", "lz4", UZFS_EFEATURE);     // lz4_compress not enabled
    SET_FAILS(*p, "prinh/v", "compression", "zstd", UZFS_EFEATURE);
    SET_FAILS(*p, "prinh/v", "checksum", "sha512", UZFS_EFEATURE);
    SET_FAILS(*p, "prinh/v", "dedup", "on", UZFS_ENOTSUP);
    SET_FAILS(*p, "prinh/v", "nosuchprop", "1", UZFS_EINVAL);
    SET_FAILS(*p, "prinh/v", "copies", "4", UZFS_EINVAL);
    SET_FAILS(*p, "prinh", "recordsize", "1M", UZFS_EFEATURE);
    SET_FAILS(*p, "prinh", "recordsize", "3000", UZFS_EINVAL);
    SET_FAILS(*p, "prinh", "mountpoint", "relative", UZFS_EINVAL);
    SET_FAILS(*p, "prinh", "snapshot_limit", "5", UZFS_ENOTSUP);
    SET_FAILS(*p, "prinh", "keylocation", "prompt", UZFS_EINVAL);
    SET_FAILS(*p, "prinh", "userquota@x", "1G", UZFS_ENOTSUP);
    SET_OK(*p, "prinh", "snapshot_limit", "none");
    SET_OK(*p, "prinh", "mountpoint", "/srv/data");
    CHECK_EQ(val(*p, "prinh", "mountpoint"), std::string("/srv/data"));
    CHECK(!p->inheritProperty("prinh/v", "refreservation", false, false).ok());   // class L without -S
    CHECK(!p->inheritProperty("prinh/v", "volsize", false, true).ok());
    INVARIANTS(*p);
    // Values survive export and re-import.
    CHECK(p->exportPool().ok());
    p = reopen(disks, "prinh");
    if (!p) return;
    CHECK_EQ(val(*p, "prinh", "atime"), std::string("off"));
    CHECK_EQ(val(*p, "prinh/v", "org.test:site"), std::string("lab"));
    CHECK_EQ(src(*p, "prinh/v", "org.test:site"), std::string("inherited from prinh"));
    // And the read-only engine reports the same.
    CHECK(p->exportPool().ok());
    auto v = openView(disks, "prinh");
    if (!v) return;
    auto mos = P::readerFor(*v);
    auto pc = P::contextFor(*v, *mos);
    CHECK(pc.ok());
    auto info = v->dataset("prinh/v");
    CHECK(info.ok());
    P::DatasetRef ref{"prinh/v", info->directory, info->object, false, true, info->volsize, info->volblocksize};
    auto r = P::getDatasetProperties(*mos, *pc, ref, {"org.test:site", "readonly", "volsize"});
    CHECK(r.ok());
    if (r && r->size() == 3) {
        CHECK_EQ((*r)[0].value, std::string("lab"));
        CHECK_EQ((*r)[1].source, std::string("temporary"));
        CHECK_EQ((*r)[2].parsable, std::to_string(16ULL << 20));
    }
    dropRamDisks(disks);
}

TEST(props_space_properties) {
    auto disks = ramDisks("space", 1);
    auto p = makePool("prsp", disks);
    if (!p) return;
    CHECK(p->createVolume("prsp/a", 32ULL << 20, 16384).ok());
    CHECK(p->createVolume("prsp/b", 32ULL << 20, 16384).ok());
    writeVolume(*p, "prsp/a", 0, randomBytes(4 << 20, 7));
    INVARIANTS(*p);
    // reservation on a volume: charged to the parent's breakdown[3].
    const uint64_t rootUsed0 = num(*p, "prsp", "used");
    SET_OK(*p, "prsp/b", "reservation", "20M");
    CHECK_EQ(num(*p, "prsp/b", "reservation"), uint64_t(20) << 20);
    const uint64_t bUsed = num(*p, "prsp/b", "used");
    {   // the MOS grows a little with the change itself
        const uint64_t want = rootUsed0 + (uint64_t(20) << 20) - bUsed, got = num(*p, "prsp", "used");
        CHECK(got >= want && got < want + (256 << 10));
    }
    INVARIANTS(*p);
    SET_FAILS(*p, "prsp/b", "reservation", "10G", UZFS_ENOSPC);
    // refreservation on a: breakdown[4] = max(R - unique, 0).
    SET_OK(*p, "prsp/a", "refreservation", "16M");
    const uint64_t aUnique = num(*p, "prsp/a", "usedbydataset");
    CHECK_EQ(num(*p, "prsp/a", "usedbyrefreservation"), (uint64_t(16) << 20) - aUnique);
    INVARIANTS(*p);
    SET_FAILS(*p, "prsp/a", "refreservation", "10G", UZFS_ENOSPC);
    // Writing into the refreservation does not change used.
    const uint64_t aUsed = num(*p, "prsp/a", "used");
    writeVolume(*p, "prsp/a", 8 << 20, randomBytes(2 << 20, 8));
    CHECK_EQ(num(*p, "prsp/a", "used"), aUsed);
    INVARIANTS(*p);
    // quota / refquota on the root filesystem.
    const uint64_t rootUsed = num(*p, "prsp", "used");
    SET_FAILS(*p, "prsp", "quota", "1M", UZFS_ENOSPC);   // below used
    SET_OK(*p, "prsp", "quota", std::to_string(rootUsed + (8 << 20)));
    CHECK_EQ(num(*p, "prsp", "quota"), rootUsed + (8 << 20));
    CHECK(num(*p, "prsp", "available") <= (8u << 20));
    CHECK(num(*p, "prsp/b", "available") <= (8u << 20) + (20u << 20));
    // The quota limits writes: the volume a cannot grow past it.
    {
        auto v = p->openVolume("prsp/b", false);
        CHECK(v.ok());
        if (v) {
            auto big = randomBytes(31 << 20, 9);
            auto w = (*v)->write(0, big);
            if (w) w = (*v)->flush();
            CHECK(!w.ok());
            if (!w) CHECK_EQ(w.error().code, UZFS_ENOSPC);
        }
    }
    INVARIANTS(*p);
    SET_OK(*p, "prsp", "quota", "none");
    SET_OK(*p, "prsp", "refquota", "1G");
    SET_OK(*p, "prsp", "refreservation", "2M");
    SET_FAILS(*p, "prsp", "refquota", "1M", UZFS_ENOSPC);   // below the refreservation
    SET_OK(*p, "prsp", "refreservation", "none");
    // inherit -S on class L reverts to "none".
    CHECK(p->inheritProperty("prsp/a", "refreservation", false, true).ok());
    CHECK_EQ(num(*p, "prsp/a", "usedbyrefreservation"), uint64_t(0));
    CHECK(p->inheritProperty("prsp/b", "reservation", false, true).ok());
    CHECK_EQ(num(*p, "prsp/b", "reservation"), uint64_t(0));
    INVARIANTS(*p);
    // Destroying a volume with a reservation gives everything back.
    SET_OK(*p, "prsp/b", "reservation", "8M");
    SET_OK(*p, "prsp/b", "refreservation", "4M");
    CHECK(p->destroyVolume("prsp/b").ok());
    INVARIANTS(*p);
    CHECK(p->exportPool().ok());
    p = reopen(disks, "prsp");
    if (!p) return;
    CHECK_EQ(num(*p, "prsp", "refquota"), uint64_t(1) << 30);
    INVARIANTS(*p);
    CHECK(p->exportPool().ok());
    dropRamDisks(disks);
}

TEST(props_volsize_changes) {
    auto disks = ramDisks("vs", 1);
    auto p = makePool("prvs", disks);
    if (!p) return;
    dsl::WritablePool::VolumeOptions thick;
    thick.sparse = false;
    CHECK(p->createVolume("prvs/t", 16ULL << 20, 16384, thick).ok());
    CHECK(p->createVolume("prvs/s", 16ULL << 20, 16384).ok());
    std::vector<P::TopLevelShape> plain(1);
    auto data = randomBytes(1 << 20, 11);
    writeVolume(*p, "prvs/t", (12 << 20), data);
    writeVolume(*p, "prvs/s", (12 << 20), data);
    // Grow: the automatic reservation follows; the sparse one stays 0.
    SET_OK(*p, "prvs/t", "volsize", "32M");
    SET_OK(*p, "prvs/s", "volsize", "32M");
    CHECK_EQ(num(*p, "prvs/t", "volsize"), uint64_t(32) << 20);
    CHECK_EQ(num(*p, "prvs/t", "refreservation"), P::autoRefreservation(32ULL << 20, 16384, plain));
    CHECK_EQ(num(*p, "prvs/s", "refreservation"), uint64_t(0));
    CHECK(readVolume(*p, "prvs/t", 12 << 20, 1 << 20) == data);
    INVARIANTS(*p);
    // Shrink below the data: blocks past the end are freed, and growing
    // again reads zeros there.
    SET_OK(*p, "prvs/t", "volsize", "8M");
    CHECK_EQ(num(*p, "prvs/t", "refreservation"), P::autoRefreservation(8ULL << 20, 16384, plain));
    SET_OK(*p, "prvs/t", "volsize", "16M");
    CHECK(readVolume(*p, "prvs/t", 12 << 20, 1 << 20) == std::vector<uint8_t>(1 << 20, 0));
    INVARIANTS(*p);
    // A hand-set reservation is left alone.
    SET_OK(*p, "prvs/t", "refreservation", "5M");
    SET_OK(*p, "prvs/t", "volsize", "24M");
    CHECK_EQ(num(*p, "prvs/t", "refreservation"), uint64_t(5) << 20);
    SET_FAILS(*p, "prvs/t", "volsize", "1000", UZFS_EINVAL);
    SET_FAILS(*p, "prvs/t", "volsize", "0", UZFS_EINVAL);
    SET_OK(*p, "prvs/t", "readonly", "on");
    SET_FAILS(*p, "prvs/t", "volsize", "32M", UZFS_EROFS);
    // refreservation=auto resolves to auto(V, B).
    SET_OK(*p, "prvs/s", "refreservation", "auto");
    CHECK_EQ(num(*p, "prvs/s", "refreservation"), P::autoRefreservation(32ULL << 20, 16384, plain));
    // An open handle follows the new size.
    {
        auto h = p->openVolume("prvs/s", false);
        CHECK(h.ok());
        SET_OK(*p, "prvs/s", "volsize", "4M");
        if (h) {
            std::vector<uint8_t> buf(4096);
            CHECK(!(*h)->read(8 << 20, buf).ok());
            CHECK((*h)->read(0, buf).ok());
        }
    }
    INVARIANTS(*p);
    CHECK(p->exportPool().ok());
    p = reopen(disks, "prvs");
    if (!p) return;
    CHECK_EQ(num(*p, "prvs/t", "volsize"), uint64_t(24) << 20);
    CHECK_EQ(num(*p, "prvs/s", "volsize"), uint64_t(4) << 20);
    INVARIANTS(*p);
    CHECK(p->exportPool().ok());
    dropRamDisks(disks);
}

TEST(props_refreservation_with_snapshots) {
    auto disks = ramDisks("rs", 1);
    auto p = makePool("prrs", disks);
    if (!p) return;
    dsl::WritablePool::VolumeOptions thick;
    thick.sparse = false;
    CHECK(p->createVolume("prrs/v", 16ULL << 20, 16384, thick).ok());
    writeVolume(*p, "prrs/v", 0, randomBytes(4 << 20, 21));
    INVARIANTS(*p);
    const uint64_t R = num(*p, "prrs/v", "refreservation");
    const uint64_t used0 = num(*p, "prrs/v", "used");
    const uint64_t unique0 = num(*p, "prrs/v", "usedbydataset");
    // S18 §6.10.6: the snapshot moves min(unique, R) into breakdown[4].
    CHECK(p->createSnapshot("prrs/v@a").ok());
    CHECK_EQ(num(*p, "prrs/v", "usedbyrefreservation"), R);
    CHECK_EQ(num(*p, "prrs/v", "used"), used0 + std::min(unique0, R));
    INVARIANTS(*p);
    writeVolume(*p, "prrs/v", 0, randomBytes(2 << 20, 22));
    INVARIANTS(*p);
    CHECK(p->createSnapshot("prrs/v@b").ok());
    INVARIANTS(*p);
    // Rollback to b, destroy a and b; the identity holds at every step.
    writeVolume(*p, "prrs/v", 4 << 20, randomBytes(1 << 20, 23));
    CHECK(p->rollback("prrs/v@b").ok());
    INVARIANTS(*p);
    CHECK(p->destroySnapshot("prrs/v@b").ok());
    INVARIANTS(*p);
    CHECK(p->destroySnapshot("prrs/v@a").ok());
    INVARIANTS(*p);
    // Snapshot user properties (S20 §6.5, §3.3).
    CHECK(p->createSnapshot("prrs/v@c").ok());
    SET_OK(*p, "prrs/v@c", "org.test:note", "before upgrade");
    SET_FAILS(*p, "prrs/v@c", "compression", "off", UZFS_EINVAL);
    CHECK_EQ(val(*p, "prrs/v@c", "org.test:note"), std::string("before upgrade"));
    CHECK_EQ(src(*p, "prrs/v@c", "org.test:note"), std::string("local"));
    CHECK_EQ(src(*p, "prrs/v@c", "volsize"), std::string("local"));
    SET_OK(*p, "prrs", "org.test:pool", "p");
    CHECK_EQ(src(*p, "prrs/v@c", "org.test:pool"), std::string("inherited from prrs"));
    INVARIANTS(*p);
    CHECK(p->inheritProperty("prrs/v@c", "org.test:note", false, false).ok());
    CHECK_EQ(val(*p, "prrs/v@c", "org.test:note"), std::string("-"));
    INVARIANTS(*p);   // the empty snapshot ZAP is gone
    auto snap = props(*p, "prrs/v@c");
    CHECK_EQ(snap["type"].value, std::string("snapshot"));
    CHECK(snap.count("defer_destroy"));
    CHECK(snap.count("userrefs"));
    CHECK(!snap.count("compression"));
    CHECK(p->exportPool().ok());
    dropRamDisks(disks);
}

// ---------------------------------------------------------------------------
// Writer policy (S20 §6.15)

TEST(props_writer_policy_blocks) {
    auto disks = ramDisks("pol", 2);
    auto p = makePool("prpol", disks);
    if (!p) return;
    const auto text = compressible(1 << 20, 31);
    std::vector<uint8_t> sparseText(1 << 20, 0);   // zero runs for zle
    for (size_t i = 0; i < sparseText.size(); i += 61) sparseText[i] = uint8_t(i * 7 + 1);
    struct Case {
        std::string vol, comp, checksum, copies;
        uint8_t wantComp, wantChecksum;
        int wantCopies;
    };
    std::vector<Case> cases = {
        {"prpol/def", "", "", "", 3, 7, 1},              // on = lzjb (no lz4_compress), fletcher4
        {"prpol/gz", "gzip-9", "sha256", "2", 13, 8, 2},
        {"prpol/zle", "zle", "fletcher2", "3", 14, 6, 3},
        {"prpol/off", "off", "off", "1", 2, 2, 1},
    };
    for (const auto& c : cases) {
        CHECK(p->createVolume(c.vol, 4ULL << 20, 16384).ok());
        std::vector<std::pair<std::string, std::string>> s;
        if (!c.comp.empty()) s.push_back({"compression", c.comp});
        if (!c.checksum.empty()) s.push_back({"checksum", c.checksum});
        if (!c.copies.empty()) s.push_back({"copies", c.copies});
        if (!s.empty()) CHECK(p->setProperties(c.vol, s).ok());
        writeVolume(*p, c.vol, 0, c.comp == "zle" ? sparseText : text);
    }
    INVARIANTS(*p);
    // gzip compresses; off does not; copies multiply used.
    CHECK(num(*p, "prpol/gz", "referenced") < (1u << 20) / 2);
    CHECK(num(*p, "prpol/off", "referenced") >= (1u << 20));
    CHECK(std::stoull(val(*p, "prpol/gz", "compressratio").substr(0, 1)) >= 2);
    CHECK_EQ(val(*p, "prpol/off", "compressratio"), std::string("1.00"));
    CHECK(p->exportPool().ok());
    auto v = openView(disks, "prpol");
    if (!v) return;
    for (const auto& c : cases) {
        auto bp = firstDataBp(*v, c.vol);
        CHECK_EQ(int(bp.compression), int(c.wantComp));
        CHECK_EQ(int(bp.checksum), int(c.wantChecksum));
        CHECK_EQ(bp.copies(), c.wantCopies);
        auto r = v->openVolume(c.vol);
        CHECK(r.ok());
        if (r) {
            std::vector<uint8_t> back(text.size());
            CHECK((*r)->read(0, back).ok());
            CHECK(back == (c.comp == "zle" ? sparseText : text));
        }
    }
    CHECK_EQ(v->blocks().stats().checksumErrors, uint64_t(0));
    v.reset();
    dropRamDisks(disks);
}

// ---------------------------------------------------------------------------
// Pool properties, features, upgrade

TEST(props_pool_properties) {
    auto disks = ramDisks("pp", 1);
    auto p = makePool("prpp", disks);
    if (!p) return;
    auto pp = poolProps(*p);
    CHECK_EQ(pp["autotrim"].value, std::string("off"));
    CHECK_EQ(pp["autotrim"].source, std::string("default"));
    CHECK_EQ(pp["health"].value, std::string("ONLINE"));
    CHECK_EQ(pp["comment"].value, std::string("-"));
    CHECK_EQ(pp["feature@lz4_compress"].value, std::string("disabled"));
    CHECK(p->setPoolProperties({{"autotrim", "on"}, {"failmode", "continue"}, {"comment", "lab pool"}, {"org.test:x", "1"}}).ok());
    CHECK(p->setPoolProperties({{"bootfs", "prpp"}, {"cachefile", "none"}, {"ashift", "12"}, {"delegation", "on"}}).ok());
    CHECK(!p->setPoolProperties({{"multihost", "on"}}).ok());
    CHECK(!p->setPoolProperties({{"comment", "this comment is far too long for a pool"}}).ok());
    CHECK(!p->setPoolProperties({{"size", "1"}}).ok());
    CHECK(!p->setPoolProperties({{"failmode", "maybe"}}).ok());
    CHECK(!p->setPoolProperties({{"bootfs", "prpp/nope"}}).ok());
    CHECK(!p->setPoolProperties({{"feature@nosuch", "enabled"}}).ok());
    CHECK(!p->setPoolProperties({{"feature@lz4_compress", "disabled"}}).ok());
    CHECK(!p->setPoolProperties({{"compatibility", "openzfs-2.2"}}).ok());
    CHECK(p->setPoolProperties({{"feature@lz4_compress", "enabled"}}).ok());
    pp = poolProps(*p);
    CHECK_EQ(pp["autotrim"].value, std::string("on"));
    CHECK_EQ(pp["autotrim"].source, std::string("local"));
    CHECK_EQ(pp["failmode"].value, std::string("continue"));
    CHECK_EQ(pp["comment"].value, std::string("lab pool"));
    CHECK_EQ(pp["bootfs"].value, std::string("prpp"));
    CHECK_EQ(pp["cachefile"].value, std::string("none"));
    CHECK_EQ(pp["ashift"].value, std::string("12"));
    CHECK_EQ(pp["delegation"].source, std::string("default"));   // stored, equal to the default
    CHECK_EQ(pp["org.test:x"].value, std::string("1"));
    CHECK_EQ(pp["feature@lz4_compress"].value, std::string("active"));   // activates on enable
    // compression=lz4 is now allowed and on resolves to lz4.
    CHECK(p->createVolume("prpp/v", 4ULL << 20, 16384).ok());
    SET_OK(*p, "prpp/v", "compression", "lz4");
    writeVolume(*p, "prpp/v", 0, compressible(1 << 20, 41));
    CHECK(p->setPoolProperties({{"org.test:x", ""}}).ok());   // "" removes
    INVARIANTS(*p);
    CHECK(p->exportPool().ok());
    p = reopen(disks, "prpp");
    if (!p) return;
    pp = poolProps(*p);
    CHECK_EQ(pp["autotrim"].value, std::string("on"));
    CHECK_EQ(pp["comment"].value, std::string("lab pool"));
    CHECK_EQ(pp["bootfs"].value, std::string("prpp"));
    CHECK_EQ(pp["cachefile"].value, std::string("-"));   // not stored
    CHECK(!pp.count("org.test:x"));
    CHECK_EQ(pp["feature@lz4_compress"].value, std::string("active"));
    CHECK(p->exportPool().ok());
    // The label carries the comment (read-only engine sees the MOS config).
    auto v = openView(disks, "prpp");
    if (!v) return;
    CHECK_EQ(v->config().getString("comment").value_or(""), std::string("lab pool"));
    auto bp = firstDataBp(*v, "prpp/v");
    CHECK_EQ(int(bp.compression), 15);
    v.reset();
    dropRamDisks(disks);
}

TEST(props_upgrade_and_dataset_features) {
    auto disks = ramDisks("up", 1);
    auto p = makePool("prup", disks);
    if (!p) return;
    CHECK(p->createVolume("prup/v", 8ULL << 20, 16384).ok());
    writeVolume(*p, "prup/v", 0, randomBytes(1 << 20, 51));
    auto en = p->upgradeFeatures();
    CHECK(en.ok());
    if (en) CHECK(en->size() > 30);
    CHECK_EQ(featureState(*p, "lz4_compress"), std::string("active"));
    CHECK_EQ(featureState(*p, "hole_birth"), std::string("active"));
    CHECK_EQ(featureState(*p, "enabled_txg"), std::string("active"));
    CHECK_EQ(featureState(*p, "zstd_compress"), std::string("enabled"));
    CHECK_EQ(featureState(*p, "extensible_dataset"), std::string("enabled"));
    CHECK_EQ(featureState(*p, "dynamic_gang_header"), std::string("disabled"));   // no upgrade
    auto again = p->upgradeFeatures();
    CHECK(again.ok());
    if (again) CHECK(again->empty());
    INVARIANTS(*p);
    // zstd set locally activates zstd_compress for the dataset (S20 §6.7).
    SET_OK(*p, "prup/v", "compression", "zstd-5");
    CHECK_EQ(featureState(*p, "zstd_compress"), std::string("active"));
    CHECK_EQ(featureState(*p, "extensible_dataset"), std::string("active"));
    const auto text = compressible(2 << 20, 52);
    writeVolume(*p, "prup/v", 2 << 20, text);
    // sha512 activates with the first block born (S18 §6.8).
    CHECK(p->createVolume("prup/s", 4ULL << 20, 16384).ok());
    SET_OK(*p, "prup/s", "checksum", "sha512");
    CHECK_EQ(featureState(*p, "sha512"), std::string("enabled"));
    writeVolume(*p, "prup/s", 0, randomBytes(64 << 10, 53));
    CHECK_EQ(featureState(*p, "sha512"), std::string("active"));
    INVARIANTS(*p);
    // Snapshots and clones carry the entries; destroys drop them.
    CHECK(p->createSnapshot("prup/v@one").ok());
    CHECK(p->cloneSnapshot("prup/v@one", "prup/c").ok());
    INVARIANTS(*p);
    writeVolume(*p, "prup/v", 0, compressible(1 << 20, 54));
    CHECK(p->rollback("prup/v@one").ok());
    INVARIANTS(*p);
    CHECK(p->destroyVolume("prup/c").ok());
    CHECK(p->destroySnapshot("prup/v@one").ok());
    INVARIANTS(*p);
    // An inherited zstd value activates nothing until a zstd block is born.
    CHECK(p->createVolume("prup/z", 4ULL << 20, 16384).ok());
    SET_OK(*p, "prup", "compression", "zstd");
    INVARIANTS(*p);
    writeVolume(*p, "prup/z", 0, text);
    INVARIANTS(*p);
    CHECK(p->destroyVolume("prup/s").ok());
    CHECK_EQ(featureState(*p, "sha512"), std::string("enabled"));
    INVARIANTS(*p);
    CHECK(p->exportPool().ok());
    // Read back with the read-only engine: zstd blocks decode.
    auto v = openView(disks, "prup");
    if (!v) return;
    auto bp = firstDataBp(*v, "prup/z");
    CHECK_EQ(int(bp.compression), 16);
    auto r = v->openVolume("prup/z");
    CHECK(r.ok());
    if (r) {
        std::vector<uint8_t> back(text.size());
        CHECK((*r)->read(0, back).ok());
        CHECK(back == text);
    }
    auto r2 = v->openVolume("prup/v");
    if (r2) {
        std::vector<uint8_t> back(text.size());
        CHECK((*r2)->read(2 << 20, back).ok());
        CHECK(back == text);
    }
    CHECK_EQ(v->blocks().stats().checksumErrors, uint64_t(0));
    v.reset();
    // Read-write again: the pool has active zstd_compress and extended datasets.
    p = reopen(disks, "prup");
    if (!p) return;
    INVARIANTS(*p);
    CHECK(p->createSnapshot("prup/v@two").ok());
    INVARIANTS(*p);
    CHECK(p->exportPool().ok());
    dropRamDisks(disks);
}

TEST(props_redundant_metadata_copies) {
    auto disks = ramDisks("rm", 1);
    auto p = makePool("prrm", disks);
    if (!p) return;
    CHECK(p->createVolume("prrm/all", 32ULL << 20, 16384).ok());
    CHECK(p->createVolume("prrm/none", 32ULL << 20, 16384).ok());
    SET_OK(*p, "prrm/none", "redundant_metadata", "none");
    auto data = randomBytes(8 << 20, 61);
    writeVolume(*p, "prrm/all", 0, data);
    writeVolume(*p, "prrm/none", 0, data);
    INVARIANTS(*p);
    CHECK(p->exportPool().ok());
    auto v = openView(disks, "prrm");
    if (!v) return;
    // The level-1 block of the data object: two DVAs with "all", one with "none".
    for (const auto& [name, want] : std::vector<std::pair<std::string, int>>{{"prrm/all", 2}, {"prrm/none", 1}}) {
        auto info = v->dataset(name);
        CHECK(info.ok());
        if (!info) continue;
        auto mos = P::readerFor(*v);
        auto rec = mos->ds(info->object);
        auto os = dmu::ObjectSet::open(v->blocks(), rec->rootBp);
        CHECK(os.ok());
        if (!os) continue;
        auto dn = (*os)->dnode(1);
        CHECK(dn.ok());
        if (!dn) continue;
        CHECK(dn->info().levels >= 2);
        CHECK_EQ(dn->info().blkptr[0].copies(), want);
        CHECK_EQ(rec->rootBp.copies(), want);   // the object-set root is metadata too
    }
    v.reset();
    dropRamDisks(disks);
}
