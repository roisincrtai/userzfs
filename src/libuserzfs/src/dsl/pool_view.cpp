// pool_view.cpp — read-only import above the object layer (S08, S18, S12, S03).

#include "pool_view.h"

#include "properties.h"

#include <algorithm>

namespace userzfs::dsl {

using codec::load64;

namespace {

constexpr uint64_t kObjectDirectory = 1;        // S08 §3.3
constexpr uint8_t kBonusDslDir = 12;            // S18 §3.1
constexpr uint8_t kBonusDslDataset = 16;
constexpr size_t kDirRecordSize = 256;          // S18 §3.2
constexpr size_t kDatasetRecordSize = 320;      // S18 §3.3
constexpr uint64_t kObjsetTypeFilesystem = 2;   // S18 §4.5
constexpr uint64_t kObjsetTypeVolume = 3;
constexpr uint64_t kVolumeDataObject = 1;       // S12 §4
constexpr uint64_t kVolumeZapObject = 2;
constexpr uint8_t kVolumeDataType = 23;

// The DSL directory record fields used here (S18 §3.2).
struct DirRecord {
    uint64_t headDataset = 0, parent = 0, origin = 0, childMap = 0, used = 0, compressed = 0, uncompressed = 0;
};

// The DSL dataset record fields used here (S18 §3.3).
struct DatasetRecord {
    uint64_t directory = 0, prevSnap = 0, snapMap = 0, children = 0, creationTime = 0, creationTxg = 0;
    uint64_t referenced = 0, compressed = 0, uncompressed = 0, unique = 0, guid = 0, flags = 0;
    format::BlockPointer rootBp;
};

Result<DirRecord> readDir(const dmu::DnodeInfo& d) {
    if (d.bonusType != kBonusDslDir || d.bonus.size() < kDirRecordSize)
        return makeError(UZFS_ECORRUPT, "object " + std::to_string(d.object) + " is not a DSL directory");
    const uint8_t* b = d.bonus.data();
    DirRecord r;
    r.headDataset = load64(b + 8, d.order);
    r.parent = load64(b + 16, d.order);
    r.origin = load64(b + 24, d.order);
    r.childMap = load64(b + 32, d.order);
    r.used = load64(b + 40, d.order);
    r.compressed = load64(b + 48, d.order);
    r.uncompressed = load64(b + 56, d.order);
    return r;
}

Result<DatasetRecord> readDataset(const dmu::DnodeInfo& d) {
    if (d.bonusType != kBonusDslDataset || d.bonus.size() < kDatasetRecordSize)
        return makeError(UZFS_ECORRUPT, "object " + std::to_string(d.object) + " is not a DSL dataset");
    const uint8_t* b = d.bonus.data();
    DatasetRecord r;
    r.directory = load64(b + 0, d.order);
    r.prevSnap = load64(b + 8, d.order);
    r.snapMap = load64(b + 32, d.order);
    r.children = load64(b + 40, d.order);
    r.creationTime = load64(b + 48, d.order);
    r.creationTxg = load64(b + 56, d.order);
    r.referenced = load64(b + 72, d.order);
    r.compressed = load64(b + 80, d.order);
    r.uncompressed = load64(b + 88, d.order);
    r.unique = load64(b + 96, d.order);
    r.guid = load64(b + 112, d.order);
    r.flags = load64(b + 120, d.order);
    // The whole record is in the dnode block's order, block pointer included (S18 §2).
    auto bp = format::decodeBlockPointer(std::span<const uint8_t, format::kBlockPointerSize>(b + 128, format::kBlockPointerSize),
                                         d.order);
    if (!bp) return bp.error();
    r.rootBp = *bp;
    return r;
}

} // namespace

const char* datasetKindName(DatasetKind k) {
    switch (k) {
    case DatasetKind::Filesystem: return "filesystem";
    case DatasetKind::Volume: return "volume";
    case DatasetKind::Snapshot: return "snapshot";
    }
    return "?";
}

uint64_t PoolView::txg() const { return m_reader->uberblock().txg; }

Result<zap::Zap> PoolView::zapObject(uint64_t object) {
    auto dn = m_mos->dnode(object);
    if (!dn) return dn.error();
    return zap::Zap::open(std::move(*dn));
}

Result<std::unique_ptr<PoolView>> PoolView::open(std::unique_ptr<pool::PoolReader> reader) {
    std::unique_ptr<PoolView> v(new PoolView());
    v->m_reader = std::move(reader);
    v->m_name = v->m_reader->name();
    v->m_guid = v->m_reader->guid();
    v->m_blocks = std::make_unique<dmu::BlockReader>(*v->m_reader);
    v->m_blocks->enableCache(v->m_guid, v->m_name);   // the ARC (cache/arc.h)

    // S08 §6.3 steps 2–3: the MOS and its object directory.
    auto mos = dmu::ObjectSet::open(*v->m_blocks, v->m_reader->uberblock().rootBp);
    if (!mos) return mos.error();
    v->m_mos = std::move(*mos);
    auto dir = v->zapObject(kObjectDirectory);
    if (!dir) return dir.error();

    // Step 4: the configuration (packed nvlist, S08 §3.4 / §6.1).
    auto cfgObj = dir->lookupUint64("config");
    if (!cfgObj) return makeError(UZFS_ECORRUPT, "object directory has no config entry");
    auto cfgDn = v->m_mos->dnode(*cfgObj);
    if (!cfgDn) return cfgDn.error();
    if (cfgDn->info().bonus.size() < 8) return makeError(UZFS_ECORRUPT, "config object has no size");
    uint64_t packed = load64(cfgDn->info().bonus.data(), cfgDn->info().order);
    auto bytes = cfgDn->read(0, packed);
    if (!bytes) return bytes.error();
    auto cfg = codec::nvUnpack(*bytes);
    if (!cfg) return cfg.error();
    v->m_config = std::move(*cfg);
    v->m_version = v->m_config.getUint64("version").value_or(0);
    if (auto n = v->m_config.getString("name")) v->m_name = *n;

    // Step 7: features (S03 §7), for pools of version 5000.
    std::set<std::string> labelFeatures;
    if (const NvList* f = v->m_reader->labelConfig().getNvList("features_for_read"))
        for (const auto& p : f->pairs()) labelFeatures.insert(p.name);
    std::map<std::string, uint64_t> forRead, forWrite;
    if (v->m_version == 5000) {
        for (auto [entry, target] : {std::pair{"features_for_read", &forRead}, std::pair{"features_for_write", &forWrite}}) {
            auto obj = dir->lookupUint64(entry);
            if (!obj) return makeError(UZFS_ECORRUPT, std::string("object directory has no ") + entry);
            auto z = v->zapObject(*obj);
            if (!z) return z.error();
            auto r = z->forEach([&](const zap::ZapEntry& e) {
                (*target)[e.name] = e.values.empty() ? 0 : e.values[0];
                return true;
            });
            if (!r) return r.error();
        }
    }
    v->m_featureCheck = codec::checkImport(labelFeatures, forRead, forWrite);
    for (const auto* m : {&forRead, &forWrite})
        for (const auto& [guid, ref] : *m) {
            const auto* info = codec::featureByGuid(guid);
            v->m_features[info ? std::string(info->name) : guid] = ref;
        }
    if (v->m_featureCheck.mode == codec::ImportMode::Refuse) {
        std::string list;
        for (const auto& g : v->m_featureCheck.unsupportedForRead) list += (list.empty() ? "" : ", ") + g;
        return makeError(UZFS_EFEATURE, "pool uses features this library cannot read: " + list);
    }

    // Step 8: the DSL root and the $ORIGIN snapshot (S18 §4.4).
    auto root = dir->lookupUint64("root_dataset");
    if (!root) return makeError(UZFS_ECORRUPT, "object directory has no root_dataset");
    v->m_rootDir = *root;
    if (auto rootDn = v->m_mos->dnode(v->m_rootDir); rootDn) {
        if (auto rd = readDir(rootDn->info()); rd) {
            if (auto children = v->zapObject(rd->childMap); children) {
                if (auto originDir = children->lookupUint64("$ORIGIN"); originDir) {
                    if (auto odn = v->m_mos->dnode(*originDir); odn) {
                        if (auto od = readDir(odn->info()); od && od->headDataset) {
                            if (auto hdn = v->m_mos->dnode(od->headDataset); hdn)
                                if (auto h = readDataset(hdn->info()); h) v->m_originSnapshot = h->prevSnap;
                        }
                    }
                }
            }
        } else {
            return rd.error();
        }
    } else {
        return rootDn.error();
    }
    return v;
}

Result<DatasetInfo> PoolView::describe(uint64_t dsObj, const std::string& name, bool snapshot) {
    auto dn = m_mos->dnode(dsObj);
    if (!dn) return dn.error();
    auto ds = readDataset(dn->info());
    if (!ds) return ds.error();
    auto dirDn = m_mos->dnode(ds->directory);
    if (!dirDn) return dirDn.error();
    auto dir = readDir(dirDn->info());
    if (!dir) return dir.error();

    DatasetInfo info;
    info.name = name;
    info.object = dsObj;
    info.directory = ds->directory;
    info.referenced = ds->referenced;
    info.compressed = ds->compressed;
    info.uncompressed = ds->uncompressed;
    info.creationTime = ds->creationTime;
    info.creationTxg = ds->creationTxg;
    info.guid = ds->guid;
    info.inconsistent = ds->flags & 1;
    info.used = snapshot ? ds->unique : dir->used;   // S18 §5.4

    // Kind from the object-set type of the root block pointer (S18 §4.5).
    uint64_t osType = kObjsetTypeFilesystem;
    std::unique_ptr<dmu::ObjectSet> os;
    if (!ds->rootBp.isHole()) {
        auto o = dmu::ObjectSet::open(*m_blocks, ds->rootBp);
        if (!o) return o.error();
        osType = (*o)->type();
        os = std::move(*o);
    }
    if (snapshot) {
        info.kind = DatasetKind::Snapshot;
        info.volumeSnapshot = osType == kObjsetTypeVolume;
    } else {
        info.kind = osType == kObjsetTypeVolume ? DatasetKind::Volume : DatasetKind::Filesystem;
    }
    if (osType == kObjsetTypeVolume && os) {
        if (auto data = os->dnode(kVolumeDataObject); data) info.volblocksize = data->info().dataBlockSize;
        if (auto zdn = os->dnode(kVolumeZapObject); zdn)
            if (auto z = zap::Zap::open(std::move(*zdn)); z)
                if (auto size = z->lookupUint64("size"); size) info.volsize = *size;
    }
    // A clone's origin (S18 §4.4: origin ≠ 0 and ≠ $ORIGIN@$ORIGIN).
    if (!snapshot && dir->origin != 0 && dir->origin != m_originSnapshot) info.originObject = dir->origin;
    return info;
}

Result<void> PoolView::walk(uint64_t dirObj, const std::string& name, std::vector<DatasetInfo>& out) {
    // S18 §6.2.
    auto dn = m_mos->dnode(dirObj);
    if (!dn) return dn.error();
    auto dir = readDir(dn->info());
    if (!dir) return dir.error();
    if (dir->headDataset) {
        auto head = describe(dir->headDataset, name, false);
        if (!head) return head.error();
        out.push_back(*head);
        auto hdn = m_mos->dnode(dir->headDataset);
        if (!hdn) return hdn.error();
        auto hrec = readDataset(hdn->info());
        if (!hrec) return hrec.error();
        if (hrec->snapMap) {
            auto snaps = zapObject(hrec->snapMap);
            if (!snaps) return snaps.error();
            std::vector<std::pair<std::string, uint64_t>> list;
            auto r = snaps->forEach([&](const zap::ZapEntry& e) {
                if (!e.values.empty()) list.emplace_back(e.name, e.values[0]);
                return true;
            });
            if (!r) return r.error();
            std::sort(list.begin(), list.end());
            for (const auto& [snapName, obj] : list) {
                auto s = describe(obj, name + "@" + snapName, true);
                if (!s) return s.error();
                out.push_back(*s);
            }
        }
    }
    if (dir->childMap) {
        auto children = zapObject(dir->childMap);
        if (!children) return children.error();
        std::vector<std::pair<std::string, uint64_t>> list;
        auto r = children->forEach([&](const zap::ZapEntry& e) {
            if (!e.name.empty() && e.name[0] != '$' && e.name[0] != '%' && !e.values.empty())
                list.emplace_back(e.name, e.values[0]);
            return true;
        });
        if (!r) return r.error();
        std::sort(list.begin(), list.end());
        for (const auto& [childName, obj] : list) {
            auto w = walk(obj, name + "/" + childName, out);
            if (!w) return w;
        }
    }
    return {};
}

Result<std::vector<DatasetInfo>> PoolView::datasets() {
    std::vector<DatasetInfo> out;
    auto r = walk(m_rootDir, m_name, out);
    if (!r) return r.error();
    // A clone's origin is named after the walk: the snapshot's full name (S18 §6.1).
    std::map<uint64_t, std::string> names;
    for (const auto& d : out) names[d.object] = d.name;
    for (auto& d : out)
        if (d.originObject) d.origin = names.count(d.originObject) ? names[d.originObject] : std::to_string(d.originObject);
    return out;
}

Result<DatasetInfo> PoolView::dataset(const std::string& name) {
    auto all = datasets();
    if (!all) return all.error();
    for (const auto& d : *all)
        if (d.name == name) return d;
    return makeError(UZFS_ENOENT, "no dataset " + name);
}

Result<std::unique_ptr<VolumeReader>> PoolView::openVolume(const std::string& name) {
    auto info = dataset(name);
    if (!info) return info.error();
    bool isVolume = info->kind == DatasetKind::Volume || (info->kind == DatasetKind::Snapshot && info->volumeSnapshot);
    if (!isVolume) return makeError(UZFS_EINVAL, name + " is not a volume");
    if (info->inconsistent) return makeError(UZFS_EBUSY, name + " is being received");
    auto dn = m_mos->dnode(info->object);
    if (!dn) return dn.error();
    auto ds = readDataset(dn->info());
    if (!ds) return ds.error();
    auto os = dmu::ObjectSet::open(*m_blocks, ds->rootBp);
    if (!os) return os.error();
    if ((*os)->type() != kObjsetTypeVolume) return makeError(UZFS_ECORRUPT, name + ": object set is not a volume");
    (*os)->setCacheHints(cacheHints(*info));
    auto data = (*os)->dnode(kVolumeDataObject);   // S12 §5.1
    if (!data) return data.error();
    if (data->info().type != kVolumeDataType) return makeError(UZFS_ECORRUPT, name + ": object 1 is not volume data");
    uint64_t size = info->volsize, bs = data->info().dataBlockSize;
    if (size == 0 || bs == 0 || size % bs != 0) return makeError(UZFS_ECORRUPT, name + ": invalid size or block size");
    auto vr = std::unique_ptr<VolumeReader>(new VolumeReader(std::move(*os), std::move(*data), size, bs));
    return vr;
}

// primarycache, secondarycache and prefetch of a dataset (S20); the
// defaults (all) when a value cannot be read.
cache::CacheHints PoolView::cacheHints(const DatasetInfo& info) {
    cache::CacheHints h;
    auto mos = props::readerFor(*this);
    auto pc = props::contextFor(*this, *mos);
    if (!pc) return h;
    props::DatasetRef ref;
    ref.name = info.name;
    ref.dirObj = info.directory;
    ref.dsObj = info.object;
    ref.snapshot = info.kind == DatasetKind::Snapshot;
    ref.volume = info.kind == DatasetKind::Volume || info.volumeSnapshot;
    auto get = [&](const char* n, cache::Policy& out) {
        auto L = props::lookupProperty(*mos, *pc, ref, n, true);
        if (L && L->found && !L->value.isString) out = cache::policyFromValue(L->value.num);
    };
    get("primarycache", h.primary);
    get("secondarycache", h.secondary);
    get("prefetch", h.prefetch);
    return h;
}

Result<void> VolumeReader::read(uint64_t offset, std::span<uint8_t> out) {
    // S12 §5.2–5.3: same offsets in the data object; holes and blocks past
    // the object's last block read as zeros; never past the volume size.
    if (offset > m_size || out.size() > m_size - offset) return makeError(UZFS_EINVAL, "read past the end of the volume");
    uint64_t objectEnd = m_data.info().logicalSize();
    uint64_t inObject = offset >= objectEnd ? 0 : std::min<uint64_t>(out.size(), objectEnd - offset);
    if (inObject) {
        auto r = m_data.read(offset, out.first(inObject));
        if (!r) return r;
    }
    std::fill(out.begin() + inObject, out.end(), 0);
    return {};
}

} // namespace userzfs::dsl
