// property_writer.cpp — WritablePool members for properties: zfs get / set /
// inherit (S20 §6.1–§6.13), quota and reservation accounting (§6.8, §6.9;
// S16 §5.9), volume size and automatic reservation (§6.11), writer policy
// from property values (§6.15), per-dataset feature activation (S18 §6.8,
// S03 §5.4), pool properties (§6.14) and feature enable / upgrade (S03 §5.1).

#include <ctime>
#include "writable_pool.h"

#include "../codec/compress.h"
#include "../codec/checksum.h"
#include "../codec/features.h"
#include "../zap/zap.h"
#include "../zap/zap_writer.h"

#include <algorithm>
#include <cstdlib>
#include <random>
#include <set>

namespace userzfs::dsl {

using props::Cls;
using props::Kind;
using props::PropDef;
using props::PropValue;
using props::Value;

namespace {

constexpr uint64_t kObjectDirectory = 1;
constexpr uint8_t kTypeExtended = 196;      // S18 §3.4
const std::string kSnapshotsChanged = "com.ixsystems:snapshots_changed";   // S18 3.4
constexpr uint8_t kTypePoolProps = 31;      // S08 §3.5
constexpr uint8_t kTypeFeatureZap = 196;    // S03 §4
constexpr uint64_t kNone64 = UINT64_MAX;
constexpr size_t kMaxStringValue = 8191;    // S20 §3.2 (pool version >= 16)
// Q1: suffixed entries must fit the 255-byte ZAP name limit.
constexpr size_t kMaxUserName = 255 - std::char_traits<char>::length("$inherit") - 1;

Result<zap::Zap> openZap(write::ObjectWriter& os, uint64_t obj) {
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
    opts.maxMicroBlock = zap::kMosMicroMaxBlock;
    return zap::Zap::open(std::move(fetch), bs, opts);
}

Result<props::ZapMap> zapMapOf(write::ObjectWriter& os, uint64_t obj) {
    auto z = openZap(os, obj);
    if (!z) return z.error();
    props::ZapMap m;
    auto r = z->forEach([&](const zap::ZapEntry& e) {
        Value v;
        if (e.intSize == 1) {
            v.isString = true;
            v.str = e.valueString();
            while (!v.str.empty() && v.str.back() == '\0') v.str.pop_back();
        } else {
            v.num = e.values.empty() ? 0 : e.values[0];
        }
        m[e.name] = std::move(v);
        return true;
    });
    if (!r) return r.error();
    return m;
}

Result<void> removeIfPresent(write::ObjectWriter& os, uint64_t zapObj, const std::string& name) {
    auto r = zap::ZapWriter(os, zapObj).remove(name);
    if (!r && r.error().code != UZFS_ENOENT) return r;
    return {};
}

std::string signedText(uint64_t v) { return std::to_string(static_cast<int64_t>(v)); }

bool isPow2(uint64_t v) { return v && !(v & (v - 1)); }

// $iuv cases (S20 §3.2).
bool iuvValue(std::string_view prop, uint64_t v) {
    if (prop == "redundant_metadata") return v == 2 || v == 3;
    if (prop == "snapdir") return v == 2;
    return false;
}

// Properties whose change has accounting or record effects (S20 §6.8, §6.9).
bool spaceProperty(std::string_view n) {
    return n == "quota" || n == "reservation" || n == "refquota" || n == "refreservation";
}

uint64_t randomGuid() {
    static std::mt19937_64 rng{std::random_device{}() ^ (uint64_t(std::random_device{}()) << 32)};
    uint64_t v;
    do v = rng(); while (v == 0);
    return v;
}

} // namespace

// ---------------------------------------------------------------------------
// The MOS reader of the property engine (dirty state included)

class WritablePool::PropMos final : public props::MosReader {
public:
    explicit PropMos(WritablePool& p) : m_p(p) {}
    Result<DirRecord> dir(uint64_t obj) override { return m_p.dir(obj); }
    Result<DatasetRecord> ds(uint64_t obj) override { return m_p.ds(obj); }
    Result<props::ZapMap> zap(uint64_t obj) override { return zapMapOf(*m_p.m_mos, obj); }
    Result<uint8_t> objectType(uint64_t obj) override {
        auto i = m_p.m_mos->info(obj);
        if (!i) return i.error();
        return i->type;
    }
    Result<uint64_t> deadlistUsed(uint64_t obj) override {
        auto b = m_p.m_mos->bonus(obj);
        if (!b) return b.error();
        if (b->size() < 8) return makeError(UZFS_ECORRUPT, "deadlist header too short");
        return codec::load64(b->data(), m_p.m_mos->order());
    }

private:
    WritablePool& m_p;
};

props::PoolContext WritablePool::propContext() {
    props::PoolContext pc;
    pc.poolName = m_name;
    pc.rootDir = m_rootDir;
    pc.originSnap = m_originSnap;
    pc.dirNames[m_rootDir] = m_name;
    for (auto& [n, d] : m_datasets) {
        pc.dsNames[d->dsObj] = n;
        if (!d->snapshot) pc.dirNames[d->dirObj] = n;
    }
    pc.haveSpace = true;
    uint64_t rootUsed = 0;
    if (auto r = dir(m_rootDir)) rootUsed = r->used;
    pc.adjustedPoolSize = availableBytes() + rootUsed;
    pc.zplValue = [this](uint64_t dsObj, const std::string& prop) { return zplPropertyLocked(dsObj, prop); };   // writable_fs.cpp
    return pc;
}

props::DatasetRef WritablePool::propRef(Dataset& d) {
    props::DatasetRef r;
    r.name = d.name;
    r.dirObj = d.dirObj;
    r.dsObj = d.dsObj;
    r.snapshot = d.snapshot;
    r.volume = d.objsetType == dmu::kObjsetTypeZvol;
    if (r.volume) {
        if (auto os = objsetFor(d)) {
            if (auto info = (*os)->info(1)) r.volblocksize = info->dataBlockSize;
            if (auto z = zapMapOf(**os, 2))
                if (auto it = z->find("size"); it != z->end()) r.volsize = it->second.num;
        }
    }
    return r;
}

Result<void> WritablePool::logPropertyChange(const std::string& op, const std::string& text, const std::string& dsname,
                                             uint64_t dsid) {
    // S20 §6.13 / §6.14: one internal record per change, in the same txg.
    return logInternalLocked(op, text, dsname, dsid);
}

// ---------------------------------------------------------------------------
// Features (S03 §5)

bool WritablePool::featureEnabled(const std::string& name) const {
    const auto* info = codec::featureByName(name);
    return info && m_features.count(std::string(info->guid));
}

std::vector<std::pair<std::string, std::string>> WritablePool::featureStates() {
    std::lock_guard<std::mutex> lock(m_mutex);
    std::vector<std::pair<std::string, std::string>> out;
    for (const auto& f : codec::featureTable()) {
        auto it = m_features.find(std::string(f.guid));
        out.emplace_back(std::string(f.name), it == m_features.end() ? "disabled" : it->second.refcount ? "active" : "enabled");
    }
    return out;
}

Result<void> WritablePool::enableFeatureLocked(const std::string& name, std::vector<std::string>& enabled) {
    const auto* info = codec::featureByName(name);
    if (!info) return makeError(UZFS_EINVAL, "unknown feature '" + name + "'");
    const std::string guid(info->guid);
    if (m_features.count(guid)) return {};   // 5.1 step 1
    for (auto dep : info->depends)          // step 2
        if (auto r = enableFeatureLocked(std::string(dep), enabled); !r) return r;
    // S03 §10.3 / §8: enabling head_errlog converts a classic error log;
    // only empty logs are accepted here (nothing to convert).
    if (name == "head_errlog")
        for (const char* e : {"errlog_last", "errlog_scrub"})
            if (auto obj = zapLookup(kObjectDirectory, e); obj && *obj) {
                uint64_t n = 0;
                if (auto r = zapForEach(*obj, [&](const std::string&, uint64_t) { ++n; }); !r) return r;
                if (n) return makeError(UZFS_ENOTSUP, "enabling head_errlog needs the error log converted (S22); clear the pool's errors first");
            }
    for (const char* e : {"features_for_read", "features_for_write"}) {
        uint64_t& member = std::string(e) == "features_for_read" ? m_featuresForRead : m_featuresForWrite;
        if (!member) {
            auto obj = zapLookup(kObjectDirectory, e);
            if (!obj) return makeError(UZFS_ECORRUPT, std::string("object directory has no ") + e);
            member = *obj;
        }
    }
    auto desc = zapLookup(kObjectDirectory, "feature_descriptions");
    if (!desc) return makeError(UZFS_ECORRUPT, "object directory has no feature_descriptions");
    // Step 3: libuserzfs writes its own wording (S03 §4).
    if (auto r = zap::ZapWriter(*m_mos, *desc).setString(guid, "Feature " + std::string(info->name) + " (enabled by userzfs)"); !r)
        return r;
    // Step 4.
    const bool forRead = !(info->flags & codec::kFeatureReadOnlyCompat);
    const uint64_t ref = (info->flags & codec::kFeatureActivateOnEnable) ? 1 : 0;
    if (auto r = zap::ZapWriter(*m_mos, forRead ? m_featuresForRead : m_featuresForWrite).setUint64(guid, ref); !r) return r;
    m_features[guid] = FeatureState{ref, forRead};
    // Step 5: the enabling txg, once enabled_txg is enabled (itself included).
    if (featureEnabled("enabled_txg")) {
        auto fet = zapLookup(kObjectDirectory, "feature_enabled_txg");
        uint64_t fetObj = 0;
        if (fet) {
            fetObj = *fet;
        } else {
            auto z = zap::ZapWriter::create(*m_mos, kTypeFeatureZap);
            if (!z) return z.error();
            fetObj = *z;
            if (auto r = zap::ZapWriter(*m_mos, kObjectDirectory).setUint64("feature_enabled_txg", fetObj); !r) return r;
        }
        if (auto r = zap::ZapWriter(*m_mos, fetObj).setUint64(guid, m_openTxg); !r) return r;
        if (auto r = featureAdd("enabled_txg", 1); !r) return r;
    }
    // Step 6: a MOS feature active from now on changes the label list.
    if ((info->flags & codec::kFeatureMos) && ref) m_configDirty = true;
    m_adminDirty = true;
    enabled.push_back(name);
    // History: one record per feature (S20 §6.14).
    if (auto r = logPropertyChange("set", "feature@" + name + "=enabled", "", 0); !r) return r;
    return {};
}

Result<std::vector<std::string>> WritablePool::upgradeFeatures() {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_exported) return makeError(UZFS_ESTATE, "pool was exported");
    // S03 §9: a compatibility setting limits "enable all".
    std::string compat = m_config.getString("compatibility").value_or("off");
    if (compat == "legacy") return std::vector<std::string>{};
    if (!compat.empty() && compat != "off")
        return makeError(UZFS_ENOTSUP, "compatibility '" + compat + "': compatibility files are not supported yet");
    std::vector<std::string> enabled;
    for (const auto& f : codec::featureTable()) {
        if (f.flags & codec::kFeatureNoUpgrade) continue;
        if (auto r = enableFeatureLocked(std::string(f.name), enabled); !r) return r.error();
    }
    if (auto r = refreshPolicies(); !r) return r.error();
    if (auto r = syncLocked(); !r) return r.error();
    return enabled;
}

// ---------------------------------------------------------------------------
// Per-dataset features (S03 §5.4, S18 §3.4, §6.8)

Result<std::map<std::string, uint64_t>> WritablePool::datasetFeatureEntries(uint64_t dsObj) {
    std::map<std::string, uint64_t> out;
    auto info = m_mos->info(dsObj);
    if (!info) return info.error();
    if (info->type != kTypeExtended) return out;
    auto z = zapMapOf(*m_mos, dsObj);
    if (!z) return z.error();
    for (const auto& [k, v] : *z) {
        const auto* f = codec::featureByGuid(k);
        if (f && (f->flags & codec::kFeaturePerDataset)) out[k] = v.num;
    }
    return out;
}

bool WritablePool::extendedObjectHandled(uint64_t obj) {
    // Extended datasets whose entries are all per-dataset features of
    // boolean type are kept consistent by copy/drop/match below; extended
    // directories whose only entry is snapshots_changed by
    // touchSnapshotsChanged().
    auto info = m_mos->info(obj);
    if (!info || info->type != kTypeExtended) return false;
    if (info->bonusType == kTypeDslDir) {
        auto z = zapMapOf(*m_mos, obj);
        if (!z) return false;
        for (const auto& [k, v] : *z)
            if (k != kSnapshotsChanged) return false;
        return true;
    }
    if (info->bonusType != kTypeDslDataset) return false;
    auto z = zapMapOf(*m_mos, obj);
    if (!z) return false;
    for (const auto& [k, v] : *z) {
        const auto* f = codec::featureByGuid(k);
        if (!f || !(f->flags & codec::kFeaturePerDataset) || f->type != codec::FeatureType::Boolean) return false;
    }
    return true;
}

Result<void> WritablePool::touchSnapshotsChanged(uint64_t dirObj) {
    // S18 §6.10 (extensible_dataset row), §6.12.3 step 4, §6.16.8, §6.19:
    // while extensible_dataset is enabled, every snapshot create, destroy
    // or rename sets the directory's snapshots_changed to the current time,
    // extending the directory first (which adds 1 to the feature).
    if (!featureEnabled("extensible_dataset")) return {};
    auto info = m_mos->info(dirObj);
    if (!info) return info.error();
    if (info->type != kTypeExtended) {
        if (auto r = m_mos->setObjectType(dirObj, kTypeExtended); !r) return r;
        if (auto r = zap::ZapWriter::createAt(*m_mos, dirObj, kTypeExtended); !r) return r;
        if (auto r = featureAdd("extensible_dataset", 1); !r) return r;
    }
    timespec ts{};
    clock_gettime(CLOCK_REALTIME, &ts);
    const uint64_t v[2] = {uint64_t(ts.tv_sec), uint64_t(ts.tv_nsec)};
    return zap::ZapWriter(*m_mos, dirObj).setArray(kSnapshotsChanged, 8, v);
}

Result<void> WritablePool::releaseExtendedDir(uint64_t dirObj) {
    // The directory is about to be freed: its extension counted 1.
    auto info = m_mos->info(dirObj);
    if (!info) return info.error();
    if (info->type != kTypeExtended) return {};
    return featureAdd("extensible_dataset", -1);
}

Result<void> WritablePool::activateDatasetFeature(uint64_t dsObj, const std::string& feature) {
    const auto* f = codec::featureByName(feature);
    if (!f) return makeError(UZFS_EINVAL, "unknown feature " + feature);
    if (!featureEnabled(feature)) return makeError(UZFS_EFEATURE, "feature " + feature + " is not enabled");
    auto info = m_mos->info(dsObj);
    if (!info) return info.error();
    if (info->type != kTypeExtended) {
        if (!featureEnabled("extensible_dataset")) return makeError(UZFS_EFEATURE, "feature extensible_dataset is not enabled");
        if (auto r = m_mos->setObjectType(dsObj, kTypeExtended); !r) return r;
        if (auto r = zap::ZapWriter::createAt(*m_mos, dsObj, kTypeExtended); !r) return r;
        if (auto r = featureAdd("extensible_dataset", 1); !r) return r;
    } else if (auto z = zapMapOf(*m_mos, dsObj); z && z->count(std::string(f->guid))) {
        return {};
    }
    if (auto r = zap::ZapWriter(*m_mos, dsObj).setUint64(std::string(f->guid), 0); !r) return r;
    if (auto r = featureAdd(feature, 1); !r) return r;
    m_adminDirty = true;
    return {};
}

Result<void> WritablePool::copyDatasetFeatures(uint64_t fromDs, uint64_t toDs) {
    auto entries = datasetFeatureEntries(fromDs);
    if (!entries) return entries.error();
    for (const auto& [guid, v] : *entries) {
        const auto* f = codec::featureByGuid(guid);
        if (auto r = activateDatasetFeature(toDs, std::string(f->name)); !r) return r;
    }
    return {};
}

Result<void> WritablePool::dropDatasetFeatures(uint64_t dsObj) {
    // The object is about to be freed: each entry −1, the extension −1.
    auto info = m_mos->info(dsObj);
    if (!info) return info.error();
    if (info->type != kTypeExtended) return {};
    auto entries = datasetFeatureEntries(dsObj);
    if (!entries) return entries.error();
    for (const auto& [guid, v] : *entries) {
        const auto* f = codec::featureByGuid(guid);
        if (auto r = featureAdd(std::string(f->name), -1); !r) return r;
    }
    return featureAdd("extensible_dataset", -1);
}

Result<void> WritablePool::matchDatasetFeatures(uint64_t dsObj, uint64_t likeDs) {
    // S18 §6.14.2: the head's entries become exactly the snapshot's.
    auto mine = datasetFeatureEntries(dsObj);
    if (!mine) return mine.error();
    auto want = datasetFeatureEntries(likeDs);
    if (!want) return want.error();
    for (const auto& [guid, v] : *want)
        if (!mine->count(guid))
            if (auto r = activateDatasetFeature(dsObj, std::string(codec::featureByGuid(guid)->name)); !r) return r;
    for (const auto& [guid, v] : *mine)
        if (!want->count(guid)) {
            if (auto r = zap::ZapWriter(*m_mos, dsObj).remove(guid); !r) return r;
            if (auto r = featureAdd(std::string(codec::featureByGuid(guid)->name), -1); !r) return r;
        }
    return {};
}

Result<void> WritablePool::activateBornFeatures(Dataset& d) {
    // S18 §6.8: a block with sha512 or zstd born in the head activates the
    // feature for it at the end of its sync.
    const auto born = m_writer->takeBorn();
    if (d.snapshot) return {};
    if (born.checksum[uint8_t(codec::ChecksumAlgo::Sha512)] && featureEnabled("sha512"))
        if (auto r = activateDatasetFeature(d.dsObj, "sha512"); !r) return r;
    if (born.compression[uint8_t(codec::CompressAlgo::Zstd)] && featureEnabled("zstd_compress"))
        if (auto r = activateDatasetFeature(d.dsObj, "zstd_compress"); !r) return r;
    return {};
}

// ---------------------------------------------------------------------------
// Writer policy (S20 §6.15)

Result<void> WritablePool::applyDatasetPolicy(Dataset& d) {
    if (!d.os || d.snapshot) return {};
    PropMos mos(*this);
    auto pc = propContext();
    props::DatasetRef ref;
    ref.name = d.name;
    ref.dirObj = d.dirObj;
    ref.dsObj = d.dsObj;
    auto get = [&](const char* n) -> Result<uint64_t> {
        auto L = props::lookupProperty(mos, pc, ref, n, true);
        if (!L) return L.error();
        return L->value.isString ? props::find(n)->defNum : L->value.num;
    };
    auto ck = get("checksum");
    if (!ck) return ck.error();
    auto comp = get("compression");
    if (!comp) return comp.error();
    auto copies = get("copies");
    if (!copies) return copies.error();
    auto rm = get("redundant_metadata");
    if (!rm) return rm.error();
    auto p = d.os->policy();
    // primarycache / secondarycache / prefetch (S20): the cache policies.
    for (auto [name, field] : {std::pair{"primarycache", &p.cache.primary}, std::pair{"secondarycache", &p.cache.secondary},
                               std::pair{"prefetch", &p.cache.prefetch}}) {
        auto v = get(name);
        if (!v) return v.error();
        *field = cache::policyFromValue(*v);
    }
    const uint8_t onAlgo = uint8_t(codec::resolveCompressOn(featureEnabled("lz4_compress")));
    // checksum: on = fletcher4; algorithms this writer cannot compute or
    // whose feature is not enabled fall back to fletcher4 (S03 §10.3).
    uint8_t c = uint8_t(*ck);
    const codec::ChecksumInfo* ci = codec::checksumInfo(c);
    if (c == 1 || !ci || !ci->implemented || ci->embedded || ci->salted || (c == 11 && !featureEnabled("sha512")))
        c = uint8_t(codec::ChecksumAlgo::Fletcher4);
    p.checksum = c;
    // compression: on resolves by S04 §6; zstd needs its feature.
    uint8_t algo = props::compressionAlgorithm(*comp), level = props::compressionLevel(*comp);
    if (algo == 1) algo = onAlgo;
    const codec::CompressInfo* ki = codec::compressInfo(algo);
    if (!ki || !ki->storedInBlockPointer || !ki->canCompress || (algo == 16 && !featureEnabled("zstd_compress")) ||
        (algo == 15 && !featureEnabled("lz4_compress"))) {
        algo = uint8_t(codec::CompressAlgo::Off);
        level = 0;
    }
    p.dataCompression = algo;
    p.dataCompressionLevel = algo == 16 ? level : 0;
    p.metadataCompression = onAlgo;
    // copies and redundant_metadata.
    const int n = int(std::clamp<uint64_t>(*copies, 1, 3));
    p.dataCopies = n;
    p.redundantMetadata = int(std::min<uint64_t>(*rm, 3));
    p.metadataCopies = std::min(3, n + (*rm == 3 ? 0 : 1));
    p.holeBirth = featureActive("hole_birth");
    d.os->setPolicy(p);
    return {};
}

// The effective numeric value of a dataset property (S20 §6.1); index and
// number properties only.  Used by the file layer (writable_fs.cpp).
Result<uint64_t> WritablePool::propertyNumberLocked(Dataset& d, const std::string& name) {
    PropMos mos(*this);
    auto pc = propContext();
    props::DatasetRef ref = propRef(d);
    auto L = props::lookupProperty(mos, pc, ref, name, true);
    if (!L) return L.error();
    const auto* def = props::find(name);
    if (L->value.isString) return def ? def->defNum : uint64_t(0);
    return L->value.num;
}

Result<void> WritablePool::refreshPolicies() {
    m_limitCache.clear();
    ++m_propGeneration;   // filesystems re-read their properties (writable_fs.cpp)
    if (m_mos) {
        auto p = m_mos->policy();
        p.holeBirth = featureActive("hole_birth");
        m_mos->setPolicy(p);
    }
    for (auto& [n, d] : m_datasets)
        if (d->os)
            if (auto r = applyDatasetPolicy(*d); !r) return r;
    return {};
}

// ---------------------------------------------------------------------------
// Accounting helpers (S20 §6.8, §6.9; S16 §5.9.6)

uint64_t WritablePool::writeRoom(Dataset& d) {
    auto it = m_limitCache.find(d.serial);
    if (it == m_limitCache.end()) {
        uint64_t R = 0, Q = 0;
        if (auto dr = dir(d.dirObj); dr && dr->props)
            if (auto z = zapMapOf(*m_mos, dr->props)) {
                auto own = [&](const std::string& p) -> uint64_t {
                    if (auto x = z->find(p); x != z->end() && !x->second.isString) return x->second.num;
                    if (auto x = z->find(p + "$recvd"); x != z->end() && !x->second.isString) return x->second.num;
                    return 0;
                };
                R = own("refreservation");
                Q = own("refquota");
            }
        it = m_limitCache.emplace(d.serial, std::make_pair(R, Q)).first;
    }
    const auto [R, Q] = it->second;
    // A(D) of S20 §6.10 with P = the adjusted pool size.
    uint64_t rootUsed = 0;
    if (auto r = dir(m_rootDir)) rootUsed = r->used;
    props::PoolContext pc;
    pc.adjustedPoolSize = availableBytes() + rootUsed;
    PropMos mos(*this);
    auto a = props::availableToDir(mos, pc, d.dirObj);
    if (!a) return 0;
    uint64_t v = *a;
    auto H = ds(d.dsObj);
    if (!H) return 0;
    if (R > H->unique && v != UINT64_MAX) v += R - H->unique;
    if (Q) v = H->referenced < Q ? std::min(v, Q - H->referenced) : 0;
    return v;
}

uint64_t WritablePool::refreservationOf(uint64_t dirObj) {
    auto dr = dir(dirObj);
    if (!dr || !dr->props) return 0;
    auto z = zapMapOf(*m_mos, dr->props);
    if (!z) return 0;
    if (auto it = z->find("refreservation"); it != z->end() && !it->second.isString) return it->second.num;
    if (auto it = z->find("refreservation$recvd"); it != z->end() && !it->second.isString) return it->second.num;
    return 0;
}

Result<void> WritablePool::addDirUsed(uint64_t dirObj, int64_t delta, int bucket) {
    if (delta == 0) return {};
    auto d = dir(dirObj);
    if (!d) return d.error();
    uint64_t e0 = d->used;
    d->used += uint64_t(delta);
    if (d->flags & kDirFlagUsedBreakdown) d->breakdown[size_t(bucket)] += uint64_t(delta);
    if (auto r = putDir(dirObj, *d); !r) return r;
    uint64_t parent = d->parent, Q = d->reservation;
    while (parent) {
        const uint64_t after = e0 + uint64_t(delta);
        const int64_t d2 = int64_t(std::max(after, Q) - std::max(e0, Q));
        auto f = dir(parent);
        if (!f) return f.error();
        const uint64_t f0 = f->used;
        f->used += uint64_t(d2);
        if (f->flags & kDirFlagUsedBreakdown) {
            f->breakdown[kUsedByChildren] += uint64_t(delta);
            f->breakdown[kUsedByChildReserv] -= uint64_t(delta - d2);
        }
        if (auto r = putDir(parent, *f); !r) return r;
        e0 = f0;
        delta = d2;
        Q = f->reservation;
        parent = f->parent;
        if (delta == 0) break;
    }
    return {};
}

Result<void> WritablePool::refreservationUniqueChanged(uint64_t dirObj, uint64_t before, uint64_t after) {
    const uint64_t R = refreservationOf(dirObj);
    if (!R) return {};
    const int64_t delta = int64_t(R > after ? R - after : 0) - int64_t(R > before ? R - before : 0);
    return addDirUsed(dirObj, delta, kUsedByRefreserv);
}

Result<void> WritablePool::setReservationField(uint64_t dirObj, uint64_t v) {
    // S20 §6.8 writes: D.reservation = v; the parent is charged δ.
    auto d = dir(dirObj);
    if (!d) return d.error();
    const uint64_t u = d->used, R0 = d->reservation;
    const int64_t delta = int64_t(std::max(u, v)) - int64_t(std::max(u, R0));
    d->reservation = v;
    if (auto r = putDir(dirObj, *d); !r) return r;
    if (d->parent && delta)
        if (auto r = addDirUsed(d->parent, delta, kUsedByChildReserv); !r) return r;
    return {};
}

// ---------------------------------------------------------------------------
// zfs get

Result<std::vector<PropValue>> WritablePool::getProperties(const std::string& dataset, const std::vector<std::string>& names) {
    std::lock_guard<std::mutex> lock(m_mutex);
    Dataset* d = findDataset(dataset);
    if (!d) return makeError(UZFS_ENOENT, "dataset does not exist: " + dataset);
    // S37 names (userquota@…, userused@…) are answered by the file layer.
    std::vector<std::string> rest;
    std::vector<props::PropValue> quotaValues;
    for (const auto& n : names) {
        if (auto q = quotaPropertyGetLocked(*d, n)) {
            if (!*q) return q->error();
            quotaValues.push_back(**q);
        } else {
            rest.push_back(n);
        }
    }
    if (rest.empty() && !names.empty()) return quotaValues;
    PropMos mos(*this);
    auto ref = propRef(*d);
    auto out = props::getDatasetProperties(mos, propContext(), ref, rest);
    if (!out) return out;
    out->insert(out->end(), quotaValues.begin(), quotaValues.end());
    return out;
}

// ---------------------------------------------------------------------------
// zfs set (S20 §6.2, §6.6–§6.12)

namespace {

struct Change {
    std::string name;            // canonical or user property name
    const PropDef* def = nullptr;
    Value value;
    std::string given;           // the text as given (history of strings)
};

} // namespace

Result<void> WritablePool::setPropertiesLocked(Dataset& d, const std::vector<std::pair<std::string, std::string>>& values) {
    if (m_exported) return makeError(UZFS_ESTATE, "pool was exported");
    PropMos mos(*this);
    auto pc = propContext();
    auto ref = propRef(d);
    const uint8_t type = d.snapshot ? props::kSnap : ref.volume ? props::kVol : props::kFs;
    auto lookup = [&](const std::string& n, bool inh) -> Result<props::Lookup> {
        return props::lookupProperty(mos, pc, ref, n, inh);
    };
    auto effNum = [&](const std::string& n) -> Result<uint64_t> {
        const PropDef* def = props::find(n);
        auto L = lookup(n, def->cls == Cls::Inherit || def->cls == Cls::Once);
        if (!L) return L.error();
        return L->value.isString ? def->defNum : L->value.num;
    };

    // 1. Parse and validate everything (S20 §6.6).
    std::vector<Change> changes;
    bool setsRefreserv = false;
    std::optional<uint64_t> newVolsize;
    for (const auto& [rawName, text] : values) {
        Change c;
        c.given = text;
        if (props::isUserPropertyName(rawName)) {
            if (rawName.size() > kMaxUserName)
                return makeError(UZFS_EINVAL, "user property names are limited to " + std::to_string(kMaxUserName) + " bytes");
            if (text.size() > kMaxStringValue) return makeError(UZFS_EINVAL, rawName + ": value longer than 8191 bytes");
            c.name = rawName;
            c.value.isString = true;
            c.value.str = text;
            changes.push_back(std::move(c));
            continue;
        }
        if (props::isReservedQueryName(rawName))
            return makeError(UZFS_ENOTSUP, "'" + rawName + "': user, group and project quotas are not supported yet (S37)");
        const PropDef* def = props::find(rawName);
        if (!def) return makeError(UZFS_EINVAL, "invalid property '" + rawName + "'");
        c.def = def;
        c.name = std::string(def->name);
        if (d.snapshot) return makeError(UZFS_EINVAL, "'" + c.name + "': only user properties can be set on snapshots");
        if (!(def->types & type))
            return makeError(UZFS_EINVAL, "'" + c.name + "' does not apply to datasets of this type");
        if (def->cls == Cls::ReadOnly || !def->settable) {
            if (def->cls == Cls::Once) return makeError(UZFS_EINVAL, "'" + c.name + "' can only be set at creation");
            return makeError(UZFS_EINVAL, "'" + c.name + "' is read-only");
        }
        if (c.name == "refreservation" && text == "auto") {
            if (!ref.volume) return makeError(UZFS_EINVAL, "refreservation=auto is only valid for volumes");
            c.value.num = UINT64_MAX;   // resolved below, with the volume size of this request
            changes.push_back(std::move(c));
            setsRefreserv = true;
            continue;
        }
        auto v = props::parseValue(*def, text);
        if (!v) return v.error();
        c.value = *v;
        const std::string& n = c.name;
        const uint64_t x = c.value.num;
        if (def->kind == Kind::String && c.value.str.size() > kMaxStringValue)
            return makeError(UZFS_EINVAL, n + ": value longer than 8191 bytes");
        if (n == "checksum") {
            if (x == 11 && !featureEnabled("sha512")) return makeError(UZFS_EFEATURE, "checksum=sha512 needs feature sha512 enabled");
            if (x == 12 || x == 13 || x == 14) {
                const char* f = x == 12 ? "skein" : x == 13 ? "edonr" : "blake3";
                if (!featureEnabled(f)) return makeError(UZFS_EFEATURE, "checksum=" + std::string(f) + " needs feature " + f + " enabled");
                return makeError(UZFS_ENOTSUP, "checksum=" + std::string(f) + " is not supported by this writer (S02)");
            }
        } else if (n == "compression") {
            const uint8_t a = props::compressionAlgorithm(x);
            if (a == 15 && !featureEnabled("lz4_compress")) return makeError(UZFS_EFEATURE, "compression=lz4 needs feature lz4_compress enabled");
            if (a == 16) {
                if (!featureEnabled("zstd_compress")) return makeError(UZFS_EFEATURE, "compression=zstd needs feature zstd_compress enabled");
                if (!codec::compressInfo(16)->canCompress) return makeError(UZFS_ENOTSUP, "zstd compression is not available in this build");
            }
        } else if (n == "dedup") {
            if (x != 2) return makeError(UZFS_ENOTSUP, "dedup is not supported yet (S25)");
        } else if (n == "recordsize") {
            const uint64_t max = featureEnabled("large_blocks") ? 16777216 : 131072;
            if (!isPow2(x) || x < 512 || x > 16777216) return makeError(UZFS_EINVAL, "recordsize must be a power of two from 512 to 16M");
            if (x > max) return makeError(UZFS_EFEATURE, "recordsize above 128K needs feature large_blocks enabled");
        } else if (n == "dnodesize") {
            if (x != 0 && !featureEnabled("large_dnode")) return makeError(UZFS_EFEATURE, "dnodesize other than legacy needs feature large_dnode enabled");
        } else if (n == "filesystem_limit" || n == "snapshot_limit") {
            if (x != kNone64)
                return makeError(UZFS_ENOTSUP, n + ": limits need filesystem and snapshot counting (S20 §6.12), not supported yet");
        } else if (n == "longname") {
            if (x == 1 && !featureEnabled("longname")) return makeError(UZFS_EFEATURE, "longname=on needs feature longname enabled");
        } else if (n == "sharesmb") {
            return makeError(UZFS_ENOTSUP, "sharesmb needs the filesystem version (S33), which is not read yet");
        } else if (n == "keylocation") {
            return makeError(UZFS_EINVAL, "keylocation can only be set on an encryption root");
        } else if (n == "mountpoint") {
            const std::string& s = c.value.str;
            if (!(s == "legacy" || s == "none" || (!s.empty() && s[0] == '/')))
                return makeError(UZFS_EINVAL, "mountpoint must be an absolute path, 'none' or 'legacy'");
        } else if (n == "special_small_blocks") {
            if (x != 0 && (!isPow2(x) || x < 512 || x > (featureEnabled("large_blocks") ? 16777216u : 131072u)))
                return makeError(UZFS_EINVAL, "special_small_blocks must be 0 or a power of two from 512 to the maximum block size");
        } else if (n == "volsize") {
            if (x == 0 || ref.volblocksize == 0 || x % ref.volblocksize)
                return makeError(UZFS_EINVAL, "volsize must be a positive multiple of volblocksize (" + std::to_string(ref.volblocksize) + ")");
            auto ro = effNum("readonly");
            if (!ro) return ro.error();
            if (*ro) return makeError(UZFS_EROFS, "volsize cannot be changed while readonly=on");
            newVolsize = x;
        }
        if (n == "refreservation") setsRefreserv = true;
        changes.push_back(std::move(c));
    }

    // 2. A volume size change of a non-sparse volume also moves its
    //    refreservation (S20 §6.11).
    std::vector<props::TopLevelShape> shapes;
    for (const auto& c : m_root->children()) {
        props::TopLevelShape s;
        s.raidz = c->kind() == vdev::VdevKind::Raidz;
        s.children = c->children().size();
        s.parity = s.raidz ? c->nparity() : 0;
        s.ashift = c->ashift();
        shapes.push_back(s);
    }
    if (newVolsize && !setsRefreserv) {
        auto R = effNum("refreservation");
        if (!R) return R.error();
        if (*R && *R == props::autoRefreservation(ref.volsize, ref.volblocksize, shapes)) {
            Change c;
            c.def = props::find("refreservation");
            c.name = "refreservation";
            c.value.num = props::autoRefreservation(*newVolsize, ref.volblocksize, shapes);
            c.given = std::to_string(c.value.num);
            changes.push_back(std::move(c));
        }
    }
    for (auto& c : changes)
        if (c.name == "refreservation" && c.value.num == UINT64_MAX && c.given == "auto") {
            c.value.num = props::autoRefreservation(newVolsize.value_or(ref.volsize), ref.volblocksize, shapes);
            c.given = std::to_string(c.value.num);
        }

    // 3. Apply, space properties and volsize first (each with its checks).
    std::stable_sort(changes.begin(), changes.end(), [](const Change& a, const Change& b) {
        auto rank = [](const Change& c) { return c.name == "volsize" ? 0 : spaceProperty(c.name) ? 1 : 2; };
        return rank(a) < rank(b);
    });
    auto dr0 = dir(d.dirObj);
    if (!dr0) return dr0.error();
    uint64_t Z = dr0->props;
    if (!Z && !d.snapshot) {
        auto z = zap::ZapWriter::create(*m_mos, kTypeProps);
        if (!z) return z.error();
        Z = *z;
        dr0->props = Z;
        if (auto r = putDir(d.dirObj, *dr0); !r) return r;
    }
    for (const auto& c : changes) {
        if (d.snapshot) {
            // S20 §6.5 / §3.3: user properties in the snapshot's own ZAP.
            auto S = ds(d.dsObj);
            if (!S) return S.error();
            if (!S->snapProps) {
                auto z = zap::ZapWriter::create(*m_mos, kTypeProps);
                if (!z) return z.error();
                S->snapProps = *z;
                if (auto r = putDs(d.dsObj, *S); !r) return r;
            }
            if (auto r = removeIfPresent(*m_mos, S->snapProps, c.name + "$inherit"); !r) return r;
            if (auto r = zap::ZapWriter(*m_mos, S->snapProps).setString(c.name, c.value.str); !r) return r;
            if (auto r = logPropertyChange("set", c.name + "=" + c.value.str, d.name, d.dsObj); !r) return r;
            continue;
        }
        if (c.name == "volsize") {
            // S12 §5.4: the size entry first; frees from the new size to the
            // end in a later txg.
            auto os = objsetFor(d);
            if (!os) return os.error();
            if (auto r = zap::ZapWriter(**os, 2).setUint64("size", c.value.num); !r) return r;
            d.volsize = c.value.num;
            m_adminDirty = true;
            if (auto r = syncLocked(); !r) return r;
            auto info = (*os)->info(1);
            if (!info) return info.error();
            if (info->logicalSize() > c.value.num)
                if (auto r = (*os)->freeRange(1, c.value.num, info->logicalSize() - c.value.num); !r) return r;
            if (auto r = syncLocked(); !r) return r;
            ref.volsize = c.value.num;
            continue;   // volsize changes write no internal record (S20 §6.13)
        }
        const uint64_t v = c.value.num;
        auto D = dir(d.dirObj);
        if (!D) return D.error();
        auto H = ds(d.dsObj);
        if (!H) return H.error();
        // Checks of S20 §6.8 / §6.9 with v = the new effective value (local).
        if (c.name == "quota" && v) {
            if ((D->quota == 0 || v < D->quota) && (v < D->reservation || v < D->used))
                return makeError(UZFS_ENOSPC, "quota " + std::to_string(v) + " is below the space used or reserved");
        } else if (c.name == "reservation" && v) {
            const int64_t delta = int64_t(std::max(D->used, v)) - int64_t(std::max(D->used, D->reservation));
            if (delta > 0) {
                uint64_t room = 0;
                if (D->parent) {
                    auto a = props::availableToDir(mos, pc, D->parent);
                    if (!a) return a.error();
                    room = *a;
                } else {
                    room = pc.adjustedPoolSize > D->used ? pc.adjustedPoolSize - D->used : 0;
                }
                if (uint64_t(delta) > room) return makeError(UZFS_ENOSPC, "reservation " + std::to_string(v) + ": out of space");
            }
            if (D->quota && v > D->quota) return makeError(UZFS_ENOSPC, "reservation is larger than the quota");
        } else if (c.name == "refquota" && v) {
            const uint64_t R0 = refreservationOf(d.dirObj);
            if (v < H->referenced || v < R0) return makeError(UZFS_ENOSPC, "refquota is below the space referenced or reserved");
        } else if (c.name == "refreservation" && v) {
            const uint64_t U = H->unique, R0 = refreservationOf(d.dirObj);
            const int64_t delta = int64_t(std::max(U, v)) - int64_t(std::max(U, R0));
            if (delta > 0) {
                auto a = props::availableToDir(mos, pc, d.dirObj);
                if (!a) return a.error();
                if (uint64_t(delta) > *a) return makeError(UZFS_ENOSPC, "refreservation " + std::to_string(v) + ": out of space");
            }
            auto Q = effNum("refquota");
            if (!Q) return Q.error();
            if (*Q && v > *Q) return makeError(UZFS_ENOSPC, "refreservation is larger than the refquota");
        }
        const uint64_t R0 = c.name == "refreservation" ? refreservationOf(d.dirObj) : 0;
        // ZAP operations of a local change (S20 §6.2).
        if (auto r = removeIfPresent(*m_mos, Z, c.name + "$inherit"); !r) return r;
        if (c.value.isString) {
            if (auto r = zap::ZapWriter(*m_mos, Z).setString(c.name, c.value.str); !r) return r;
        } else if (c.def && iuvValue(c.def->name, v)) {
            if (auto r = zap::ZapWriter(*m_mos, Z).setUint64(c.name + "$iuv", v); !r) return r;
            if (auto r = zap::ZapWriter(*m_mos, Z).setUint64(c.name, c.def->defNum); !r) return r;
        } else {
            if (auto r = zap::ZapWriter(*m_mos, Z).setUint64(c.name, v); !r) return r;
            if (c.def && (c.name == "redundant_metadata" || c.name == "snapdir"))
                if (auto r = removeIfPresent(*m_mos, Z, c.name + "$iuv"); !r) return r;
        }
        // Record fields and accounting from the new effective value.
        if (c.name == "quota") {
            D = dir(d.dirObj);
            if (!D) return D.error();
            D->quota = v;
            if (auto r = putDir(d.dirObj, *D); !r) return r;
        } else if (c.name == "reservation") {
            if (auto r = setReservationField(d.dirObj, v); !r) return r;
        } else if (c.name == "refreservation") {
            const uint64_t U = H->unique;
            const int64_t delta = int64_t(v > U ? v - U : 0) - int64_t(R0 > U ? R0 - U : 0);
            if (auto r = addDirUsed(d.dirObj, delta, kUsedByRefreserv); !r) return r;
        }
        // Feature activation by value (S20 §6.7).
        if (c.name == "compression" && props::compressionAlgorithm(v) == 16)
            if (auto r = activateDatasetFeature(d.dsObj, "zstd_compress"); !r) return r;
        // History (S20 §6.13).
        std::string text = c.value.isString ? c.name + "=" + c.value.str : c.name + "=" + signedText(v);
        if (auto r = logPropertyChange("set", text, d.name, d.dsObj); !r) return r;
        m_adminDirty = true;
    }
    if (auto r = refreshPolicies(); !r) return r;
    return syncLocked();
}

Result<void> WritablePool::setProperties(const std::string& dataset, const std::vector<std::pair<std::string, std::string>>& values) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_exported) return makeError(UZFS_ESTATE, "pool was exported");
    Dataset* d = findDataset(dataset);
    if (!d) return makeError(UZFS_ENOENT, "dataset does not exist: " + dataset);
    if (values.empty()) return makeError(UZFS_EINVAL, "no property given");
    if (auto r = syncLocked(); !r) return r;
    std::vector<std::pair<std::string, std::string>> rest;
    bool quotas = false;
    for (const auto& [n, v] : values) {
        if (auto q = quotaPropertySetLocked(*d, n, v)) {   // S37 §2.4 (writable_fs.cpp)
            if (!*q) return q->error();
            quotas = true;
        } else {
            rest.emplace_back(n, v);
        }
    }
    if (rest.empty()) return quotas ? syncLocked() : Result<void>{};
    return setPropertiesLocked(*d, rest);
}

// ---------------------------------------------------------------------------
// zfs inherit (S20 §6.2)

Result<void> WritablePool::inheritProperty(const std::string& dataset, const std::string& rawName, bool recursive, bool received) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_exported) return makeError(UZFS_ESTATE, "pool was exported");
    Dataset* top = findDataset(dataset);
    if (!top) return makeError(UZFS_ENOENT, "dataset does not exist: " + dataset);
    const bool user = props::isUserPropertyName(rawName);
    const PropDef* def = user ? nullptr : props::find(rawName);
    if (!user && !def) return makeError(UZFS_EINVAL, "invalid property '" + rawName + "'");
    const std::string name = user ? rawName : std::string(def->name);
    if (def) {
        if (def->cls == Cls::ReadOnly || !def->settable) return makeError(UZFS_EINVAL, "'" + name + "' is read-only or set at creation only");
        if (name == "volsize" || name == "version") return makeError(UZFS_EINVAL, "'" + name + "' cannot be inherited");
        if ((def->cls == Cls::Local || def->cls == Cls::Once) && !received)
            return makeError(UZFS_EINVAL, "'" + name + "' cannot be inherited (use zfs inherit -S to revert to the received value)");
    }
    if (auto r = syncLocked(); !r) return r;
    std::vector<Dataset*> targets{top};
    if (recursive) {
        const std::string head = dataset.substr(0, dataset.find('@'));
        for (auto& [n, d] : m_datasets) {
            if (d.get() == top) continue;
            const bool below = n.rfind(head + "/", 0) == 0 || (n.rfind(head + "@", 0) == 0 && top->snapshot == false);
            if (!below) continue;
            if (d->snapshot && !user) continue;
            targets.push_back(d.get());
        }
    }
    PropMos mos(*this);
    for (Dataset* d : targets) {
        auto pc = propContext();
        auto ref = propRef(*d);
        if (d->snapshot) {
            if (!user) {
                if (d == top) return makeError(UZFS_EINVAL, "'" + name + "': only user properties apply to snapshots");
                continue;
            }
            auto S = ds(d->dsObj);
            if (!S) return S.error();
            if (!S->snapProps) continue;   // §6.5: nothing to remove
            if (auto r = removeIfPresent(*m_mos, S->snapProps, name); !r) return r;
            if (received)
                if (auto r = removeIfPresent(*m_mos, S->snapProps, name + "$inherit"); !r) return r;
            uint64_t left = 0;
            if (auto r = zapForEach(S->snapProps, [&](const std::string&, uint64_t) { ++left; }); !r) return r;
            if (left == 0) {   // §3.3: destroyed when empty
                if (auto r = m_mos->destroyObject(S->snapProps); !r) return r;
                S->snapProps = 0;
                if (auto r = putDs(d->dsObj, *S); !r) return r;
            }
            auto L = props::lookupProperty(mos, pc, ref, name, true);
            if (!L) return L.error();
            if (auto r = logPropertyChange("inherit", name + "=" + (L->found ? L->value.str : ""), d->name, d->dsObj); !r)
                return r;
            m_adminDirty = true;
            continue;
        }
        if (def && !(def->types & (ref.volume ? props::kVol : props::kFs))) {
            if (d == top) return makeError(UZFS_EINVAL, "'" + name + "' does not apply to datasets of this type");
            continue;
        }
        auto D = dir(d->dirObj);
        if (!D) return D.error();
        const uint64_t Z = D->props;
        if (!Z) continue;
        auto H = ds(d->dsObj);
        if (!H) return H.error();
        const uint64_t R0 = name == "refreservation" ? refreservationOf(d->dirObj) : 0;
        // New effective value for the space properties (class L): the
        // received value, else none.
        uint64_t vNew = 0;
        if (def && spaceProperty(name)) {
            auto z = zapMapOf(*m_mos, Z);
            if (!z) return z.error();
            if (auto it = z->find(name + "$recvd"); it != z->end()) vNew = it->second.num;
            // Checks only when the reservation grows (S20 §6.8, §6.9).
            if (name == "reservation" && vNew > D->reservation) return makeError(UZFS_ENOTSUP, "reverting to a larger received reservation is not supported yet");
            if (name == "refreservation" && vNew > R0) return makeError(UZFS_ENOTSUP, "reverting to a larger received refreservation is not supported yet");
        }
        // ZAP operations.
        if (auto r = removeIfPresent(*m_mos, Z, name); !r) return r;
        // Q2: the $iuv entry goes too, so the local value is really gone.
        if (auto r = removeIfPresent(*m_mos, Z, name + "$iuv"); !r) return r;
        if (received) {
            if (auto r = removeIfPresent(*m_mos, Z, name + "$inherit"); !r) return r;
        } else {
            // §6.1 rule 3: $hasrecvd on the dataset or an ancestor.
            bool hasRecvd = false;
            for (uint64_t o = d->dirObj; o && !hasRecvd;) {
                auto x = dir(o);
                if (!x) return x.error();
                if (x->props)
                    if (auto z = zapMapOf(*m_mos, x->props); z && z->count("$hasrecvd")) hasRecvd = true;
                o = x->parent;
            }
            if (hasRecvd)
                if (auto r = zap::ZapWriter(*m_mos, Z).setUint64(name + "$inherit", 0); !r) return r;
        }
        if (name == "quota") {
            D = dir(d->dirObj);
            if (!D) return D.error();
            D->quota = vNew;
            if (auto r = putDir(d->dirObj, *D); !r) return r;
        } else if (name == "reservation") {
            if (auto r = setReservationField(d->dirObj, vNew); !r) return r;
        } else if (name == "refreservation") {
            const uint64_t U = H->unique;
            const int64_t delta = int64_t(vNew > U ? vNew - U : 0) - int64_t(R0 > U ? R0 - U : 0);
            if (auto r = addDirUsed(d->dirObj, delta, kUsedByRefreserv); !r) return r;
        }
        // History: the effective value after the change (S20 §6.13).
        auto L = props::lookupProperty(mos, propContext(), ref, name, def ? (def->cls == Cls::Inherit || def->cls == Cls::Once) : true);
        if (!L) return L.error();
        std::string text;
        if (!def || def->kind == Kind::String) text = name + "=" + (L->found || def ? L->value.str : "");
        else text = name + "=" + signedText(L->value.isString ? def->defNum : L->value.num);
        if (auto r = logPropertyChange("inherit", text, d->name, d->dsObj); !r) return r;
        m_adminDirty = true;
    }
    if (auto r = refreshPolicies(); !r) return r;
    return syncLocked();
}

// ---------------------------------------------------------------------------
// zfs create -V with options

Result<void> WritablePool::createVolume(const std::string& name, uint64_t volsize, uint32_t vbs, const VolumeOptions& opts) {
    if (vbs == 0) vbs = 16384;
    bool explicitRefres = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_exported) return makeError(UZFS_ESTATE, "pool was exported");
        // Validate the names and values against a volume before creating.
        for (const auto& [n, v] : opts.props) {
            if (props::isUserPropertyName(n)) continue;
            const PropDef* def = props::find(n);
            if (!def) return makeError(UZFS_EINVAL, "invalid property '" + n + "'");
            if (def->name == "volsize" || def->name == "volblocksize") continue;
            if (!(def->types & props::kVol)) return makeError(UZFS_EINVAL, "'" + std::string(def->name) + "' does not apply to volumes");
            if (def->cls == Cls::ReadOnly || !def->settable) return makeError(UZFS_EINVAL, "'" + std::string(def->name) + "' cannot be set");
            if (def->name == "refreservation") explicitRefres = true;
            if (!(def->name == "refreservation" && v == "auto"))
                if (auto p = props::parseValue(*def, v); !p) return p.error();
        }
        // Room for the automatic reservation in the parent (S20 §6.11).
        if (!opts.sparse && !explicitRefres) {
            const std::string parentName = name.substr(0, name.rfind('/'));
            Dataset* parent = findDataset(parentName);
            if (parent && !parent->snapshot) {
                std::vector<props::TopLevelShape> shapes;
                for (const auto& c : m_root->children()) {
                    props::TopLevelShape s;
                    s.raidz = c->kind() == vdev::VdevKind::Raidz;
                    s.children = c->children().size();
                    s.parity = s.raidz ? c->nparity() : 0;
                    s.ashift = c->ashift();
                    shapes.push_back(s);
                }
                PropMos mos(*this);
                auto pc = propContext();
                auto a = props::availableToDir(mos, pc, parent->dirObj);
                if (!a) return a.error();
                const uint64_t need = props::autoRefreservation(volsize, vbs, shapes);
                if (need > *a) return makeError(UZFS_ENOSPC, "out of space: a " + std::to_string(volsize) + "-byte volume needs a reservation of " +
                                                              std::to_string(need) + " bytes (create it sparse with -s)");
            }
        }
    }
    if (auto r = createVolume(name, volsize, vbs); !r) return r;
    std::vector<std::pair<std::string, std::string>> props;
    for (const auto& [n, v] : opts.props) {
        const PropDef* def = props::find(n);
        if (def && (def->name == "volsize" || def->name == "volblocksize")) continue;
        props.emplace_back(n, v);
    }
    if (!opts.sparse && !explicitRefres) props.emplace_back("refreservation", "auto");
    if (props.empty()) return {};
    Result<void> r;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        Dataset* d = findDataset(name);
        if (!d) return makeError(UZFS_ENOENT, "volume vanished after creation");
        r = setPropertiesLocked(*d, props);
    }
    if (!r) {
        (void)destroyVolume(name);   // creation fails as a whole
        return r;
    }
    return {};
}

// ---------------------------------------------------------------------------
// Checks used by snapshot and rollback (S18 §6.10.1, §6.14.1)

Result<void> WritablePool::snapshotPropertyCheck(Dataset& head) {
    const uint64_t R = refreservationOf(head.dirObj);
    if (!R) return {};
    auto H = ds(head.dsObj);
    if (!H) return H.error();
    const uint64_t need = std::min(H->unique, R);
    if (!need) return {};
    PropMos mos(*this);
    auto a = props::availableToDir(mos, propContext(), head.dirObj);
    if (!a) return a.error();
    if (need > *a) return makeError(UZFS_ENOSPC, "out of space: the snapshot of " + head.name + " needs " + std::to_string(need) +
                                                 " bytes for its refreservation");
    return {};
}

Result<void> WritablePool::rollbackPropertyCheck(Dataset& head, uint64_t snapObj) {
    auto H = ds(head.dsObj);
    if (!H) return H.error();
    auto S = ds(snapObj);
    if (!S) return S.error();
    PropMos mos(*this);
    auto pc = propContext();
    auto D = dir(head.dirObj);
    if (!D) return D.error();
    if (D->props) {
        auto z = zapMapOf(*m_mos, D->props);
        if (!z) return z.error();
        uint64_t Q = 0;
        if (auto it = z->find("refquota"); it != z->end()) Q = it->second.num;
        if (Q && S->referenced > Q) return makeError(UZFS_ENOSPC, "rollback would exceed the refquota");
    }
    const uint64_t R = refreservationOf(head.dirObj);
    const uint64_t need = std::min(R, H->unique);
    if (need) {
        auto a = props::availableToDir(mos, pc, head.dirObj);
        if (!a) return a.error();
        if (need > *a) return makeError(UZFS_ENOSPC, "out of space for the refreservation after rollback");
    }
    return {};
}

// ---------------------------------------------------------------------------
// Invariants (S20 §7)

void WritablePool::propertyInvariants(std::vector<std::string>& bad) {
    static const std::set<std::string> elsewhere = {"volsize", "volblocksize", "version", "normalization", "utf8only",
                                                    "casesensitivity", "encryption", "keyformat", "pbkdf2iters", "pbkdf2salt"};
    std::map<std::string, uint64_t> perDataset;   // feature guid -> datasets with the entry
    uint64_t extended = 0;
    for (auto& [n, d] : m_datasets) {
        if (auto info = m_mos->info(d->dsObj); info && info->type == kTypeExtended) {
            ++extended;
            if (auto e = datasetFeatureEntries(d->dsObj))
                for (const auto& [g, v] : *e) ++perDataset[g];
        }
        if (d->snapshot) {
            auto S = ds(d->dsObj);
            if (!S || !S->snapProps) continue;
            auto z = zapMapOf(*m_mos, S->snapProps);
            if (!z) continue;
            if (z->empty()) bad.push_back(n + ": empty snapshot properties ZAP (S20 §7 inv. 4)");
            for (const auto& [k, v] : *z) {
                std::string base = k.substr(0, k.find('$'));
                if (k != "$hasrecvd" && !props::isUserPropertyName(base))
                    bad.push_back(n + ": snapshot ZAP holds native entry " + k + " (S20 §7 inv. 4)");
            }
            continue;
        }
        auto D = dir(d->dirObj);
        auto H = ds(d->dsObj);
        if (!D || !H) continue;
        if (D->props) {
            auto z = zapMapOf(*m_mos, D->props);
            if (z) {
                auto own = [&](const std::string& p) -> uint64_t {
                    if (auto it = z->find(p); it != z->end() && !it->second.isString) return it->second.num;
                    if (auto it = z->find(p + "$recvd"); it != z->end() && !it->second.isString) return it->second.num;
                    return 0;
                };
                if (D->quota != own("quota")) bad.push_back(n + ": quota field " + std::to_string(D->quota) + " != property (S20 §7 inv. 1)");
                if (D->reservation != own("reservation"))
                    bad.push_back(n + ": reservation field " + std::to_string(D->reservation) + " != property (S20 §7 inv. 1)");
                for (const auto& [k, v] : *z) {
                    std::string base = k.substr(0, k.find('$'));
                    const PropDef* def = props::find(base);
                    if (elsewhere.count(base) || (def && def->cls == Cls::ReadOnly))
                        bad.push_back(n + ": properties ZAP holds " + k + " (S20 §7 inv. 3)");
                    if (k.size() > 4 && k.substr(k.size() - 4) == "$iuv") {
                        if (!(base == "redundant_metadata" || base == "snapdir")) bad.push_back(n + ": unexpected " + k + " (inv. 6)");
                        else if (auto it = z->find(base); it == z->end() || it->second.num != 0)
                            bad.push_back(n + ": " + base + " does not hold the default next to " + k + " (S20 §7 inv. 6)");
                    }
                }
                // Invariant 7: a local or received zstd value has the feature entry.
                for (const char* key : {"compression", "compression$recvd"})
                    if (auto it = z->find(key); it != z->end() && props::compressionAlgorithm(it->second.num) == 16) {
                        auto e = datasetFeatureEntries(d->dsObj);
                        if (e && !e->count("org.freebsd:zstd_compress")) bad.push_back(n + ": zstd compression without the zstd_compress entry (S20 §7 inv. 7)");
                    }
            }
        }
        if (D->flags & kDirFlagUsedBreakdown) {
            const uint64_t R = refreservationOf(d->dirObj);
            const uint64_t want = R > H->unique ? R - H->unique : 0;
            if (D->breakdown[kUsedByRefreserv] != want)
                bad.push_back(n + ": usedbyrefreservation " + std::to_string(D->breakdown[kUsedByRefreserv]) + " != max(R - unique, 0) = " +
                              std::to_string(want) + " (S20 §7 inv. 2)");
        }
    }
    // Children's unused reservations (S16 §5.9.7).
    std::function<void(uint64_t, const std::string&)> walk = [&](uint64_t dirObj, const std::string& name) {
        auto D = dir(dirObj);
        if (!D) return;
        uint64_t sum = 0;
        std::vector<std::pair<std::string, uint64_t>> kids;
        (void)zapForEach(D->childMap, [&](const std::string& k, uint64_t v) { kids.emplace_back(k, v); });
        for (auto& [k, o] : kids) {
            auto c = dir(o);
            if (c && c->reservation > c->used) sum += c->reservation - c->used;
            walk(o, name + "/" + k);
        }
        if ((D->flags & kDirFlagUsedBreakdown) && D->breakdown[kUsedByChildReserv] != sum)
            bad.push_back(name + ": breakdown[3] " + std::to_string(D->breakdown[kUsedByChildReserv]) + " != unused child reservations " +
                          std::to_string(sum));
    };
    walk(m_rootDir, m_name);
    // Feature refcounts of per-dataset features (S03 §5.4) on pools where
    // every dataset is in the catalog.
    for (const auto& f : codec::featureTable()) {
        if (!(f.flags & codec::kFeaturePerDataset)) continue;
        auto it = m_features.find(std::string(f.guid));
        if (it == m_features.end()) continue;
        if (f.name == "userobj_accounting" || f.name == "project_quota" || f.name == "zilsaxattr" || f.name == "large_blocks")
            continue;   // also counted by objects this catalog does not walk
        const uint64_t have = perDataset[std::string(f.guid)];
        if (it->second.refcount != have)
            bad.push_back("feature " + std::string(f.name) + ": refcount " + std::to_string(it->second.refcount) + " != datasets with the entry " +
                          std::to_string(have));
    }
    (void)extended;
}

// ---------------------------------------------------------------------------
// Pool properties (S20 §6.14)

Result<std::vector<PropValue>> WritablePool::poolProperties(const std::vector<std::string>& names, const std::string& health) {
    std::lock_guard<std::mutex> lock(m_mutex);
    props::PoolPropInput in;
    in.name = m_name;
    in.guid = m_guid;
    in.health = health;
    in.readOnly = false;
    in.haveSize = in.haveAllocated = true;
    const auto st = m_space->stats();
    in.size = st.size;
    in.allocated = st.allocated;
    if (m_freeDir)
        if (auto f = dir(m_freeDir)) in.freeing = f->used;
    if (auto rd = dir(m_rootDir))
        if (auto leak = zapLookup(rd->childMap, "$LEAK"))
            if (auto l = dir(*leak)) in.leaked = l->used;
    if (!m_loadGuid) m_loadGuid = randomGuid();
    in.loadGuid = m_loadGuid;
    in.comment = m_config.getString("comment");
    in.compatibility = m_config.getString("compatibility");
    in.cachefile = m_cachefile;
    if (auto pp = zapLookup(kObjectDirectory, "pool_props")) {
        auto z = zapMapOf(*m_mos, *pp);
        if (!z) return z.error();
        in.poolProps = *z;
    }
    for (const auto& [guid, st2] : m_features) in.features[guid] = st2.refcount;
    for (auto& [n, d] : m_datasets) in.dsNames[d->dsObj] = n;
    return props::getPoolProperties(in, names);
}

Result<void> WritablePool::setPoolProperties(const std::vector<std::pair<std::string, std::string>>& values) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_exported) return makeError(UZFS_ESTATE, "pool was exported");
    if (values.empty()) return makeError(UZFS_EINVAL, "no property given");
    struct PoolChange {
        std::string name;
        bool isString = false, configKey = false, runtime = false, feature = false;
        uint64_t num = 0;
        std::string str;
    };
    std::vector<PoolChange> changes;
    for (const auto& [n, v] : values) {
        PoolChange c;
        c.name = n;
        if (n.rfind("feature@", 0) == 0) {
            const std::string f = n.substr(8);
            if (!codec::featureByName(f)) return makeError(UZFS_EINVAL, "unknown feature '" + f + "'");
            if (v != "enabled") return makeError(UZFS_EINVAL, "feature@" + f + ": the only value that can be set is 'enabled'");
            std::string compat = m_config.getString("compatibility").value_or("off");
            if (compat == "legacy") return makeError(UZFS_EINVAL, "feature@" + f + ": compatibility=legacy allows no features");
            c.feature = true;
            changes.push_back(c);
            continue;
        }
        if (n.find(':') != std::string::npos) {
            if (!props::isUserPropertyName(n)) return makeError(UZFS_EINVAL, "invalid user property name '" + n + "'");
            if (v.size() > kMaxStringValue) return makeError(UZFS_EINVAL, n + ": value longer than 8191 bytes");
            c.isString = true;
            c.str = v;
            changes.push_back(c);
            continue;
        }
        const auto* def = props::findPool(n);
        if (!def) return makeError(UZFS_EINVAL, "invalid pool property '" + n + "'");
        c.name = std::string(def->name);
        if (!def->settable) return makeError(UZFS_EINVAL, "'" + c.name + "' is read-only");
        if (c.name == "version") {
            if (v != "5000" && v != "-") return makeError(UZFS_EINVAL, "version can only be raised; this pool uses feature flags (5000)");
            continue;
        }
        if (c.name == "multihost") {
            if (v == "on") return makeError(UZFS_ENOTSUP, "multihost=on needs multi-modifier protection (S32), not supported yet");
        }
        if (c.name == "cachefile") {
            if (!(v.empty() || v == "none" || v[0] == '/')) return makeError(UZFS_EINVAL, "cachefile must be an absolute path, '' or 'none'");
            c.runtime = true;
            c.str = v;
            changes.push_back(c);
            continue;
        }
        if (c.name == "comment") {
            if (v.size() > 32) return makeError(UZFS_EINVAL, "comment is limited to 32 bytes");
            for (unsigned char ch : v)
                if (ch < 0x20 || ch > 0x7e) return makeError(UZFS_EINVAL, "comment must be printable");
            c.configKey = c.isString = true;
            c.str = v;
            changes.push_back(c);
            continue;
        }
        if (c.name == "compatibility") {
            if (!(v == "off" || v == "legacy" || v.empty()))
                return makeError(UZFS_ENOTSUP, "compatibility files are not supported yet (use off or legacy)");
            c.configKey = c.isString = true;
            c.str = v;
            changes.push_back(c);
            continue;
        }
        if (c.name == "bootfs") {
            if (v.empty()) {
                c.num = 0;
            } else {
                Dataset* d = findDataset(v);
                if (!d || d->snapshot || d->objsetType != dmu::kObjsetTypeZfs)
                    return makeError(UZFS_EINVAL, "bootfs must name a filesystem of this pool");
                c.num = d->dsObj;
            }
            changes.push_back(c);
            continue;
        }
        if (def->kind == Kind::Index) {
            bool ok = false;
            for (const auto& nm : def->names)
                if (nm.name == v) {
                    c.num = nm.value;
                    ok = true;
                }
            if (!ok) return makeError(UZFS_EINVAL, "bad " + c.name + " value '" + v + "'");
        } else if (c.name == "ashift") {
            char* end = nullptr;
            unsigned long a = std::strtoul(v.c_str(), &end, 10);
            if (v.empty() || *end || !(a == 0 || (a >= 9 && a <= 16))) return makeError(UZFS_EINVAL, "ashift must be 0 or 9 - 16");
            c.num = a;
        } else if (c.name == "dedup_table_quota") {
            if (v == "none") c.num = 0;
            else if (v == "auto") c.num = UINT64_MAX;
            else {
                auto x = props::parseSizeText(v, false);
                if (!x) return x.error();
                c.num = *x;
            }
        }
        changes.push_back(c);
    }
    if (auto r = syncLocked(); !r) return r;
    std::vector<std::string> enabled;
    uint64_t pp = 0;
    for (const auto& c : changes) {
        if (c.feature) {
            if (auto r = enableFeatureLocked(c.name.substr(8), enabled); !r) return r;
            continue;
        }
        if (c.runtime) {
            m_cachefile = c.str;
            continue;
        }
        if (c.configKey) {
            // S08 §3.4.1: rewritten in the MOS configuration and every label.
            if (c.name == "compatibility" && (c.str.empty() || c.str == "off")) m_config.remove(c.name);
            else m_config.addString(c.name, c.str);
            m_configDirty = true;
            if (auto r = logPropertyChange("set", c.name + "=" + c.str, "", 0); !r) return r;
            continue;
        }
        if (!pp) {
            auto obj = zapLookup(kObjectDirectory, "pool_props");
            if (obj) {
                pp = *obj;
            } else {
                auto z = zap::ZapWriter::create(*m_mos, kTypePoolProps);
                if (!z) return z.error();
                pp = *z;
                if (auto r = zap::ZapWriter(*m_mos, kObjectDirectory).setUint64("pool_props", pp); !r) return r;
            }
        }
        if (c.isString) {
            if (c.str.empty()) {
                if (auto r = removeIfPresent(*m_mos, pp, c.name); !r) return r;
            } else if (auto r = zap::ZapWriter(*m_mos, pp).setString(c.name, c.str); !r) {
                return r;
            }
            if (auto r = logPropertyChange("set", c.name + "=" + c.str, "", 0); !r) return r;
        } else {
            if (auto r = zap::ZapWriter(*m_mos, pp).setUint64(c.name, c.num); !r) return r;
            if (auto r = logPropertyChange("set", c.name + "=" + signedText(c.num), "", 0); !r) return r;
        }
        m_adminDirty = true;
    }
    if (auto r = refreshPolicies(); !r) return r;
    return syncLocked();
}

} // namespace userzfs::dsl
