// writable_fs.cpp — filesystems of a writable pool: zfs create of a
// filesystem (S18 §6.6, S33 §5.2), the file layer handle (zpl/zpl.h), the
// accounting mode of filesystem object sets (S37 §3.3, §6) and the intent
// logs left by other writers (S17 §5.4–5.7).
#include "writable_pool.h"

#include "../zap/zap_writer.h"
#include "../zpl/zpl.h"

#include <algorithm>
#include <cstring>
#include <ctime>

namespace userzfs::dsl {

namespace {

constexpr uint64_t kDirtyLimitFs = 64ull << 20;

bool validLeaf(const std::string& n) {
    if (n.empty() || n.size() > 255) return false;
    for (char c : n)
        if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-' || c == '.' || c == ':' || c == ' ')) return false;
    return n[0] != '$' && n[0] != '%';
}

zpl::Timespec wallClock() {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return {int64_t(ts.tv_sec), uint32_t(ts.tv_nsec)};
}

// One-time properties kept in the master node (S20 §5.2, S33 §3.2).
Result<uint64_t> parseNameRule(const std::string& prop, const std::string& v) {
    if (prop == "normalization") {
        if (v == "none") return uint64_t(0);
        if (v == "formD") return uint64_t(0x10);
        if (v == "formKD") return uint64_t(0x20);
        if (v == "formC") return uint64_t(0x50);
        if (v == "formKC") return uint64_t(0x60);
    } else if (prop == "utf8only") {
        if (v == "on") return uint64_t(1);
        if (v == "off") return uint64_t(0);
    } else if (prop == "casesensitivity") {
        if (v == "sensitive") return uint64_t(0);
        if (v == "insensitive") return uint64_t(1);
        if (v == "mixed") return uint64_t(2);
    }
    return makeError(UZFS_EINVAL, "bad value '" + v + "' for " + prop);
}

} // namespace

// ---------------------------------------------------------------------------
// Accounting mode and parameters

void WritablePool::applyAccountingMode(Dataset& d) {
    if (!d.os || d.snapshot || d.objsetType != dmu::kObjsetTypeZfs) return;
    write::WritableObjectSet::AccountingMode m;   // S37 §3.3: version 5000 keeps space accounting
    m.space = true;
    m.objects = featureEnabled("userobj_accounting");
    m.project = featureEnabled("project_quota");
    d.os->setAccounting(m);
}

Result<zpl::FsParams> WritablePool::fsParamsLocked(Dataset& d) {
    zpl::FsParams p;
    p.poolVersion = 5000;
    auto num = [&](const char* n, uint64_t dflt) -> uint64_t {
        auto v = propertyNumberLocked(d, n);
        return v ? *v : dflt;
    };
    p.recordsize = uint32_t(std::min<uint64_t>(num("recordsize", 131072), 131072));
    const uint64_t dn = num("dnodesize", 0);   // S20 §4.5: legacy 0, auto 1, else bytes
    p.dnodeSize = featureEnabled("large_dnode") ? (dn == 0 ? 512 : dn == 1 ? 1024 : uint32_t(std::min<uint64_t>(dn, 16384))) : 512;
    p.xattr = unsigned(num("xattr", 2));
    p.aclmode = unsigned(num("aclmode", 0));
    p.aclinherit = unsigned(num("aclinherit", 4));
    p.readOnly = d.snapshot || num("readonly", 0) != 0;
    p.project = featureEnabled("project_quota");
    p.largeBlocks = false;
    p.txg = [this] { return m_openTxg; };
    p.now = wallClock;
    return p;
}

// The master-node properties (zfs get version, normalization, utf8only,
// casesensitivity; S20 §5.2).
std::optional<uint64_t> WritablePool::zplPropertyLocked(uint64_t dsObj, const std::string& prop) {
    for (auto& [n, d] : m_datasets) {
        if (d->dsObj != dsObj) continue;
        if (d->objsetType != dmu::kObjsetTypeZfs) return std::nullopt;
        zpl::FsParams p;
        p.readOnly = true;
        if (!d->snapshot) {
            auto os = objsetFor(*d);
            if (!os) return std::nullopt;
            auto fs = zpl::Filesystem::open(**os, p);
            if (!fs) return std::nullopt;
            return zpl::masterNodeProperty(**fs, prop);
        }
        auto rec = ds(dsObj);
        if (!rec || rec->rootBp.isHole()) return std::nullopt;
        auto os = dmu::ObjectSet::open(*m_blocks, rec->rootBp);
        if (!os) return std::nullopt;
        auto objs = zpl::readOnlyObjects(**os);
        auto fs = zpl::Filesystem::open(*objs, p);
        if (!fs) return std::nullopt;
        return zpl::masterNodeProperty(**fs, prop);
    }
    return std::nullopt;
}

// ---------------------------------------------------------------------------
// S37 quota and usage properties

namespace {

struct QuotaName {
    bool used = false;
    zpl::QuotaKind kind = zpl::QuotaKind::User;
    std::string who;
};

std::optional<QuotaName> parseQuotaName(const std::string& n) {
    static const struct { const char* prefix; bool used; zpl::QuotaKind k; } names[] = {
        {"userquota@", false, zpl::QuotaKind::User}, {"groupquota@", false, zpl::QuotaKind::Group},
        {"projectquota@", false, zpl::QuotaKind::Project}, {"userobjquota@", false, zpl::QuotaKind::UserObj},
        {"groupobjquota@", false, zpl::QuotaKind::GroupObj}, {"projectobjquota@", false, zpl::QuotaKind::ProjectObj},
        {"userused@", true, zpl::QuotaKind::User}, {"groupused@", true, zpl::QuotaKind::Group},
        {"projectused@", true, zpl::QuotaKind::Project}, {"userobjused@", true, zpl::QuotaKind::UserObj},
        {"groupobjused@", true, zpl::QuotaKind::GroupObj}, {"projectobjused@", true, zpl::QuotaKind::ProjectObj}};
    for (const auto& x : names)
        if (n.rfind(x.prefix, 0) == 0 && n.size() > std::strlen(x.prefix)) return QuotaName{x.used, x.k, n.substr(std::strlen(x.prefix))};
    return std::nullopt;
}

// A numeric id, or a SID (S-1-…) mapped to a FUID (S36 §5.3).
Result<uint64_t> quotaId(zpl::Filesystem& fs, const std::string& who, bool project, bool create) {
    if (!who.empty() && std::all_of(who.begin(), who.end(), [](char c) { return std::isdigit(static_cast<unsigned char>(c)); })) {
        const unsigned long long v = std::strtoull(who.c_str(), nullptr, 10);
        if (v > 0xFFFFFFFFull) return makeError(UZFS_EINVAL, "identity out of range");
        return uint64_t(v);
    }
    if (!project && who.rfind("S-1-", 0) == 0) {
        const auto dash = who.rfind('-');
        const unsigned long long rid = std::strtoull(who.c_str() + dash + 1, nullptr, 10);
        if (rid > 0xFFFFFFFFull) return makeError(UZFS_EINVAL, "RID out of range");
        auto idx = fs.fuidIndex(who.substr(0, dash), create);
        if (!idx) return idx.error();
        return (uint64_t(*idx) << 32) | rid;
    }
    if (project) return makeError(UZFS_EINVAL, "'" + who + "': a project is a numeric id");
    return makeError(UZFS_ENOTSUP, "'" + who + "': give a numeric id or a SID" +
                                      " (names need a name service this library does not have)");
}

} // namespace

std::optional<Result<props::PropValue>> WritablePool::quotaPropertyGetLocked(Dataset& d, const std::string& name) {
    auto q = parseQuotaName(name);
    if (!q) return std::nullopt;
    if (d.objsetType != dmu::kObjsetTypeZfs) return Result<props::PropValue>(makeError(UZFS_EINVAL, name + ": not a filesystem"));
    std::unique_ptr<dmu::ObjectSet> snapOs;
    std::unique_ptr<write::ObjectWriter> snapObjs;
    write::ObjectWriter* objs = nullptr;
    if (d.snapshot) {
        auto rec = ds(d.dsObj);
        if (!rec) return Result<props::PropValue>(rec.error());
        auto os = dmu::ObjectSet::open(*m_blocks, rec->rootBp);
        if (!os) return Result<props::PropValue>(os.error());
        snapOs = std::move(*os);
        snapObjs = zpl::readOnlyObjects(*snapOs);
        objs = snapObjs.get();
    } else {
        auto os = objsetFor(d);
        if (!os) return Result<props::PropValue>(os.error());
        objs = *os;
    }
    zpl::FsParams p;
    p.readOnly = true;
    auto fs = zpl::Filesystem::open(*objs, p);
    if (!fs) return Result<props::PropValue>(fs.error());
    const bool project = q->kind == zpl::QuotaKind::Project || q->kind == zpl::QuotaKind::ProjectObj;
    auto id = quotaId(**fs, q->who, project, false);
    const bool objects = q->kind == zpl::QuotaKind::UserObj || q->kind == zpl::QuotaKind::GroupObj || q->kind == zpl::QuotaKind::ProjectObj;
    props::PropDef def{"", props::Kind::Number, 0, props::Cls::Local, props::Store::Zap, 0};
    def.fmt = objects ? props::Fmt::Count : props::Fmt::SizeNone;
    props::PropValue v;
    v.property = name;
    v.received = "-";
    uint64_t value = 0;
    if (q->used) {
        def.fmt = objects ? props::Fmt::Count : props::Fmt::Size;
        if (id) {
            auto u = (*fs)->used(q->kind, *id);
            if (!u) return Result<props::PropValue>(u.error());
            value = *u;
        }
        v.source = "-";
    } else {
        v.source = "-";
        if (id) {
            auto l = (*fs)->quota(q->kind, *id);
            if (!l) return Result<props::PropValue>(l.error());
            if (*l) {
                value = **l;
                v.source = "local";
            } else if ((*fs)->defaultQuota(q->kind)) {
                value = (*fs)->defaultQuota(q->kind);
                v.source = "default";
            }
        }
        if (!value) {
            v.value = v.parsable = "none";
            return Result<props::PropValue>(v);
        }
    }
    v.value = props::formatNumber(def, value, false);
    v.parsable = props::formatNumber(def, value, true);
    return Result<props::PropValue>(v);
}

std::optional<Result<void>> WritablePool::quotaPropertySetLocked(Dataset& d, const std::string& name, const std::string& value) {
    auto q = parseQuotaName(name);
    if (!q) return std::nullopt;
    if (q->used) return Result<void>(makeError(UZFS_EINVAL, name + " is read-only"));
    if (d.snapshot || d.objsetType != dmu::kObjsetTypeZfs) return Result<void>(makeError(UZFS_EINVAL, name + ": not a filesystem"));
    const bool objects = q->kind == zpl::QuotaKind::UserObj || q->kind == zpl::QuotaKind::GroupObj || q->kind == zpl::QuotaKind::ProjectObj;
    Result<uint64_t> limit = uint64_t(0);
    if (value != "none") {
        if (objects) {
            char* end = nullptr;
            const unsigned long long v = std::strtoull(value.c_str(), &end, 10);
            if (value.empty() || *end) return Result<void>(makeError(UZFS_EINVAL, "bad object count '" + value + "'"));
            limit = uint64_t(v);
        } else {
            limit = props::parseSizeText(value, true);
            if (!limit) return Result<void>(limit.error());
        }
    }
    auto os = objsetFor(d);
    if (!os) return Result<void>(os.error());
    auto params = fsParamsLocked(d);
    if (!params) return Result<void>(params.error());
    auto fs = zpl::Filesystem::open(**os, *params);
    if (!fs) return Result<void>(fs.error());
    if (auto r = prepareForWriteLocked(d, fs->get()); !r) return Result<void>(r.error());
    const bool project = q->kind == zpl::QuotaKind::Project || q->kind == zpl::QuotaKind::ProjectObj;
    auto id = quotaId(**fs, q->who, project, true);
    if (!id) return Result<void>(id.error());
    if (auto r = (*fs)->setQuota(q->kind, *id, *limit); !r) return Result<void>(r.error());
    ++m_propGeneration;   // open file-layer handles re-read the master node
    (void)logPropertyChange("set", name + "=" + value, d.name, d.dsObj);
    return Result<void>();
}

// ---------------------------------------------------------------------------
// zfs create (filesystem)

Result<void> WritablePool::createFilesystem(const std::string& name, const FilesystemOptions& opts) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_exported) return makeError(UZFS_ESTATE, "pool was exported");
    return createFilesystemLocked(name, opts);
}

Result<void> WritablePool::createFilesystemLocked(const std::string& name, const FilesystemOptions& opts) {
    if (name.size() > 255) return makeError(UZFS_EINVAL, "name too long");
    if (name.find('@') != std::string::npos) return makeError(UZFS_EINVAL, "filesystem names cannot contain '@'");
    const auto slash = name.rfind('/');
    if (slash == std::string::npos) return makeError(UZFS_EINVAL, "filesystem name must be pool/name");
    const std::string parentName = name.substr(0, slash), leaf = name.substr(slash + 1);
    if (!validLeaf(leaf)) return makeError(UZFS_EINVAL, "invalid dataset name '" + leaf + "'");
    if (findDataset(name)) return makeError(UZFS_EEXIST, "dataset already exists: " + name);
    Dataset* parent = findDataset(parentName);
    if (!parent && opts.parents && parentName.find('/') != std::string::npos) {
        if (auto r = createFilesystemLocked(parentName, FilesystemOptions{{}, true}); !r) return r;
        parent = findDataset(parentName);
    }
    if (!parent || parent->snapshot) return makeError(UZFS_ENOENT, "parent does not exist: " + parentName);
    if (parent->objsetType != dmu::kObjsetTypeZfs) return makeError(UZFS_EINVAL, "parent is not a filesystem");

    // Name rules: requested, else inherited from the parent's master node (S33 §5.2).
    uint64_t rules[3] = {0, 0, 0};   // normalization, utf8only, casesensitivity
    bool given[3] = {false, false, false};
    std::vector<std::pair<std::string, std::string>> zapProps;
    for (const auto& [k, v] : opts.props) {
        int idx = k == "normalization" ? 0 : k == "utf8only" ? 1 : k == "casesensitivity" ? 2 : -1;
        if (idx >= 0) {
            auto x = parseNameRule(k, v);
            if (!x) return x.error();
            rules[idx] = *x;
            given[idx] = true;
        } else if (k == "version") {
            if (v != "5" && v != "current") return makeError(UZFS_ENOTSUP, "only ZPL version 5 filesystems are created");
        } else {
            zapProps.emplace_back(k, v);
        }
    }
    if (!(given[0] && given[1] && given[2])) {
        auto pos = objsetFor(*parent);
        if (!pos) return pos.error();
        zpl::FsParams pp;
        pp.readOnly = true;
        auto pfs = zpl::Filesystem::open(**pos, pp);
        if (pfs) {
            if (!given[0]) rules[0] = (*pfs)->normalization();
            if (!given[1]) rules[1] = (*pfs)->utf8only();
            if (!given[2]) rules[2] = (*pfs)->casesensitivity();
        }
    }
    if (rules[0]) rules[1] = 1;   // a normalisation form forces utf8only (S33 §4.2)

    if (auto r = syncLocked(); !r) return r;   // the dataset is created in a txg of its own
    auto e = newDirectory(parent->dirObj, leaf);
    if (!e) return e.error();
    auto h = newDataset(*e, m_originSnap, m_openTxg);
    if (!h) return h.error();
    if (rules[2] == 1) {   // S18 §6.6 step 3
        auto hr = ds(*h);
        if (!hr) return hr.error();
        hr->flags |= kDsFlagCaseInsensitive;
        if (auto r = putDs(*h, *hr); !r) return r;
    }
    auto os = write::WritableObjectSet::create(dmu::kObjsetTypeZfs, *m_blocks);
    if (!os) return os.error();
    auto entry = std::make_unique<Dataset>();
    entry->name = name;
    entry->dirObj = *e;
    entry->dsObj = *h;
    entry->objsetType = dmu::kObjsetTypeZfs;
    entry->os = std::move(*os);
    entry->drained = true;
    Dataset& d = *entry;
    m_datasets[name] = std::move(entry);
    installKillHandler(d);
    if (auto r = applyDatasetPolicy(d); !r) return r;   // S20 §6.15
    applyAccountingMode(d);
    const auto mode = d.os->accounting();
    // S37 §5.1: complete from the first txg; the features become active for H.
    d.os->setRootFlags(0x1 | (mode.objects ? 0x2 : 0) | (mode.project ? 0x4 : 0));
    if (mode.objects)
        if (auto r = activateDatasetFeature(*h, "userobj_accounting"); !r) return r;
    if (mode.project)
        if (auto r = activateDatasetFeature(*h, "project_quota"); !r) return r;
    if (!zapProps.empty())
        if (auto r = setPropertiesLocked(d, zapProps); !r) return r;
    auto params = fsParamsLocked(d);
    if (!params) return params.error();
    zpl::MkfsOptions mo;
    mo.normalization = rules[0];
    mo.utf8only = rules[1];
    mo.casesensitivity = rules[2];
    mo.dnodeSize = params->dnodeSize;
    mo.project = mode.project;
    mo.txg = m_openTxg;
    mo.now = wallClock();
    if (auto r = zpl::mkfs(*d.os, mo); !r) return r;
    if (auto r = logInternalLocked("create", " ", name, *h); !r) return r;   // S18 §6.6 step 9
    m_adminDirty = true;
    return syncLocked();
}

// ---------------------------------------------------------------------------
// The file layer handle

Result<std::unique_ptr<WritableFilesystem>> WritablePool::openFilesystem(const std::string& name, bool readOnly) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_exported) return makeError(UZFS_ESTATE, "pool was exported");
    Dataset* d = findDataset(name);
    if (!d) return makeError(UZFS_ENOENT, "no such filesystem '" + name + "'");
    if (d->objsetType != dmu::kObjsetTypeZfs) return makeError(UZFS_EINVAL, "'" + name + "' is not a filesystem");
    bool ro = readOnly || d->snapshot;
    if (!ro && d->zilBlocked)
        return makeError(UZFS_EROFS, "'" + name + "' has an intent log that was never replayed (" + d->zilDetail +
                                         "); import it with stock ZFS once to replay it, or open it read-only");
    return std::unique_ptr<WritableFilesystem>(new WritableFilesystem(*this, name, d->serial, ro));
}

WritableFilesystem::WritableFilesystem(WritablePool& pool, std::string name, uint64_t serial, bool ro)
    : m_pool(&pool), m_name(std::move(name)), m_serial(serial), m_readOnly(ro) {}

WritableFilesystem::~WritableFilesystem() = default;

Result<void> WritableFilesystem::run(const std::function<Result<void>(zpl::Filesystem&)>& fn, bool modifies, uint64_t bytes) {
    std::lock_guard<std::mutex> lock(m_pool->m_mutex);
    if (m_pool->m_exported) return makeError(UZFS_ESTATE, "pool was exported");
    auto* d = m_pool->resolveHandle(m_name, m_serial);
    if (!d) return makeError(UZFS_ENOENT, "filesystem is gone");
    if (modifies && (m_readOnly || d->snapshot)) return makeError(UZFS_EROFS, "filesystem is open read-only");
    if (d->snapshot) {
        if (!m_fs) {
            auto rec = m_pool->ds(d->dsObj);
            if (!rec) return rec.error();
            auto os = dmu::ObjectSet::open(*m_pool->m_blocks, rec->rootBp);
            if (!os) return os.error();
            m_snapOs = std::move(*os);
            m_snapObjects = zpl::readOnlyObjects(*m_snapOs);
            zpl::FsParams p;
            p.readOnly = true;
            auto fs = zpl::Filesystem::open(*m_snapObjects, p);
            if (!fs) return fs.error();
            m_fs = std::move(*fs);
        }
        return fn(*m_fs);
    }
    auto os = m_pool->objsetFor(*d);
    if (!os) return os.error();
    if (!m_fs || m_instance != (*os)->instanceId() || m_propGen != m_pool->m_propGeneration) {
        auto params = m_pool->fsParamsLocked(*d);
        if (!params) return params.error();
        if (m_readOnly || d->zilBlocked) params->readOnly = true;
        {   // re-opened: properties and master-node entries (quota objects) may have changed
            m_fs.reset();
            auto fs = zpl::Filesystem::open(**os, *params);
            if (!fs && !params->readOnly && !(*os)->info(1)) {
                // An empty filesystem object set (a pool root made by older
                // versions of this library) gets the contents of S33 §5.2
                // on its first writable open.
                const auto mode = (*os)->accounting();
                if ((*os)->rootFlags() == 0) (*os)->setRootFlags(mode.space ? 0x1 : 0);
                zpl::MkfsOptions mo;
                mo.dnodeSize = params->dnodeSize;
                mo.project = params->project;
                mo.txg = m_pool->m_openTxg;
                mo.now = wallClock();
                if (auto r = zpl::mkfs(**os, mo); !r) return r;
                fs = zpl::Filesystem::open(**os, *params);
            }
            if (!fs) return fs.error();
            m_fs = std::move(*fs);
            m_instance = (*os)->instanceId();
        }
        m_propGen = m_pool->m_propGeneration;
    }
    if (modifies) {
        if (d->zilBlocked) return makeError(UZFS_EROFS, "unreplayed intent log (" + d->zilDetail + ")");
        if (m_fs->params().readOnly) return makeError(UZFS_EROFS, "filesystem is read-only");
        // A claimed intent log is replayed first (S17 §5.5: after the delete
        // queue in the reference; both happen before this modification).
        if (m_fs->usesSa() && m_fs->version() >= 5)
            if (auto r = m_pool->prepareForWriteLocked(*d, m_fs.get()); !r) return r;
        if (!d->drained) {   // S33 §5.4 "When": queued objects of a crashed writer
            auto n = m_fs->drainDeleteQueue(100000);
            if (!n) return n.error();
            d->drained = true;
        }
        if (bytes && m_pool->writeRoom(*d) < d->pendingBytes + bytes) {
            // quota / refquota of the dataset or an ancestor (S20 §6.8, §6.9) or the pool itself
            if (m_pool->availableBytes() >= d->pendingBytes + bytes) return makeError(UZFS_EDQUOT, "dataset quota exceeded");
            return makeError(UZFS_ENOSPC, "out of space");
        }
    }
    auto r = fn(*m_fs);
    if (modifies) {
        d->pendingBytes += bytes + 512;
        if (d->pendingBytes >= kDirtyLimitFs)
            if (auto s = m_pool->syncLocked(); !s) return s;
    }
    return r;
}

Result<void> WritableFilesystem::commit() {
    if (m_readOnly) return {};
    return m_pool->sync();
}

Result<WritableFilesystem::Space> WritableFilesystem::space() {
    std::lock_guard<std::mutex> lock(m_pool->m_mutex);
    auto* d = m_pool->resolveHandle(m_name, m_serial);
    if (!d) return makeError(UZFS_ENOENT, "filesystem is gone");
    auto info = m_pool->describe(*d);
    if (!info) return info.error();
    Space s;
    s.used = info->used;
    s.referenced = info->referenced;
    s.available = d->snapshot ? 0 : m_pool->writeRoom(*d);
    return s;
}

} // namespace userzfs::dsl
