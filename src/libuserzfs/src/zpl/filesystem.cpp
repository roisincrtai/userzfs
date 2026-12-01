// filesystem.cpp — opening a filesystem (S33 §5.1), reading znodes (S34
// §5.2), lookup and listing (S35 §5.3, §5.6), file data (S34 §5.8),
// symbolic links (§5.5), ACLs (S36 §2) and the FUID table (S36 §5.2).
#include "fs_internal.h"

#include "../zap/zap.h"

#include <algorithm>
#include <cstring>
#include <ctime>
#include <set>

namespace userzfs::zpl {

using codec::load16;
using codec::load32;
using codec::load64;

namespace {

uint64_t maxZplVersion(uint64_t poolVersion) {   // S33 §4.1
    if (poolVersion >= 5000) return 5;
    if (poolVersion >= 24) return 5;
    if (poolVersion >= 15) return 4;
    if (poolVersion >= 9) return 3;
    return 2;
}

zap::MatchMode matchMode(uint64_t cs, uint64_t dirflags, NameMatch m) {   // S35 §4.3
    switch (cs) {
    case 0: return dirflags == 0 ? zap::MatchMode::Exact : zap::MatchMode::Normalised;
    case 1: return m == NameMatch::ExactCase ? zap::MatchMode::NormalisedCaseSensitive : zap::MatchMode::Normalised;
    default: return m == NameMatch::CaseInsensitive ? zap::MatchMode::Normalised : zap::MatchMode::NormalisedCaseSensitive;
    }
}

// Micro ZAP entries in slot order, without hashing (S11 §3.2) — used for
// directories whose names this library cannot hash (non-ASCII names with
// normalisation flags), where the ZAP order is unknown.
Result<std::vector<std::pair<std::string, uint64_t>>> rawMicroEntries(write::ObjectWriter& os, uint64_t dir) {
    auto info = os.info(dir);
    if (!info) return info.error();
    if (info->maxBlockId != 0) return makeError(UZFS_ENOTSUP, "directory names need text preparation this library lacks");
    std::vector<uint8_t> b(info->dataBlockSize);
    if (auto r = os.read(dir, 0, b); !r) return r.error();
    if (load64(b.data(), os.order()) != 0x8000000000000003ull)
        return makeError(UZFS_ENOTSUP, "directory names need text preparation this library lacks");
    std::vector<std::pair<std::string, uint64_t>> out;
    for (size_t i = 1; i < b.size() / 64; ++i) {
        const uint8_t* s = b.data() + 64 * i;
        if (s[14] == 0) continue;
        const char* name = reinterpret_cast<const char*>(s + 14);
        out.emplace_back(std::string(name, strnlen(name, 50)), load64(s, os.order()));
    }
    return out;
}

} // namespace

Timespec Filesystem::now() const {
    if (m_params.now) return m_params.now();
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return {int64_t(ts.tv_sec), uint32_t(ts.tv_nsec)};
}

uint64_t Filesystem::txg() const { return m_params.txg ? m_params.txg() : 0; }

uint32_t Filesystem::newDnodeSlots() const {
    const uint32_t s = std::max<uint32_t>(512, m_params.dnodeSize) / 512;
    return std::min<uint32_t>(s, 32);
}

Result<void> Filesystem::requireWritable() const {
    if (m_params.readOnly) return makeError(UZFS_EROFS, "filesystem is read-only");
    if (!m_sa || m_version < 5)
        return makeError(UZFS_ENOTSUP, "writing filesystems below ZPL version 5 (legacy znodes only) is not supported");
    if (!m_params.txg) return makeError(UZFS_ESTATE, "no open txg");
    return {};
}

Result<std::unique_ptr<Filesystem>> Filesystem::open(write::ObjectWriter& os, const FsParams& params) {
    std::unique_ptr<Filesystem> fs(new Filesystem(os, params));
    if (auto r = fs->load(); !r) return r.error();
    return fs;
}

Result<void> Filesystem::load() {
    auto mi = m_os.info(1);   // S33 §5.1
    if (!mi) return makeError(mi.error().code, "master node: " + mi.error().message);
    if (mi->type != 21) return makeError(UZFS_ECORRUPT, "object 1 is not a ZFS master node (S33 §3.2)");
    auto z = openZap(m_os, 1);
    if (!z) return z.error();
    auto get = [&](const char* n) -> Result<std::optional<uint64_t>> {
        auto v = z->lookupUint64(n);
        if (v) return std::optional<uint64_t>(*v);
        if (v.error().code == UZFS_ENOENT) return std::optional<uint64_t>();
        return v.error();
    };
    auto ver = get("VERSION");
    if (!ver) return ver.error();
    m_version = ver->value_or(5);
    if (m_version < 1 || m_version > maxZplVersion(m_params.poolVersion))
        return makeError(UZFS_ENOTSUP, "ZPL version " + std::to_string(m_version) + " is above the pool's maximum (S33 §4.1)");
    for (auto [name, field] : {std::pair<const char*, uint64_t*>{"normalization", &m_norm}, {"utf8only", &m_utf8},
                               {"casesensitivity", &m_cs}, {"ROOT", &m_root}, {"DELETE_QUEUE", &m_deleteQueue},
                               {"SA_ATTRS", &m_saMaster}, {"SHARES", &m_shares}, {"FUID", &m_fuidObj}}) {
        auto v = get(name);
        if (!v) return v.error();
        *field = v->value_or(0);
    }
    if (!m_root || !m_deleteQueue) return makeError(UZFS_ECORRUPT, "master node lacks ROOT or DELETE_QUEUE (S33 §3.2)");
    static const char* defaults[6] = {"defaultuserquota", "defaultgroupquota", "defaultprojectquota",
                                      "defaultuserobjquota", "defaultgroupobjquota", "defaultprojectobjquota"};
    for (size_t k = 0; k < 6; ++k) {   // S33 §3.2, S37 §2.4
        auto q = get(quotaEntryName(QuotaKind(k)));
        if (!q) return q.error();
        m_quotaObj[k] = q->value_or(0);
        auto d = get(defaults[k]);
        if (!d) return d.error();
        m_defaultQuota[k] = d->value_or(0);
    }
    if (m_cs > 2) return makeError(UZFS_ECORRUPT, "invalid casesensitivity");
    m_dirflags = m_norm | (m_cs ? 0x02 : 0);   // S33 §4.2
    m_sa = m_version >= 5 && m_params.poolVersion >= 24;
    if (m_sa && !m_saMaster) return makeError(UZFS_ECORRUPT, "ZPL version 5 filesystem without SA_ATTRS (S33 §3.2)");
    auto t = SaTable::load(m_os, m_saMaster);
    if (!t) return t.error();
    m_table = std::move(*t);
    auto root = getattr(m_root);   // step 7
    if (!root) return makeError(root.error().code, "root directory: " + root.error().message);
    if (!root->isDir()) return makeError(UZFS_ECORRUPT, "root is not a directory");
    return {};
}

// --- znodes -------------------------------------------------------------------

Result<Filesystem::Znode> Filesystem::loadZnode(uint64_t obj) {
    auto info = m_os.info(obj);
    if (!info) return info.error();
    Znode z;
    z.obj = obj;
    z.dn = std::move(*info);
    z.order = m_os.order();
    if (z.dn.type != 19 && z.dn.type != 20) return zcorrupt(obj, "not a file or directory (type " + std::to_string(z.dn.type) + ")");
    if (z.dn.bonusType == kBonusZnode) {   // S34 §5.2 step 1
        z.legacy = true;
        z.order = z.dn.order;
        z.raw = z.dn.bonus;
        auto items = decodeZnode(m_table, z.raw, z.order);
        if (!items) return makeError(items.error().code, "object " + std::to_string(obj) + ": " + items.error().message);
        z.attrs = std::move(*items);
        return z;
    }
    if (z.dn.bonusType != kBonusSa) return zcorrupt(obj, "bonus type " + std::to_string(z.dn.bonusType) + " is not a ZPL bonus");
    if (auto r = decodeSaBuffer(m_table, z.dn.bonus, z.order, z.attrs); !r)
        return makeError(r.error().code, "object " + std::to_string(obj) + " bonus: " + r.error().message);
    if (z.dn.hasSpill()) {   // step 4
        auto sp = m_os.spill(obj);
        if (!sp) return sp.error();
        z.spillSize = sp->size();
        if (auto r = decodeSaBuffer(m_table, *sp, z.order, z.attrs); !r)
            return makeError(r.error().code, "object " + std::to_string(obj) + " spill: " + r.error().message);
    }
    return z;
}

Result<Attr> Filesystem::attrOf(const Znode& z) {
    for (A a : {A::Mode, A::Gen, A::Size, A::Links, A::Flags, A::Parent, A::Uid, A::Gid, A::Atime, A::Mtime, A::Ctime,
                A::Crtime})
        if (!zfind(m_table, z, a)) return zcorrupt(z.obj, std::string("lacks ") + attrDef(a).name + " (S34 §5.2 step 5)");
    Attr at;
    at.object = z.obj;
    at.mode = zu64(m_table, z, A::Mode);
    at.gen = zu64(m_table, z, A::Gen);
    at.size = zu64(m_table, z, A::Size);
    at.links = zu64(m_table, z, A::Links);
    at.flags = zu64(m_table, z, A::Flags);
    at.parent = zu64(m_table, z, A::Parent);
    at.uid = zu64(m_table, z, A::Uid);
    at.gid = zu64(m_table, z, A::Gid);
    at.rdev = zu64(m_table, z, A::Rdev);
    at.xattrDir = zu64(m_table, z, A::Xattr);
    at.projid = (at.flags & zflag::kProjid) ? zu64(m_table, z, A::Projid) : 0;
    at.atime = zgetTime(m_table, z, A::Atime);
    at.mtime = zgetTime(m_table, z, A::Mtime);
    at.ctime = zgetTime(m_table, z, A::Ctime);
    at.crtime = zgetTime(m_table, z, A::Crtime);
    at.usedBytes = z.dn.usedBytes();
    at.blockSize = z.dn.dataBlockSize;
    at.legacy = z.legacy;
    if (at.gen == 0) return zcorrupt(z.obj, "generation 0 (S33 §5.6.2)");
    const bool dirType = z.dn.type == 20;
    if (dirType != at.isDir()) return zcorrupt(z.obj, "mode file type disagrees with the object type (S34 §4.2)");
    return at;
}

Result<Attr> Filesystem::getattr(uint64_t obj) {
    auto z = loadZnode(obj);
    if (!z) return z.error();
    return attrOf(*z);
}

// --- directories ----------------------------------------------------------------

Result<std::optional<std::pair<std::string, uint64_t>>> Filesystem::dirFind(uint64_t dir, const std::string& name,
                                                                           NameMatch m) {
    using Found = std::optional<std::pair<std::string, uint64_t>>;
    if (name.empty() || name.size() > 1023) return Found();
    auto z = openZap(m_os, dir);
    if (!z) return z.error();
    if (name.size() <= 255) {
        auto e = z->lookup(name, matchMode(m_cs, m_dirflags, m));
        if (e) {
            if (e->values.empty() || e->intSize != 8) return zcorrupt(dir, "directory entry with an invalid value (S35 §3.2)");
            return Found(std::make_pair(e->name, e->values[0]));
        }
        if (e.error().code == UZFS_ENOENT) return Found();
        if (e.error().code != UZFS_ENOTSUP) return e.error();
    }
    // Fallback (names this library cannot prepare): exact bytes.
    auto raw = rawMicroEntries(m_os, dir);
    if (!raw) return raw.error();
    for (auto& [n, v] : *raw)
        if (n == name) return Found(std::make_pair(n, v));
    return Found();
}

Result<uint64_t> Filesystem::lookup(uint64_t dir, const std::string& name, NameMatch match, std::string* stored) {
    auto d = loadZnode(dir);
    if (!d) return d.error();
    const uint64_t mode = zu64(m_table, *d, A::Mode);
    if ((mode & kIfMt) != kIfDir) return makeError(UZFS_ENOTDIR, "not a directory");
    if (name.empty() || name == ".") {
        if (stored) *stored = name;
        return dir;
    }
    if (name == "..") {
        if (stored) *stored = name;
        return zu64(m_table, *d, A::Parent);
    }
    auto f = dirFind(dir, name, match);
    if (!f) return f.error();
    if (!*f) return makeError(UZFS_ENOENT, "no such entry: " + name);
    if (stored) *stored = (*f)->first;
    return (*f)->second & ((uint64_t(1) << 48) - 1);
}

Result<uint64_t> Filesystem::entryCount(uint64_t dir) {
    auto z = openZap(m_os, dir);
    if (!z) return z.error();
    return z->count();
}

Result<void> Filesystem::readdir(uint64_t dir, uint64_t cookie, const std::function<bool(const DirEntry&)>& fn) {
    auto d = loadZnode(dir);
    if (!d) return d.error();
    if ((zu64(m_table, *d, A::Mode) & kIfMt) != kIfDir) return makeError(UZFS_ENOTDIR, "not a directory");
    auto z = openZap(m_os, dir);
    if (!z) return z.error();
    // Cookie: (truncated hash, cd) of the entry, plus one (S11 §5.6).
    std::vector<DirEntry> batch;
    auto r = z->forEach([&](const zap::ZapEntry& e) {
        const uint64_t key = (e.hash & ~uint64_t(0xFFFFF)) | std::min<uint64_t>(e.cd, 0xFFFFF);
        const uint64_t c = key + 1;
        if (c <= cookie) return true;
        if (e.values.empty()) return true;
        DirEntry de;
        de.name = e.name;
        de.object = e.values[0] & ((uint64_t(1) << 48) - 1);
        de.type = unsigned(e.values[0] >> kDirTypeShift);
        de.cookie = c;
        return fn(de);
    });
    if (r) return {};
    if (r.error().code != UZFS_ENOTSUP) return r;
    auto raw = rawMicroEntries(m_os, dir);   // slot order; cookie = slot position
    if (!raw) return raw.error();
    uint64_t pos = 0;
    for (auto& [n, v] : *raw) {
        ++pos;
        if (pos <= cookie) continue;
        DirEntry de;
        de.name = n;
        de.object = v & ((uint64_t(1) << 48) - 1);
        de.type = unsigned(v >> kDirTypeShift);
        de.cookie = pos;
        if (!fn(de)) break;
    }
    return {};
}

// --- data -------------------------------------------------------------------------

Result<size_t> Filesystem::read(uint64_t obj, uint64_t offset, std::span<uint8_t> out) {
    auto z = loadZnode(obj);
    if (!z) return z.error();
    const uint64_t mode = zu64(m_table, *z, A::Mode);
    if ((mode & kIfMt) == kIfDir) return makeError(UZFS_EISDIR, "is a directory");
    const uint64_t size = zu64(m_table, *z, A::Size);
    if (offset >= size || out.empty()) return size_t(0);
    const size_t n = size_t(std::min<uint64_t>(out.size(), size - offset));
    const uint64_t logical = z->dn.logicalSize();   // S34 §5.8: beyond the last block reads as zero
    size_t inObject = offset >= logical ? 0 : size_t(std::min<uint64_t>(n, logical - offset));
    if (inObject)
        if (auto r = m_os.read(obj, offset, out.first(inObject)); !r) return r.error();
    std::fill(out.begin() + inObject, out.begin() + n, 0);
    return n;
}

Result<std::vector<std::pair<uint64_t, uint64_t>>> Filesystem::allocatedRanges(uint64_t obj, uint64_t offset, uint64_t len) {
    auto a = getattr(obj);
    if (!a) return a.error();
    std::vector<std::pair<uint64_t, uint64_t>> out;
    if (offset >= a->size) return out;
    out.emplace_back(offset, std::min(len, a->size - offset));
    return out;
}

Result<std::string> Filesystem::readlink(uint64_t obj) {
    auto z = loadZnode(obj);
    if (!z) return z.error();
    if ((zu64(m_table, *z, A::Mode) & kIfMt) != kIfLnk) return makeError(UZFS_EINVAL, "not a symbolic link");
    const uint64_t size = zu64(m_table, *z, A::Size);
    if (!z->legacy) {   // S34 §5.5
        const SaItem* it = zfind(m_table, *z, A::Symlink);
        if (it) return std::string(it->bytes.begin(), it->bytes.end());
        // No ZPL_SYMLINK: a target stored in block 0 (software that does not use the attribute).
    } else if (size + kZnodeSize <= z->raw.size()) {
        return std::string(z->raw.begin() + kZnodeSize, z->raw.begin() + kZnodeSize + size);
    }
    if (size > 65536) return zcorrupt(obj, "symbolic link target too long");
    std::string target(size, '\0');
    if (size) {
        auto r = m_os.read(obj, 0, std::span<uint8_t>(reinterpret_cast<uint8_t*>(target.data()), size));
        if (!r) return r.error();
    }
    return target;
}

// --- ACLs ---------------------------------------------------------------------------

Result<std::vector<Ace>> Filesystem::aclOf(const Znode& z, bool* present) {
    if (present) *present = true;
    if (!z.legacy) {   // S36 §2.5
        const SaItem* aces = zfind(m_table, z, A::DaclAces);
        auto count = zget64(m_table, z, A::DaclCount);
        if (!aces || !count) {
            if (present) *present = false;
            return std::vector<Ace>{};
        }
        return parseFuidAces(aces->bytes, *count, z.order);
    }
    // Legacy record (S36 §2.3).
    const uint8_t* rec = z.raw.data() + kZnodeAclOffset;
    const uint64_t ext = load64(rec, z.order);
    const uint32_t sizeOrCount = load32(rec + 8, z.order);
    const uint16_t version = load16(rec + 12, z.order);
    const uint16_t count = load16(rec + 14, z.order);
    if (version > 1) return zcorrupt(z.obj, "ACL version " + std::to_string(version));
    const uint64_t n = version == 1 ? count : sizeOrCount;
    const uint64_t bytes = version == 1 ? sizeOrCount : 12ull * sizeOrCount;
    std::vector<uint8_t> data;
    ByteOrder order = z.order;
    if (ext == 0) {
        if (bytes > 72) return zcorrupt(z.obj, "embedded ACL longer than 72 bytes");
        data.assign(rec + 16, rec + 16 + bytes);
    } else {
        auto info = m_os.info(ext);
        if (!info) return info.error();
        if (info->type != (version == 1 ? 33 : 18)) return zcorrupt(z.obj, "external ACL object has the wrong type (S36 §2.4)");
        if (bytes > info->logicalSize()) return zcorrupt(z.obj, "external ACL shorter than its size");
        data.resize(bytes);
        if (auto r = m_os.read(ext, 0, data); !r) return r.error();
        order = info->order;
    }
    return version == 1 ? parseFuidAces(data, n, order) : parseV0Aces(data, n, order);
}

Result<AclInfo> Filesystem::getAcl(uint64_t obj) {
    auto z = loadZnode(obj);
    if (!z) return z.error();
    AclInfo out;
    auto a = aclOf(*z, &out.present);
    if (!a) return a.error();
    out.aces = std::move(*a);
    out.flags = zu64(m_table, *z, A::Flags) & (pflag::kAclWide | pflag::kNoExecsDenied);
    return out;
}

// --- FUIDs ---------------------------------------------------------------------------

Result<void> Filesystem::loadFuids() {
    if (m_fuidLoaded) return {};
    m_fuidDomains.clear();
    if (m_fuidObj) {   // S36 §5.2
        auto b = m_os.bonus(m_fuidObj);
        if (!b) return b.error();
        if (b->size() < 8) return zcorrupt(m_fuidObj, "FUID table without a size");
        const uint64_t L = load64(b->data(), m_os.order());
        if (L) {
            auto info = m_os.info(m_fuidObj);
            if (!info) return info.error();
            if (L > info->logicalSize()) return zcorrupt(m_fuidObj, "FUID table shorter than its size");
            std::vector<uint8_t> data(L);
            if (auto r = m_os.read(m_fuidObj, 0, data); !r) return r.error();
            auto nv = codec::nvUnpack(data);
            if (!nv) return nv.error();
            if (const auto* arr = nv->getNvListArray("fuid_nvlist")) {
                for (const auto& e : *arr) {
                    auto idx = e.getUint64("fuid_idx");
                    auto dom = e.getString("fuid_domain");
                    if (!idx || !dom || *idx == 0 || *idx > 1u << 20) return zcorrupt(m_fuidObj, "bad FUID table entry");
                    if (m_fuidDomains.size() < *idx) m_fuidDomains.resize(*idx);
                    m_fuidDomains[*idx - 1] = *dom;
                }
            }
        }
    }
    m_fuidLoaded = true;
    return {};
}

Result<std::string> Filesystem::fuidDomain(uint32_t index) {
    if (index == 0) return std::string();
    if (auto r = loadFuids(); !r) return r.error();
    if (index > m_fuidDomains.size()) return std::string();
    return m_fuidDomains[index - 1];
}

// --- quotas -----------------------------------------------------------------------------

const char* quotaEntryName(QuotaKind k) {
    static const char* n[6] = {"userquota@", "groupquota@", "projectquota@", "userobjquota@", "groupobjquota@", "projectobjquota@"};
    return n[size_t(k)];
}

Result<std::optional<uint64_t>> Filesystem::quota(QuotaKind k, uint64_t id) {
    const uint64_t obj = m_quotaObj[size_t(k)];
    if (!obj) return std::optional<uint64_t>();
    return zapGet(m_os, obj, hex64(id));
}

Result<uint64_t> Filesystem::used(QuotaKind k, uint64_t id) {
    const bool objects = k == QuotaKind::UserObj || k == QuotaKind::GroupObj || k == QuotaKind::ProjectObj;
    const QuotaKind base = objects ? QuotaKind(size_t(k) - 3) : k;
    const uint64_t obj = base == QuotaKind::User ? dmu::kUserUsedObject : base == QuotaKind::Group ? dmu::kGroupUsedObject
                                                                                                    : dmu::kProjectUsedObject;
    auto info = m_os.info(obj);
    if (!info || !info->allocated()) return uint64_t(0);
    auto v = zapGet(m_os, obj, (objects ? "obj-" : "") + hex64(id));
    if (!v) return v.error();
    return v->value_or(0);
}

Result<void> Filesystem::checkQuota(uint64_t uid, uint64_t gid, uint64_t projid, bool objects) {
    if (m_replaying) return {};
    struct Q { QuotaKind k; uint64_t id; };
    std::vector<Q> qs = {{objects ? QuotaKind::UserObj : QuotaKind::User, uid}, {objects ? QuotaKind::GroupObj : QuotaKind::Group, gid}};
    if (projid != 0) qs.push_back({objects ? QuotaKind::ProjectObj : QuotaKind::Project, projid});
    for (const Q& q : qs) {
        uint64_t limit = m_defaultQuota[size_t(q.k)];
        if (m_quotaObj[size_t(q.k)]) {
            auto e = quota(q.k, q.id);
            if (!e) return e.error();
            if (*e) limit = **e;
        }
        if (!limit) continue;
        auto u = used(q.k, q.id);
        if (!u) return u.error();
        if (*u >= limit) return makeError(UZFS_EDQUOT, std::string(quotaEntryName(q.k)) + hex64(q.id) + " exceeded (S37 §4.4)");
    }
    return {};
}

// --- extended attributes ---------------------------------------------------------------

Result<std::optional<NvList>> Filesystem::saXattrs(const Znode& z) {
    if (z.legacy) return std::optional<NvList>();
    const SaItem* it = zfind(m_table, z, A::Dxattr);
    if (!it || it->bytes.empty()) return std::optional<NvList>();
    auto nv = codec::nvUnpack(it->bytes);
    if (!nv) return makeError(nv.error().code, "object " + std::to_string(z.obj) + ": SA xattrs: " + nv.error().message);
    for (const auto& p : nv->pairs())
        if (p.type != NvType::ByteArray) return zcorrupt(z.obj, "SA xattr " + p.name + " is not a byte array (S38 §2.2)");
    return std::optional<NvList>(std::move(*nv));
}

namespace {
bool forbiddenPrefix(const std::string& n) {   // S38 §3.2
    for (const char* p : {"user.", "trusted.", "security.", "system.", "freebsd:"})
        if (n.rfind(p, 0) == 0) return true;
    return false;
}
} // namespace

Result<std::vector<std::string>> Filesystem::listXattrs(uint64_t obj) {
    auto z = loadZnode(obj);
    if (!z) return z.error();
    std::vector<std::string> out;
    std::set<std::string> seen;
    auto sa = saXattrs(*z);
    if (!sa) return sa.error();
    if (*sa)
        for (const auto& p : (*sa)->pairs())
            if (seen.insert(p.name).second) out.push_back(p.name);
    const uint64_t xd = zu64(m_table, *z, A::Xattr);
    if (xd) {
        auto r = readdir(xd, 0, [&](const DirEntry& e) {
            if ((e.type == 8 || e.type == 0) && seen.insert(e.name).second) out.push_back(e.name);
            return true;
        });
        if (!r) return r.error();
    }
    return out;
}

Result<std::vector<uint8_t>> Filesystem::getXattr(uint64_t obj, const std::string& name) {
    auto z = loadZnode(obj);
    if (!z) return z.error();
    auto sa = saXattrs(*z);
    if (!sa) return sa.error();
    std::vector<std::string> names = {name};
    if (!forbiddenPrefix(name)) names.push_back("user." + name);   // S38 §4.5
    for (const auto& n : names) {
        if (*sa)
            if (const auto* p = (*sa)->find(n)) return std::get<std::vector<uint8_t>>(p->value);
        const uint64_t xd = zu64(m_table, *z, A::Xattr);
        if (!xd) continue;
        auto f = dirFind(xd, n, NameMatch::ExactCase);
        if (!f) return f.error();
        if (!*f) continue;
        const uint64_t fo = (*f)->second & ((uint64_t(1) << 48) - 1);
        auto a = getattr(fo);
        if (!a) return a.error();
        if (a->size > (uint64_t(1) << 30)) return makeError(UZFS_EINVAL, "extended attribute too large");
        std::vector<uint8_t> v(a->size);
        auto got = read(fo, 0, v);
        if (!got) return got.error();
        return v;
    }
    return makeError(UZFS_ENOENT, "no such extended attribute: " + name);
}

} // namespace userzfs::zpl
