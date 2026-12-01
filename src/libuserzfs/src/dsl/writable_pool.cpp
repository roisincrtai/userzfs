// writable_pool.cpp — pool creation, volumes, txg sync and commit
// (S18 §6.5–6.7, §6.9; S16 §5.1, §5.6, §5.7, §5.9; S19 §5.2–5.3; S08; S03 §4).

#include "writable_pool.h"

#include "deadlist.h"
#include "../zap/zap.h"
#include "../zap/zap_writer.h"
#include "../scan/scrub.h"
#include "../zpl/zpl.h"

#include <algorithm>
#include "../format/objtype.h"
#include "../codec/features.h"
#include <cstring>
#include <ctime>
#include <random>
#include <set>
#include <unistd.h>

namespace userzfs::dsl {

using codec::load64;

Result<void> checkStructureInvariants(WritablePool& pool, std::vector<std::string>& bad);   // rename_promote.cpp

namespace {

constexpr uint64_t kObjectDirectory = 1;         // S08 §3.3
constexpr uint8_t kTypeObjectDirectory = 1;
constexpr uint8_t kTypePackedNvlist = 3;         // S08 §3.4
constexpr uint8_t kTypePackedNvlistSize = 4;
constexpr uint8_t kTypeBpobj = 5;                // S16 §3.1
constexpr uint8_t kTypeBpobjHeader = 6;
constexpr uint16_t kBpobjHeaderV2 = 48;
constexpr uint8_t kTypeFeatureZap = 196;         // S03 §4 (generic ZAP metadata)
constexpr uint8_t kTypeZvol = 23;                // S18 §6.7
constexpr uint8_t kTypeZvolProp = 24;
constexpr uint64_t kVersion = 5000;
constexpr uint64_t kUberblockMagic = 0x00bab10c; // S06
constexpr uint32_t kConfigBlock = 16384;
constexpr uint32_t kMetaBlock = 512;             // data block size of objects without data
constexpr uint64_t kSnapMapNorm = 0x2;           // S18 §6.5
constexpr int kMaxPasses = 100;
constexpr uint64_t kDirtyLimit = 64ull << 20;    // sync when a volume has this much unsynced

uint64_t now() { return static_cast<uint64_t>(std::time(nullptr)); }

uint64_t randomGuid() {
    static std::mt19937_64 rng{std::random_device{}() ^ (uint64_t(std::random_device{}()) << 32)};
    uint64_t v;
    do v = rng(); while (v == 0);
    return v;
}

std::string thisHost() {
    char buf[256] = {};
    if (gethostname(buf, sizeof buf - 1) != 0) return "localhost";
    return buf;
}

// The vdev tree as the block reader's DVA source (pools being created have
// no PoolReader).
class VdevDvaSource final : public dmu::DvaSource {
public:
    explicit VdevDvaSource(vdev::Vdev& root) : m_root(root) {}
    vdev::Vdev* top(uint32_t id) {
        const auto& c = m_root.children();
        return id < c.size() ? c[id].get() : nullptr;
    }
    dmu::TopLevelInfo topLevel(uint32_t id) override {
        dmu::TopLevelInfo info;
        vdev::Vdev* v = top(id);
        if (!v) return info;
        info.exists = true;
        info.hole = v->kind() == vdev::VdevKind::Hole;
        info.sizeKnown = v->kind() != vdev::VdevKind::Missing && v->asize() > 0;
        info.ashift = v->ashift();
        info.asize = v->asize();
        info.nparity = v->kind() == vdev::VdevKind::Raidz ? v->nparity() : 0;
        return info;
    }
    Result<void> readDva(const format::Dva& dva, std::span<uint8_t> out, int variant) override {
        vdev::Vdev* v = top(dva.vdev);
        if (!v) return makeError(UZFS_ENOENT, "no such top-level vdev");
        return v->readDva(dva, out, variant);
    }

private:
    vdev::Vdev& m_root;
};

// A ZAP read through an object writer (dirty state included).
Result<zap::Zap> zapOn(write::ObjectWriter& os, uint64_t obj, bool mos) {
    auto info = os.info(obj);
    if (!info) return info.error();
    uint32_t bs = info->dataBlockSize;
    ByteOrder order = os.order();
    zap::BlockFetcher fetch = [&os, obj, bs, order](uint64_t blockId) -> Result<dmu::BlockData> {
        auto buf = std::make_shared<std::vector<uint8_t>>(bs);
        auto r = os.read(obj, blockId * bs, *buf);
        if (!r) return r.error();
        dmu::BlockData d;
        d.bytes = buf;
        d.order = order;
        return d;
    };
    zap::ZapOpenOptions opts;
    if (mos) opts.maxMicroBlock = zap::kMosMicroMaxBlock;
    return zap::Zap::open(std::move(fetch), bs, opts);
}

// Features this writer supports as a writer (S03 10.1 read-write rule):
// every active feature of a pool must be one of these.
const std::set<std::string>& writerFeatures() {
    static const std::set<std::string> k = {
        "lz4_compress", "embedded_data", "hole_birth", "spacemap_v2", "spacemap_histogram", "log_spacemap",
        "vdev_zaps_v2", "extensible_dataset", "enabled_txg", "head_errlog", "userobj_accounting", "project_quota",
        "empty_bpobj", "async_destroy",
        // Filesystems (zpl/): dnodes with extra slots are written and read;
        // no intent log is ever written, so zilsaxattr needs nothing.
        "large_dnode", "zilsaxattr",
        // Per-dataset features whose entries snapshot, clone, rollback and
        // destroy keep (property_writer.cpp, S03 §10.3).
        "sha512", "zstd_compress",
    };
    return k;
}

// Writer policy for version 1 (no features): metadata compressed with lzjb,
// which needs no feature (S04); data uncompressed; fletcher4.
constexpr uint8_t kCompressLzjb = 3;
void applyPolicy(write::WritableObjectSet& os, bool holeBirth) {
    auto p = os.policy();
    p.metadataCompression = kCompressLzjb;
    p.holeBirth = holeBirth;   // S03 10.4.1: holes carry their birth while hole_birth is active
    os.setPolicy(p);
}

bool validComponent(const std::string& n) {
    if (n.empty() || n.size() > 255) return false;
    for (char c : n)
        if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-' || c == '.' || c == ':' || c == ' '))
            return false;
    return n[0] != '$' && n[0] != '%';
}

int64_t maxDelta(uint64_t before, int64_t delta, uint64_t floor) {
    // max(before + delta, floor) − max(before, floor), in wrapping arithmetic
    uint64_t after = before + static_cast<uint64_t>(delta);
    uint64_t a = std::max(after, floor), b = std::max(before, floor);
    return static_cast<int64_t>(a - b);
}

} // namespace

// ---------------------------------------------------------------------------
// Records

Result<DirRecord> WritablePool::dir(uint64_t obj) {
    auto b = m_mos->bonus(obj);
    if (!b) return b.error();
    return DirRecord::decode(*b, m_mos->order());
}

Result<void> WritablePool::putDir(uint64_t obj, const DirRecord& r) { return m_mos->setBonus(obj, r.encode(m_mos->order())); }

Result<DatasetRecord> WritablePool::ds(uint64_t obj) {
    auto b = m_mos->bonus(obj);
    if (!b) return b.error();
    return DatasetRecord::decode(*b, m_mos->order());
}

Result<void> WritablePool::putDs(uint64_t obj, const DatasetRecord& r) {
    auto b = r.encode(m_mos->order());
    if (!b) return b.error();
    return m_mos->setBonus(obj, *b);
}

Result<uint64_t> WritablePool::zapLookup(uint64_t zapObj, const std::string& name) {
    auto z = zapOn(*m_mos, zapObj, true);
    if (!z) return z.error();
    return z->lookupUint64(name);
}

Result<void> WritablePool::zapForEach(uint64_t zapObj, const std::function<void(const std::string&, uint64_t)>& fn) {
    auto z = zapOn(*m_mos, zapObj, true);
    if (!z) return z.error();
    return z->forEach([&](const zap::ZapEntry& e) {
        fn(e.name, e.values.empty() ? 0 : e.values[0]);
        return true;
    });
}

Result<void> WritablePool::addHexKey(uint64_t zapObj, uint64_t value) {
    return zap::ZapWriter(*m_mos, zapObj).setUint64(hexKey(value), value);
}

// ---------------------------------------------------------------------------
// Creation steps (S18 §6.5)

Result<uint64_t> WritablePool::newBpobj(uint32_t blockSize, bool compressionOff) {
    (void)compressionOff;   // the MOS is written without data compression in version 1
    return Bpobj::create(*m_mos, blockSize);
}

Result<uint64_t> WritablePool::newDeadlist(bool withKeyZero) {
    // S19 §5.2; with key 0 for datasets created from $ORIGIN@$ORIGIN (§5.3).
    auto obj = Deadlist::create(*m_mos);
    if (!obj) return obj.error();
    if (withKeyZero)
        if (auto r = Deadlist(*m_mos, *obj, &m_empty).addKey(0); !r) return r.error();
    return *obj;
}

Result<uint64_t> WritablePool::newDirectory(uint64_t parent, const std::string& name) {
    auto childMap = zap::ZapWriter::create(*m_mos, kTypeChildMap);
    if (!childMap) return childMap.error();
    auto props = zap::ZapWriter::create(*m_mos, kTypeProps);
    if (!props) return props.error();
    auto obj = m_mos->createObject(kTypeDslDir, kMetaBlock, kTypeDslDir, kDirRecordSize);
    if (!obj) return obj.error();
    DirRecord r;
    r.creationTime = now();
    r.parent = parent;
    r.childMap = *childMap;
    r.props = *props;
    r.flags = kDirFlagUsedBreakdown;
    if (auto w = putDir(*obj, r); !w) return w.error();
    if (parent) {
        auto p = dir(parent);
        if (!p) return p.error();
        if (auto w = zap::ZapWriter(*m_mos, p->childMap).setUint64(name, *obj); !w) return w.error();
    }
    return *obj;
}

Result<uint64_t> WritablePool::newDataset(uint64_t dirObj, uint64_t originSnap, uint64_t creationTxg) {
    auto snapMap = zap::ZapWriter::create(*m_mos, kTypeSnapMap, kSnapMapNorm);
    if (!snapMap) return snapMap.error();
    auto obj = m_mos->createObject(kTypeDslDataset, kMetaBlock, kTypeDslDataset, kDatasetRecordSize);
    if (!obj) return obj.error();
    DatasetRecord h;
    h.directory = dirObj;
    h.snapMap = *snapMap;
    h.creationTime = now();
    h.creationTxg = creationTxg;
    h.fsid = randomGuid() & ((uint64_t(1) << 56) - 1);
    h.guid = randomGuid();
    h.flags = kDsFlagUniqueAccurate;
    auto d = dir(dirObj);
    if (!d) return d.error();
    if (originSnap) {
        auto o = ds(originSnap);
        if (!o) return o.error();
        h.prevSnap = originSnap;
        h.prevSnapTxg = o->creationTxg;
        h.referenced = o->referenced;
        h.compressed = o->compressed;
        h.uncompressed = o->uncompressed;
        h.rootBp = o->rootBp;
        h.flags |= o->flags & (kDsFlagInconsistent | kDsFlagCaseInsensitive);
        o->children += 1;
        if (!o->nextClones) {
            auto nc = zap::ZapWriter::create(*m_mos, kTypeNextClones);
            if (!nc) return nc.error();
            o->nextClones = *nc;
        }
        if (auto r = putDs(originSnap, *o); !r) return r.error();
        if (auto r = addHexKey(o->nextClones, *obj); !r) return r.error();
        d->origin = originSnap;
        // The origin's directory gets the clones entry (version >= 26).
        auto od = dir(o->directory);
        if (!od) return od.error();
        if (!od->clones) {
            auto c = zap::ZapWriter::create(*m_mos, kTypeDirClones);
            if (!c) return c.error();
            od->clones = *c;
            if (auto r = putDir(o->directory, *od); !r) return r.error();
        }
        if (auto r = addHexKey(od->clones, *obj); !r) return r.error();
        // Re-read: the origin directory may be the same object as dirObj's parent chain.
        auto d2 = dir(dirObj);
        if (!d2) return d2.error();
        d2->origin = originSnap;
        d = d2;
    }
    Result<uint64_t> dl = uint64_t(0);
    if (originSnap) {
        // S19 §5.3: an empty entry for every key of the origin head's deadlist below O.creation.
        auto o = ds(originSnap);
        if (!o) return o.error();
        auto od = dir(o->directory);
        if (!od) return od.error();
        auto oh = ds(od->headDataset);
        if (!oh) return oh.error();
        dl = Deadlist(*m_mos, oh->deadlist, &m_empty).cloneUpTo(o->creationTxg);
    } else {
        dl = newDeadlist(false);
    }
    if (!dl) return dl.error();
    h.deadlist = *dl;
    if (auto r = putDs(*obj, h); !r) return r.error();
    // S18 §6.8: a clone gets its origin's per-dataset feature entries.
    if (originSnap && originSnap != m_originSnap)
        if (auto r = copyDatasetFeatures(originSnap, *obj); !r) return r.error();
    d->headDataset = *obj;
    if (auto r = putDir(dirObj, *d); !r) return r.error();
    return *obj;
}

NvList WritablePool::buildPoolConfig() const {
    // An imported pool keeps every key of its MOS configuration (per-vdev
    // ZAPs, hostid, comment, ...); the keys below are replaced.
    NvList c = m_config;
    c.addUint64("version", kVersion);
    c.addString("name", m_name);
    c.addUint64("state", m_state);
    c.addUint64("txg", m_openTxg);
    c.addUint64("pool_guid", m_guid);
    if (!c.has("errata")) c.addUint64("errata", 0);
    c.addString("hostname", m_hostname);
    uint64_t children = 0;
    if (const auto* ch = m_vdevTree.getNvListArray("children")) children = ch->size();
    c.addUint64("vdev_children", children);
    c.addNvList("vdev_tree", m_vdevTree);
    // S03 5.3 / 10.1 obligation 3: the MOS-flagged features with refcount > 0.
    NvList ffr;
    for (const auto& [guid, st] : m_features) {
        const auto* info = codec::featureByGuid(guid);
        if (st.refcount > 0 && info && (info->flags & codec::kFeatureMos)) ffr.addBoolean(guid);
    }
    c.addNvList("features_for_read", ffr);
    return c;
}

Result<void> WritablePool::writeConfigObject() {
    // Top-level vdevs carry their metaslab arrays (S05 §6.2).
    if (const auto* ch = m_vdevTree.getNvListArray("children")) {
        std::vector<NvList> kids = *ch;
        for (size_t i = 0; i < kids.size(); ++i) {
            kids[i].addUint64("metaslab_array", m_space->metaslabArray(static_cast<uint32_t>(i)));
            kids[i].addUint64("metaslab_shift", m_space->metaslabShift(static_cast<uint32_t>(i)));
        }
        m_vdevTree.addNvListArray("children", std::move(kids));
    }
    m_config = buildPoolConfig();
    auto packed = codec::nvPack(m_config, codec::NvEncoding::Xdr);
    if (!packed) return packed.error();
    std::vector<uint8_t> data(*packed);
    data.resize((data.size() + kConfigBlock - 1) / kConfigBlock * kConfigBlock, 0);
    // Shrink first so stale blocks past the new end are freed.
    if (auto info = m_mos->info(m_configObj); info && info->logicalSize() > data.size()) {
        if (auto r = m_mos->freeRange(m_configObj, data.size(), info->logicalSize() - data.size()); !r) return r.error();
    }
    if (auto r = m_mos->write(m_configObj, 0, data); !r) return r.error();
    std::vector<uint8_t> bonus(8);
    codec::store64(bonus.data(), packed->size(), m_mos->order());
    return m_mos->setBonus(m_configObj, bonus);
}

Result<std::unique_ptr<WritablePool>> WritablePool::create(const CreateOptions& o) {
    if (o.name.empty() || !std::isalpha(static_cast<unsigned char>(o.name[0])) || !validComponent(o.name) ||
        o.name == "mirror" || o.name == "raidz" || o.name == "spare" || o.name == "log")
        return makeError(UZFS_EINVAL, "invalid pool name '" + o.name + "'");
    if (o.tops.empty()) return makeError(UZFS_EINVAL, "no devices given");

    std::unique_ptr<WritablePool> p(new WritablePool());
    p->m_name = o.name;
    p->m_hostname = o.hostname.empty() ? thisHost() : o.hostname;
    auto tree = pool::buildNewTree(o.tops, o.ashift, o.force);
    if (!tree) return tree.error();
    p->m_ownRoot = std::move(tree->root);
    p->m_root = p->m_ownRoot.get();
    p->m_vdevTree = std::move(tree->vdevTree);
    p->m_guid = p->m_vdevTree.getUint64("guid").value_or(0);
    p->m_source = std::make_unique<VdevDvaSource>(*p->m_root);
    p->m_blocks = std::make_unique<dmu::BlockReader>(*p->m_source);
    p->m_blocks->enableCache(p->m_guid, p->m_name);   // the ARC (cache/arc.h)
    auto space = space::SpaceManager::forNewPool(*p->m_root);
    if (!space) return space.error();
    p->m_space = std::move(*space);
    p->m_writer = std::make_unique<write::BlockWriter>(*p->m_root, *p->m_space);
    p->m_writer->setCache(p->m_blocks->cache());
    p->m_openTxg = pool::kFirstTxg;
    p->m_newPool = true;

    // Labels of devices being added: txg 0, create_txg 4 (S16 §5.1).
    if (auto r = pool::writeLabels(*p->m_root, p->buildPoolConfig(), 0); !r) return r.error();

    auto mos = write::WritableObjectSet::create(dmu::kObjsetTypeMeta, *p->m_blocks);
    if (!mos) return mos.error();
    p->m_mos = std::move(*mos);
    applyPolicy(*p->m_mos, false);
    write::ObjectWriter& m = *p->m_mos;

    // 1. Object directory.
    if (auto r = m.createObjectAt(kObjectDirectory, kTypeObjectDirectory, kMetaBlock, 0, 0); !r) return r.error();
    if (auto r = zap::ZapWriter::createAt(m, kObjectDirectory, kTypeObjectDirectory); !r) return r.error();
    zap::ZapWriter od(m, kObjectDirectory);

    // 2. Root directory.
    auto root = p->newDirectory(0, "");
    if (!root) return root.error();
    p->m_rootDir = *root;
    if (auto r = od.setUint64("root_dataset", *root); !r) return r.error();
    // 3. $MOS.
    auto mosDir = p->newDirectory(*root, "$MOS");
    if (!mosDir) return mosDir.error();
    p->m_mosDir = *mosDir;
    // 4. $FREE and free_bpobj.
    auto freeDir = p->newDirectory(*root, "$FREE");
    if (!freeDir) return freeDir.error();
    p->m_freeDir = *freeDir;
    auto freeBp = p->newBpobj(131072, false);
    if (!freeBp) return freeBp.error();
    if (auto r = od.setUint64("free_bpobj", *freeBp); !r) return r.error();
    p->m_freeBpobj = *freeBp;
    // 5. $ORIGIN, its head D0 and the snapshot S0.
    auto originDir = p->newDirectory(*root, "$ORIGIN");
    if (!originDir) return originDir.error();
    p->m_originDir = *originDir;
    auto d0 = p->newDataset(*originDir, 0, 1);
    if (!d0) return d0.error();
    auto d0r = p->ds(*d0);
    if (!d0r) return d0r.error();
    auto s0 = m.createObject(kTypeDslDataset, kMetaBlock, kTypeDslDataset, kDatasetRecordSize);
    if (!s0) return s0.error();
    {
        DatasetRecord s;
        s.directory = *originDir;
        s.nextSnap = *d0;
        s.children = 1;
        s.creationTime = now();
        s.creationTxg = 1;
        s.deadlist = d0r->deadlist;
        s.flags = d0r->flags;
        s.fsid = randomGuid() & ((uint64_t(1) << 56) - 1);
        s.guid = randomGuid();
        if (auto r = p->putDs(*s0, s); !r) return r.error();
    }
    p->m_originSnap = *s0;
    {
        auto dl = p->newDeadlist(true);
        if (!dl) return dl.error();
        auto h = p->ds(*d0);
        if (!h) return h.error();
        h->deadlist = *dl;
        h->prevSnap = *s0;
        h->prevSnapTxg = 1;
        h->unique = 0;
        if (auto r = p->putDs(*d0, *h); !r) return r.error();
        if (auto r = zap::ZapWriter(m, h->snapMap).setUint64("$ORIGIN", *s0); !r) return r.error();
    }
    // 6. Feature objects (S03 §4): no features enabled.
    for (const char* entry : {"features_for_read", "features_for_write", "feature_descriptions"}) {
        auto z = zap::ZapWriter::create(m, kTypeFeatureZap);
        if (!z) return z.error();
        if (auto r = od.setUint64(entry, *z); !r) return r.error();
    }
    // 7. The root dataset, a clone of $ORIGIN@$ORIGIN.
    auto rds = p->newDataset(*root, *s0, 1);
    if (!rds) return rds.error();
    // 8. Its object set: a filesystem with the contents of S33 §5.2.  The
    //    pool has no features yet, so space accounting only (S37 §5.1).
    auto ros = write::WritableObjectSet::create(dmu::kObjsetTypeZfs, *p->m_blocks);
    if (!ros) return ros.error();
    applyPolicy(**ros, false);
    {
        write::WritableObjectSet::AccountingMode am;
        am.space = true;
        (*ros)->setAccounting(am);
        (*ros)->setRootFlags(0x1);
        zpl::MkfsOptions mo;
        mo.txg = pool::kFirstTxg;
        mo.now = {int64_t(std::time(nullptr)), 0};
        if (auto r = zpl::mkfs(**ros, mo); !r) return r.error();
    }
    auto rootEntry = std::make_unique<Dataset>();
    rootEntry->name = p->m_name;
    rootEntry->dirObj = *root;
    rootEntry->dsObj = *rds;
    rootEntry->objsetType = dmu::kObjsetTypeZfs;
    rootEntry->os = std::move(*ros);
    p->installKillHandler(*rootEntry);
    p->m_datasets[p->m_name] = std::move(rootEntry);

    // Outside the DSL: config, creation_version, deflate, sync_bplist.
    auto cfg = m.createObject(kTypePackedNvlist, kConfigBlock, kTypePackedNvlistSize, 8);
    if (!cfg) return cfg.error();
    p->m_configObj = *cfg;
    if (auto r = od.setUint64("config", *cfg); !r) return r.error();
    if (auto r = od.setUint64("creation_version", kVersion); !r) return r.error();
    if (auto r = od.setUint64("deflate", 1); !r) return r.error();
    auto syncBp = p->newBpobj(16384, true);
    if (!syncBp) return syncBp.error();
    if (auto r = od.setUint64("sync_bplist", *syncBp); !r) return r.error();
    p->m_syncBplist = *syncBp;
    // The history object and its creation record (S18 §6.5, S08 §3.6).
    if (auto r = p->logInternalLocked("create", creationHistoryText()); !r) return r.error();

    p->m_configDirty = true;
    p->m_adminDirty = true;
    if (auto r = p->syncLocked(); !r) return r.error();
    p->startBackgroundWork(false);
    return p;
}

// ---------------------------------------------------------------------------
// Read-write import

Result<std::unique_ptr<WritablePool>> WritablePool::open(const pool::PoolCandidate& candidate) {
    pool::OpenOptions oo;
    oo.readOnly = false;
    auto reader = pool::PoolReader::open(candidate, oo);
    if (!reader) return reader.error();
    std::unique_ptr<WritablePool> p(new WritablePool());
    p->m_reader = std::move(*reader);
    p->m_root = &p->m_reader->root();
    p->m_name = p->m_reader->name();
    p->m_guid = p->m_reader->guid();
    p->m_hostname = thisHost();
    p->m_blocks = std::make_unique<dmu::BlockReader>(*p->m_reader);
    p->m_blocks->enableCache(p->m_guid, p->m_name);   // the ARC (cache/arc.h)
    const auto& ub = p->m_reader->uberblock();
    if (ub.version != kVersion) return makeError(UZFS_ENOTSUP, "read-write import needs a pool at version 5000");
    auto mos = write::WritableObjectSet::open(ub.rootBp, *p->m_blocks);
    if (!mos) return mos.error();
    p->m_mos = std::move(*mos);
    applyPolicy(*p->m_mos, false);

    auto cfgObj = p->zapLookup(kObjectDirectory, "config");
    if (!cfgObj) return makeError(UZFS_ECORRUPT, "object directory has no config entry");
    p->m_configObj = *cfgObj;
    auto bonus = p->m_mos->bonus(*cfgObj);
    if (!bonus || bonus->size() < 8) return makeError(UZFS_ECORRUPT, "config object has no size");
    uint64_t packed = load64(bonus->data(), p->m_mos->order());
    std::vector<uint8_t> bytes(packed);
    if (auto r = p->m_mos->read(*cfgObj, 0, bytes); !r) return r.error();
    auto cfg = codec::nvUnpack(bytes);
    if (!cfg) return cfg.error();
    p->m_config = std::move(*cfg);
    if (auto n = p->m_config.getString("name")) p->m_name = *n;
    if (p->m_config.getUint64("version").value_or(0) != kVersion)
        return makeError(UZFS_ENOTSUP, "read-write import needs a pool at version 5000");
    const NvList* vt = p->m_config.getNvList("vdev_tree");
    if (!vt) return makeError(UZFS_ECORRUPT, "config has no vdev_tree");
    p->m_vdevTree = *vt;

    // S03 10.1: every active feature must be one this writer supports.
    std::string unsupported;
    for (const char* entry : {"features_for_read", "features_for_write"}) {
        auto obj = p->zapLookup(kObjectDirectory, entry);
        if (!obj) return makeError(UZFS_ECORRUPT, std::string("object directory has no ") + entry);
        const bool forRead = std::string(entry) == "features_for_read";
        (forRead ? p->m_featuresForRead : p->m_featuresForWrite) = *obj;
        if (auto r = p->zapForEach(*obj, [&](const std::string& guid, uint64_t ref) {
                p->m_features[guid] = FeatureState{ref, forRead};
                if (ref == 0) return;
                const auto* info = codec::featureByGuid(guid);
                if (!info || !writerFeatures().count(std::string(info->name)))
                    unsupported += (unsupported.empty() ? "" : ", ") + (info ? std::string(info->name) : guid);
            });
            !r)
            return r.error();
    }
    if (!unsupported.empty())
        return makeError(UZFS_EFEATURE, "read-write import needs writer support for active features: " + unsupported);
    if (auto eb = p->zapLookup(kObjectDirectory, "empty_bpobj"); eb) p->m_empty.object = *eb;
    applyPolicy(*p->m_mos, p->featureActive("hole_birth"));
    // Frees left in sync_bplist are processed by the first txg (S16 §5.5.3).
    if (auto sb = p->zapLookup(kObjectDirectory, "sync_bplist"); sb) p->m_syncBplist = *sb;
    if (auto fb = p->zapLookup(kObjectDirectory, "free_bpobj"); fb) p->m_freeBpobj = *fb;

    std::vector<uint64_t> arrays, shifts;
    if (const auto* ch = p->m_vdevTree.getNvListArray("children"))
        for (const auto& c : *ch) {
            arrays.push_back(c.getUint64("metaslab_array").value_or(0));
            shifts.push_back(c.getUint64("metaslab_shift").value_or(0));
        }
    // Log space maps (S15) are replayed by the load; the per-vdev ZAPs name
    // the unflushed txgs.
    space::LogSpacemapSource logs;
    const bool perVdevZaps = p->m_config.has("com.delphix:has_per_vdev_zaps");
    if (const auto* ch = p->m_vdevTree.getNvListArray("children"))
        for (const auto& c : *ch) logs.vdevZapTop.push_back(perVdevZaps ? c.getUint64("com.delphix:vdev_zap_top").value_or(0) : 0);
    auto space = space::SpaceManager::load(*p->m_root, *p->m_mos, arrays, shifts, ub.txg, logs);
    if (!space) return space.error();
    p->m_space = std::move(*space);
    p->m_writer = std::make_unique<write::BlockWriter>(*p->m_root, *p->m_space);
    p->m_writer->setCache(p->m_blocks->cache());
    p->m_lastTxg = ub.txg;
    p->m_openTxg = p->m_reader->nextTxg();

    if (auto r = p->loadCatalog(); !r) return r.error();
    // Intent logs of every head are claimed in the first txg, before
    // anything is allocated (S17 §5.4); intent_log.cpp.
    auto maxClaimed = p->claimIntentLogsLocked();
    if (!maxClaimed) return maxClaimed.error();
    p->m_searchedDevices = candidate.searched;
    p->loadCacheDevices();   // the MOS l2cache list (S27 §5.3)
    // The first txg rewrites the labels (state active, this host).
    p->m_configDirty = true;
    if (*maxClaimed) {
        // The claims are committed in the first txg, then empty txgs follow
        // until no claimed block is born in the pool's future (S17 §5.4).
        if (auto r = p->syncLocked(); !r) return r.error();
        while (p->m_lastTxg < *maxClaimed) {
            p->m_adminDirty = true;
            if (auto r = p->syncLocked(); !r) return r.error();
        }
    }
    p->startBackgroundWork(true);   // resumes a recorded scrub or trim (S22 §5.8, S23 §5.2)
    return p;
}

Result<void> WritablePool::loadCatalog() {
    auto root = zapLookup(kObjectDirectory, "root_dataset");
    if (!root) return makeError(UZFS_ECORRUPT, "object directory has no root_dataset");
    m_rootDir = *root;
    auto rd = dir(m_rootDir);
    if (!rd) return rd.error();
    if (auto v = zapLookup(rd->childMap, "$MOS")) m_mosDir = *v;
    if (auto v = zapLookup(rd->childMap, "$FREE")) m_freeDir = *v;
    if (auto v = zapLookup(rd->childMap, "$ORIGIN")) {
        m_originDir = *v;
        if (auto od = dir(m_originDir); od && od->headDataset)
            if (auto h = ds(od->headDataset)) m_originSnap = h->prevSnap;
    }
    std::function<Result<void>(uint64_t, const std::string&)> walk = [&](uint64_t dirObj, const std::string& name) -> Result<void> {
        auto d = dir(dirObj);
        if (!d) return d.error();
        if (d->headDataset) {
            auto h = ds(d->headDataset);
            if (!h) return h.error();
            uint64_t type = 0;
            if (!h->rootBp.isHole()) {
                auto os = dmu::ObjectSet::open(*m_blocks, h->rootBp);
                if (!os) return os.error();
                type = (*os)->type();
            }
            auto e = std::make_unique<Dataset>();
            e->name = name;
            e->dirObj = dirObj;
            e->dsObj = d->headDataset;
            e->objsetType = type;
            std::vector<std::pair<std::string, uint64_t>> snaps;
            if (h->snapMap)
                if (auto r = zapForEach(h->snapMap, [&](const std::string& n, uint64_t v) { snaps.emplace_back(n, v); }); !r)
                    return r.error();
            m_datasets[name] = std::move(e);
            for (auto& [sn, so] : snaps) {
                auto s = std::make_unique<Dataset>();
                s->name = name + "@" + sn;
                s->dirObj = dirObj;
                s->dsObj = so;
                s->snapshot = true;
                s->objsetType = type;
                m_datasets[s->name] = std::move(s);
            }
        }
        std::vector<std::pair<std::string, uint64_t>> kids;
        if (auto r = zapForEach(d->childMap, [&](const std::string& n, uint64_t v) { kids.emplace_back(n, v); }); !r)
            return r.error();
        for (auto& [kn, ko] : kids) {
            if (!kn.empty() && (kn[0] == '$' || kn[0] == '%')) continue;
            if (auto r = walk(ko, name + "/" + kn); !r) return r;
        }
        return {};
    };
    return walk(m_rootDir, m_name);
}

// ---------------------------------------------------------------------------
// Accounting (S16 §5.9.2, §5.9.5, §5.9.6)

Result<void> WritablePool::chargeDirectory(uint64_t dirObj, int64_t used, int64_t comp, int64_t uncomp, bool headBorn,
                                           uint64_t refresv, uint64_t u0) {
    auto d = dir(dirObj);
    if (!d) return d.error();
    uint64_t e0 = d->used;
    // S16 §5.9.2: with a refreservation R the directory changes by
    // Δ = max(u0 + U, R) − max(u0, R); breakdown[4] absorbs U − Δ.
    const int64_t own = refresv ? maxDelta(u0, used, refresv) : used;
    d->used += static_cast<uint64_t>(own);
    d->compressed += static_cast<uint64_t>(comp);
    d->uncompressed += static_cast<uint64_t>(uncomp);
    if ((d->flags & kDirFlagUsedBreakdown) && headBorn) d->breakdown[kUsedByDataset] += static_cast<uint64_t>(used);
    if ((d->flags & kDirFlagUsedBreakdown) && own != used) d->breakdown[kUsedByRefreserv] -= static_cast<uint64_t>(used - own);
    if (auto r = putDir(dirObj, *d); !r) return r;
    int64_t delta = own;
    uint64_t parent = d->parent;
    uint64_t reservation = d->reservation;
    while (parent) {
        int64_t d2 = maxDelta(e0, delta, reservation);
        auto f = dir(parent);
        if (!f) return f.error();
        uint64_t f0 = f->used;
        f->used += static_cast<uint64_t>(d2);
        f->compressed += static_cast<uint64_t>(comp);
        f->uncompressed += static_cast<uint64_t>(uncomp);
        if (f->flags & kDirFlagUsedBreakdown) {
            f->breakdown[kUsedByChildren] += static_cast<uint64_t>(delta);
            f->breakdown[kUsedByChildReserv] -= static_cast<uint64_t>(delta - d2);
        }
        if (auto r = putDir(parent, *f); !r) return r;
        e0 = f0;
        delta = d2;
        reservation = f->reservation;
        parent = f->parent;
    }
    return {};
}

// ---------------------------------------------------------------------------
// Sync and commit (S16 §5.6, §5.7)

Result<void> WritablePool::sync() {
    std::lock_guard<std::mutex> lock(m_mutex);
    return syncLocked();
}

Result<void> WritablePool::syncLocked() {
    if (m_exported) return makeError(UZFS_ESTATE, "pool was exported");
    if (m_scan) (void)m_scan->flushReadErrorsLocked();   // errors of ordinary reads (S22 §3.8)
    bool dsDirty = false;
    for (auto& [n, d] : m_datasets)
        if (d->os && d->os->dirty()) dsDirty = true;
    if (!dsDirty && !m_adminDirty && !m_configDirty && !m_mos->dirty()) return {};

    const uint64_t t = m_openTxg;
    bool configChanged = false;
    format::BlockPointer rootBp;
    bool synced = false;
    for (int pass = 1;; ++pass) {
        if (pass > kMaxPasses) return makeError(UZFS_EIO, "txg " + std::to_string(t) + " did not converge");
        if (pass == 1) {
            // Dataset object sets (S16 §5.6 rule 7), then their records.
            for (auto& [n, d] : m_datasets) {
                if (!d->os || !d->os->dirty()) continue;
                if (auto r = syncDataset(*d, t); !r) return r;
            }
            if (auto r = processFreeBpobj(t); !r) return r;
            if (auto r = applyFeatureChanges(); !r) return r;
        }
        if (pass == 1)
            if (auto r = processSyncBplist(t); !r) return r;
        // $MOS charges of the previous pass (§5.6 rule 6).
        if ((m_mosUsed || m_mosComp) && m_mosDir) {
            if (auto r = chargeDirectory(m_mosDir, m_mosUsed, m_mosComp, m_mosComp, true); !r) return r;
            m_mosUsed = m_mosComp = 0;
        }
        if (pass == 1 && m_space->logSchemePending()) {
            // S15 §4.6 / S03 10.4.5: leave the log scheme in the first txg;
            // the feature stays active with an empty index.
            space::LogSchemeChanges changes;
            if (auto r = m_space->leaveLogScheme(t, *m_mos, changes); !r) return r;
        }
        auto spaceDirty = m_space->syncTxg(t, *m_mos);
        if (!spaceDirty) return spaceDirty.error();
        if (int64_t d = m_space->takeHistogramRefcountDelta(); d != 0)
            if (auto r = featureAdd("spacemap_histogram", d); !r) return r;
        if (m_configDirty) {
            if (auto r = writeConfigObject(); !r) return r;
            m_configDirty = false;
            configChanged = true;
        }
        if (!m_mos->dirty()) break;
        auto nr = m_mos->sync(t, *m_writer);
        if (!nr) return nr.error();
        rootBp = *nr;
        synced = true;
        auto acc = m_mos->takeAccounting();
        m_mosUsed += acc.used;
        m_mosComp += acc.compressed;
    }
    if (!synced) rootBp = m_mos->rootBp();
    if (auto r = commit(t, rootBp, configChanged); !r) return r;
    m_space->txgDone(t);
    m_lastTxg = t;
    m_openTxg = t + 1;
    m_adminDirty = false;
    m_newPool = false;
    return {};
}

void WritablePool::installKillHandler(Dataset& d) {
    // S16 §5.9.3: a block born after the previous snapshot is freed (case
    // A); one born at or before it is still in the snapshot (case B) and is
    // kept for the deadlist.
    Dataset* dp = &d;
    d.os->setKillHandler([this, dp](const format::BlockPointer& bp, uint64_t txg) {
        if (allocBirth(bp) <= dp->prevSnapTxg) dp->killedHeld.push_back(bp);
        else m_writer->free(bp, txg);
    });
}

Result<void> WritablePool::syncDataset(Dataset& d, uint64_t t) {
    auto rec = ds(d.dsObj);
    if (!rec) return rec.error();
    d.prevSnapTxg = rec->prevSnapTxg;
    d.killedHeld.clear();
    (void)m_writer->takeBorn();   // per-dataset feature triggers of this sync only
    auto nr = d.os->sync(t, *m_writer);
    if (!nr) return nr.error();
    auto acc = d.os->takeAccounting();   // born minus every killed block
    rec = ds(d.dsObj);
    if (!rec) return rec.error();
    // Case B blocks: into the deadlist; the snapshot keeps their space.
    SpaceTotals held, toSnapshots;
    uint64_t prevUnique = 0;
    DatasetRecord prev;
    bool prevSameDir = false;
    if (rec->prevSnap) {
        auto pr = ds(rec->prevSnap);
        if (!pr) return pr.error();
        prev = *pr;
        prevSameDir = prev.nextSnap == d.dsObj;
    }
    auto dirRec = dir(d.dirObj);
    if (!dirRec) return dirRec.error();
    uint64_t originTxg = 0;   // o of S16 §5.9.3: the origin's creation txg for clones
    if (dirRec->origin && dirRec->origin != m_originSnap) {
        auto o = ds(dirRec->origin);
        if (!o) return o.error();
        originTxg = o->creationTxg;
    }
    Deadlist dl(*m_mos, rec->deadlist, &m_empty);
    for (const auto& bp : d.killedHeld) {
        SpaceTotals sz = blockSpace(bp, *m_writer);
        if (auto r = dl.insert(bp, sz); !r) return r;
        held += sz;
        const uint64_t a = allocBirth(bp);
        if (prevSameDir && a > prev.prevSnapTxg) prevUnique += uint64_t(sz.used);
        if (a > originTxg) toSnapshots.used += sz.used;
    }
    d.killedHeld.clear();
    rec->rootBp = *nr;
    rec->referenced += static_cast<uint64_t>(acc.used);
    rec->compressed += static_cast<uint64_t>(acc.compressed);
    rec->uncompressed += static_cast<uint64_t>(acc.uncompressed);
    const uint64_t u0 = rec->unique;
    rec->unique += static_cast<uint64_t>(acc.used + held.used);
    if (auto r = putDs(d.dsObj, *rec); !r) return r;
    if (prevUnique) {
        prev.unique += prevUnique;
        if (auto r = putDs(rec->prevSnap, prev); !r) return r;
    }
    if (auto r = activateBornFeatures(d); !r) return r;
    if (d.os->takeLargeDnodeWritten() && !d.snapshot && featureEnabled("large_dnode"))   // S18 §6.8
        if (auto r = activateDatasetFeature(d.dsObj, "large_dnode"); !r) return r;
    if (auto r = chargeDirectory(d.dirObj, acc.used + held.used, acc.compressed + held.comp, acc.uncompressed + held.uncomp, true,
                                 refreservationOf(d.dirObj), u0); !r)
        return r;
    if (toSnapshots.used) {
        auto dr = dir(d.dirObj);
        if (!dr) return dr.error();
        if (dr->flags & kDirFlagUsedBreakdown) {
            dr->breakdown[kUsedByDataset] -= uint64_t(toSnapshots.used);
            dr->breakdown[kUsedBySnapshots] += uint64_t(toSnapshots.used);
            if (auto r = putDir(d.dirObj, *dr); !r) return r;
        }
    }
    d.pendingBytes = 0;
    return {};
}

Result<void> WritablePool::processFreeBpobj(uint64_t txg) {
    // S16 §5.5.4: blocks queued by destroys are freed; $FREE gives back
    // their charge.  Version 1 processes the whole list in one txg.
    if (!m_freeBpobj) return {};
    Bpobj fb(*m_mos, m_freeBpobj);
    auto h = fb.header();
    if (!h) return h.error();
    if (h->entries == 0 && h->subCount == 0) return {};
    auto removed = fb.processAll([&](const format::BlockPointer& bp) -> Result<void> {
        if (bp.isGang()) return makeError(UZFS_ENOTSUP, "free_bpobj lists a gang block; freeing it is not supported yet");
        if (!bp.embedded) m_writer->free(bp, txg);
        return {};
    });
    if (!removed) return removed.error();
    if (m_freeDir)
        if (auto r = chargeDirectory(m_freeDir, -removed->used, -removed->comp, -removed->uncomp, true); !r) return r;
    return {};
}

bool WritablePool::featureActive(const std::string& name) const {
    const auto* info = codec::featureByName(name);
    if (!info) return false;
    auto it = m_features.find(std::string(info->guid));
    return it != m_features.end() && it->second.refcount > 0;
}

Result<void> WritablePool::featureAdd(const std::string& name, int64_t delta) {
    if (delta == 0) return {};
    const auto* info = codec::featureByName(name);
    if (!info) return makeError(UZFS_EINVAL, "unknown feature " + name);
    auto it = m_features.find(std::string(info->guid));
    if (it == m_features.end()) return makeError(UZFS_EFEATURE, "feature " + name + " is not enabled");
    const uint64_t before = it->second.refcount;
    if (delta < 0 && uint64_t(-delta) > before) return makeError(UZFS_ECORRUPT, "refcount of " + name + " would go below zero");
    it->second.refcount = before + uint64_t(delta);
    const uint64_t zapObj = it->second.forRead ? m_featuresForRead : m_featuresForWrite;
    if (auto r = zap::ZapWriter(*m_mos, zapObj).setUint64(it->first, it->second.refcount); !r) return r;
    // A MOS feature crossing zero changes the label list (S03 5.3).
    if ((info->flags & codec::kFeatureMos) && ((before == 0) != (it->second.refcount == 0))) m_configDirty = true;
    return {};
}

Result<void> WritablePool::applyFeatureChanges() {
    // empty_bpobj: references dropped by deadlist operations (S16 3.5).
    if (m_empty.delta) {
        const int64_t d = m_empty.delta;
        m_empty.delta = 0;
        if (auto r = featureAdd("empty_bpobj", d); !r) return r;
        if (featureActive("empty_bpobj") == false && m_empty.object) {
            if (auto r = m_mos->destroyObject(m_empty.object); !r) return r;
            if (auto r = zap::ZapWriter(*m_mos, kObjectDirectory).remove("empty_bpobj"); !r) return r;
            m_empty.object = 0;
        }
    }
    return {};
}

Result<void> WritablePool::requireDatasetOpsSupported(const std::string& what, const std::vector<uint64_t>& objects) {
    // Features whose structures snapshot and destroy operations would have
    // to maintain and this writer does not maintain yet (S03 10.5.2, 10.5.3).
    for (const char* f : {"bookmarks", "bookmark_v2", "bookmark_written", "redaction_bookmarks", "livelist",
                          "filesystem_limits", "encryption", "block_cloning", "redacted_datasets"})
        if (featureActive(f)) return makeError(UZFS_ENOTSUP, what + " on pools with feature " + f + " active is not supported yet");
    for (uint64_t obj : objects) {
        if (!obj) continue;
        auto info = m_mos->info(obj);
        if (!info) return info.error();
        if (info->type == 196 && !extendedObjectHandled(obj))
            return makeError(UZFS_ENOTSUP, what + ": extended DSL objects (per-dataset features) are not supported yet");
    }
    return {};
}

Result<void> WritablePool::processSyncBplist(uint64_t txg) {
    // S16 §5.5.3: in the first non-empty txg every listed block is freed and
    // the list emptied.  The DSL was charged when the blocks were killed.
    if (!m_syncBplist) return {};
    auto b = m_mos->bonus(m_syncBplist);
    if (!b) return b.error();
    if (b->size() < 16) return makeError(UZFS_ECORRUPT, "sync_bplist header too short");
    const ByteOrder order = m_mos->order();
    uint64_t n = load64(b->data(), order);
    if (n == 0) return {};
    std::vector<uint8_t> entries(n * format::kBlockPointerSize);
    if (auto r = m_mos->read(m_syncBplist, 0, entries); !r) return r;
    std::vector<format::BlockPointer> bps;
    for (uint64_t i = 0; i < n; ++i) {
        auto bp = format::decodeBlockPointer(
            std::span<const uint8_t, format::kBlockPointerSize>(entries.data() + i * format::kBlockPointerSize, format::kBlockPointerSize),
            order);
        if (!bp) return bp.error();
        if (bp->embedded || bp->isHole()) continue;
        if (bp->isGang()) return makeError(UZFS_ENOTSUP, "sync_bplist lists a gang block; freeing it is not supported yet");
        bps.push_back(*bp);
    }
    for (const auto& bp : bps)
        for (const auto& d : bp.dva)
            if (!d.empty()) m_space->free(d, txg, false);
    std::vector<uint8_t> header(*b);
    std::fill(header.begin(), header.begin() + std::min<size_t>(header.size(), 32), 0);   // entries, bytes, comp, uncomp
    if (auto r = m_mos->setBonus(m_syncBplist, header); !r) return r;
    if (auto info = m_mos->info(m_syncBplist); info && info->logicalSize())
        if (auto r = m_mos->freeRange(m_syncBplist, 0, info->logicalSize()); !r) return r;
    return {};
}

Result<void> WritablePool::commit(uint64_t txg, const format::BlockPointer& rootBp, bool configChanged) {
    pool::Uberblock ub;
    ub.magic = kUberblockMagic;
    ub.version = kVersion;
    ub.txg = txg;
    ub.guidSum = pool::guidSumOf(m_vdevTree);
    ub.timestamp = now();
    ub.rootBp = rootBp;
    ub.softwareVersion = kVersion;
    ub.order = m_mos->order();
    return pool::commitTxg(*m_root, ub, configChanged ? &m_config : nullptr);
}

Result<void> WritablePool::exportPool() {
    stopBackgroundWork();   // scrub and trim record their resume points
    std::lock_guard<std::mutex> lock(m_mutex);
    if (auto r = syncLocked(); !r) return r;
    m_state = 1;   // exported (S05 §7.1)
    m_configDirty = true;
    if (auto r = syncLocked(); !r) return r;
    m_exported = true;
    return {};
}

Result<void> WritablePool::destroyPool() {
    stopBackgroundWork();
    std::lock_guard<std::mutex> lock(m_mutex);
    if (auto r = syncLocked(); !r) return r;
    m_state = 2;   // destroyed (S05 §7.1)
    m_configDirty = true;
    if (auto r = syncLocked(); !r) return r;
    m_exported = true;
    return {};
}

Result<void> WritablePool::collectTree(const format::BlockPointer& bp, std::vector<format::BlockPointer>& out, uint64_t minBirth) {
    if (bp.isHole() || bp.embedded) return {};
    // A subtree is never younger than its parent (S07 §5): skip older ones.
    if (bp.logicalBirth <= minBirth) return {};
    if (bp.isGang()) return makeError(UZFS_ENOTSUP, "freeing gang blocks is not supported yet");
    if (allocBirth(bp) > minBirth) out.push_back(bp);
    const bool walkData = bp.level > 0 || bp.type == format::objtype::kDnode || bp.type == format::objtype::kObjset;
    if (!walkData) return {};
    auto data = m_blocks->read(bp);
    if (!data) return data.error();
    std::span<const uint8_t> b(data->data(), data->size());
    auto childBps = [&](const dmu::DnodeInfo& d) -> Result<void> {
        if (!d.allocated()) return {};
        for (const auto& c : d.blkptr)
            if (auto r = collectTree(c, out, minBirth); !r) return r;
        if (d.spill)
            if (auto r = collectTree(*d.spill, out, minBirth); !r) return r;
        return {};
    };
    if (bp.level > 0) {
        for (size_t off = 0; off + format::kBlockPointerSize <= b.size(); off += format::kBlockPointerSize) {
            auto c = format::decodeBlockPointer(std::span<const uint8_t, format::kBlockPointerSize>(b.data() + off, format::kBlockPointerSize), data->order);
            if (!c) return c.error();
            if (auto r = collectTree(*c, out, minBirth); !r) return r;
        }
        return {};
    }
    if (bp.type == format::objtype::kDnode) {
        auto slots = dmu::dnodeSlotMap(b);
        if (!slots) return slots.error();
        for (size_t i = 0; i < slots->size(); ++i) {
            int n = (*slots)[i];
            if (n <= 0) continue;
            auto d = dmu::decodeDnode(b.subspan(i * 512, size_t(n) * 512), data->order, 0);
            if (!d) return d.error();
            if (auto r = childBps(*d); !r) return r;
        }
        return {};
    }
    // Object-set root: meta-dnode, then the accounting dnodes when present (S09).
    for (size_t off : {size_t(0), size_t(1024), size_t(1536), size_t(2048)}) {
        if (off + 512 > b.size()) break;
        if (off == 0 || std::any_of(b.begin() + off, b.begin() + off + 512, [](uint8_t x) { return x != 0; })) {
            auto d = dmu::decodeDnode(b.subspan(off, 512), data->order, 0);
            if (!d) return d.error();
            if (auto r = childBps(*d); !r) return r;
        }
    }
    return {};
}

Result<void> WritablePool::destroyVolume(const std::string& name) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_exported) return makeError(UZFS_ESTATE, "pool was exported");
    Dataset* d = findDataset(name);
    if (!d) return makeError(UZFS_ENOENT, "dataset does not exist: " + name);
    if (d->snapshot) return makeError(UZFS_EINVAL, name + " is a snapshot");
    if (d->objsetType != dmu::kObjsetTypeZvol && d->objsetType != dmu::kObjsetTypeZfs)
        return makeError(UZFS_ENOTSUP, "only volumes and filesystems can be destroyed");
    if (name == m_name) return makeError(UZFS_EINVAL, "the pool's root filesystem cannot be destroyed");
    for (auto& [n, o] : m_datasets) {
        if (n.rfind(name + "@", 0) == 0) return makeError(UZFS_EBUSY, name + " has snapshots");
        if (n.rfind(name + "/", 0) == 0) return makeError(UZFS_EBUSY, name + " has children");
    }
    auto pre = ds(d->dsObj);
    if (!pre) return pre.error();
    if (auto r = requireDatasetOpsSupported("zfs destroy", {d->dsObj, d->dirObj}); !r) return r;
    // head_errlog: a head with recorded errors needs its error-log entries removed (S03 10.4.12).
    for (const char* e : {"errlog_last", "errlog_scrub"})
        if (auto obj = zapLookup(kObjectDirectory, e); obj && *obj)
            if (zapLookup(*obj, hexKey(d->dsObj)))
                return makeError(UZFS_ENOTSUP, name + " has recorded errors; destroying it is not supported yet");
    // Everything written so far is committed first; the volume's tree is then
    // released in one txg together with its DSL objects.
    if (auto r = syncLocked(); !r) return r;
    d->os.reset();
    const uint64_t t = m_openTxg;
    if (auto r = logInternalLocked("destroy", " ", name, d->dsObj); !r) return r;   // history (S08 §3.6)
    auto h = ds(d->dsObj);
    if (!h) return h.error();
    auto e = dir(d->dirObj);
    if (!e) return e.error();
    // The head's intent log goes with it (S17 §5.3, §5.6).
    if (auto r = freeLogOfRootLocked(h->rootBp); !r) return r;
    // Only blocks born after the previous snapshot (the origin) belong to the head.
    std::vector<format::BlockPointer> blocks;
    if (auto r = collectTree(h->rootBp, blocks, h->prevSnapTxg); !r) return r;
    for (const auto& bp : blocks) m_writer->free(bp, t);
    // A reservation of the directory is given back first (S20 §6.8).
    if (e->reservation) {
        if (auto r = setReservationField(d->dirObj, 0); !r) return r;
        e = dir(d->dirObj);
        if (!e) return e.error();
    }
    // The directory's space leaves its ancestors (S16 §5.9.3 case A for every block).
    if (auto r = chargeDirectory(d->dirObj, -int64_t(e->used), -int64_t(e->compressed), -int64_t(e->uncompressed), true); !r)
        return r;
    if (auto r = dropDatasetFeatures(d->dsObj); !r) return r;
    // S19 §5.7: unlink from the origin snapshot.
    auto o = ds(h->prevSnap);
    if (!o) return o.error();
    o->children -= 1;
    if (o->nextClones)
        if (auto r = zap::ZapWriter(*m_mos, o->nextClones).remove(hexKey(d->dsObj)); !r) return r;
    if (auto r = putDs(h->prevSnap, *o); !r) return r;
    if (auto od = dir(o->directory); od && od->clones)
        if (auto r = zap::ZapWriter(*m_mos, od->clones).remove(hexKey(d->dsObj)); !r) return r;
    // dl(H) holds only blocks the origin still references: freed without freeing them.
    if (auto r = Deadlist(*m_mos, h->deadlist, &m_empty).destroy(); !r) return r;
    for (uint64_t obj : {h->snapMap, e->childMap, e->props, e->delegations, e->clones, d->dsObj})
        if (obj)
            if (auto r = m_mos->destroyObject(obj); !r) return r;
    auto parent = dir(e->parent);
    if (!parent) return parent.error();
    const std::string leaf = name.substr(name.rfind('/') + 1);
    if (auto r = zap::ZapWriter(*m_mos, parent->childMap).remove(leaf); !r) return r;
    if (auto r = releaseExtendedDir(d->dirObj); !r) return r;
    if (auto r = m_mos->destroyObject(d->dirObj); !r) return r;
    m_datasets.erase(name);
    m_adminDirty = true;
    // The origin's deferred destroy completes with its last clone (§6.12.2).
    if ((o->flags & kDsFlagDeferDestroy) && o->children <= 1 && h->prevSnap != m_originSnap) {
        uint64_t nholds = 0;
        if (o->userHolds)
            if (auto r = zapForEach(o->userHolds, [&](const std::string&, uint64_t) { ++nholds; }); !r) return r;
        std::string originName;
        for (auto& [n, x] : m_datasets)
            if (x->snapshot && x->dsObj == h->prevSnap) originName = n;
        if (nholds == 0 && !originName.empty()) {
            if (auto r = syncLocked(); !r) return r;
            return destroySnapshotLocked(originName);
        }
    }
    return syncLocked();
}

// ---------------------------------------------------------------------------
// Snapshots, rollback, clones (S18 §6.10–6.15, S19 §5.5–5.6)

Result<void> WritablePool::createSnapshot(const std::string& name) { return createSnapshots({name}); }

Result<void> WritablePool::snapshotCheck(const std::string& name) {
    auto at = name.find('@');
    if (at == std::string::npos) return makeError(UZFS_EINVAL, "snapshot names have the form dataset@name");
    const std::string head = name.substr(0, at), snap = name.substr(at + 1);
    if (name.size() > 255) return makeError(UZFS_EINVAL, "name too long");
    if (snap.empty() || snap.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_.: ") != std::string::npos ||
        snap[0] == '$')
        return makeError(UZFS_EINVAL, "invalid snapshot name '" + snap + "'");
    Dataset* d = findDataset(head);
    if (!d || d->snapshot) return makeError(UZFS_ENOENT, "dataset does not exist: " + head);
    if (findDataset(name)) return makeError(UZFS_EEXIST, "snapshot already exists: " + name);
    auto h = ds(d->dsObj);
    if (!h) return h.error();
    if (h->flags & kDsFlagInconsistent) return makeError(UZFS_EBUSY, head + " is inconsistent");
    if (h->prevSnapTxg >= m_openTxg || h->creationTxg >= m_openTxg) return makeError(UZFS_EBUSY, "try again in the next txg");
    return {};
}

Result<void> WritablePool::createSnapshots(const std::vector<std::string>& names) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_exported) return makeError(UZFS_ESTATE, "pool was exported");
    if (names.empty()) return {};
    // The heads' writes are committed first (§6.10.2): the snapshot txg then
    // follows every block of the heads, and no head was created in it.
    if (auto r = syncLocked(); !r) return r;
    std::set<std::string> heads;
    for (const auto& n : names) {
        if (auto r = snapshotCheck(n); !r) return r;
        if (auto r = snapshotPropertyCheck(*findDataset(n.substr(0, n.find('@')))); !r) return r;
        Dataset* hd = findDataset(n.substr(0, n.find('@')));
        if (auto r = requireDatasetOpsSupported("zfs snapshot", {hd->dsObj, hd->dirObj}); !r) return r;
        if (!heads.insert(n.substr(0, n.find('@'))).second)
            return makeError(UZFS_EINVAL, "two snapshots of " + n.substr(0, n.find('@')) + " in one request");
    }
    const uint64_t when = now();
    for (const auto& n : names)
        if (auto r = snapshotApply(n, when); !r) return r;
    m_adminDirty = true;
    return syncLocked();
}

Result<void> WritablePool::snapshotApply(const std::string& name, uint64_t creationTime) {
    const std::string head = name.substr(0, name.find('@')), snap = name.substr(name.find('@') + 1);
    Dataset* d = findDataset(head);
    const uint64_t t = m_openTxg;
    auto h = ds(d->dsObj);
    if (!h) return h.error();
    const uint64_t P = h->prevSnap, p = h->prevSnapTxg;
    auto sObj = m_mos->createObject(kTypeDslDataset, kMetaBlock, kTypeDslDataset, kDatasetRecordSize);
    if (!sObj) return sObj.error();
    if (auto r = logInternalLocked("snapshot", " ", name, *sObj); !r) return r;   // S18 §6.10.9
    DatasetRecord s;
    s.directory = d->dirObj;
    s.prevSnap = P;
    s.prevSnapTxg = p;
    s.nextSnap = d->dsObj;
    s.children = 1;
    s.creationTime = creationTime;
    s.creationTxg = t;
    s.deadlist = h->deadlist;   // moves to S (S19 §5.5 step 1)
    s.referenced = h->referenced;
    s.compressed = h->compressed;
    s.uncompressed = h->uncompressed;
    s.unique = 0;
    s.fsid = randomGuid() & ((uint64_t(1) << 56) - 1);
    s.guid = randomGuid();
    s.flags = h->flags;
    s.rootBp = h->rootBp;
    if (auto r = putDs(*sObj, s); !r) return r;
    if (auto r = copyDatasetFeatures(d->dsObj, *sObj); !r) return r;   // S18 §6.10.10 (2)
    const uint64_t uniqueBefore = h->unique;
    // H: a new deadlist (clone of the old one plus key p), previous snapshot S.
    auto ndl = Deadlist(*m_mos, h->deadlist, &m_empty).cloneUpTo(UINT64_MAX);
    if (!ndl) return ndl.error();
    if (auto r = Deadlist(*m_mos, *ndl, &m_empty).addKey(p); !r) return r;
    h->deadlist = *ndl;
    h->prevSnap = *sObj;
    h->prevSnapTxg = t;
    h->unique = 0;
    h->flags |= kDsFlagUniqueAccurate;
    if (auto r = putDs(d->dsObj, *h); !r) return r;
    // S18 §6.10.6: min(unique, R) moves into breakdown[4].
    if (auto r = refreservationUniqueChanged(d->dirObj, uniqueBefore, 0); !r) return r;
    if (auto r = zap::ZapWriter(*m_mos, h->snapMap).setUint64(snap, *sObj); !r) return r;
    if (auto r = touchSnapshotsChanged(d->dirObj); !r) return r;
    // The previous snapshot (§6.10.5).
    if (P) {
        auto pr = ds(P);
        if (!pr) return pr.error();
        if (pr->nextSnap == d->dsObj) {
            pr->nextSnap = *sObj;
            if (auto r = putDs(P, *pr); !r) return r;
        } else if (pr->nextClones) {
            zap::ZapWriter z(*m_mos, pr->nextClones);
            if (auto r = z.remove(hexKey(d->dsObj)); !r && r.error().code != UZFS_ENOENT) return r;
            if (auto r = z.setUint64(hexKey(*sObj), *sObj); !r) return r;
        }
    }
    auto e = std::make_unique<Dataset>();
    e->name = name;
    e->dirObj = d->dirObj;
    e->dsObj = *sObj;
    e->snapshot = true;
    e->objsetType = d->objsetType;
    m_datasets[name] = std::move(e);
    return {};
}

Result<void> WritablePool::removeKeyFromClones(uint64_t dirObj, uint64_t key, uint64_t afterTxg) {
    // S19 §5.6 step 7: clone heads whose origin was created after `afterTxg`.
    auto dr = dir(dirObj);
    if (!dr) return dr.error();
    if (!dr->clones) return {};
    std::vector<uint64_t> heads;
    if (auto r = zapForEach(dr->clones, [&](const std::string&, uint64_t v) { heads.push_back(v); }); !r) return r;
    for (uint64_t c : heads) {
        auto cr = ds(c);
        if (!cr) return cr.error();
        auto cd = dir(cr->directory);
        if (!cd) return cd.error();
        auto origin = ds(cd->origin);
        if (!origin) return origin.error();
        if (origin->creationTxg <= afterTxg) continue;
        Deadlist cdl(*m_mos, cr->deadlist, &m_empty);
        auto keys = cdl.keys();
        if (!keys) return keys.error();
        if (keys->count(key))
            if (auto r = cdl.removeKey(key); !r) return r;
        if (auto r = removeKeyFromClones(cr->directory, key, afterTxg); !r) return r;
    }
    return {};
}

Result<void> WritablePool::destroySnapshot(const std::string& name) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_exported) return makeError(UZFS_ESTATE, "pool was exported");
    return destroySnapshotLocked(name);
}

Result<void> WritablePool::destroySnapshotDeferred(const std::string& name) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_exported) return makeError(UZFS_ESTATE, "pool was exported");
    Dataset* d = findDataset(name);
    if (!d || !d->snapshot) return {};   // a missing snapshot counts as destroyed (§6.12.1)
    if (auto r = syncLocked(); !r) return r;
    auto S = ds(d->dsObj);
    if (!S) return S.error();
    uint64_t nholds = 0;
    if (S->userHolds)
        if (auto r = zapForEach(S->userHolds, [&](const std::string&, uint64_t) { ++nholds; }); !r) return r;
    if (nholds == 0 && S->children <= 1) return destroySnapshotLocked(name);
    if (auto r = logInternalLocked("defer_destroy", " ", name, d->dsObj); !r) return r;   // S18 §6.12.2
    S->flags |= kDsFlagDeferDestroy;
    if (auto r = putDs(d->dsObj, *S); !r) return r;
    m_adminDirty = true;
    return syncLocked();
}

Result<void> WritablePool::hold(const std::string& snapshot, const std::string& tag) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_exported) return makeError(UZFS_ESTATE, "pool was exported");
    if (tag.empty() || tag.size() > 255) return makeError(UZFS_EINVAL, "hold tags are 1 to 255 bytes");
    Dataset* d = findDataset(snapshot);
    if (!d || !d->snapshot) return makeError(UZFS_ENOENT, "snapshot does not exist: " + snapshot);
    if (auto r = syncLocked(); !r) return r;
    auto S = ds(d->dsObj);
    if (!S) return S.error();
    if (!S->userHolds) {
        auto z = zap::ZapWriter::create(*m_mos, kTypeUserHolds);
        if (!z) return z.error();
        S->userHolds = *z;
        if (auto r = putDs(d->dsObj, *S); !r) return r;
    } else if (zapLookup(S->userHolds, tag)) {
        return makeError(UZFS_EEXIST, "tag '" + tag + "' is already held on " + snapshot);
    }
    if (auto r = zap::ZapWriter(*m_mos, S->userHolds).setUint64(tag, now()); !r) return r;
    uint64_t refs = 0;
    if (auto r = zapForEach(S->userHolds, [&](const std::string&, uint64_t) { ++refs; }); !r) return r;
    if (auto r = logInternalLocked("hold", "tag=" + tag + " temp=0 refs=" + std::to_string(refs), snapshot, d->dsObj); !r) return r;
    m_adminDirty = true;
    return syncLocked();
}

Result<void> WritablePool::release(const std::string& snapshot, const std::string& tag) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_exported) return makeError(UZFS_ESTATE, "pool was exported");
    Dataset* d = findDataset(snapshot);
    if (!d || !d->snapshot) return makeError(UZFS_ENOENT, "snapshot does not exist: " + snapshot);
    if (auto r = syncLocked(); !r) return r;
    auto S = ds(d->dsObj);
    if (!S) return S.error();
    if (!S->userHolds || !zapLookup(S->userHolds, tag)) return makeError(UZFS_ENOENT, "no hold '" + tag + "' on " + snapshot);
    if (auto r = zap::ZapWriter(*m_mos, S->userHolds).remove(tag); !r) return r;
    uint64_t left = 0;
    if (auto r = zapForEach(S->userHolds, [&](const std::string&, uint64_t) { ++left; }); !r) return r;
    if (auto r = logInternalLocked("release", "tag=" + tag + " refs=" + std::to_string(left), snapshot, d->dsObj); !r) return r;
    m_adminDirty = true;
    // A deferred destroy completes once the last hold is gone (§6.12.2).
    if (left == 0 && (S->flags & kDsFlagDeferDestroy) && S->children <= 1) {
        if (auto r = syncLocked(); !r) return r;
        return destroySnapshotLocked(snapshot);
    }
    return syncLocked();
}

Result<std::vector<std::pair<std::string, uint64_t>>> WritablePool::holds(const std::string& snapshot) {
    std::lock_guard<std::mutex> lock(m_mutex);
    Dataset* d = findDataset(snapshot);
    if (!d || !d->snapshot) return makeError(UZFS_ENOENT, "snapshot does not exist: " + snapshot);
    auto S = ds(d->dsObj);
    if (!S) return S.error();
    std::vector<std::pair<std::string, uint64_t>> out;
    if (S->userHolds)
        if (auto r = zapForEach(S->userHolds, [&](const std::string& n, uint64_t v) { out.emplace_back(n, v); }); !r) return r.error();
    return out;
}

Result<void> WritablePool::destroySnapshotLocked(const std::string& name) {
    Dataset* d = findDataset(name);
    if (!d || !d->snapshot) return makeError(UZFS_ENOENT, "snapshot does not exist: " + name);
    if (auto r = syncLocked(); !r) return r;
    auto S = ds(d->dsObj);
    if (!S) return S.error();
    if (S->children > 1) return makeError(UZFS_EBUSY, name + " has clones");
    if (auto r = requireDatasetOpsSupported("zfs destroy", {d->dsObj, S->nextSnap, S->directory}); !r) return r;
    if (S->userHolds) {
        uint64_t holds = 0;
        if (auto r = zapForEach(S->userHolds, [&](const std::string&, uint64_t) { ++holds; }); !r) return r;
        if (holds) return makeError(UZFS_EBUSY, name + " has user holds");
    }
    const uint64_t sObj = d->dsObj, P = S->prevSnap, p = S->prevSnapTxg, c = S->creationTxg, N = S->nextSnap;
    if (auto r = logInternalLocked("destroy", " ", name, sObj); !r) return r;   // S18 §6.12.3 step 1
    auto Dd = dir(S->directory);
    if (!Dd) return Dd.error();
    const uint64_t H = Dd->headDataset;
    auto n = ds(N);
    if (!n) return n.error();
    bool afterBranch = false;
    DatasetRecord pr;
    if (P) {
        auto x = ds(P);
        if (!x) return x.error();
        pr = *x;
        afterBranch = pr.nextSnap != sObj;
    }
    // Step 1.
    n->prevSnap = P;
    n->prevSnapTxg = p;
    Deadlist dlN(*m_mos, n->deadlist, &m_empty);
    // Step 2.
    if (P && !afterBranch) {
        auto sp = dlN.space(pr.prevSnapTxg, p);
        if (!sp) return sp.error();
        pr.unique += uint64_t(sp->used);
    }
    // Step 3: blocks born only in S, killed between S and N.
    auto F = dlN.space(p, UINT64_MAX);
    if (!F) return F.error();
    if (auto r = chargeDirectory(S->directory, -F->used, -F->comp, -F->uncomp, false); !r) return r;
    if (F->used) {
        auto dr = dir(S->directory);
        if (!dr) return dr.error();
        if (dr->flags & kDirFlagUsedBreakdown) dr->breakdown[kUsedBySnapshots] -= uint64_t(F->used);
        if (auto r = putDir(S->directory, *dr); !r) return r;
    }
    // Step 4: into free_bpobj, charged to $FREE.
    auto moved = dlN.moveToBpobj(p, m_freeBpobj);
    if (!moved) return moved.error();
    if (!moved->zero() && m_freeDir)
        if (auto r = chargeDirectory(m_freeDir, moved->used, moved->comp, moved->uncomp, true); !r) return r;
    // Step 5.
    if (auto r = dlN.mergeFrom(S->deadlist); !r) return r;
    if (auto r = Deadlist(*m_mos, S->deadlist, &m_empty).destroy(); !r) return r;
    // Step 1 (links) and step 2 (P.unique) written.
    if (P) {
        if (afterBranch) {
            if (pr.nextClones) {
                zap::ZapWriter z(*m_mos, pr.nextClones);
                if (auto r = z.remove(hexKey(sObj)); !r && r.error().code != UZFS_ENOENT) return r;
                if (auto r = z.setUint64(hexKey(N), N); !r) return r;
            }
        } else {
            pr.nextSnap = N;
        }
        if (auto r = putDs(P, pr); !r) return r;
    }
    if (auto r = putDs(N, *n); !r) return r;
    // Step 7.
    if (auto r = removeKeyFromClones(S->directory, c, c); !r) return r;
    if (N != H) {
        // Step 8: N is a snapshot.
        n = ds(N);
        if (!n) return n.error();
        auto n2 = ds(n->nextSnap);
        if (!n2) return n2.error();
        auto sp = Deadlist(*m_mos, n2->deadlist, &m_empty).space(p, c);
        if (!sp) return sp.error();
        n->unique += uint64_t(sp->used);
        if (auto r = putDs(N, *n); !r) return r;
        auto h = ds(H);
        if (!h) return h.error();
        Deadlist hdl(*m_mos, h->deadlist, &m_empty);
        auto keys = hdl.keys();
        if (!keys) return keys.error();
        if (keys->count(c))
            if (auto r = hdl.removeKey(c); !r) return r;
    } else {
        // Step 9: N is the head.
        auto h = ds(H);
        if (!h) return h.error();
        auto hdr = Deadlist(*m_mos, h->deadlist, &m_empty).header();
        if (!hdr) return hdr.error();
        uint64_t rp = 0;
        if (P) {
            auto x = ds(P);
            if (!x) return x.error();
            rp = x->referenced;
        }
        const uint64_t uniqueBefore = h->unique;
        h->unique = h->referenced - (rp - uint64_t(hdr->used));
        if (auto r = putDs(H, *h); !r) return r;
        if (auto r = refreservationUniqueChanged(S->directory, uniqueBefore, h->unique); !r) return r;   // S19 §5.6 step 9
    }
    // §6.12.3 steps 4 and 6.
    auto h = ds(H);
    if (!h) return h.error();
    const std::string snapName = name.substr(name.find('@') + 1);
    if (auto r = zap::ZapWriter(*m_mos, h->snapMap).remove(snapName); !r) return r;
    if (auto r = touchSnapshotsChanged(S->directory); !r) return r;
    if (auto r = dropDatasetFeatures(sObj); !r) return r;
    for (uint64_t obj : {S->nextClones, S->snapProps, S->userHolds, sObj})
        if (obj)
            if (auto r = m_mos->destroyObject(obj); !r) return r;
    m_datasets.erase(name);
    m_adminDirty = true;
    return syncLocked();
}

Result<void> WritablePool::rollback(const std::string& snapshot) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_exported) return makeError(UZFS_ESTATE, "pool was exported");
    auto at = snapshot.find('@');
    if (at == std::string::npos) return makeError(UZFS_EINVAL, "rollback needs a snapshot name");
    Dataset* d = findDataset(snapshot.substr(0, at));
    Dataset* sd = findDataset(snapshot);
    if (!d || !sd || !sd->snapshot) return makeError(UZFS_ENOENT, "snapshot does not exist: " + snapshot);
    if (auto r = syncLocked(); !r) return r;
    auto h = ds(d->dsObj);
    if (!h) return h.error();
    if (h->prevSnap != sd->dsObj) return makeError(UZFS_EEXIST, snapshot + " is not the most recent snapshot (destroy the newer ones first, zfs rollback -r)");
    auto S = ds(sd->dsObj);
    if (!S) return S.error();
    if (S->creationTxg < 4) return makeError(UZFS_EINVAL, "cannot roll back to " + snapshot);
    if (auto r = requireDatasetOpsSupported("zfs rollback", {d->dsObj, sd->dsObj, d->dirObj}); !r) return r;
    if (auto r = rollbackPropertyCheck(*d, sd->dsObj); !r) return r;
    const uint64_t uniqueBefore = h->unique;
    const uint64_t t = m_openTxg;
    if (auto r = freeLogOfRootLocked(h->rootBp); !r) return r;   // H's old intent log (S18 §6.14.2)
    d->os.reset();
    auto dr = dir(d->dirObj);
    if (!dr) return dr.error();
    uint64_t o = 0;
    if (dr->origin && dr->origin != m_originSnap)
        if (auto x = ds(dr->origin)) o = x->creationTxg;
    Deadlist old(*m_mos, h->deadlist, &m_empty);
    auto e = old.space(o, UINT64_MAX);
    if (!e) return e.error();
    // Blocks born after S are released (freed: no async_destroy).
    std::vector<format::BlockPointer> blocks;
    if (auto r = collectTree(h->rootBp, blocks, S->creationTxg); !r) return r;
    SpaceTotals released;
    for (const auto& bp : blocks) {
        released += blockSpace(bp, *m_writer);
        m_writer->free(bp, t);
    }
    auto ndl = old.cloneUpTo(S->creationTxg);
    if (!ndl) return ndl.error();
    if (auto r = old.destroy(); !r) return r;
    h->deadlist = *ndl;
    h->rootBp = S->rootBp;
    h->referenced = S->referenced;
    h->compressed = S->compressed;
    h->uncompressed = S->uncompressed;
    h->unique = 0;
    if (auto r = putDs(d->dsObj, *h); !r) return r;
    if (S->nextSnap == d->dsObj && S->unique) {
        S->unique = 0;
        if (auto r = putDs(sd->dsObj, *S); !r) return r;
    }
    // D: used −= u (no refreservation); breakdown[0] −u +e; breakdown[1] −e.
    if (auto r = chargeDirectory(d->dirObj, -released.used, -released.comp, -released.uncomp, true,
                                 refreservationOf(d->dirObj), uniqueBefore); !r) return r;
    if (auto r = matchDatasetFeatures(d->dsObj, sd->dsObj); !r) return r;   // S18 §6.14.2
    if (auto r = resetIntentLogHeaderLocked(*d); !r) return r;            // a zero log header (S18 §6.14.2)
    if (e->used) {
        auto d2 = dir(d->dirObj);
        if (!d2) return d2.error();
        if (d2->flags & kDirFlagUsedBreakdown) {
            d2->breakdown[kUsedByDataset] += uint64_t(e->used);
            d2->breakdown[kUsedBySnapshots] -= uint64_t(e->used);
            if (auto r = putDir(d->dirObj, *d2); !r) return r;
        }
    }
    m_adminDirty = true;
    return syncLocked();
}

Result<void> WritablePool::cloneSnapshot(const std::string& snapshot, const std::string& target) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_exported) return makeError(UZFS_ESTATE, "pool was exported");
    Dataset* sd = findDataset(snapshot);
    if (!sd || !sd->snapshot) return makeError(UZFS_ENOENT, "snapshot does not exist: " + snapshot);
    if (target.find('@') != std::string::npos || target.size() > 255) return makeError(UZFS_EINVAL, "invalid clone name");
    auto slash = target.rfind('/');
    if (slash == std::string::npos) return makeError(UZFS_EINVAL, "clone name must be pool/name");
    const std::string parentName = target.substr(0, slash), leaf = target.substr(slash + 1);
    if (!validComponent(leaf)) return makeError(UZFS_EINVAL, "invalid dataset name '" + leaf + "'");
    if (findDataset(target)) return makeError(UZFS_EEXIST, "dataset already exists");
    if (target.substr(0, target.find('/')) != m_name) return makeError(UZFS_EINVAL, "clones must be in the same pool");
    Dataset* parent = findDataset(parentName);
    if (!parent || parent->snapshot) return makeError(UZFS_ENOENT, "parent does not exist");
    if (parent->objsetType != dmu::kObjsetTypeZfs) return makeError(UZFS_EINVAL, "parent is not a filesystem");
    if (auto r = requireDatasetOpsSupported("zfs clone", {sd->dsObj}); !r) return r;
    if (auto r = syncLocked(); !r) return r;
    auto eDir = newDirectory(parent->dirObj, leaf);
    if (!eDir) return eDir.error();
    auto k = newDataset(*eDir, sd->dsObj, m_openTxg);
    if (!k) return k.error();
    if (auto r = logInternalLocked("clone", "origin=" + snapshot + " (" + std::to_string(sd->dsObj) + ")", target, *k); !r)
        return r;   // S18 §6.15
    auto entry = std::make_unique<Dataset>();
    entry->name = target;
    entry->dirObj = *eDir;
    entry->dsObj = *k;
    entry->objsetType = sd->objsetType;
    Dataset& clone = *entry;
    m_datasets[target] = std::move(entry);
    if (auto r = resetIntentLogHeaderLocked(clone); !r) return r;   // intent-log reset (S18 §6.15)
    m_adminDirty = true;
    return syncLocked();
}

Result<std::vector<std::string>> WritablePool::checkInvariants() {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (auto r = syncLocked(); !r) return r.error();
    std::vector<std::string> bad;
    auto fail = [&](const std::string& m) { bad.push_back(m); };
    auto bpobjTotals = [&](uint64_t obj) -> Result<SpaceTotals> {
        auto h = Bpobj(*m_mos, obj).header();
        if (!h) return h.error();
        return h->totals;
    };
    // Deadlist header = Σ entry bpobj totals.
    auto checkDeadlist = [&](uint64_t dl, const std::string& who) -> Result<void> {
        Deadlist d(*m_mos, dl, &m_empty);
        auto hdr = d.header();
        if (!hdr) return hdr.error();
        auto all = d.space(0, UINT64_MAX);
        if (!all) return all.error();
        if (hdr->used != all->used || hdr->comp != all->comp || hdr->uncomp != all->uncomp)
            fail(who + ": deadlist header " + std::to_string(hdr->used) + " != entries " + std::to_string(all->used));
        return {};
    };
    std::function<Result<uint64_t>(uint64_t, const std::string&)> walk = [&](uint64_t dirObj, const std::string& name) -> Result<uint64_t> {
        auto D = dir(dirObj);
        if (!D) return D.error();
        uint64_t childUsed = 0;
        std::vector<std::pair<std::string, uint64_t>> kids;
        if (auto r = zapForEach(D->childMap, [&](const std::string& n, uint64_t v) { kids.emplace_back(n, v); }); !r) return r.error();
        for (auto& [kn, ko] : kids) {
            auto u = walk(ko, name + "/" + kn);
            if (!u) return u.error();
            childUsed += *u;
        }
        if (D->flags & kDirFlagUsedBreakdown) {
            uint64_t sum = 0;
            for (uint64_t b : D->breakdown) sum += b;
            if (sum != D->used) fail(name + ": used " + std::to_string(D->used) + " != breakdown sum " + std::to_string(sum));
            if (D->breakdown[kUsedByChildren] != childUsed)
                fail(name + ": usedbychildren " + std::to_string(D->breakdown[kUsedByChildren]) + " != children used " + std::to_string(childUsed));
        }
        if (D->headDataset) {
            uint64_t o = 0;
            const bool clone = D->origin && D->origin != m_originSnap;
            if (clone)
                if (auto x = ds(D->origin)) o = x->creationTxg;
            auto H = ds(D->headDataset);
            if (!H) return H.error();
            if (auto r = checkDeadlist(H->deadlist, name); !r) return r.error();
            auto hdl = Deadlist(*m_mos, H->deadlist, &m_empty).header();
            if (!hdl) return hdl.error();
            uint64_t pref = 0;
            if (H->prevSnap)
                if (auto x = ds(H->prevSnap)) pref = x->referenced;
            if ((H->flags & kDsFlagUniqueAccurate) && H->unique != H->referenced - (pref - uint64_t(hdl->used)))
                fail(name + ": head unique " + std::to_string(H->unique) + " != " +
                     std::to_string(H->referenced - (pref - uint64_t(hdl->used))));
            if (!clone && (D->flags & kDirFlagUsedBreakdown) && name.find('$') == std::string::npos &&
                D->breakdown[kUsedByDataset] != H->referenced)
                fail(name + ": usedbydataset " + std::to_string(D->breakdown[kUsedByDataset]) + " != referenced " + std::to_string(H->referenced));
            // Snapshots: unique, deadlists, and D.breakdown[1].
            auto snapSpace = Deadlist(*m_mos, H->deadlist, &m_empty).space(o, UINT64_MAX);
            if (!snapSpace) return snapSpace.error();
            uint64_t bySnaps = uint64_t(snapSpace->used);
            uint64_t sObj = H->prevSnap;
            while (sObj && sObj != m_originSnap) {
                auto S = ds(sObj);
                if (!S) return S.error();
                if (S->directory != dirObj) break;
                if (auto r = checkDeadlist(S->deadlist, name + "@" + std::to_string(sObj)); !r) return r.error();
                auto N = ds(S->nextSnap);
                if (!N) return N.error();
                auto su = Deadlist(*m_mos, N->deadlist, &m_empty).space(S->prevSnapTxg, UINT64_MAX);
                if (!su) return su.error();
                if (S->unique != uint64_t(su->used))
                    fail(name + "@" + std::to_string(sObj) + ": snapshot unique " + std::to_string(S->unique) + " != " + std::to_string(su->used));
                auto ss = Deadlist(*m_mos, S->deadlist, &m_empty).space(o, UINT64_MAX);
                if (!ss) return ss.error();
                bySnaps += uint64_t(ss->used);
                sObj = S->prevSnap;
            }
            if ((D->flags & kDirFlagUsedBreakdown) && D->breakdown[kUsedBySnapshots] != bySnaps)
                fail(name + ": usedbysnapshots " + std::to_string(D->breakdown[kUsedBySnapshots]) + " != deadlists " + std::to_string(bySnaps));
        }
        return D->used;
    };
    if (auto r = walk(m_rootDir, m_name); !r) return r.error();
    // Structure: child maps, snapshot maps, origins, clones ZAPs (S18 §7; rename_promote.cpp).
    if (auto r = checkStructureInvariants(*this, bad); !r) return r.error();
    propertyInvariants(bad);   // S20 §7 (property_writer.cpp)
    if (m_freeDir && m_freeBpobj) {
        auto fd = dir(m_freeDir);
        auto ft = bpobjTotals(m_freeBpobj);
        if (fd && ft && fd->used != uint64_t(ft->used))
            fail("$FREE used " + std::to_string(fd->used) + " != free_bpobj " + std::to_string(ft->used));
    }
    return bad;
}

WritablePool::~WritablePool() = default;

space::SpaceStats WritablePool::spaceStats() const { return m_space->stats(); }

uint64_t WritablePool::availableBytes() {
    const uint64_t dn = m_space->normalClassSpace();
    const auto st = m_space->stats();
    const uint64_t deferred = st.size ? uint64_t(double(st.deferred) * double(dn) / double(st.size)) : 0;
    uint64_t used = 0;
    if (auto r = dir(m_rootDir)) used = r->used;
    const uint64_t taken = m_space->slopSpace() + deferred + used;
    return dn > taken ? dn - taken : 0;
}

// ---------------------------------------------------------------------------
// Datasets and volumes

WritablePool::Dataset* WritablePool::findDataset(const std::string& name) {
    auto it = m_datasets.find(name);
    return it == m_datasets.end() ? nullptr : it->second.get();
}

Result<write::WritableObjectSet*> WritablePool::objsetFor(Dataset& d) {
    if (d.os) return d.os.get();
    auto rec = ds(d.dsObj);
    if (!rec) return rec.error();
    auto os = write::WritableObjectSet::open(rec->rootBp, *m_blocks);
    if (!os) return os.error();
    applyPolicy(**os, featureActive("hole_birth"));
    d.os = std::move(*os);
    if (auto r = applyDatasetPolicy(d); !r) return r.error();   // S20 §6.15
    applyAccountingMode(d);   // S37 §6 (writable_fs.cpp)
    installKillHandler(d);
    return d.os.get();
}

Result<void> WritablePool::createVolume(const std::string& name, uint64_t volsize, uint32_t vbs) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_exported) return makeError(UZFS_ESTATE, "pool was exported");
    if (name.size() > 255) return makeError(UZFS_EINVAL, "name too long");
    auto slash = name.rfind('/');
    if (slash == std::string::npos) return makeError(UZFS_EINVAL, "volume name must be pool/name");
    std::string parentName = name.substr(0, slash), leaf = name.substr(slash + 1);
    if (!validComponent(leaf)) return makeError(UZFS_EINVAL, "invalid dataset name '" + leaf + "'");
    if (findDataset(name)) return makeError(UZFS_EEXIST, "dataset already exists");
    Dataset* parent = findDataset(parentName);
    if (!parent || parent->snapshot) return makeError(UZFS_ENOENT, "parent does not exist");
    if (parent->objsetType != dmu::kObjsetTypeZfs) return makeError(UZFS_EINVAL, "parent is not a filesystem");
    if (vbs < 512 || vbs > 131072 || (vbs & (vbs - 1))) return makeError(UZFS_EINVAL, "volblocksize must be a power of two from 512 to 128K");
    if (volsize == 0 || volsize % vbs) return makeError(UZFS_EINVAL, "volsize must be a multiple of volblocksize");

    auto e = newDirectory(parent->dirObj, leaf);
    if (!e) return e.error();
    auto h = newDataset(*e, m_originSnap, m_openTxg);
    if (!h) return h.error();
    // S18 §6.7: the volume object set.
    auto os = write::WritableObjectSet::create(dmu::kObjsetTypeZvol, *m_blocks);
    if (!os) return os.error();
    applyPolicy(**os, featureActive("hole_birth"));
    if (auto r = (*os)->createObjectAt(1, kTypeZvol, vbs, 0, 0, 17); !r) return r;
    if (auto r = (*os)->createObjectAt(2, kTypeZvolProp, kMetaBlock, 0, 0, 17); !r) return r;
    if (auto r = zap::ZapWriter::createAt(**os, 2, kTypeZvolProp); !r) return r;
    if (auto r = zap::ZapWriter(**os, 2).setUint64("size", volsize); !r) return r;
    auto entry = std::make_unique<Dataset>();
    entry->name = name;
    entry->dirObj = *e;
    entry->dsObj = *h;
    entry->objsetType = dmu::kObjsetTypeZvol;
    entry->os = std::move(*os);
    installKillHandler(*entry);
    if (auto r = applyDatasetPolicy(*entry); !r) return r;   // S20 §6.15
    if (auto r = logInternalLocked("create", " ", name, *h); !r) return r;   // S18 §6.6 step 9
    m_datasets[name] = std::move(entry);
    m_adminDirty = true;
    return syncLocked();
}

Result<std::unique_ptr<WritableVolume>> WritablePool::openVolume(const std::string& name, bool readOnly) {
    std::lock_guard<std::mutex> lock(m_mutex);
    Dataset* d = findDataset(name);
    if (!d) return makeError(UZFS_ENOENT, "no such volume '" + name + "'");
    if (d->objsetType != dmu::kObjsetTypeZvol) return makeError(UZFS_EINVAL, "'" + name + "' is not a volume");
    if (d->snapshot && !readOnly) return makeError(UZFS_EROFS, "snapshots are read-only");

    auto os = objsetFor(*d);
    if (!os) return os.error();
    if (!readOnly)   // a claimed log is replayed before the first write (S17 §5.5)
        if (auto r = prepareForWriteLocked(*d, nullptr); !r) return r.error();
    auto info = (*os)->info(1);
    if (!info) return info.error();
    auto z = zapOn(**os, 2, false);
    if (!z) return z.error();
    auto size = z->lookupUint64("size");
    if (!size) return makeError(UZFS_ECORRUPT, "volume has no size");
    return std::unique_ptr<WritableVolume>(new WritableVolume(*this, name, d->dsObj, *size, info->dataBlockSize, readOnly, d->serial));
}

Result<DatasetInfo> WritablePool::describe(Dataset& d) {
    DatasetInfo i;
    i.name = d.name;
    i.object = d.dsObj;
    i.directory = d.dirObj;
    i.kind = d.snapshot ? DatasetKind::Snapshot : d.objsetType == dmu::kObjsetTypeZvol ? DatasetKind::Volume : DatasetKind::Filesystem;
    i.volumeSnapshot = d.snapshot && d.objsetType == dmu::kObjsetTypeZvol;
    auto rec = ds(d.dsObj);
    if (!rec) return rec.error();
    auto dr = dir(d.dirObj);
    if (!dr) return dr.error();
    i.used = d.snapshot ? rec->unique : dr->used;
    i.referenced = rec->referenced;
    i.compressed = rec->compressed;
    i.uncompressed = rec->uncompressed;
    i.creationTime = rec->creationTime;
    i.creationTxg = rec->creationTxg;
    i.guid = rec->guid;
    i.inconsistent = rec->flags & kDsFlagInconsistent;
    if (!d.snapshot) {
        i.hasAvailable = true;
        i.available = availableBytes();   // no quotas or reservations yet
    }
    if (!d.snapshot && dr->origin && dr->origin != m_originSnap) {
        i.originObject = dr->origin;
        for (auto& [n, o] : m_datasets)
            if (o->snapshot && o->dsObj == dr->origin) i.origin = n;
    }
    if (d.objsetType == dmu::kObjsetTypeZvol) {
        auto os = objsetFor(d);
        if (!os) return os.error();
        if (auto info = (*os)->info(1)) i.volblocksize = info->dataBlockSize;
        if (auto z = zapOn(**os, 2, false))
            if (auto s = z->lookupUint64("size")) i.volsize = *s;
    }
    return i;
}

Result<std::vector<DatasetInfo>> WritablePool::datasets() {
    std::lock_guard<std::mutex> lock(m_mutex);
    std::vector<DatasetInfo> out;
    for (auto& [n, d] : m_datasets) {
        auto i = describe(*d);
        if (!i) return i.error();
        out.push_back(std::move(*i));
    }
    return out;
}

WritableVolume::~WritableVolume() = default;

Result<void> WritableVolume::read(uint64_t offset, std::span<uint8_t> out) {
    std::lock_guard<std::mutex> lock(m_pool->m_mutex);
    auto* d = m_pool->resolveHandle(m_name, m_serial);
    if (!d) return makeError(UZFS_ENOENT, "volume is gone");
    if (d->volsize) m_size = d->volsize;   // after zfs set volsize
    if (offset > m_size || out.size() > m_size - offset) return makeError(UZFS_EINVAL, "read past the end of the volume");
    auto os = m_pool->objsetFor(*d);
    if (!os) return os.error();
    auto info = (*os)->info(1);
    if (!info) return info.error();
    uint64_t logical = info->logicalSize();
    std::fill(out.begin(), out.end(), 0);
    if (offset >= logical) return {};
    size_t n = static_cast<size_t>(std::min<uint64_t>(out.size(), logical - offset));
    scan::ReadOriginScope origin(m_pool->m_scan.get(), {d->dsObj, d->dirObj, 1, offset / std::max<uint32_t>(m_blockSize, 1)});
    return (*os)->read(1, offset, out.subspan(0, n));
}

Result<void> WritableVolume::write(uint64_t offset, std::span<const uint8_t> data) {
    if (m_readOnly) return makeError(UZFS_EROFS, "volume is open read-only");
    std::lock_guard<std::mutex> lock(m_pool->m_mutex);
    auto* d = m_pool->resolveHandle(m_name, m_serial);
    if (!d) return makeError(UZFS_ENOENT, "volume is gone");
    if (d->volsize) m_size = d->volsize;   // after zfs set volsize
    if (offset > m_size || data.size() > m_size - offset) return makeError(UZFS_EINVAL, "write past the end of the volume");
    auto os = m_pool->objsetFor(*d);
    if (!os) return os.error();
    // S13 §4.9: ordinary writes stop when only the slop would be left.  The
    // unsynced data counts as taken (a rewrite may need new blocks too).
    // The dataset's own room counts quotas and its refreservation (S20 §6.10).
    if (m_pool->writeRoom(*d) < d->pendingBytes + data.size())
        return makeError(UZFS_ENOSPC, "out of space");
    if (auto r = (*os)->write(1, offset, data); !r) return r;
    d->pendingBytes += data.size();
    if (d->pendingBytes >= kDirtyLimit) return m_pool->syncLocked();
    return {};
}

Result<void> WritableVolume::flush() {
    if (m_readOnly) return {};
    return m_pool->sync();
}

} // namespace userzfs::dsl
