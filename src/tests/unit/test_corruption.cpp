// test_corruption.cpp — disk corruption and device faults (S22 §5.5–5.7
// verification and repair, S05 §8 labels, S06 §5 uberblocks, S16 §5.7 crash
// consistency, S21 §7 reconstruction) on RAM and file devices.
//
// Every scenario keeps the same rules: nothing crashes, a read either
// returns exactly the data that was written or fails, errors are counted,
// damage within the pool's redundancy is repaired (by ordinary reads or by a
// scrub), after which a second scrub is clean and the DSL invariants hold.
//
// Randomness is seeded (UZT_SEED overrides the base seed); UZT_LONG=1 runs
// many more iterations.  All test names start with "corruption_".

#include "test.h"

#include "codec/sha2.h"
#include "dmu/block_reader.h"
#include "dmu/objset.h"
#include "dsl/dsl_records.h"
#include "dsl/writable_pool.h"
#include "format/objtype.h"
#include "platform/device.h"
#include "pool/pool_reader.h"
#include "scan/scrub.h"
#include "vdev/label.h"
#include "vdev/raidz.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <mutex>
#include <random>
#include <set>
#include <unistd.h>

using namespace userzfs;

namespace {

platform::DeviceRegistry& registry() { return platform::DeviceRegistry::instance(); }

bool longMode() {
    const char* e = std::getenv("UZT_LONG");
    return e && *e && std::string(e) != "0";
}

uint32_t baseSeed() {
    const char* e = std::getenv("UZT_SEED");
    return e && *e ? uint32_t(std::strtoul(e, nullptr, 0)) : 20261201u;
}

int iterations(int normal, int extended) { return longMode() ? extended : normal; }

std::vector<uint8_t> randomBytes(size_t n, uint64_t seed) {
    std::mt19937_64 rng(seed);
    std::vector<uint8_t> d(n);
    for (size_t i = 0; i < n; i += 8) {
        uint64_t v = rng();
        std::memcpy(d.data() + i, &v, std::min<size_t>(8, n - i));
    }
    return d;
}

std::string fmt(const char* f, uint64_t a = 0, uint64_t b = 0, uint64_t c = 0) {
    char buf[256];
    std::snprintf(buf, sizeof buf, f, (unsigned long long)a, (unsigned long long)b, (unsigned long long)c);
    return buf;
}

// ---------------------------------------------------------------------------
// Layouts and device sets

struct Layout {
    std::string tag;
    std::string type;     // "stripe" = one single-device top-level vdev per device
    size_t devices;
    uint32_t tolerance;   // devices (mirror children, raidz columns) a block may lose
    uint32_t ashift;      // 0 = from the devices
};

const std::vector<Layout>& layouts() {
    static const std::vector<Layout> l = {
        {"stripe", "stripe", 2, 0, 0},  {"mirror", "mirror", 2, 1, 0}, {"mirror3", "mirror", 3, 2, 0},
        {"raidz1", "raidz1", 3, 1, 0},  {"raidz2", "raidz2", 4, 2, 12}, {"raidz3", "raidz3", 5, 3, 0},
    };
    return l;
}

const Layout& layout(const std::string& tag) {
    for (const auto& l : layouts())
        if (l.tag == tag) return l;
    return layouts()[0];
}

constexpr uint64_t kDeviceSize = 80ull << 20;

// The devices of one pool: RAM disks (default) or files.
struct DeviceSet {
    std::vector<std::string> specs;
    std::vector<std::string> names;   // RAM disk names, or file paths
    bool files = false;
    std::string dir;

    std::shared_ptr<platform::Device> device(size_t i, bool readOnly = false) const {
        if (!files) return registry().findRamDisk(names[i]);
        auto d = platform::openFileDevice(names[i], 0, readOnly);
        return d ? *d : nullptr;
    }
    void drop() {
        for (size_t i = 0; i < names.size(); ++i) {
            if (files) std::filesystem::remove(names[i]);
            else (void)registry().destroyRamDisk(names[i]);
        }
        if (files && !dir.empty()) std::filesystem::remove_all(dir);
    }
};

DeviceSet makeDevices(const std::string& tag, size_t n, bool files = false) {
    DeviceSet s;
    s.files = files;
    if (files) {
        char tmpl[] = "/tmp/uzt-corrupt-XXXXXX";
        const char* d = mkdtemp(tmpl);
        CHECK(d != nullptr);
        s.dir = d ? d : "/tmp";
    }
    for (size_t i = 0; i < n; ++i) {
        if (files) {
            const std::string path = s.dir + "/" + tag + "-" + std::to_string(i) + ".img";
            CHECK(platform::createFileDevice(path, kDeviceSize).ok());
            s.names.push_back(path);
            s.specs.push_back(path);
        } else {
            const std::string name = "cz-" + tag + "-" + std::to_string(i);
            (void)registry().destroyRamDisk(name);
            CHECK(registry().createRamDisk(name, kDeviceSize, 512).ok());
            s.names.push_back(name);
            s.specs.push_back("ram:" + name);
        }
    }
    return s;
}

// A sparse copy of the devices' contents (1 MiB chunks that are not all zero).
struct Image {
    std::vector<std::map<uint64_t, std::vector<uint8_t>>> chunks;
};

constexpr uint64_t kChunk = 1 << 20;

Image capture(const DeviceSet& s) {
    Image img;
    std::vector<uint8_t> buf(kChunk);
    for (size_t i = 0; i < s.names.size(); ++i) {
        img.chunks.emplace_back();
        auto dev = s.device(i, true);
        CHECK(dev != nullptr);
        for (uint64_t off = 0; off + kChunk <= dev->info().size; off += kChunk) {
            CHECK(dev->read(off, buf).ok());
            if (std::any_of(buf.begin(), buf.end(), [](uint8_t b) { return b != 0; })) img.chunks.back()[off] = buf;
        }
    }
    return img;
}

void restore(const DeviceSet& s, const Image& img) {
    for (size_t i = 0; i < s.names.size(); ++i) {
        if (s.files) {
            std::filesystem::remove(s.names[i]);
            CHECK(platform::createFileDevice(s.names[i], kDeviceSize).ok());
        } else {
            (void)registry().destroyRamDisk(s.names[i]);
            CHECK(registry().createRamDisk(s.names[i], kDeviceSize, 512).ok());
        }
        auto dev = s.device(i);
        CHECK(dev != nullptr);
        for (const auto& [off, data] : img.chunks[i]) CHECK(dev->write(off, data).ok());
        CHECK(dev->flush().ok());
    }
}

// Highest device offset holding data, over the image of device i.
uint64_t usedEnd(const Image& img, size_t i) {
    uint64_t end = 0;
    for (const auto& [off, d] : img.chunks[i])
        if (off < kDeviceSize - (1 << 20)) end = std::max(end, off + kChunk);   // the back labels are not "data"
    return std::max<uint64_t>(end, vdev::kDataAreaStart + kChunk);
}

std::vector<pool::TopLevelSpec> topsFor(const Layout& l, const DeviceSet& s) {
    std::vector<pool::TopLevelSpec> tops;
    if (l.type == "stripe")
        for (const auto& d : s.specs) tops.push_back({"disk", {d}});
    else
        tops.push_back({l.type, s.specs});
    return tops;
}

Result<std::unique_ptr<dsl::WritablePool>> importPool(const std::vector<std::string>& specs) {
    auto pools = pool::findPools(pool::readLabels(specs));
    if (pools.size() != 1) return makeError(UZFS_ENOENT, "found " + std::to_string(pools.size()) + " pools");
    return dsl::WritablePool::open(pools[0]);
}

// ---------------------------------------------------------------------------
// The reference pool: a volume with snapshots, a destroyed snapshot (merged
// deadlists) and a clone, exported.

constexpr uint64_t kVolSize = 4ull << 20;
constexpr uint32_t kVolBlock = 8192;

struct Reference {
    std::string pool;
    std::map<std::string, std::vector<uint8_t>> volumes;   // name -> expected contents
};

void overwriteSome(std::vector<uint8_t>& img, uint64_t seed, double fraction) {
    std::mt19937_64 rng(seed);
    const uint64_t blocks = img.size() / kVolBlock;
    for (uint64_t b = 0; b < blocks; ++b) {
        if (std::uniform_real_distribution<double>(0, 1)(rng) >= fraction) continue;
        auto junk = randomBytes(kVolBlock, rng());
        std::memcpy(img.data() + b * kVolBlock, junk.data(), kVolBlock);
    }
}

bool writeAll(dsl::WritablePool& p, const std::string& vol, const std::vector<uint8_t>& img) {
    auto v = p.openVolume(vol, false);
    if (!v) return false;
    if (!(*v)->write(0, img)) return false;
    return bool((*v)->flush());
}

Reference buildReference(const Layout& l, const DeviceSet& s, uint64_t seed) {
    Reference ref;
    ref.pool = "cz" + l.tag;
    dsl::CreateOptions o;
    o.name = ref.pool;
    o.tops = topsFor(l, s);
    o.ashift = l.ashift;
    auto created = dsl::WritablePool::create(o);
    if (!created) {
        uzt::fail(__FILE__, __LINE__, "create " + ref.pool + ": " + created.error().message);
        return ref;
    }
    auto& p = **created;
    const std::string vol = ref.pool + "/vol";
    CHECK(p.createVolume(vol, kVolSize, kVolBlock).ok());
    auto img = randomBytes(kVolSize, seed);
    CHECK(writeAll(p, vol, img));
    CHECK(p.createSnapshot(vol + "@s1").ok());
    ref.volumes[vol + "@s1"] = img;
    overwriteSome(img, seed + 1, 0.3);
    CHECK(writeAll(p, vol, img));
    CHECK(p.createSnapshot(vol + "@s2").ok());
    overwriteSome(img, seed + 2, 0.3);
    CHECK(writeAll(p, vol, img));
    CHECK(p.createSnapshot(vol + "@s3").ok());
    ref.volumes[vol + "@s3"] = img;
    CHECK(p.destroySnapshot(vol + "@s2").ok());   // its deadlist merges into s3's
    CHECK(p.cloneSnapshot(vol + "@s1", ref.pool + "/clone").ok());
    auto cimg = ref.volumes[vol + "@s1"];
    overwriteSome(cimg, seed + 3, 0.1);
    CHECK(writeAll(p, ref.pool + "/clone", cimg));
    ref.volumes[ref.pool + "/clone"] = cimg;
    overwriteSome(img, seed + 4, 0.2);
    CHECK(writeAll(p, vol, img));
    ref.volumes[vol] = img;
    CHECK(p.sync().ok());
    auto inv = p.checkInvariants();
    CHECK(inv.ok() && inv->empty());
    CHECK(p.exportPool().ok());
    return ref;
}

// ---------------------------------------------------------------------------
// Block enumeration (read-only traversal of the exported pool)

struct FoundBlock {
    format::BlockPointer bp;
    std::string cls;      // data, indirect, dnode, objset, zap, spacemap, deadlist, other
    uint64_t objset = 0;  // 0 = MOS
};

std::string classify(const format::BlockPointer& bp, uint8_t ownerType, bool mos) {
    if (bp.level > 0) return "indirect";
    if (bp.type == format::objtype::kDnode) return "dnode";
    if (bp.type == format::objtype::kObjset) return "objset";
    if (!mos && ownerType == 23) return "data";   // zvol object (S10 §3.4)
    if (ownerType == 5 || ownerType == 6 || ownerType == 50 || ownerType == 51 || ownerType == 53) return "deadlist";
    if (ownerType == 7 || ownerType == 8) return "spacemap";
    if (format::objectTypeInfo(ownerType).byteswap == format::ByteswapClass::Zap) return "zap";
    return "other";
}

class Enumerator {
public:
    explicit Enumerator(dmu::BlockReader& r) : m_r(r) {}
    std::vector<FoundBlock> out;

    void objset(const format::BlockPointer& root, uint64_t id) {
        if (root.isHole() || root.embedded) return;
        add(root, "objset", id);
        auto b = m_r.read(root);
        CHECK(b.ok());
        if (!b) return;
        auto meta = dmu::decodeDnode(std::span<const uint8_t>(b->data(), dmu::kDnodeSlotSize), b->order, 0);
        CHECK(meta.ok());
        if (meta) dnode(*meta, id, true);
    }

private:
    dmu::BlockReader& m_r;
    std::set<std::pair<uint32_t, uint64_t>> m_seen;   // DVA0 (vdev, offset)

    bool add(const format::BlockPointer& bp, const std::string& cls, uint64_t id) {
        if (!m_seen.insert({bp.dva[0].vdev, bp.dva[0].offset}).second) return false;
        out.push_back({bp, cls, id});
        return true;
    }

    // The meta-dnode (metaDnode = true): its level-0 blocks are dnode blocks.
    void dnode(const dmu::DnodeInfo& d, uint64_t id, bool metaDnode) {
        for (const auto& bp : d.blkptr) tree(bp, d.type, id, metaDnode, int(d.levels) - 1);
        if (d.spill) tree(*d.spill, d.type, id, false, 0);
    }

    void tree(const format::BlockPointer& bp, uint8_t ownerType, uint64_t id, bool metaDnode, int level) {
        if (bp.isHole() || bp.embedded) return;
        if (!add(bp, classify(bp, ownerType, id == 0), id)) return;
        if (bp.level == 0 && !metaDnode) return;
        auto b = m_r.read(bp);
        CHECK(b.ok());
        if (!b) return;
        if (bp.level > 0) {
            for (size_t i = 0; i + format::kBlockPointerSize <= b->size(); i += format::kBlockPointerSize) {
                auto c = format::decodeBlockPointer(
                    std::span<const uint8_t, format::kBlockPointerSize>(b->data() + i, format::kBlockPointerSize), b->order);
                if (c) tree(*c, ownerType, id, metaDnode, level - 1);
            }
            return;
        }
        // A dnode block: every allocated dnode of the object set.
        std::span<const uint8_t> blk(b->data(), b->size());
        auto slots = dmu::dnodeSlotMap(blk);
        CHECK(slots.ok());
        if (!slots) return;
        for (size_t i = 0; i < slots->size(); ++i) {
            const int n = (*slots)[i];
            if (n <= 0) continue;
            auto d = dmu::decodeDnode(blk.subspan(i * dmu::kDnodeSlotSize, size_t(n) * dmu::kDnodeSlotSize), b->order, i);
            if (!d || !d->allocated()) continue;
            dnode(*d, id, false);
            // DSL datasets name object sets (heads, snapshots, $ORIGIN).
            if (id == 0 && d->type == 16 && !d->bonus.empty()) {
                auto rec = dsl::DatasetRecord::decode(d->bonus, d->order);
                if (rec && !rec->rootBp.isHole()) pendingObjsets.push_back({rec->rootBp, pendingObjsets.size() + 1});
            }
        }
    }

public:
    std::vector<std::pair<format::BlockPointer, uint64_t>> pendingObjsets;
};

std::vector<FoundBlock> enumerateBlocks(const std::vector<std::string>& specs) {
    std::vector<FoundBlock> none;
    auto pools = pool::findPools(pool::readLabels(specs));
    CHECK_EQ(pools.size(), size_t(1));
    if (pools.size() != 1) return none;
    auto reader = pool::PoolReader::open(pools[0]);
    CHECK(reader.ok());
    if (!reader) return none;
    dmu::BlockReader blocks(**reader);
    Enumerator e(blocks);
    e.objset((*reader)->uberblock().rootBp, 0);
    for (size_t i = 0; i < e.pendingObjsets.size(); ++i) e.objset(e.pendingObjsets[i].first, e.pendingObjsets[i].second);
    return e.out;
}

// ---------------------------------------------------------------------------
// Physical extents of a block copy: one "unit" per mirror child or raidz
// column; a copy survives when at most `tolerance` units are damaged.

struct Extent {
    size_t device;        // index into the device set
    uint64_t offset;      // device byte offset
    uint64_t length;      // bytes that matter (data within psize, or parity)
    bool parity = false;  // a raidz parity column
};

std::vector<Extent> unitsOf(const Layout& l, const format::Dva& dva, uint64_t psize) {
    std::vector<Extent> units;
    const uint32_t ashift = l.ashift ? l.ashift : 9;
    const uint64_t sector = uint64_t(1) << ashift;
    const uint64_t size = (psize + sector - 1) / sector * sector;
    if (l.type == "stripe") {
        units.push_back({size_t(dva.vdev), vdev::kDataAreaStart + dva.offset, psize});
    } else if (l.type == "mirror") {
        for (size_t c = 0; c < l.devices; ++c) units.push_back({c, vdev::kDataAreaStart + dva.offset, psize});
    } else {
        auto map = vdev::raidzMapBlock(uint32_t(l.devices), l.tolerance, ashift, dva.offset, size);
        CHECK(map.ok());
        if (!map) return units;
        uint64_t dataPos = 0;
        for (size_t c = 0; c < map->columns.size(); ++c) {
            const auto& col = map->columns[c];
            uint64_t len = col.size;
            if (c >= map->parity) {   // only the part of a data column inside psize is checksummed
                len = dataPos >= psize ? 0 : std::min<uint64_t>(col.size, psize - dataPos);
                dataPos += col.size;
            }
            if (len) units.push_back({col.child, vdev::kDataAreaStart + col.offset, len, c < map->parity});
        }
    }
    return units;
}

uint32_t copyTolerance(const Layout& l) { return l.type == "stripe" ? 0 : l.tolerance; }

enum class Damage { BitFlips, SectorGarbage, Zero };

void damageExtent(const DeviceSet& s, const Extent& e, Damage kind, std::mt19937_64& rng) {
    auto dev = s.device(e.device);
    CHECK(dev != nullptr);
    if (!dev || e.length == 0) return;
    const uint64_t first = e.offset / 512 * 512;
    const uint64_t end = (e.offset + e.length + 511) / 512 * 512;
    std::vector<uint8_t> buf(end - first);
    CHECK(dev->read(first, buf).ok());
    const uint64_t base = e.offset - first;
    switch (kind) {
    case Damage::BitFlips: {
        const int flips = 1 + int(rng() % 8);
        for (int i = 0; i < flips; ++i) {
            const uint64_t bit = rng() % (e.length * 8);
            buf[base + bit / 8] ^= uint8_t(1u << (bit % 8));
        }
        break;
    }
    case Damage::SectorGarbage: {
        const uint64_t at = base + (rng() % e.length) / 512 * 512;
        const uint64_t n = std::min<uint64_t>(512, buf.size() - at);
        const auto junk = randomBytes(n, rng());
        // Guarantee a change inside the checksummed range.
        const uint8_t before = buf[base + std::min<uint64_t>(at - base, e.length - 1)];
        std::memcpy(buf.data() + at, junk.data(), n);
        uint8_t& probe = buf[base + std::min<uint64_t>(at - base, e.length - 1)];
        if (probe == before) probe ^= 0x5a;
        break;
    }
    case Damage::Zero: {
        bool allZero = true;
        for (uint64_t i = 0; i < e.length; ++i)
            if (buf[base + i]) allZero = false;
        std::fill(buf.begin() + std::ptrdiff_t(base), buf.begin() + std::ptrdiff_t(base + e.length), 0);
        if (allZero) buf[base] = 0xff;   // zeros on zeros would change nothing
        break;
    }
    }
    CHECK(dev->write(first, buf).ok());
}

// ---------------------------------------------------------------------------
// Checks

struct ReadResult {
    uint64_t good = 0, failed = 0, wrong = 0;
};

// Reads every volume block by block: a block is either exactly right or fails.
ReadResult readVolumes(dsl::WritablePool& p, const Reference& ref) {
    ReadResult r;
    for (const auto& [name, expected] : ref.volumes) {
        auto v = p.openVolume(name, true);
        if (!v) {
            r.failed += expected.size() / kVolBlock;
            continue;
        }
        std::vector<uint8_t> buf(kVolBlock);
        for (uint64_t off = 0; off < expected.size(); off += kVolBlock) {
            if (!(*v)->read(off, buf)) {
                ++r.failed;
                continue;
            }
            if (std::memcmp(buf.data(), expected.data() + off, kVolBlock) == 0) ++r.good;
            else ++r.wrong;
        }
    }
    return r;
}

uint64_t errorCounters(dsl::WritablePool& p) {
    uint64_t n = 0;
    for (const auto& [g, c] : p.scanEngine().counters()) n += c.cksum + c.read;
    return n;
}

scan::ScanStatus scrub(dsl::WritablePool& p, bool mayFail = false) {
    auto r = p.scanEngine().start();
    if (!r) {
        // A pool whose MOS lost blocks beyond repair may not be able to
        // record a scrub; that is an error, never a crash.
        if (!mayFail) uzt::fail(__FILE__, __LINE__, "scrub start: " + r.error().message);
        return p.scanEngine().status();
    }
    CHECK(p.scanEngine().wait(300000));
    return p.scanEngine().status();
}

bool anyLeafClosed(const vdev::Vdev& v) {
    if (v.isLeaf()) return !v.state().open;
    if (v.kind() == vdev::VdevKind::Missing) return true;
    for (const auto& c : v.children())
        if (anyLeafClosed(*c)) return true;
    return false;
}

// After damage within redundancy: everything reads back, the scrub finds no
// unrecoverable block, a second scrub repairs nothing, invariants hold, and
// the pool exports and imports again with the same contents.
void expectHealthy(dsl::WritablePool& p, const Reference& ref, const std::string& what, bool expectRepair) {
    const auto r0 = readVolumes(p, ref);
    if (r0.wrong || r0.failed)
        uzt::fail(__FILE__, __LINE__, what + fmt(": reads before scrub: %llu wrong, %llu failed", r0.wrong, r0.failed));
    const uint64_t healed = p.scanEngine().selfHealedBytes();
    auto s1 = scrub(p);
    if (s1.phys.errors() != 0) uzt::fail(__FILE__, __LINE__, what + fmt(": scrub found %llu errors", s1.phys.errors()));
    if (expectRepair && healed + s1.phys.repaired() == 0)
        uzt::fail(__FILE__, __LINE__, what + ": damage was neither healed by reads nor repaired by the scrub");
    if (expectRepair && errorCounters(p) == 0) uzt::fail(__FILE__, __LINE__, what + ": no error was counted");
    CHECK_EQ(s1.errlogEntries, uint64_t(0));
    const auto r1 = readVolumes(p, ref);
    CHECK_EQ(r1.wrong, uint64_t(0));
    CHECK_EQ(r1.failed, uint64_t(0));
    p.scanEngine().clearCounters(0);
    auto s2 = scrub(p);
    if (s2.phys.repaired() != 0 || s2.phys.errors() != 0)
        uzt::fail(__FILE__, __LINE__, what + fmt(": second scrub repaired %llu bytes, %llu errors", s2.phys.repaired(), s2.phys.errors()));
    CHECK_EQ(errorCounters(p), uint64_t(0));
    auto inv = p.checkInvariants();
    if (!inv || !inv->empty())
        uzt::fail(__FILE__, __LINE__, what + ": invariants: " + (inv ? (inv->empty() ? "" : (*inv)[0]) : inv.error().message));
}

// ---------------------------------------------------------------------------
// One prepared layout: reference pool, its image and its blocks.

struct Prepared {
    Layout l;
    DeviceSet devs;
    Reference ref;
    Image clean;
    std::vector<FoundBlock> blocks;
    std::map<std::string, std::vector<size_t>> byClass;
};

std::unique_ptr<Prepared> prepare(const std::string& tag, uint64_t seed, bool files = false) {
    auto p = std::make_unique<Prepared>();
    p->l = layout(tag);
    p->devs = makeDevices(tag + (files ? "f" : ""), p->l.devices, files);
    p->ref = buildReference(p->l, p->devs, seed);
    p->clean = capture(p->devs);
    p->blocks = enumerateBlocks(p->devs.specs);
    for (size_t i = 0; i < p->blocks.size(); ++i) p->byClass[p->blocks[i].cls].push_back(i);
    return p;
}

// ---------------------------------------------------------------------------
// Targeted damage of single blocks of every class.

void targetedRun(const std::string& tag, int iters) {
    const uint64_t seed = baseSeed() ^ std::hash<std::string>()(tag);
    auto prep = prepare(tag, seed);
    const Layout& l = prep->l;
    for (const char* cls : {"data", "indirect", "dnode", "objset", "zap", "spacemap", "deadlist"})
        if (!prep->byClass.count(cls)) uzt::fail(__FILE__, __LINE__, tag + ": no block of class " + cls);
    const std::vector<std::string> classes = {"data", "indirect", "dnode", "objset", "zap", "spacemap", "deadlist", "other"};
    std::mt19937_64 rng(seed);
    uint64_t recoverableRuns = 0, unrecoverableRuns = 0, importFailures = 0;
    for (int it = 0; it < iters; ++it) {
        std::string cls = classes[size_t(it) % classes.size()];
        if (!prep->byClass.count(cls)) cls = "data";
        const auto& pool = prep->byClass[cls];
        const FoundBlock& fb = prep->blocks[pool[rng() % pool.size()]];
        const Damage kind = Damage(rng() % 3);
        // Recoverable: one DVA keeps at most `tolerance` damaged units.
        // Unrecoverable (every third run): every DVA loses more.
        const bool recoverable = it % 3 != 2;
        const uint32_t tol = copyTolerance(l);
        std::vector<int> dvas;
        for (int d = 0; d < 3; ++d)
            if (fb.bp.dva[size_t(d)].asize) dvas.push_back(d);
        const int keeper = dvas[rng() % dvas.size()];
        bool expectGood = recoverable;
        restore(prep->devs, prep->clean);
        for (int d : dvas) {
            auto units = unitsOf(l, fb.bp.dva[size_t(d)], fb.bp.psize);
            std::shuffle(units.begin(), units.end(), rng);
            size_t n;
            if (!recoverable) n = std::min<size_t>(units.size(), tol + 1 + rng() % 2);
            else if (d == keeper) n = tol == 0 ? 0 : 1 + rng() % tol;
            else n = 1 + rng() % units.size();
            if (recoverable && d == keeper && tol == 0 && dvas.size() == 1) {
                // A single copy without redundancy cannot be damaged recoverably.
                expectGood = false;
                n = 1;
            }
            for (size_t u = 0; u < n && u < units.size(); ++u) damageExtent(prep->devs, units[u], kind, rng);
        }
        const std::string what = tag + fmt(" iter %llu ", uint64_t(it)) + cls + (expectGood ? " recoverable" : " unrecoverable") +
                                 fmt(" kind %llu", uint64_t(kind)) + " [" + fb.bp.describe() + "]";
        auto p = importPool(prep->devs.specs);
        if (!p) {
            // Only damage beyond redundancy may make the pool unimportable.
            if (expectGood) uzt::fail(__FILE__, __LINE__, what + ": import failed: " + p.error().message);
            ++importFailures;
            continue;
        }
        if (expectGood) {
            ++recoverableRuns;
            // MOS blocks may be rewritten by the import's first txg before
            // anything reads the damaged copy; dataset blocks are not.
            expectHealthy(**p, prep->ref, what, fb.objset != 0);
        } else {
            ++unrecoverableRuns;
            const auto r0 = readVolumes(**p, prep->ref);
            if (r0.wrong) uzt::fail(__FILE__, __LINE__, what + fmt(": %llu blocks read back wrong", r0.wrong));
            auto s1 = scrub(**p, fb.objset == 0);
            const auto r1 = readVolumes(**p, prep->ref);
            CHECK_EQ(r1.wrong, uint64_t(0));
            // A damaged block that is still referenced is reported.
            const bool ran = s1.present && s1.phys.state() == scan::kStateFinished;
            if (ran && s1.phys.errors() == 0 && r1.failed != 0)
                uzt::fail(__FILE__, __LINE__, what + ": unreadable blocks but the scrub found no error");
            if (r1.failed && s1.errlogEntries == 0) uzt::fail(__FILE__, __LINE__, what + ": nothing in the error log");
            auto s2 = scrub(**p, fb.objset == 0);
            CHECK_EQ(s2.phys.repaired(), uint64_t(0));
            CHECK_EQ(s2.phys.errors(), s1.phys.errors());
            (void)(*p)->checkInvariants();   // must not crash; reading may fail
        }
        (void)(*p)->exportPool();
    }
    std::printf("      %s: %d runs (%llu recoverable, %llu unrecoverable, %llu refused import), %zu blocks\n", tag.c_str(), iters,
                (unsigned long long)recoverableRuns, (unsigned long long)unrecoverableRuns,
                (unsigned long long)importFailures, prep->blocks.size());
    prep->devs.drop();
}

// ---------------------------------------------------------------------------
// Random damage anywhere on up to `tolerance` devices (labels, rings,
// metadata, data, free space).

void randomDeviceRun(const std::string& tag, int iters, bool files = false) {
    const uint64_t seed = baseSeed() ^ (std::hash<std::string>()(tag) * 3);
    auto prep = prepare(tag, seed, files);
    const Layout& l = prep->l;
    std::mt19937_64 rng(seed);
    for (int it = 0; it < iters; ++it) {
        restore(prep->devs, prep->clean);
        const size_t victims = l.tolerance == 0 ? 1 : 1 + rng() % l.tolerance;
        std::vector<size_t> order(l.devices);
        for (size_t i = 0; i < order.size(); ++i) order[i] = i;
        std::shuffle(order.begin(), order.end(), rng);
        uint64_t events = 0;
        for (size_t v = 0; v < victims; ++v) {
            const size_t dev = order[v];
            const uint64_t end = usedEnd(prep->clean, dev);
            const int n = 10 + int(rng() % 200);
            for (int e = 0; e < n; ++e) {
                Extent x{dev, 0, 0};
                const unsigned where = unsigned(rng() % 10);
                if (where == 0) {            // somewhere in the labels (front or back)
                    const int label = int(rng() % 4);
                    x.offset = vdev::labelOffset(label, vdev::alignedDeviceSize(kDeviceSize)) + rng() % vdev::kLabelSize;
                } else {                     // the used part of the data area
                    x.offset = vdev::kDataAreaStart + rng() % (end - vdev::kDataAreaStart);
                }
                const unsigned big = unsigned(rng() % 20);
                x.length = big == 0 ? 65536 : big < 4 ? 4096 : 512;
                x.offset = x.offset / 512 * 512;
                if (x.offset + x.length > kDeviceSize) x.offset = kDeviceSize - x.length;
                damageExtent(prep->devs, x, Damage(rng() % 3), rng);
                ++events;
            }
        }
        const std::string what = tag + fmt(" iter %llu, %llu events on %llu devices", uint64_t(it), events, victims);
        auto p = importPool(prep->devs.specs);
        if (!p) {
            if (l.tolerance) uzt::fail(__FILE__, __LINE__, what + ": import failed: " + p.error().message);
            continue;
        }
        if (l.tolerance) {
            expectHealthy(**p, prep->ref, what, false);
        } else {
            const auto r = readVolumes(**p, prep->ref);
            if (r.wrong) uzt::fail(__FILE__, __LINE__, what + fmt(": %llu blocks read back wrong", r.wrong));
            (void)scrub(**p);
            CHECK_EQ(readVolumes(**p, prep->ref).wrong, uint64_t(0));
        }
        (void)(*p)->exportPool();
    }
    std::printf("      %s%s: %d random-damage runs\n", tag.c_str(), files ? " (files)" : "", iters);
    prep->devs.drop();
}

// ---------------------------------------------------------------------------
// Ordinary reads heal what they find (S22 §5.6 last rule).

void selfHealRun(const std::string& tag) {
    const uint64_t seed = baseSeed() ^ (std::hash<std::string>()(tag) * 5);
    auto prep = prepare(tag, seed);
    const Layout& l = prep->l;
    std::mt19937_64 rng(seed);
    const auto& data = prep->byClass["data"];
    CHECK(!data.empty());
    // Damage up to `tolerance` units of 20 data blocks of the head volume.
    std::vector<std::pair<Extent, std::vector<uint8_t>>> damaged;   // extent, original bytes
    restore(prep->devs, prep->clean);
    std::set<size_t> picked;
    while (picked.size() < std::min<size_t>(20, data.size())) picked.insert(data[rng() % data.size()]);
    for (size_t pick : picked) {
        const FoundBlock& fb = prep->blocks[pick];
        // Ordinary reads see what they read: a mirror's first child, raidz
        // data columns (parity is read only when a reconstruction needs it).
        auto all = unitsOf(l, fb.bp.dva[0], fb.bp.psize);
        std::vector<Extent> units;
        for (size_t u = 0; u < all.size(); ++u)
            if (l.type == "mirror" ? u == 0 : !all[u].parity) units.push_back(all[u]);
        std::shuffle(units.begin(), units.end(), rng);
        for (uint32_t u = 0; u < std::max<uint32_t>(1, l.tolerance) && u < units.size(); ++u) {
            std::vector<uint8_t> orig((units[u].length + 511) / 512 * 512);
            auto dev = prep->devs.device(units[u].device);
            CHECK(dev->read(units[u].offset, orig).ok());
            damageExtent(prep->devs, units[u], Damage::BitFlips, rng);
            damaged.push_back({units[u], orig});
        }
    }
    auto p = importPool(prep->devs.specs);
    CHECK(p.ok());
    if (!p) return;
    const auto r = readVolumes(**p, prep->ref);
    CHECK_EQ(r.wrong, uint64_t(0));
    CHECK_EQ(r.failed, uint64_t(0));
    CHECK(errorCounters(**p) > 0);
    CHECK((*p)->scanEngine().selfHealedBytes() > 0);
    // The damaged sectors hold their original bytes again, before any scrub.
    uint64_t restored = 0;
    for (const auto& [x, orig] : damaged) {
        std::vector<uint8_t> now(orig.size());
        CHECK(prep->devs.device(x.device)->read(x.offset, now).ok());
        if (std::memcmp(now.data(), orig.data(), x.length) == 0) ++restored;
    }
    CHECK_EQ(restored, uint64_t(damaged.size()));
    // Healing left nothing for the scrub.
    auto s = scrub(**p);
    CHECK_EQ(s.phys.errors(), uint64_t(0));
    CHECK_EQ(s.phys.repaired(), uint64_t(0));
    (void)(*p)->exportPool();
    prep->devs.drop();
}

// Unrecoverable blocks found by ordinary reads go to the last error log.
TEST(corruption_unrecoverable_read_is_logged) {
    auto prep = prepare("stripe", baseSeed() + 7);
    std::mt19937_64 rng(baseSeed() + 7);
    restore(prep->devs, prep->clean);
    // A data block of the head only (born after the newest snapshot).
    const FoundBlock* target = nullptr;
    for (size_t i : prep->byClass["data"]) {
        const auto& fb = prep->blocks[i];
        if (fb.bp.copies() == 1) {
            target = &fb;
            break;
        }
    }
    CHECK(target != nullptr);
    if (!target) return;
    for (const auto& u : unitsOf(prep->l, target->bp.dva[0], target->bp.psize)) damageExtent(prep->devs, u, Damage::Zero, rng);
    {
        auto p = importPool(prep->devs.specs);
        CHECK(p.ok());
        if (!p) return;
        const auto r = readVolumes(**p, prep->ref);
        CHECK_EQ(r.wrong, uint64_t(0));
        CHECK(r.failed >= 1);
        auto st = (*p)->scanEngine().status();
        CHECK(st.errlogEntries >= 1);
        CHECK(!st.errlog.empty());
        CHECK(errorCounters(**p) >= 1);
        CHECK((*p)->sync().ok());   // written to errlog_last
        CHECK((*p)->exportPool().ok());
    }
    auto q = importPool(prep->devs.specs);
    CHECK(q.ok());
    if (q) {
        CHECK((*q)->scanEngine().status().errlogEntries >= 1);
        (void)(*q)->exportPool();
    }
    prep->devs.drop();
}

// ---------------------------------------------------------------------------
// Labels (S05 §8.2–8.5)

void damageLabel(const DeviceSet& s, size_t dev, int label, bool ringToo, std::mt19937_64& rng) {
    const uint64_t at = vdev::labelOffset(label, vdev::alignedDeviceSize(kDeviceSize));
    const uint64_t len = ringToo ? vdev::kLabelSize : vdev::kLabelRingOffset;
    auto junk = randomBytes(len, rng());
    CHECK(s.device(dev)->write(at, junk).ok());
}

size_t validLabels(const DeviceSet& s, size_t dev) {
    auto labels = vdev::readDeviceLabels(*s.device(dev, true));
    return labels ? labels->labels.size() : 0;
}

void labelRun(const std::string& tag) {
    const uint64_t seed = baseSeed() ^ (std::hash<std::string>()(tag) * 7);
    auto prep = prepare(tag, seed);
    const Layout& l = prep->l;
    std::mt19937_64 rng(seed);
    for (int count = 1; count <= 4; ++count) {
        for (int ring = 0; ring < 2; ++ring) {
            restore(prep->devs, prep->clean);
            const size_t dev = rng() % l.devices;
            std::vector<int> which = {0, 1, 2, 3};
            std::shuffle(which.begin(), which.end(), rng);
            for (int i = 0; i < count; ++i) damageLabel(prep->devs, dev, which[size_t(i)], ring != 0, rng);
            CHECK_EQ(validLabels(prep->devs, dev), size_t(4 - count));
            const std::string what = tag + fmt(": %llu labels of device %llu damaged (rings too: %llu)", uint64_t(count), dev, uint64_t(ring));
            auto p = importPool(prep->devs.specs);
            if (count == 4 && l.tolerance == 0) {
                // The device is not recognised: a stripe misses a top-level vdev.
                if (p) uzt::fail(__FILE__, __LINE__, what + ": import of a stripe without one device succeeded");
                continue;
            }
            if (!p) {
                uzt::fail(__FILE__, __LINE__, what + ": import failed: " + p.error().message);
                continue;
            }
            CHECK_EQ(anyLeafClosed((*p)->root()), count == 4);
            expectHealthy(**p, prep->ref, what, false);
            CHECK((*p)->exportPool().ok());
            // The import rewrote every label of every open device.
            if (count < 4) CHECK_EQ(validLabels(prep->devs, dev), size_t(4));
        }
    }
    prep->devs.drop();
}

// ---------------------------------------------------------------------------
// Uberblock rings (S06 §5.2–5.5)

struct TxgPool {
    DeviceSet devs;
    std::vector<std::pair<uint64_t, std::vector<uint8_t>>> history;   // committed txg -> volume contents
    std::string name;
};

// A pool with a volume synced three times, then dropped without export
// (the labels keep the txg of creation).
TxgPool makeTxgPool(const std::string& tag, uint64_t seed) {
    TxgPool t;
    const Layout& l = layout(tag);
    t.devs = makeDevices("ub" + tag, l.devices);
    t.name = "czub" + tag;
    dsl::CreateOptions o;
    o.name = t.name;
    o.tops = topsFor(l, t.devs);
    o.ashift = l.ashift;
    auto p = dsl::WritablePool::create(o);
    CHECK(p.ok());
    if (!p) return t;
    const std::string vol = t.name + "/vol";
    CHECK((*p)->createVolume(vol, 1 << 20, kVolBlock).ok());
    std::vector<uint8_t> img(1 << 20, 0);
    for (int i = 0; i < 4; ++i) {
        overwriteSome(img, seed + uint64_t(i), 0.5);
        CHECK(writeAll(**p, vol, img));
        CHECK((*p)->sync().ok());
        t.history.push_back({(*p)->lastTxg(), img});
    }
    return t;   // the pool object is dropped here: no export
}

// Damages every ring slot holding an uberblock of txg >= `fromTxg` on
// devices `devs`.
void damageUberblocks(const DeviceSet& s, const std::vector<size_t>& devs, uint64_t fromTxg, uint32_t slotShift) {
    const uint64_t slot = uint64_t(1) << slotShift;
    for (size_t d : devs) {
        auto dev = s.device(d);
        for (int label = 0; label < 4; ++label) {
            const uint64_t ring = vdev::labelOffset(label, vdev::alignedDeviceSize(kDeviceSize)) + vdev::kLabelRingOffset;
            for (uint64_t n = 0; n < vdev::kLabelRingSize / slot; ++n) {
                std::vector<uint8_t> buf(slot);
                CHECK(dev->read(ring + n * slot, buf).ok());
                auto ub = pool::decodeUberblockSlot(buf, ring + n * slot);
                if (!ub || ub->txg < fromTxg) continue;
                buf[100 + (n % 64)] ^= 0x10;   // inside the root block pointer: the slot checksum fails
                CHECK(dev->write(ring + n * slot, buf).ok());
            }
        }
    }
}

void uberblockRun(const std::string& tag) {
    const uint64_t seed = baseSeed() ^ (std::hash<std::string>()(tag) * 11);
    const Layout& l = layout(tag);
    const uint32_t slotShift = vdev::uberblockSlotShift(l.ashift ? l.ashift : 9);
    std::vector<size_t> all(l.devices);
    for (size_t i = 0; i < all.size(); ++i) all[i] = i;
    for (int back = 0; back <= 2; ++back) {
        TxgPool t = makeTxgPool(tag, seed);
        CHECK_EQ(t.history.size(), size_t(4));
        if (t.history.size() != 4) { t.devs.drop(); return; }
        const auto& newest = t.history.back();
        const auto& expect = t.history[t.history.size() - 1 - size_t(back)];
        if (back > 0) damageUberblocks(t.devs, all, t.history[t.history.size() - size_t(back)].first, slotShift);
        // Damage on some devices only never changes the choice.
        damageUberblocks(t.devs, {0}, newest.first - 1, slotShift);
        auto pools = pool::findPools(pool::readLabels(t.devs.specs));
        CHECK_EQ(pools.size(), size_t(1));
        {
            auto reader = pool::PoolReader::open(pools[0]);
            CHECK(reader.ok());
            if (reader) CHECK_EQ((*reader)->uberblock().txg, expect.first);
        }
        auto p = importPool(t.devs.specs);
        const std::string what = tag + fmt(": newest %llu uberblocks damaged", uint64_t(back));
        if (!p) {
            uzt::fail(__FILE__, __LINE__, what + ": import failed: " + p.error().message);
            t.devs.drop();
            continue;
        }
        auto v = (*p)->openVolume(t.name + "/vol", true);
        CHECK(v.ok());
        std::vector<uint8_t> got(1 << 20);
        CHECK(v && (*v)->read(0, got).ok());
        if (got != expect.second) uzt::fail(__FILE__, __LINE__, what + ": volume is not that of the older txg");
        // The first txg after the rewind is newer than every txg found (S06 §5.6).
        CHECK((*p)->sync().ok());
        auto s = scrub(**p);
        CHECK_EQ(s.phys.errors(), uint64_t(0));
        auto inv = (*p)->checkInvariants();
        CHECK(inv.ok() && inv->empty());
        CHECK((*p)->exportPool().ok());
        auto q = importPool(t.devs.specs);
        CHECK(q.ok());
        if (q) {
            auto v2 = (*q)->openVolume(t.name + "/vol", true);
            CHECK(v2 && (*v2)->read(0, got).ok());
            CHECK(got == expect.second);
            (void)(*q)->exportPool();
        }
        t.devs.drop();
    }
}

// ---------------------------------------------------------------------------
// Whole devices: data area zeroed, whole device zeroed, device missing.

void zeroRange(const DeviceSet& s, size_t dev, uint64_t from, uint64_t to) {
    std::vector<uint8_t> zeros(kChunk, 0);
    auto d = s.device(dev);
    for (uint64_t off = from; off < to; off += kChunk) CHECK(d->write(off, std::span<const uint8_t>(zeros.data(), std::min(kChunk, to - off))).ok());
}

void wholeDeviceRun(const std::string& tag, bool files) {
    const uint64_t seed = baseSeed() ^ (std::hash<std::string>()(tag) * 13);
    auto prep = prepare(tag, seed, files);
    const Layout& l = prep->l;
    const uint32_t lose = l.tolerance;
    // 1. Data areas of `lose` devices zeroed, labels intact: the scrub rewrites them.
    restore(prep->devs, prep->clean);
    for (uint32_t d = 0; d < lose; ++d) zeroRange(prep->devs, d, vdev::kDataAreaStart, vdev::dataAreaEnd(vdev::alignedDeviceSize(kDeviceSize)));
    {
        auto p = importPool(prep->devs.specs);
        CHECK(p.ok());
        if (p) {
            CHECK(!anyLeafClosed((*p)->root()));
            const auto r = readVolumes(**p, prep->ref);
            CHECK_EQ(r.wrong, uint64_t(0));
            CHECK_EQ(r.failed, uint64_t(0));
            auto s = scrub(**p);
            CHECK_EQ(s.phys.errors(), uint64_t(0));
            CHECK(s.phys.repaired() + (*p)->scanEngine().selfHealedBytes() > (1u << 20));
            expectHealthy(**p, prep->ref, tag + ": data areas zeroed, after repair", false);
            CHECK((*p)->exportPool().ok());
        }
    }
    // 2. Whole devices zeroed (labels too) and 3. devices missing: degraded.
    for (int mode = 0; mode < 2; ++mode) {
        restore(prep->devs, prep->clean);
        std::vector<std::string> specs = prep->devs.specs;
        for (uint32_t d = 0; d < lose; ++d) {
            if (mode == 0) zeroRange(prep->devs, d, 0, kDeviceSize);
        }
        if (mode == 1) specs.erase(specs.begin(), specs.begin() + lose);
        const std::string what = tag + (mode == 0 ? ": devices zeroed" : ": devices missing");
        auto p = importPool(specs);
        if (!p) {
            uzt::fail(__FILE__, __LINE__, what + ": degraded import failed: " + p.error().message);
            continue;
        }
        CHECK(anyLeafClosed((*p)->root()));   // DEGRADED in zpool status
        expectHealthy(**p, prep->ref, what, false);
        // Still writable while degraded; the data survives a re-import.
        auto img = prep->ref.volumes[prep->ref.pool + "/vol"];
        overwriteSome(img, seed + 99, 0.1);
        CHECK(writeAll(**p, prep->ref.pool + "/vol", img));
        CHECK((*p)->exportPool().ok());
        auto q = importPool(specs);
        CHECK(q.ok());
        if (q) {
            Reference r2 = prep->ref;
            r2.volumes[prep->ref.pool + "/vol"] = img;
            const auto rr = readVolumes(**q, r2);
            CHECK_EQ(rr.wrong, uint64_t(0));
            CHECK_EQ(rr.failed, uint64_t(0));
            (void)(*q)->exportPool();
        }
    }
    prep->devs.drop();
}

// ---------------------------------------------------------------------------
// Torn writes: power fails while a write is in flight; unflushed writes
// reach the medium entirely, not at all, or torn at a sector boundary.

class TornDevice;
struct Power {
    std::atomic<uint64_t> writes{0};
    uint64_t cutAt = UINT64_MAX;
    std::atomic<bool> off{false};
    std::mt19937_64 rng{1};
    std::mutex mu;
    uint64_t torn = 0;
    std::vector<TornDevice*> devices;   // every device loses power at once
};

class TornDevice final : public platform::Device {
public:
    TornDevice(std::shared_ptr<platform::Device> medium, Power& power) : m_medium(std::move(medium)), m_power(power) {}
    const platform::DeviceInfo& info() const override { return m_medium->info(); }
    Result<void> read(uint64_t offset, std::span<uint8_t> out) override {
        std::lock_guard<std::mutex> l(m_mu);
        if (m_power.off) return makeError(UZFS_EIO, "power is off");
        if (auto r = m_medium->read(offset, out); !r) return r;
        for (const auto& w : m_cache) {
            uint64_t a = std::max(offset, w.offset), b = std::min(offset + out.size(), w.offset + w.data.size());
            if (a < b) std::memcpy(out.data() + (a - offset), w.data.data() + (a - w.offset), b - a);
        }
        return {};
    }
    Result<void> write(uint64_t offset, std::span<const uint8_t> in) override {
        std::lock_guard<std::mutex> l(m_mu);
        if (m_power.off) return makeError(UZFS_EIO, "power is off");
        m_cache.push_back({offset, std::vector<uint8_t>(in.begin(), in.end())});
        if (++m_power.writes == m_power.cutAt) {
            m_power.off = true;
            applyCacheLocked();
            for (TornDevice* d : m_power.devices)
                if (d != this) d->applyCache();
            return makeError(UZFS_EIO, "power is off");
        }
        return {};
    }
    Result<void> flush() override {
        std::lock_guard<std::mutex> l(m_mu);
        if (m_power.off) return makeError(UZFS_EIO, "power is off");
        for (const auto& w : m_cache)
            if (auto r = m_medium->write(w.offset, w.data); !r) return r;
        m_cache.clear();
        return m_medium->flush();
    }
    Result<void> discard(uint64_t, uint64_t) override { return {}; }
    void cut() {
        m_power.off = true;
        for (TornDevice* d : m_power.devices) d->applyCache();
    }
    void applyCache() {
        std::lock_guard<std::mutex> l(m_mu);
        applyCacheLocked();
    }

private:
    // Power fails: each unflushed write is lost, reaches the medium, or is torn.
    void applyCacheLocked() {
        std::lock_guard<std::mutex> pl(m_power.mu);
        std::shuffle(m_cache.begin(), m_cache.end(), m_power.rng);
        for (const auto& w : m_cache) {
            const unsigned fate = unsigned(m_power.rng() % 3);
            if (fate == 0) continue;                                     // lost
            if (fate == 1 || w.data.size() <= 512) {                     // reached the medium
                (void)m_medium->write(w.offset, w.data);
                continue;
            }
            const uint64_t sectors = w.data.size() / 512;                // torn: a prefix of sectors
            const uint64_t keep = 1 + m_power.rng() % (sectors - 1);
            (void)m_medium->write(w.offset, std::span<const uint8_t>(w.data.data(), keep * 512));
            ++m_power.torn;
        }
        m_cache.clear();
    }
    struct W { uint64_t offset; std::vector<uint8_t> data; };
    std::shared_ptr<platform::Device> m_medium;
    Power& m_power;
    std::mutex m_mu;
    std::vector<W> m_cache;
};

std::string sha(const std::vector<uint8_t>& v) {
    codec::Sha256 h;
    h.update(v.data(), v.size());
    uint8_t d[32];
    h.finish(d);
    std::string s;
    for (uint8_t b : d) s += fmt("%02llx", b);
    return s;
}

// Returns the number of torn writes the cut produced.
uint64_t tornRun(const std::string& tag, uint64_t cutAt, uint32_t seed) {
    const Layout& l = layout(tag);
    const std::string name = "cztorn-" + tag + "-" + std::to_string(cutAt);
    Power power;
    power.rng.seed(seed);
    std::vector<std::string> specs, media;
    std::vector<std::shared_ptr<TornDevice>> torn;
    for (size_t i = 0; i < l.devices; ++i) {
        auto m = platform::makeMemoryDevice(name + "-m" + std::to_string(i), 72ull << 20, 512);
        auto t = std::make_shared<TornDevice>(m, power);
        const std::string tn = name + "-t" + std::to_string(i), mn = name + "-m" + std::to_string(i);
        (void)registry().destroyRamDisk(tn);
        (void)registry().destroyRamDisk(mn);
        CHECK(registry().addRamDisk(tn, t).ok());
        CHECK(registry().addRamDisk(mn, m).ok());
        specs.push_back("ram:" + tn);
        media.push_back("ram:" + mn);
        torn.push_back(t);
        power.devices.push_back(t.get());
    }
    auto cleanup = [&] {
        for (const auto& s : specs) (void)registry().destroyRamDisk(s.substr(4));
        for (const auto& s : media) (void)registry().destroyRamDisk(s.substr(4));
    };
    std::map<uint64_t, std::string> imageAt;
    std::vector<uint8_t> image(2 << 20, 0);
    uint64_t lastSynced = 0;
    {
        DeviceSet ds;
        ds.specs = specs;
        dsl::CreateOptions o;
        o.name = "cztorn";
        o.tops = topsFor(l, ds);
        o.ashift = l.ashift;
        auto p = dsl::WritablePool::create(o);
        if (!p) { uzt::fail(__FILE__, __LINE__, "create: " + p.error().message); cleanup(); return 0; }
        CHECK((*p)->createVolume("cztorn/vol", image.size(), 4096).ok());
        CHECK((*p)->sync().ok());
        imageAt[(*p)->lastTxg()] = sha(image);
        lastSynced = (*p)->lastTxg();
        auto v = (*p)->openVolume("cztorn/vol", false);
        CHECK(v.ok());
        power.writes = 0;
        power.cutAt = cutAt;
        std::mt19937_64 rng(seed);
        for (int round = 0; round < 12 && !power.off; ++round) {
            for (int w = 0; w < 8; ++w) {
                const uint64_t off = (rng() % (image.size() / 4096)) * 4096;
                const uint64_t len = 4096 * (1 + rng() % 8);
                const uint64_t n = std::min<uint64_t>(len, image.size() - off);
                auto junk = randomBytes(n, rng());
                std::memcpy(image.data() + off, junk.data(), n);
                if (!(*v)->write(off, junk)) break;
            }
            const uint64_t txg = (*p)->lastTxg();
            imageAt[txg + 1] = sha(image);   // what the txg being committed holds
            if ((*v)->flush()) lastSynced = (*p)->lastTxg();
        }
        if (!power.off) torn[0]->cut();
        v->reset();
    }
    // Import from the media.
    auto pools = pool::findPools(pool::readLabels(media));
    CHECK_EQ(pools.size(), size_t(1));
    if (pools.size() != 1) { cleanup(); return power.torn; }
    auto q = dsl::WritablePool::open(pools[0]);
    if (!q) {
        uzt::fail(__FILE__, __LINE__, tag + fmt(": cut at write %llu: import failed: ", cutAt) + q.error().message);
        cleanup();
        return power.torn;
    }
    const uint64_t txg = (*q)->lastTxg();
    CHECK(txg >= lastSynced);
    auto v = (*q)->openVolume("cztorn/vol", true);
    std::vector<uint8_t> got(image.size());
    CHECK(v.ok() && (*v)->read(0, got).ok());
    auto it = imageAt.find(txg);
    if (it == imageAt.end() || it->second != sha(got))
        uzt::fail(__FILE__, __LINE__, tag + fmt(": cut at write %llu: volume does not match txg %llu", cutAt, txg));
    auto s = scrub(**q);
    if (s.phys.errors() != 0 || s.phys.repaired() != 0)
        uzt::fail(__FILE__, __LINE__, tag + fmt(": cut at write %llu: scrub after import: %llu errors, %llu repaired", cutAt, s.phys.errors(), s.phys.repaired()));
    auto inv = (*q)->checkInvariants();
    CHECK(inv.ok() && inv->empty());
    CHECK((*q)->exportPool().ok());
    cleanup();
    return power.torn;
}

void tornSweep(const std::string& tag) {
    const int cuts = iterations(12, 80);
    uint64_t tornTotal = 0;
    for (int i = 0; i < cuts; ++i) {
        const uint64_t cutAt = 3 + uint64_t(i) * (longMode() ? 7 : 37);
        tornTotal += tornRun(tag, cutAt, baseSeed() + uint32_t(i));
    }
    std::printf("      %s: %d power cuts, %llu torn writes\n", tag.c_str(), cuts, (unsigned long long)tornTotal);
    CHECK(tornTotal > 0);
}

} // namespace

TEST(corruption_selfheal_read_mirror) { selfHealRun("mirror"); }
TEST(corruption_selfheal_read_raidz1) { selfHealRun("raidz1"); }
TEST(corruption_selfheal_read_raidz3) { selfHealRun("raidz3"); }

TEST(corruption_targeted_stripe) { targetedRun("stripe", iterations(16, 160)); }
TEST(corruption_targeted_mirror) { targetedRun("mirror", iterations(16, 160)); }
TEST(corruption_targeted_mirror3) { targetedRun("mirror3", iterations(8, 120)); }
TEST(corruption_targeted_raidz1) { targetedRun("raidz1", iterations(16, 160)); }
TEST(corruption_targeted_raidz2) { targetedRun("raidz2", iterations(16, 160)); }
TEST(corruption_targeted_raidz3) { targetedRun("raidz3", iterations(16, 160)); }

TEST(corruption_random_stripe) { randomDeviceRun("stripe", iterations(4, 60)); }
TEST(corruption_random_mirror) { randomDeviceRun("mirror", iterations(6, 80)); }
TEST(corruption_random_mirror_files) { randomDeviceRun("mirror", iterations(2, 20), true); }
TEST(corruption_random_raidz1) { randomDeviceRun("raidz1", iterations(6, 80)); }
TEST(corruption_random_raidz2) { randomDeviceRun("raidz2", iterations(6, 80)); }
TEST(corruption_random_raidz3) { randomDeviceRun("raidz3", iterations(4, 60)); }

TEST(corruption_labels_stripe) { labelRun("stripe"); }
TEST(corruption_labels_mirror) { labelRun("mirror"); }
TEST(corruption_labels_raidz1) { labelRun("raidz1"); }
TEST(corruption_labels_raidz2) { labelRun("raidz2"); }

TEST(corruption_uberblocks_stripe) { uberblockRun("stripe"); }
TEST(corruption_uberblocks_mirror) { uberblockRun("mirror"); }
TEST(corruption_uberblocks_raidz2) { uberblockRun("raidz2"); }

TEST(corruption_device_mirror) { wholeDeviceRun("mirror", false); }
TEST(corruption_device_mirror3_files) { wholeDeviceRun("mirror3", true); }
TEST(corruption_device_raidz1) { wholeDeviceRun("raidz1", false); }
TEST(corruption_device_raidz2) { wholeDeviceRun("raidz2", false); }
TEST(corruption_device_raidz3) { wholeDeviceRun("raidz3", false); }

TEST(corruption_torn_writes_stripe) { tornSweep("stripe"); }
TEST(corruption_torn_writes_mirror) { tornSweep("mirror"); }
TEST(corruption_torn_writes_raidz1) { tornSweep("raidz1"); }
