// fs_write.cpp — changes to a filesystem (S33 §5.2, §5.6; S34 §5.4–5.9;
// S35 §5.1, §5.4–5.8; S36 §4.6–4.8; S38 §4.2).  Every public operation is
// done in the caller's open txg.
#include "fs_internal.h"

#include "../zap/zap.h"
#include "../zap/zap_writer.h"

#include <algorithm>
#include <cstring>

namespace userzfs::zap {
size_t longestNonStarterRun(std::string_view name);   // text_prep.cpp
}

namespace userzfs::zpl {

using codec::load64;
using codec::store64;

namespace {

constexpr uint32_t kMaxRecord = 131072;   // without large_blocks (S20)
constexpr size_t kSaXattrMaxValue = 32768, kSaXattrMaxList = 65536, kSaAttrMax = 65535;   // S38 §2.3

bool isPow2(uint64_t v) { return v && !(v & (v - 1)); }
uint64_t round512(uint64_t x) { return (x + 511) / 512 * 512; }

std::vector<uint8_t> u64bytes(uint64_t v, ByteOrder o) {
    std::vector<uint8_t> b(8);
    store64(b.data(), v, o);
    return b;
}
std::vector<uint8_t> timeBytes(const Timespec& t, ByteOrder o) {
    std::vector<uint8_t> b(16);
    store64(b.data(), uint64_t(t.sec), o);
    store64(b.data() + 8, t.nsec, o);
    return b;
}

bool validUtf8(const std::string& s) {   // S35 §5.1 rule 4
    const auto* p = reinterpret_cast<const unsigned char*>(s.data());
    size_t i = 0, n = s.size();
    auto cont = [&](size_t k, unsigned lo = 0x80, unsigned hi = 0xBF) { return k < n && p[k] >= lo && p[k] <= hi; };
    while (i < n) {
        const unsigned c = p[i];
        if (c < 0x80) { ++i; continue; }
        if (c >= 0xC2 && c <= 0xDF) { if (!cont(i + 1)) return false; i += 2; continue; }
        if (c == 0xE0) { if (!cont(i + 1, 0xA0, 0xBF) || !cont(i + 2)) return false; i += 3; continue; }
        if ((c >= 0xE1 && c <= 0xEC) || c == 0xEE || c == 0xEF) { if (!cont(i + 1) || !cont(i + 2)) return false; i += 3; continue; }
        if (c == 0xED) { if (!cont(i + 1, 0x80, 0x9F) || !cont(i + 2)) return false; i += 3; continue; }
        if (c == 0xF0) { if (!cont(i + 1, 0x90, 0xBF) || !cont(i + 2) || !cont(i + 3)) return false; i += 4; continue; }
        if (c >= 0xF1 && c <= 0xF3) { if (!cont(i + 1) || !cont(i + 2) || !cont(i + 3)) return false; i += 4; continue; }
        if (c == 0xF4) { if (!cont(i + 1, 0x80, 0x8F) || !cont(i + 2) || !cont(i + 3)) return false; i += 4; continue; }
        return false;
    }
    return true;
}

bool asciiOnly(const std::string& s) {
    return std::all_of(s.begin(), s.end(), [](char c) { return (unsigned char)c < 0x80; });
}

bool forbiddenXattrPrefix(const std::string& n) {   // S38 §3.2
    for (const char* p : {"user.", "trusted.", "security.", "system.", "freebsd:"})
        if (n.rfind(p, 0) == 0) return true;
    return false;
}

ObjKind kindOf(uint64_t mode) {
    switch (mode & kIfMt) {
    case kIfReg: return ObjKind::Regular;
    case kIfDir: return ObjKind::Directory;
    case kIfLnk: return ObjKind::Symlink;
    default: return ObjKind::Other;
    }
}

// Attribute-set builder of a new object (S34 §5.4.2).
struct NewObject {
    uint64_t mode = 0, size = 0, gen = 0, uid = 0, gid = 0, parent = 0, flags = 0, links = 0, projid = 0, rdev = 0;
    Timespec atime, mtime, ctime, crtime;
    bool project = false;
    std::vector<Ace> aces;
    std::string target;
};

Result<SaList> buildAttrs(write::ObjectWriter& os, SaTable& t, const NewObject& n) {
    if (auto r = t.ensureRegistered(os); !r) return r.error();
    const ByteOrder o = os.order();
    SaList l;
    auto add = [&](A a, std::vector<uint8_t> b) -> Result<void> {
        auto num = t.num(a);
        if (!num) return makeError(UZFS_ECORRUPT, std::string("attribute ") + attrDef(a).name + " is not registered");
        l.push_back({*num, std::move(b)});
        return {};
    };
    const uint64_t type = n.mode & kIfMt;
    std::vector<std::pair<A, std::vector<uint8_t>>> seq = {
        {A::Mode, u64bytes(n.mode, o)},    {A::Size, u64bytes(n.size, o)},     {A::Gen, u64bytes(n.gen, o)},
        {A::Uid, u64bytes(n.uid, o)},      {A::Gid, u64bytes(n.gid, o)},       {A::Parent, u64bytes(n.parent, o)},
        {A::Flags, u64bytes(n.flags, o)},  {A::Atime, timeBytes(n.atime, o)},  {A::Mtime, timeBytes(n.mtime, o)},
        {A::Ctime, timeBytes(n.ctime, o)}, {A::Crtime, timeBytes(n.crtime, o)}, {A::Links, u64bytes(n.links, o)},
    };
    if (n.project) seq.push_back({A::Projid, u64bytes(n.projid, o)});
    if (type == kIfBlk || type == kIfChr) seq.push_back({A::Rdev, u64bytes(n.rdev, o)});
    seq.push_back({A::DaclCount, u64bytes(n.aces.size(), o)});
    seq.push_back({A::DaclAces, encodeFuidAces(n.aces, o)});
    if (type == kIfLnk) seq.push_back({A::Symlink, std::vector<uint8_t>(n.target.begin(), n.target.end())});
    for (auto& [a, b] : seq)
        if (auto r = add(a, std::move(b)); !r) return r.error();
    return l;
}

Result<void> writeNewAttrs(write::ObjectWriter& os, SaTable& t, uint64_t obj, const SaList& attrs) {
    auto info = os.info(obj);
    if (!info) return info.error();
    auto enc = encodeSa(os, t, attrs, 512 * size_t(info->slots()), info->nblkptr, 0);
    if (!enc) return enc.error();
    if (!enc->spill.empty())
        if (auto r = os.setSpill(obj, enc->spill); !r) return r;
    return os.setBonus(obj, enc->bonus);
}

} // namespace

// --- znode helpers ---------------------------------------------------------------

namespace {

Result<void> zset(write::ObjectWriter& os, SaTable& t, Filesystem::Znode& z, A a, std::vector<uint8_t> bytes) {
    if (!z.legacy)
        if (auto r = t.ensureRegistered(os); !r) return r;
    auto num = t.num(a);
    if (!num) return makeError(UZFS_ECORRUPT, std::string("attribute ") + attrDef(a).name + " is not registered");
    for (SaItem& it : z.attrs)
        if (it.num == *num) {
            it.bytes = std::move(bytes);
            return {};
        }
    if (z.legacy) return makeError(UZFS_ENOTSUP, "legacy znodes cannot gain attributes");
    z.attrs.push_back({*num, std::move(bytes)});   // S34 §5.4.3: appended
    return {};
}
Result<void> zset64(write::ObjectWriter& os, SaTable& t, Filesystem::Znode& z, A a, uint64_t v) {
    return zset(os, t, z, a, u64bytes(v, z.order));
}
Result<void> zsetTime(write::ObjectWriter& os, SaTable& t, Filesystem::Znode& z, A a, const Timespec& ts) {
    return zset(os, t, z, a, timeBytes(ts, z.order));
}

} // namespace

Result<void> Filesystem::convertLegacy(Znode& z) {
    // S34 §5.7: the legacy fields become the SA set of §5.4.2.
    bool present = true;
    auto aces = aclOf(z, &present);
    if (!aces) return aces.error();
    if (auto r = m_table.ensureRegistered(m_os); !r) return r;
    const uint64_t mode = zu64(m_table, z, A::Mode), flags = zu64(m_table, z, A::Flags);
    const uint64_t ext = load64(z.raw.data() + kZnodeAclOffset, z.order);
    NewObject n;
    n.mode = mode;
    n.size = zu64(m_table, z, A::Size);
    n.gen = zu64(m_table, z, A::Gen);
    n.uid = zu64(m_table, z, A::Uid);
    n.gid = zu64(m_table, z, A::Gid);
    n.parent = zu64(m_table, z, A::Parent);
    n.links = zu64(m_table, z, A::Links);
    n.rdev = zu64(m_table, z, A::Rdev);
    n.atime = zgetTime(m_table, z, A::Atime);
    n.mtime = zgetTime(m_table, z, A::Mtime);
    n.ctime = zgetTime(m_table, z, A::Ctime);
    n.crtime = zgetTime(m_table, z, A::Crtime);
    n.project = m_params.project;
    n.flags = (flags & ~zflag::kBonusScanstamp) | (n.project ? zflag::kProjid : 0);
    n.aces = std::move(*aces);
    if (n.aces.empty()) n.aces = modeAcl(mode, (mode & kIfMt) == kIfDir);
    if (z.order != m_os.order()) return makeError(UZFS_ENOTSUP, "legacy znode in the other byte order");
    auto attrs = buildAttrs(m_os, m_table, n);
    if (!attrs) return attrs.error();
    const uint64_t xd = zu64(m_table, z, A::Xattr);
    if (xd) attrs->push_back({*m_table.num(A::Xattr), u64bytes(xd, z.order)});
    if ((flags & zflag::kBonusScanstamp) && z.raw.size() >= kZnodeSize + 32)
        attrs->push_back({*m_table.num(A::Scanstamp), std::vector<uint8_t>(z.raw.begin() + kZnodeSize, z.raw.begin() + kZnodeSize + 32)});
    if (auto r = m_os.setBonusType(z.obj, kBonusSa); !r) return r;
    if (ext)
        if (auto r = m_os.destroyObject(ext); !r) return r;
    z.legacy = false;
    z.raw.clear();
    z.attrs = std::move(*attrs);
    z.spillSize = 0;
    return {};
}

Result<void> Filesystem::storeZnode(Znode& z) {
    const uint64_t mode = zu64(m_table, z, A::Mode);
    if (z.legacy && (mode & kIfMt) != kIfLnk)
        if (auto r = convertLegacy(z); !r) return r;
    if (z.legacy) {   // symbolic links stay legacy (S34 §5.7): fields patched in place
        static const size_t offs[16] = {0, 16, 32, 48, 64, 72, 80, 88, 96, 104, 112, 120, 128, 136, 144, 176};
        for (int i = 0; i < 16; ++i) {
            const SaItem* it = zfind(m_table, z, A(i));
            if (it) std::memcpy(z.raw.data() + offs[i], it->bytes.data(), it->bytes.size());
        }
        return m_os.setBonus(z.obj, z.raw);
    }
    auto enc = encodeSa(m_os, m_table, z.attrs, 512 * size_t(z.dn.slots()), z.dn.nblkptr, z.spillSize);
    if (!enc) return enc.error();
    if (!enc->spill.empty() || z.spillSize) {
        bool same = false;
        if (z.spillSize && enc->spill.size() == z.spillSize) {
            auto cur = m_os.spill(z.obj);
            same = cur && *cur == enc->spill;
        }
        if (!same)
            if (auto r = m_os.setSpill(z.obj, enc->spill); !r) return r;
    }
    if (auto r = m_os.setBonus(z.obj, enc->bonus); !r) return r;
    z.spillSize = enc->spill.size();
    return {};
}

// S36 §4.8 steps 1–3 for a znode (the caller stores it).
Result<void> Filesystem::putAcl(Znode& z, const std::vector<Ace>& aces) {
    const uint64_t mode = zu64(m_table, z, A::Mode);
    if (z.legacy) {
        if ((mode & kIfMt) != kIfLnk) {
            if (auto r = convertLegacy(z); !r) return r;
        } else {
            auto bytes = encodeFuidAces(aces, z.order);
            if (bytes.size() > 72 || load64(z.raw.data() + kZnodeAclOffset, z.order) != 0)
                return makeError(UZFS_ENOTSUP, "ACL of a legacy symbolic link does not fit its znode");
            uint8_t* rec = z.raw.data() + kZnodeAclOffset;
            std::memset(rec, 0, 88);
            codec::store32(rec + 8, uint32_t(bytes.size()), z.order);
            codec::store16(rec + 12, 1, z.order);
            codec::store16(rec + 14, uint16_t(aces.size()), z.order);
            std::memcpy(rec + 16, bytes.data(), bytes.size());
            return {};
        }
    }
    if (auto r = zset64(m_os, m_table, z, A::DaclCount, aces.size()); !r) return r;
    return zset(m_os, m_table, z, A::DaclAces, encodeFuidAces(aces, z.order));
}

// --- directories --------------------------------------------------------------------

Result<void> Filesystem::validateName(uint64_t dir, const std::string& name) {
    if (name.empty()) return makeError(UZFS_EINVAL, "empty name (S35 §5.1)");
    if (name.size() > 255) return makeError(UZFS_ENAMETOOLONG, "names are at most 255 bytes (S35 §5.1, long names need the longname feature)");
    if (name.find('\0') != std::string::npos || name.find('/') != std::string::npos)
        return makeError(UZFS_EINVAL, "names cannot contain NUL or '/'");
    if (name == "." || name == "..") return makeError(UZFS_EINVAL, "'.' and '..' are never stored");
    if (dir == m_root && name == ".zfs") return makeError(UZFS_EINVAL, "'.zfs' is reserved in the root directory (S33 §5.5)");
    if (m_utf8 && !validUtf8(name)) return makeError(UZFS_EILSEQ, "illegal byte sequence (utf8only, S35 §5.1)");
    // S35 Q1 (a): the stream-safe departure of §5.2.3 step 2.4 is not
    // confirmed, so names that would reach it are not created.
    if (m_dirflags && !asciiOnly(name) && zap::longestNonStarterRun(name) > 30)
        return makeError(UZFS_EILSEQ, "names with more than 30 combining characters in a row are not created (S35 Q1)");
    return {};
}

Result<void> Filesystem::checkDirWritable(const Znode& dir) {
    const uint64_t mode = zu64(m_table, dir, A::Mode);
    if ((mode & kIfMt) != kIfDir) return makeError(UZFS_ENOTDIR, "not a directory");
    if (zu64(m_table, dir, A::Links) == 0) return makeError(UZFS_ENOENT, "directory was removed");
    if (zu64(m_table, dir, A::Flags) & zflag::kImmutable) return makeError(UZFS_EPERM, "directory is immutable");
    return {};
}

Result<void> Filesystem::dirAdd(uint64_t dir, const std::string& name, uint64_t obj, uint64_t mode) {
    const uint64_t value = obj | (m_version >= 2 ? uint64_t(entryType(mode)) << kDirTypeShift : 0);   // S35 §3.2
    return zap::ZapWriter(m_os, dir).setUint64(name, value);
}

Result<void> Filesystem::dirRemove(uint64_t dir, const std::string& storedName) {
    return zap::ZapWriter(m_os, dir).remove(storedName);
}

Result<void> Filesystem::touchDir(Znode& d, int64_t sizeDelta, int64_t linkDelta, const Timespec& t) {
    if (auto r = zset64(m_os, m_table, d, A::Size, zu64(m_table, d, A::Size) + uint64_t(sizeDelta)); !r) return r;
    if (linkDelta)
        if (auto r = zset64(m_os, m_table, d, A::Links, zu64(m_table, d, A::Links) + uint64_t(linkDelta)); !r) return r;
    if (auto r = zsetTime(m_os, m_table, d, A::Mtime, t); !r) return r;
    if (auto r = zsetTime(m_os, m_table, d, A::Ctime, t); !r) return r;
    if (fuids())   // S34 §5.9
        if (auto r = zset64(m_os, m_table, d, A::Flags, zu64(m_table, d, A::Flags) | zflag::kArchive | zflag::kAvModified); !r)
            return r;
    return storeZnode(d);
}

// --- object life cycle -----------------------------------------------------------------

Result<uint64_t> Filesystem::allocZnode(const Znode& parent, uint64_t mode, uint64_t uid, uint64_t gid, uint64_t rdev,
                                        const std::string& target, const std::vector<Ace>* acl, uint64_t aclWide,
                                        uint64_t dosFlags, bool xattrDir, uint64_t parentForAttr,
                                        const std::optional<Timespec>& crtime, const std::optional<Timespec>& mtime,
                                        const std::optional<Timespec>& atime) {
    const bool isDir = (mode & kIfMt) == kIfDir;
    const uint64_t pflags = zu64(m_table, parent, A::Flags);
    const bool parentXattr = (pflags & zflag::kXattr) && zu64(m_table, parent, A::Mode) >> 12 == 4;
    NewAcl na;
    if (acl) {
        if (auto r = validateAcl(*acl); !r) return r.error();
        na = suppliedAcl(*acl, aclWide, isDir, mode, uid, gid);
    } else {
        auto pa = aclOf(parent);
        if (!pa) return pa.error();
        na = inheritAcl(*pa, pflags, parentXattr, kindOf(mode), mode, m_params.aclinherit, m_params.aclmode, uid, gid);
    }
    NewObject n;   // S33 §5.6.3, S34 §5.4.2
    n.mode = (mode & kIfMt) | (na.mode & 07777);
    n.size = isDir ? 2 : (mode & kIfMt) == kIfLnk ? target.size() : 0;
    n.gen = m_force.gen ? m_force.gen : txg();
    if (n.gen == 0) return makeError(UZFS_ESTATE, "no open txg");
    n.uid = uid;
    n.gid = gid;
    n.parent = parentForAttr;
    n.links = isDir ? 2 : 1;
    n.rdev = rdev;
    n.project = m_params.project;
    const Timespec t = now();
    n.crtime = crtime.value_or(t);
    n.ctime = m_force.ctime.value_or(t);
    n.mtime = mtime.value_or(t);
    n.atime = atime.value_or(t);
    n.flags = (fuids() ? zflag::kArchive | zflag::kAvModified : 0) | na.flags | (dosFlags & zflag::kSettable);
    if (parentXattr || xattrDir) n.flags |= zflag::kXattr;
    if (n.project) n.flags |= zflag::kProjid;
    const bool inheritsProject = (pflags & zflag::kProjinherit) && ((mode & kIfMt) == kIfReg || isDir);
    if (inheritsProject) {
        n.flags |= zflag::kProjinherit;
        n.projid = zu64(m_table, parent, A::Projid);
    }
    n.aces = std::move(na.aces);
    n.target = target;

    write::ObjectWriter::ObjectSpec spec;
    spec.type = isDir ? 20 : 19;
    spec.dataBlockSize = 512;
    spec.bonusType = kBonusSa;
    spec.bonusLength = 0;
    spec.indirectShift = 17;
    spec.slots = uint8_t(m_force.slots ? m_force.slots : newDnodeSlots());
    spec.nblkptr = 1;
    Result<uint64_t> obj = uint64_t(0);
    if (m_force.object) {   // replay: the logged number, which must be free (S17 §5.5.1)
        if (auto r = m_os.createObjectSpecAt(m_force.object, spec); !r) return r.error();
        obj = m_force.object;
    } else {
        obj = m_os.createObjectSpec(spec, kMaxZplObject);
    }
    m_force = Force{};
    if (!obj) return obj.error();
    if (isDir)
        if (auto r = zap::ZapWriter::createAt(m_os, *obj, 20, m_dirflags); !r) return r.error();
    auto attrs = buildAttrs(m_os, m_table, n);
    if (!attrs) return attrs.error();
    if (auto r = writeNewAttrs(m_os, m_table, *obj, *attrs); !r) return r.error();
    return *obj;
}

Result<void> Filesystem::queueAdd(uint64_t obj) {
    return zap::ZapWriter(m_os, m_deleteQueue).setUint64(hex64(obj), obj);
}

Result<void> Filesystem::queueRemove(uint64_t obj) {
    auto r = zap::ZapWriter(m_os, m_deleteQueue).remove(hex64(obj));
    if (!r && r.error().code == UZFS_ENOENT) return {};
    return r;
}

// Frees an object whose last link is gone, with its extended-attribute
// directory and the files in it (S33 §5.4 steps 1–3, §5.6.7) — all in the
// open txg, so the queue entry (if any) goes in the same txg.
Result<void> Filesystem::freeObject(uint64_t obj) {
    auto z = loadZnode(obj);
    if (!z) {
        if (z.error().code == UZFS_ENOENT) return queueRemove(obj);
        return z.error();
    }
    const uint64_t xd = zu64(m_table, *z, A::Xattr);
    if (xd) {
        std::vector<uint64_t> files;
        auto r = readdir(xd, 0, [&](const DirEntry& e) {
            files.push_back(e.object);
            return true;
        });
        if (!r) return r;
        for (uint64_t f : files)
            if (auto q = freeObject(f); !q) return q;
        if (auto q = freeObject(xd); !q) return q;
    }
    if (z->legacy) {
        const uint64_t ext = load64(z->raw.data() + kZnodeAclOffset, z->order);
        if (ext)
            if (auto r = m_os.destroyObject(ext); !r) return r;
    }
    if (auto r = m_os.destroyObject(obj); !r) return r;
    return queueRemove(obj);
}

Result<void> Filesystem::dropLink(Znode& z, bool isDir, const Timespec& t) {
    const uint64_t links = zu64(m_table, z, A::Links);
    const uint64_t next = isDir ? 0 : (links ? links - 1 : 0);
    if (next > 0) {   // S33 §5.6.5 step 2
        if (auto r = zset64(m_os, m_table, z, A::Links, next); !r) return r;
        if (auto r = zsetTime(m_os, m_table, z, A::Ctime, t); !r) return r;
        if (fuids())
            if (auto r = zset64(m_os, m_table, z, A::Flags, zu64(m_table, z, A::Flags) | zflag::kArchive); !r) return r;
        return storeZnode(z);
    }
    return freeObject(z.obj);   // queued and freed in this txg
}

// --- operations -------------------------------------------------------------------------

Result<uint64_t> Filesystem::create(uint64_t dir, const std::string& name, const CreateArgs& args) {
    if (auto r = requireWritable(); !r) return r.error();
    if (auto r = validateName(dir, name); !r) return r.error();
    auto d = loadZnode(dir);
    if (!d) return d.error();
    if (auto r = checkDirWritable(*d); !r) return r.error();
    const uint64_t type = args.mode & kIfMt;
    if (type != kIfReg && type != kIfDir && type != kIfLnk && type != kIfChr && type != kIfBlk && type != kIfIfo && type != kIfSock)
        return makeError(UZFS_EINVAL, "invalid file type");
    if (type == kIfLnk && (args.target.empty() || args.target.size() > 4096))
        return makeError(UZFS_EINVAL, "symbolic link targets are 1 to 4096 bytes (S34 §5.5)");
    if (auto f = dirFind(dir, name, args.match); !f) return f.error();
    else if (*f) return makeError(UZFS_EEXIST, "'" + name + "' exists");
    const bool inXattrDir = (zu64(m_table, *d, A::Flags) & zflag::kXattr) != 0;
    if (inXattrDir && type != kIfReg) return makeError(UZFS_EINVAL, "extended-attribute directories hold regular files only");
    uint64_t mode = args.mode;
    uint64_t gid = args.gid;
    const uint64_t pmode = zu64(m_table, *d, A::Mode);
    if ((pmode & 02000) && !args.forceObject) {   // S36 §4.6: set-group-ID directories (replay keeps the logged values)
        gid = zu64(m_table, *d, A::Gid);
        if (type == kIfDir) mode |= 02000;
    }
    if (!args.forceObject) {   // quotas are not checked during replay (S37 §4.4)
        const uint64_t pf = zu64(m_table, *d, A::Flags);
        const uint64_t proj = (pf & zflag::kProjinherit) ? zu64(m_table, *d, A::Projid) : 0;
        if (auto q = checkQuota(args.uid, gid, proj, true); !q) return q.error();
        if (auto q = checkQuota(args.uid, gid, proj, false); !q) return q.error();
    }
    m_force = Force{args.forceObject, args.forceGen, args.forceSlots, args.ctime};
    auto obj = allocZnode(*d, mode, args.uid, gid, args.rdev, args.target, args.acl, args.aclWideFlags, args.dosFlags,
                          false, dir, args.crtime, args.mtime, args.atime);
    if (!obj) return obj.error();
    if (auto r = dirAdd(dir, name, *obj, mode); !r) return r.error();
    if (auto r = touchDir(*d, 1, type == kIfDir ? 1 : 0, now()); !r) return r.error();
    return *obj;
}

Result<void> Filesystem::unlink(uint64_t dir, const std::string& name, NameMatch match) {
    if (auto r = requireWritable(); !r) return r;
    auto d = loadZnode(dir);
    if (!d) return d.error();
    if (auto r = checkDirWritable(*d); !r) return r;
    auto f = dirFind(dir, name, match);
    if (!f) return f.error();
    if (!*f) return makeError(UZFS_ENOENT, "no such entry: " + name);
    if (dir == m_root && (*f)->first == ".zfs") return makeError(UZFS_EINVAL, "'.zfs' is reserved (S33 §5.5)");
    const uint64_t obj = (*f)->second & ((uint64_t(1) << 48) - 1);
    auto z = loadZnode(obj);
    if (!z) return z.error();
    if ((zu64(m_table, *z, A::Mode) & kIfMt) == kIfDir) return makeError(UZFS_EISDIR, "is a directory");
    if (zu64(m_table, *z, A::Flags) & (zflag::kImmutable | zflag::kNounlink)) return makeError(UZFS_EPERM, "immutable or no-unlink");
    const Timespec t = now();
    if (auto r = dirRemove(dir, (*f)->first); !r) return r;   // S35 §5.8.2
    if (auto r = dropLink(*z, false, t); !r) return r;
    return touchDir(*d, -1, 0, t);
}

Result<void> Filesystem::rmdir(uint64_t dir, const std::string& name, NameMatch match) {
    if (auto r = requireWritable(); !r) return r;
    if (name == "." || name == "..") return makeError(UZFS_EINVAL, "cannot remove '.' or '..'");
    auto d = loadZnode(dir);
    if (!d) return d.error();
    if (auto r = checkDirWritable(*d); !r) return r;
    auto f = dirFind(dir, name, match);
    if (!f) return f.error();
    if (!*f) return makeError(UZFS_ENOENT, "no such entry: " + name);
    if (dir == m_root && (*f)->first == ".zfs") return makeError(UZFS_EINVAL, "'.zfs' is reserved (S33 §5.5)");
    const uint64_t obj = (*f)->second & ((uint64_t(1) << 48) - 1);
    if (obj == m_root) return makeError(UZFS_EBUSY, "the root cannot be removed");
    auto z = loadZnode(obj);
    if (!z) return z.error();
    if ((zu64(m_table, *z, A::Mode) & kIfMt) != kIfDir) return makeError(UZFS_ENOTDIR, "not a directory");
    if (zu64(m_table, *z, A::Flags) & (zflag::kImmutable | zflag::kNounlink)) return makeError(UZFS_EPERM, "immutable or no-unlink");
    auto n = entryCount(obj);   // S35 §5.7: emptiness by the ZAP count
    if (!n) return n.error();
    if (*n) return makeError(UZFS_ENOTEMPTY, "directory not empty");
    const Timespec t = now();
    if (auto r = dirRemove(dir, (*f)->first); !r) return r;   // S35 §5.8.3
    if (auto r = dropLink(*z, true, t); !r) return r;
    return touchDir(*d, -1, -1, t);
}

Result<void> Filesystem::rename(uint64_t sd, const std::string& sn, uint64_t td, const std::string& tn, unsigned flags,
                                NameMatch match) {
    if (auto r = requireWritable(); !r) return r;
    if (flags & kRenameExchange) return makeError(UZFS_ENOTSUP, "rename exchange is Linux-only (S17 §5.5.1)");
    if (sn == "." || sn == ".." || sn.empty()) return makeError(UZFS_EINVAL, "invalid source name");
    if (auto r = validateName(td, tn); !r) return r;
    auto sdz = loadZnode(sd);
    if (!sdz) return sdz.error();
    if (auto r = checkDirWritable(*sdz); !r) return r;
    std::optional<Znode> tdzStore;
    if (td != sd) {
        auto t = loadZnode(td);
        if (!t) return t.error();
        if (auto r = checkDirWritable(*t); !r) return r;
        tdzStore = std::move(*t);
    }
    Znode& tdz = td == sd ? *sdz : *tdzStore;
    auto sf = dirFind(sd, sn, match);
    if (!sf) return sf.error();
    if (!*sf) return makeError(UZFS_ENOENT, "no such entry: " + sn);
    const std::string sStored = (*sf)->first;
    if (sd == m_root && sStored == ".zfs") return makeError(UZFS_EINVAL, "'.zfs' is reserved (S33 §5.5)");
    const uint64_t sObj = (*sf)->second & ((uint64_t(1) << 48) - 1);
    auto sz = loadZnode(sObj);
    if (!sz) return sz.error();
    const uint64_t sMode = zu64(m_table, *sz, A::Mode);
    const bool sIsDir = (sMode & kIfMt) == kIfDir;
    if (zu64(m_table, *sz, A::Flags) & (zflag::kImmutable | zflag::kNounlink)) return makeError(UZFS_EPERM, "immutable or no-unlink");
    const bool sdX = zu64(m_table, *sdz, A::Flags) & zflag::kXattr, tdX = zu64(m_table, tdz, A::Flags) & zflag::kXattr;
    if (sdX != tdX) return makeError(UZFS_EXDEV, "rename between namespaces (S35 §5.8.4)");
    if (sIsDir && td != sd) {   // TD is not S and not inside S
        uint64_t cur = td;
        for (int guard = 0; guard < 100000; ++guard) {
            if (cur == sObj) return makeError(UZFS_EINVAL, "cannot move a directory into itself");
            if (cur == m_root) break;
            auto a = getattr(cur);
            if (!a) return a.error();
            if (a->parent == cur) break;
            cur = a->parent;
        }
    }
    const uint64_t tdFlags = zu64(m_table, tdz, A::Flags);
    if ((tdFlags & zflag::kProjinherit) && td != sd &&
        zu64(m_table, *sz, A::Projid) != zu64(m_table, tdz, A::Projid))
        return makeError(UZFS_EXDEV, "project ID differs from the target directory's (S35 §5.8.4)");
    // No-op and case-only cases.
    NameMatch tmatch = match;
    if (sd == td) {
        auto a = zap::zapPrepareName(sStored, m_dirflags & ~uint64_t(0x02));
        auto b = zap::zapPrepareName(tn, m_dirflags & ~uint64_t(0x02));
        if (a && b && *a == *b && sStored == tn) return {};
        auto af = zap::zapPrepareName(sStored, m_dirflags), bf = zap::zapPrepareName(tn, m_dirflags);
        const bool ci = m_cs == 1 || (m_cs == 2 && match == NameMatch::CaseInsensitive);
        if (ci && af && bf && *af == *bf) tmatch = NameMatch::ExactCase;
        if (a && b && *a == *b && !(ci && af && bf && *af == *bf)) return {};
    }
    auto tf = dirFind(td, tn, tmatch);
    if (!tf) return tf.error();
    std::optional<Znode> tz;
    if (*tf) {
        const uint64_t tObj = (*tf)->second & ((uint64_t(1) << 48) - 1);
        if (tObj == sObj) return {};   // another link to the same object
        if (flags & kRenameNoReplace) return makeError(UZFS_EEXIST, "'" + tn + "' exists");
        auto t = loadZnode(tObj);
        if (!t) return t.error();
        const bool tIsDir = (zu64(m_table, *t, A::Mode) & kIfMt) == kIfDir;
        if (tIsDir != sIsDir) return makeError(tIsDir ? UZFS_EEXIST : UZFS_EINVAL, tIsDir ? "target is a directory" : "target is not a directory");
        if (zu64(m_table, *t, A::Flags) & (zflag::kImmutable | zflag::kNounlink)) return makeError(UZFS_EPERM, "target is immutable");
        if (tIsDir) {
            auto n = entryCount(tObj);
            if (!n) return n.error();
            if (*n) return makeError(UZFS_ENOTEMPTY, "target directory not empty");
        }
        tz = std::move(*t);
    }
    const Timespec t = now();
    // Step 2: the source entry.
    if (auto r = dirRemove(sd, sStored); !r) return r;
    int64_t sdSize = -1, sdLinks = sIsDir ? -1 : 0, tdSize = 0, tdLinks = 0;
    // Step 3: the replaced target.
    if (tz) {
        const bool tIsDir = (zu64(m_table, *tz, A::Mode) & kIfMt) == kIfDir;
        if (auto r = dirRemove(td, (*tf)->first); !r) return r;
        tdSize -= 1;
        if (tIsDir) tdLinks -= 1;
        if (auto r = dropLink(*tz, tIsDir, t); !r) return r;
    }
    // Step 4: the new entry.
    if (auto r = dirAdd(td, tn, sObj, sMode); !r) return r;
    tdSize += 1;
    if (sIsDir) tdLinks += 1;
    // Steps 1 and 5: the moved object.
    uint64_t sflags = zu64(m_table, *sz, A::Flags);
    if (fuids()) sflags |= zflag::kAvModified | zflag::kArchive;
    if (tdFlags & zflag::kProjinherit) sflags |= zflag::kProjinherit;
    if (auto r = zset64(m_os, m_table, *sz, A::Flags, sflags); !r) return r;
    if (auto r = zset64(m_os, m_table, *sz, A::Parent, td); !r) return r;
    if (auto r = zsetTime(m_os, m_table, *sz, A::Ctime, t); !r) return r;
    if (auto r = storeZnode(*sz); !r) return r;
    if (sd == td) return touchDir(*sdz, sdSize + tdSize, sdLinks + tdLinks, t);
    if (auto r = touchDir(*sdz, sdSize, sdLinks, t); !r) return r;
    return touchDir(tdz, tdSize, tdLinks, t);
}

Result<void> Filesystem::link(uint64_t dir, const std::string& name, uint64_t obj) {
    if (auto r = requireWritable(); !r) return r;
    if (auto r = validateName(dir, name); !r) return r;
    auto d = loadZnode(dir);
    if (!d) return d.error();
    if (auto r = checkDirWritable(*d); !r) return r;
    auto z = loadZnode(obj);
    if (!z) return z.error();
    const uint64_t mode = zu64(m_table, *z, A::Mode), zf = zu64(m_table, *z, A::Flags);
    if ((mode & kIfMt) == kIfDir) return makeError(UZFS_EPERM, "hard links to directories are not allowed");
    if (zu64(m_table, *z, A::Links) == 0) return makeError(UZFS_ENOENT, "object was removed");
    if (((zf & zflag::kXattr) != 0) != ((zu64(m_table, *d, A::Flags) & zflag::kXattr) != 0))
        return makeError(UZFS_EXDEV, "link between namespaces (S33 §5.6.4)");
    if (m_shares && zu64(m_table, *z, A::Parent) == m_shares) return makeError(UZFS_EPERM, "files of the shares directory");
    if (zf & zflag::kImmutable) return makeError(UZFS_EPERM, "immutable");
    if (auto f = dirFind(dir, name, NameMatch::Ordinary); !f) return f.error();
    else if (*f) return makeError(UZFS_EEXIST, "'" + name + "' exists");
    const Timespec t = now();
    if (auto r = zset64(m_os, m_table, *z, A::Links, zu64(m_table, *z, A::Links) + 1); !r) return r;   // S35 §5.8.1
    if (auto r = zset64(m_os, m_table, *z, A::Parent, dir); !r) return r;
    if (auto r = zsetTime(m_os, m_table, *z, A::Ctime, t); !r) return r;
    if (fuids())
        if (auto r = zset64(m_os, m_table, *z, A::Flags, zu64(m_table, *z, A::Flags) | zflag::kArchive); !r) return r;
    if (auto r = storeZnode(*z); !r) return r;
    if (auto r = dirAdd(dir, name, obj, mode); !r) return r;
    return touchDir(*d, 1, 0, t);
}

namespace {

// S34 §5.8: the data block size before a write or extension ending at E.
Result<void> growBlockSize(write::ObjectWriter& os, const dmu::DnodeInfo& dn, uint64_t Z, uint64_t E, uint32_t R) {
    const uint64_t B = dn.dataBlockSize;
    if (E <= B || Z > B || dn.maxBlockId != 0) return {};
    if (isPow2(B) && B >= R) return {};
    uint64_t cap = R;
    if (B > R && !isPow2(B)) {
        cap = 1;
        while (cap <= B) cap <<= 1;
    }
    const uint64_t next = std::max<uint64_t>(B, std::min<uint64_t>(cap, round512(E)));
    if (next == B) return {};
    return os.setBlockSize(dn.object, uint32_t(next));
}

} // namespace

Result<size_t> Filesystem::write(uint64_t obj, uint64_t offset, std::span<const uint8_t> data) {
    if (auto r = requireWritable(); !r) return r.error();
    auto z = loadZnode(obj);
    if (!z) return z.error();
    const uint64_t mode = zu64(m_table, *z, A::Mode), flags = zu64(m_table, *z, A::Flags);
    if ((mode & kIfMt) == kIfDir) return makeError(UZFS_EISDIR, "is a directory");
    if ((mode & kIfMt) != kIfReg) return makeError(UZFS_EINVAL, "not a regular file");
    if (flags & (zflag::kImmutable | zflag::kReadonly)) return makeError(UZFS_EPERM, "file is immutable or read-only");
    const uint64_t size = zu64(m_table, *z, A::Size);
    if ((flags & zflag::kAppendonly) && offset < size) return makeError(UZFS_EPERM, "file is append-only");
    if (data.empty()) return size_t(0);
    if (data.size() > (uint64_t(1) << 62) - offset) return makeError(UZFS_EINVAL, "write beyond the largest file");
    if (auto q = checkQuota(zu64(m_table, *z, A::Uid), zu64(m_table, *z, A::Gid),
                            (flags & zflag::kProjid) ? zu64(m_table, *z, A::Projid) : 0, false);
        !q)
        return q.error();
    const uint64_t E = offset + data.size();
    const uint32_t R = std::min<uint32_t>(m_params.recordsize ? m_params.recordsize : kMaxRecord, kMaxRecord);
    if (auto r = growBlockSize(m_os, z->dn, size, E, R); !r) return r.error();
    if (auto r = m_os.write(obj, offset, data); !r) return r.error();
    const Timespec t = now();
    if (E > size)
        if (auto r = zset64(m_os, m_table, *z, A::Size, E); !r) return r.error();
    if (auto r = zsetTime(m_os, m_table, *z, A::Mtime, t); !r) return r.error();
    if (auto r = zsetTime(m_os, m_table, *z, A::Ctime, t); !r) return r.error();
    if (fuids())
        if (auto r = zset64(m_os, m_table, *z, A::Flags, flags | zflag::kArchive | zflag::kAvModified); !r) return r.error();
    if (auto r = storeZnode(*z); !r) return r.error();
    return data.size();
}

Result<void> Filesystem::truncate(uint64_t obj, uint64_t newSize) {
    if (auto r = requireWritable(); !r) return r;
    auto z = loadZnode(obj);
    if (!z) return z.error();
    const uint64_t mode = zu64(m_table, *z, A::Mode);
    uint64_t flags = zu64(m_table, *z, A::Flags);
    if ((mode & kIfMt) == kIfDir) return makeError(UZFS_EISDIR, "is a directory");
    if ((mode & kIfMt) != kIfReg) return makeError(UZFS_EINVAL, "not a regular file");
    if (flags & (zflag::kImmutable | zflag::kAppendonly | zflag::kReadonly))
        return makeError(UZFS_EPERM, "file is immutable, append-only or read-only");
    if (newSize > (uint64_t(1) << 62)) return makeError(UZFS_EINVAL, "size too large");
    const uint64_t size = zu64(m_table, *z, A::Size);
    if (newSize < size) {
        // S34 §5.8: frees the blocks after the new end and zeroes the rest of
        // the last block.
        if (auto r = m_os.freeRange(obj, newSize, ~uint64_t(0) - newSize); !r) return r;
        if (newSize == 0) flags &= ~zflag::kSparse;
    } else if (newSize > size) {
        const uint32_t R = std::min<uint32_t>(m_params.recordsize ? m_params.recordsize : kMaxRecord, kMaxRecord);
        if (auto r = growBlockSize(m_os, z->dn, size, newSize, R); !r) return r;
    }
    const Timespec t = now();
    if (auto r = zset64(m_os, m_table, *z, A::Size, newSize); !r) return r;
    if (auto r = zsetTime(m_os, m_table, *z, A::Mtime, t); !r) return r;
    if (auto r = zsetTime(m_os, m_table, *z, A::Ctime, t); !r) return r;
    if (fuids()) flags |= zflag::kArchive | zflag::kAvModified;
    if (auto r = zset64(m_os, m_table, *z, A::Flags, flags); !r) return r;
    return storeZnode(*z);
}

Result<void> Filesystem::punchHole(uint64_t obj, uint64_t offset, uint64_t len) {
    if (auto r = requireWritable(); !r) return r;
    auto z = loadZnode(obj);
    if (!z) return z.error();
    const uint64_t mode = zu64(m_table, *z, A::Mode), flags = zu64(m_table, *z, A::Flags);
    if ((mode & kIfMt) != kIfReg) return makeError(UZFS_EINVAL, "not a regular file");
    if (flags & (zflag::kImmutable | zflag::kAppendonly | zflag::kReadonly)) return makeError(UZFS_EPERM, "file is immutable");
    const uint64_t size = zu64(m_table, *z, A::Size);
    if (offset >= size || len == 0) return {};
    len = std::min(len, size - offset);
    if (auto r = m_os.freeRange(obj, offset, len); !r) return r;
    const Timespec t = now();
    if (auto r = zsetTime(m_os, m_table, *z, A::Mtime, t); !r) return r;
    if (auto r = zsetTime(m_os, m_table, *z, A::Ctime, t); !r) return r;
    if (fuids())
        if (auto r = zset64(m_os, m_table, *z, A::Flags, flags | zflag::kArchive | zflag::kAvModified); !r) return r;
    return storeZnode(*z);
}

Result<void> Filesystem::setattr(uint64_t obj, const SetAttr& s) {
    if (auto r = requireWritable(); !r) return r;
    if (s.size) {
        if (auto r = truncate(obj, *s.size); !r) return r;
    }
    auto z = loadZnode(obj);
    if (!z) return z.error();
    uint64_t mode = zu64(m_table, *z, A::Mode), flags = zu64(m_table, *z, A::Flags);
    const bool isDir = (mode & kIfMt) == kIfDir;
    const bool onlyFlags = !s.mode && !s.uid && !s.gid && !s.atime && !s.mtime && !s.ctime && !s.crtime && !s.projid;
    if ((flags & zflag::kImmutable) && !onlyFlags) return makeError(UZFS_EPERM, "object is immutable");
    const Timespec t = now();
    uint64_t uid = zu64(m_table, *z, A::Uid), gid = zu64(m_table, *z, A::Gid);
    bool aclChanged = false;
    std::vector<Ace> aces;
    if (s.mode || s.uid || s.gid) {
        auto a = aclOf(*z);
        if (!a) return a.error();
        aces = std::move(*a);
        if (aces.empty()) aces = modeAcl(mode, isDir);
    }
    if (s.uid) uid = *s.uid;
    if (s.gid) gid = *s.gid;
    if (s.mode) {   // S36 §4.7
        const uint64_t m = (mode & kIfMt) | (*s.mode & 07777);
        auto na = chmodAcl(aces, flags & pflag::kAclTrivial, m, isDir, m_params.aclmode);
        if (!na) return na.error();
        aces = std::move(*na);
        aclChanged = true;
        mode = (mode & kIfMt) | (m & 07000);
    }
    if (s.mode || s.uid || s.gid) {   // the mode follows the ACL with the new owner (S36 §4.4)
        auto dm = modeFromAcl(aces, uid, gid, mode);
        mode = (mode & ~uint64_t(0777)) | (dm.mode & 0777);
        if (aclChanged) {
            if (auto r = putAcl(*z, aces); !r) return r;
            flags = aclFlags(aces, isDir, flags, dm.noExecsDenied) | (flags & ~(pflag::kAclWide | pflag::kNoExecsDenied));
        } else {
            flags = dm.noExecsDenied ? flags | pflag::kNoExecsDenied : flags & ~pflag::kNoExecsDenied;
        }
        if (auto r = zset64(m_os, m_table, *z, A::Mode, mode); !r) return r;
        if (auto r = zset64(m_os, m_table, *z, A::Uid, uid); !r) return r;
        if (auto r = zset64(m_os, m_table, *z, A::Gid, gid); !r) return r;
    }
    if (s.flags) flags = (flags & ~zflag::kSettable) | (*s.flags & zflag::kSettable);
    if (s.projid) {
        if (!m_params.project) return makeError(UZFS_ENOTSUP, "project accounting is not enabled for this filesystem");
        if (*s.projid >= 0xFFFFFFFFull) return makeError(UZFS_EINVAL, "invalid project ID (S37 §3.4)");
        if (zfind(m_table, *z, A::Projid)) {
            if (auto r = zset64(m_os, m_table, *z, A::Projid, *s.projid); !r) return r;
        } else {
            if (z->legacy && (mode & kIfMt) != kIfLnk)
                if (auto r = convertLegacy(*z); !r) return r;
            if (z->legacy) return makeError(UZFS_ENOTSUP, "project IDs on legacy symbolic links");
            // S34 §5.4.3: the canonical rewrite with PROJID 13th, carrying every attribute.
            if (auto r = m_table.ensureRegistered(m_os); !r) return r;
            const A order[] = {A::Mode, A::Size, A::Gen, A::Uid, A::Gid, A::Parent, A::Flags, A::Atime, A::Mtime,
                               A::Ctime, A::Crtime, A::Links, A::Projid, A::Rdev, A::DaclCount, A::DaclAces,
                               A::Xattr, A::Scanstamp, A::Dxattr};
            SaList next, rest = z->attrs;
            for (A a : order) {
                if (a == A::Projid) {
                    next.push_back({*m_table.num(A::Projid), u64bytes(*s.projid, z->order)});
                    continue;
                }
                auto num = m_table.num(a);
                if (!num) continue;
                auto it = std::find_if(rest.begin(), rest.end(), [&](const SaItem& i) { return i.num == *num; });
                if (it == rest.end()) continue;
                if (a == A::Xattr && load64(it->bytes.data(), z->order) == 0) {
                    rest.erase(it);
                    continue;
                }
                next.push_back(std::move(*it));
                rest.erase(it);
            }
            for (auto& i : rest) next.push_back(std::move(i));
            z->attrs = std::move(next);
        }
        flags |= zflag::kProjid;
    }
    if (s.atime)
        if (auto r = zsetTime(m_os, m_table, *z, A::Atime, *s.atime); !r) return r;
    if (s.mtime)
        if (auto r = zsetTime(m_os, m_table, *z, A::Mtime, *s.mtime); !r) return r;
    if (s.crtime)
        if (auto r = zsetTime(m_os, m_table, *z, A::Crtime, *s.crtime); !r) return r;
    if (auto r = zsetTime(m_os, m_table, *z, A::Ctime, s.ctime.value_or(t)); !r) return r;
    if (fuids() && !s.flags) flags |= zflag::kArchive | (s.mtime ? zflag::kAvModified : 0);
    if (auto r = zset64(m_os, m_table, *z, A::Flags, flags); !r) return r;
    return storeZnode(*z);
}

Result<void> Filesystem::setAcl(uint64_t obj, const std::vector<Ace>& aces, std::optional<uint64_t> wide) {
    if (auto r = requireWritable(); !r) return r;
    if (auto r = validateAcl(aces); !r) return r;
    auto z = loadZnode(obj);
    if (!z) return z.error();
    uint64_t mode = zu64(m_table, *z, A::Mode), flags = zu64(m_table, *z, A::Flags);
    if (flags & zflag::kImmutable) return makeError(UZFS_EPERM, "object is immutable");
    const bool isDir = (mode & kIfMt) == kIfDir;
    for (const Ace& a : aces)   // S36 §5.2: every FUID with index ≥ 1 is in the table
        if (!a.abstractKind() && (a.who >> 32)) {
            auto d = fuidDomain(uint32_t(a.who >> 32));
            if (!d) return d.error();
            if (d->empty()) return makeError(UZFS_EINVAL, "ACE names a FUID whose domain is not in the FUID table");
        }
    auto dm = modeFromAcl(aces, zu64(m_table, *z, A::Uid), zu64(m_table, *z, A::Gid), mode);   // S36 §4.8
    mode = (mode & ~uint64_t(0777)) | (dm.mode & 0777);
    if (auto r = putAcl(*z, aces); !r) return r;
    const uint64_t keep = wide ? *wide : flags;
    flags = (flags & ~(pflag::kAclWide | pflag::kNoExecsDenied)) | aclFlags(aces, isDir, keep, dm.noExecsDenied);
    if (fuids()) flags |= zflag::kArchive;
    if (auto r = zset64(m_os, m_table, *z, A::Mode, mode); !r) return r;
    if (auto r = zset64(m_os, m_table, *z, A::Flags, flags); !r) return r;
    if (auto r = zsetTime(m_os, m_table, *z, A::Ctime, now()); !r) return r;
    return storeZnode(*z);
}

// --- extended attributes ------------------------------------------------------------------

Result<uint64_t> Filesystem::xattrDir(Znode& z, bool create) {
    const uint64_t xd = zu64(m_table, z, A::Xattr);
    if (xd || !create) return xd;
    // S38 §2.1: mode 041777, owner and group of the file, parent the file.
    const uint64_t uid = zu64(m_table, z, A::Uid), gid = zu64(m_table, z, A::Gid);
    auto d = allocZnode(z, kIfDir | 01777, uid, gid, 0, {}, nullptr, 0, 0, true, z.obj, std::nullopt, std::nullopt, std::nullopt);
    if (!d) return d.error();
    if (z.legacy && (zu64(m_table, z, A::Mode) & kIfMt) != kIfLnk)
        if (auto r = convertLegacy(z); !r) return r.error();
    if (auto r = zset64(m_os, m_table, z, A::Xattr, *d); !r) return r.error();
    return *d;
}

Result<void> Filesystem::setXattr(uint64_t obj, const std::string& name, std::span<const uint8_t> value, int flags) {
    if (auto r = requireWritable(); !r) return r;
    if (m_params.xattr == 0) return makeError(UZFS_ENOTSUP, "xattr=off");
    if (name.empty() || name.size() > 255 || name.find('\0') != std::string::npos || name.find('/') != std::string::npos)
        return makeError(UZFS_EINVAL, "invalid extended attribute name");
    auto z = loadZnode(obj);
    if (!z) return z.error();
    if (zu64(m_table, *z, A::Flags) & zflag::kImmutable) return makeError(UZFS_EPERM, "object is immutable");
    if (zu64(m_table, *z, A::Flags) & zflag::kXattr) return makeError(UZFS_EINVAL, "extended attributes have no attributes (S38 §2.1)");
    auto sa = saXattrs(*z);
    if (!sa) return sa.error();
    NvList list = *sa ? std::move(**sa) : NvList(codec::kNvUniqueName);
    const bool hadDxattr = zfind(m_table, *z, A::Dxattr) != nullptr;
    uint64_t xd = zu64(m_table, *z, A::Xattr);
    auto inDir = [&](const std::string& n) -> Result<std::optional<std::pair<std::string, uint64_t>>> {
        if (!xd) return std::optional<std::pair<std::string, uint64_t>>();
        return dirFind(xd, n, NameMatch::ExactCase);
    };
    const std::string alias = forbiddenXattrPrefix(name) ? std::string() : "user." + name;
    bool exists = list.has(name) || (!alias.empty() && list.has(alias));
    if (!exists) {
        auto f = inDir(name);
        if (!f) return f.error();
        exists = f->has_value();
        if (!exists && !alias.empty()) {
            auto g = inDir(alias);
            if (!g) return g.error();
            exists = g->has_value();
        }
    }
    if (flags == 1 && exists) return makeError(UZFS_EEXIST, "extended attribute exists");
    if (flags == 2 && !exists) return makeError(UZFS_ENOENT, "no such extended attribute");
    const Timespec t = now();
    // Removes `n` from the directory form.
    auto removeFromDir = [&](const std::string& n) -> Result<void> {
        auto f = inDir(n);
        if (!f) return f.error();
        if (!*f) return {};
        auto dz = loadZnode(xd);
        if (!dz) return dz.error();
        if (auto r = dirRemove(xd, (*f)->first); !r) return r;
        if (auto r = freeObject((*f)->second & ((uint64_t(1) << 48) - 1)); !r) return r;
        return touchDir(*dz, -1, 0, t);
    };
    bool storedSa = false;
    if (m_params.xattr == 2 && !z->legacy && value.size() <= kSaXattrMaxValue) {   // S38 §4.2
        NvList next = list;
        auto before = codec::nvPack(list, codec::NvEncoding::Xdr);
        if (!before) return before.error();
        next.remove(name);
        if (!alias.empty()) next.remove(alias);
        next.addByteArray(name, std::vector<uint8_t>(value.begin(), value.end()));
        auto packed = codec::nvPack(next, codec::NvEncoding::Xdr);
        if (!packed) return packed.error();
        if (before->size() <= kSaXattrMaxList && packed->size() <= kSaAttrMax) {
            auto r = zset(m_os, m_table, *z, A::Dxattr, std::move(*packed));
            if (!r) return r;
            storedSa = true;
            list = std::move(next);
        }
    }
    if (storedSa) {
        if (auto r = removeFromDir(name); !r) return r;
        if (!alias.empty())
            if (auto r = removeFromDir(alias); !r) return r;
    } else {
        // Directory form: create or rewrite the attribute file.
        auto d = xattrDir(*z, true);
        if (!d) return d.error();
        xd = *d;
        if (!alias.empty())
            if (auto r = removeFromDir(alias); !r) return r;
        auto f = inDir(name);
        if (!f) return f.error();
        uint64_t file;
        if (*f) {
            file = (*f)->second & ((uint64_t(1) << 48) - 1);
            if (auto r = truncate(file, 0); !r) return r;
        } else {
            auto dz = loadZnode(xd);
            if (!dz) return dz.error();
            auto c = allocZnode(*dz, kIfReg | 0644, zu64(m_table, *z, A::Uid), zu64(m_table, *z, A::Gid),
                                0, {}, nullptr, 0, 0, false, xd, std::nullopt, std::nullopt, std::nullopt);
            if (!c) return c.error();
            file = *c;
            if (auto r = dirAdd(xd, name, file, kIfReg); !r) return r;
            if (auto r = touchDir(*dz, 1, 0, t); !r) return r;
        }
        if (!value.empty())
            if (auto r = write(file, 0, value); !r) return r.error();
        const bool inSa = list.has(name) || (!alias.empty() && list.has(alias));
        if (inSa) {
            list.remove(name);
            if (!alias.empty()) list.remove(alias);
            auto packed = codec::nvPack(list, codec::NvEncoding::Xdr);
            if (!packed) return packed.error();
            if (auto r = zset(m_os, m_table, *z, A::Dxattr, std::move(*packed)); !r) return r;
        }
    }
    (void)hadDxattr;
    if (auto r = zsetTime(m_os, m_table, *z, A::Ctime, t); !r) return r;
    if (fuids())
        if (auto r = zset64(m_os, m_table, *z, A::Flags, zu64(m_table, *z, A::Flags) | zflag::kArchive); !r) return r;
    return storeZnode(*z);
}

Result<void> Filesystem::removeXattr(uint64_t obj, const std::string& name) {
    if (auto r = requireWritable(); !r) return r;
    auto z = loadZnode(obj);
    if (!z) return z.error();
    if (zu64(m_table, *z, A::Flags) & zflag::kImmutable) return makeError(UZFS_EPERM, "object is immutable");
    auto sa = saXattrs(*z);
    if (!sa) return sa.error();
    const std::string alias = forbiddenXattrPrefix(name) ? std::string() : "user." + name;
    bool found = false;
    const Timespec t = now();
    if (*sa) {
        NvList list = std::move(**sa);
        bool changed = list.remove(name);
        if (!alias.empty()) changed = list.remove(alias) || changed;
        if (changed) {   // an empty nvlist stays (S38 §2.2)
            auto packed = codec::nvPack(list, codec::NvEncoding::Xdr);
            if (!packed) return packed.error();
            if (auto r = zset(m_os, m_table, *z, A::Dxattr, std::move(*packed)); !r) return r;
            found = true;
        }
    }
    const uint64_t xd = zu64(m_table, *z, A::Xattr);
    if (xd) {
        for (const std::string& n : {name, alias}) {
            if (n.empty()) continue;
            auto f = dirFind(xd, n, NameMatch::ExactCase);
            if (!f) return f.error();
            if (!*f) continue;
            auto dz = loadZnode(xd);
            if (!dz) return dz.error();
            if (auto r = dirRemove(xd, (*f)->first); !r) return r;
            if (auto r = freeObject((*f)->second & ((uint64_t(1) << 48) - 1)); !r) return r;
            if (auto r = touchDir(*dz, -1, 0, t); !r) return r;
            found = true;
        }
    }
    if (!found) return makeError(UZFS_ENOENT, "no such extended attribute: " + name);
    if (auto r = zsetTime(m_os, m_table, *z, A::Ctime, t); !r) return r;
    if (fuids())
        if (auto r = zset64(m_os, m_table, *z, A::Flags, zu64(m_table, *z, A::Flags) | zflag::kArchive); !r) return r;
    return storeZnode(*z);
}

Result<void> Filesystem::replayMkxattr(uint64_t file, uint64_t obj, uint8_t slots, uint64_t gen, uint64_t mode, uint64_t uid,
                                       uint64_t gid, const Timespec& crtime) {
    if (auto r = requireWritable(); !r) return r;
    auto z = loadZnode(file);
    if (!z) return z.error();
    if (zu64(m_table, *z, A::Xattr)) return makeError(UZFS_EEXIST, "the file already has an xattr directory");
    m_force = Force{obj, gen, slots, crtime};
    auto d = allocZnode(*z, (mode & 07777) | kIfDir, uid, gid, 0, {}, nullptr, 0, 0, true, file, crtime, crtime, crtime);
    if (!d) return d.error();
    if (z->legacy && (zu64(m_table, *z, A::Mode) & kIfMt) != kIfLnk)
        if (auto r = convertLegacy(*z); !r) return r;
    if (auto r = zset64(m_os, m_table, *z, A::Xattr, *d); !r) return r;
    return storeZnode(*z);
}

Result<void> Filesystem::setQuota(QuotaKind k, uint64_t id, uint64_t limit) {
    if (auto r = requireWritable(); !r) return r;
    if (m_version < 4) return makeError(UZFS_ENOTSUP, "quotas need ZPL version 4 (S37 §2.4)");
    const bool project = k == QuotaKind::Project || k == QuotaKind::ProjectObj;
    if (project && !m_params.project) return makeError(UZFS_ENOTSUP, "project quotas need project accounting (S37 §2.4)");
    if (project ? id >= 0xFFFFFFFFull : (id & 0xFFFFFFFFull) == 0xFFFFFFFFull && (id >> 32) == 0)
        return makeError(UZFS_EINVAL, "invalid identity for a quota (S37 §2.4)");
    if ((id >> 32) != 0) {   // a FUID: its domain must be in the table (S36 §5.2)
        auto d = fuidDomain(uint32_t(id >> 32));
        if (!d) return d.error();
        if (d->empty()) return makeError(UZFS_EINVAL, "FUID domain not in the FUID table");
    }
    uint64_t& obj = m_quotaObj[size_t(k)];
    if (!obj) {
        if (limit == 0) return {};
        auto o = zap::ZapWriter::create(m_os, 40);   // S37 §2.4: type 40
        if (!o) return o.error();
        obj = *o;
        if (auto r = zap::ZapWriter(m_os, 1).setUint64(quotaEntryName(k), obj); !r) return r;
    }
    if (limit == 0) {
        auto r = zap::ZapWriter(m_os, obj).remove(hex64(id));
        if (!r && r.error().code == UZFS_ENOENT) return {};
        return r;
    }
    return zap::ZapWriter(m_os, obj).setUint64(hex64(id), limit);
}

// --- FUID table -----------------------------------------------------------------------------

Result<void> Filesystem::storeFuids() {
    // S36 §5.2: the whole nvlist, elements sorted by domain.
    std::vector<std::pair<std::string, uint64_t>> byDomain;
    for (size_t i = 0; i < m_fuidDomains.size(); ++i)
        if (!m_fuidDomains[i].empty()) byDomain.emplace_back(m_fuidDomains[i], i + 1);
    std::sort(byDomain.begin(), byDomain.end());
    std::vector<NvList> elems;
    for (auto& [d, idx] : byDomain) {
        NvList e(codec::kNvUniqueName);
        e.addUint64("fuid_idx", idx);
        e.addUint64("fuid_offset", 0);
        e.addString("fuid_domain", d);
        elems.push_back(std::move(e));
    }
    NvList top(codec::kNvUniqueName);
    top.addNvListArray("fuid_nvlist", std::move(elems));
    auto packed = codec::nvPack(top, codec::NvEncoding::Xdr);
    if (!packed) return packed.error();
    if (!m_fuidObj) {
        auto o = m_os.createObject(35, 16384, 36, 8);
        if (!o) return o.error();
        m_fuidObj = *o;
        if (auto r = zap::ZapWriter(m_os, 1).setUint64("FUID", m_fuidObj); !r) return r;
    }
    auto info = m_os.info(m_fuidObj);
    if (!info) return info.error();
    std::vector<uint8_t> data(*packed);
    if (info->logicalSize() > data.size())
        if (auto r = m_os.freeRange(m_fuidObj, data.size(), info->logicalSize() - data.size()); !r) return r;
    if (auto r = m_os.write(m_fuidObj, 0, data); !r) return r;
    std::vector<uint8_t> bonus(8);
    store64(bonus.data(), packed->size(), m_os.order());
    return m_os.setBonus(m_fuidObj, bonus);
}

Result<uint32_t> Filesystem::fuidIndex(const std::string& domain, bool create) {
    if (domain.empty()) return makeError(UZFS_EINVAL, "empty FUID domain");
    if (auto r = loadFuids(); !r) return r.error();
    for (size_t i = 0; i < m_fuidDomains.size(); ++i)
        if (m_fuidDomains[i] == domain) return uint32_t(i + 1);
    if (!create) return makeError(UZFS_ENOENT, "domain not in the FUID table");
    if (auto r = requireWritable(); !r) return r.error();
    m_fuidDomains.push_back(domain);
    if (auto r = storeFuids(); !r) {
        m_fuidDomains.pop_back();
        return r.error();
    }
    return uint32_t(m_fuidDomains.size());
}

// --- delete queue -------------------------------------------------------------------------------

Result<size_t> Filesystem::drainDeleteQueue(size_t max) {
    if (auto r = requireWritable(); !r) return r.error();
    std::vector<uint64_t> queued;
    auto z = openZap(m_os, m_deleteQueue);
    if (!z) return z.error();
    if (auto r = z->forEach([&](const zap::ZapEntry& e) {
            if (!e.values.empty()) queued.push_back(e.values[0]);
            return queued.size() < max;
        });
        !r)
        return r.error();
    for (uint64_t obj : queued)
        if (auto r = freeObject(obj); !r) return r.error();
    return queued.size();
}

// --- mkfs ---------------------------------------------------------------------------------------

Result<void> mkfs(write::ObjectWriter& os, const MkfsOptions& o) {
    if (o.version != 5) return makeError(UZFS_ENOTSUP, "only ZPL version 5 filesystems are created");
    if (o.casesensitivity > 2) return makeError(UZFS_EINVAL, "invalid casesensitivity");
    if (o.normalization != 0 && o.normalization != 0x10 && o.normalization != 0x20 && o.normalization != 0x50 &&
        o.normalization != 0x60)
        return makeError(UZFS_EINVAL, "invalid normalization");
    const uint64_t utf8 = o.normalization ? 1 : o.utf8only;   // S33 §4.2
    // 1–2: master node (S33 §5.2).
    if (auto r = os.createObjectAt(1, 21, 512, 0, 0); !r) return r;
    if (auto r = zap::ZapWriter::createAt(os, 1, 21); !r) return r;
    zap::ZapWriter mn(os, 1);
    if (auto r = mn.setUint64("normalization", o.normalization); !r) return r;
    if (auto r = mn.setUint64("utf8only", utf8); !r) return r;
    if (auto r = mn.setUint64("casesensitivity", o.casesensitivity); !r) return r;
    if (o.storeDefaultQuotas)
        for (const char* q : {"defaultuserquota", "defaultgroupquota", "defaultprojectquota", "defaultuserobjquota",
                              "defaultgroupobjquota", "defaultprojectobjquota"})
            if (auto r = mn.setUint64(q, 0); !r) return r;
    if (auto r = mn.setUint64("VERSION", o.version); !r) return r;
    // 3: SA master node.
    auto sam = zap::ZapWriter::create(os, 45);
    if (!sam) return sam.error();
    if (auto r = mn.setUint64("SA_ATTRS", *sam); !r) return r;
    // 4: delete queue.
    auto dq = zap::ZapWriter::create(os, 22);
    if (!dq) return dq.error();
    if (auto r = mn.setUint64("DELETE_QUEUE", *dq); !r) return r;
    // 5: root directory; its attributes are the first SA write.
    const uint64_t dirflags = o.normalization | (o.casesensitivity ? 0x02 : 0);
    write::ObjectWriter::ObjectSpec spec;
    spec.type = 20;
    spec.dataBlockSize = 512;
    spec.bonusType = kBonusSa;
    spec.slots = uint8_t(std::min<uint32_t>(std::max<uint32_t>(o.dnodeSize, 512) / 512, 32));
    spec.nblkptr = 1;
    auto root = os.createObjectSpec(spec, kMaxZplObject);
    if (!root) return root.error();
    if (auto r = zap::ZapWriter::createAt(os, *root, 20, dirflags); !r) return r;
    auto table = SaTable::load(os, *sam);
    if (!table) return table.error();
    NewObject n;
    n.mode = kIfDir | 0755;
    n.size = 2;
    n.gen = o.txg;
    n.uid = o.uid;
    n.gid = o.gid;
    n.parent = *root;
    n.links = 2;
    n.atime = n.mtime = n.ctime = n.crtime = o.now;
    n.project = o.project;
    n.aces = modeAcl(n.mode, true);
    auto dm = modeFromAcl(n.aces, o.uid, o.gid, n.mode);
    n.flags = zflag::kArchive | zflag::kAvModified | pflag::kAclTrivial | pflag::kAclAutoInherit |
              (dm.noExecsDenied ? pflag::kNoExecsDenied : 0) | (o.project ? zflag::kProjid : 0);
    auto attrs = buildAttrs(os, *table, n);
    if (!attrs) return attrs.error();
    if (auto r = writeNewAttrs(os, *table, *root, *attrs); !r) return r;
    // 6: ROOT.
    return mn.setUint64("ROOT", *root);
}

} // namespace userzfs::zpl
