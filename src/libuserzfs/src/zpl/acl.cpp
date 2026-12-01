// acl.cpp — ACLs (S36 §2–§4).
#include "acl.h"

#include "../codec/byteorder.h"

#include <cstring>

namespace userzfs::zpl {

using namespace ace;

size_t aceSize(const Ace& a) {   // S36 §4.1
    if (a.type >= 5 && a.type <= 8) return 48;
    if ((a.type == kAllow || a.type == kDeny) && a.abstractKind()) return 8;
    return 16;
}

bool aceValid(const Ace& a) {   // S36 §4.2
    if (a.type > 16) return false;
    if (a.type <= 3) {
        const uint16_t k = a.kind();
        if (k != kKindOwner && k != kKindGroup && k != kKindEveryone && k != kKindUser && k != kKindNamedGroup) return false;
    }
    return true;
}

std::vector<Ace> parseFuidAces(std::span<const uint8_t> b, uint64_t count, ByteOrder o) {
    std::vector<Ace> out;
    size_t off = 0;
    for (uint64_t i = 0; i < count; ++i) {
        if (off + 8 > b.size()) break;
        Ace a;
        a.type = codec::load16(b.data() + off, o);
        a.flags = codec::load16(b.data() + off + 2, o);
        a.mask = codec::load32(b.data() + off + 4, o);
        const size_t sz = aceSize(a);
        if (off + sz > b.size()) break;   // S36 §4.1: the ACL ends there
        if (sz >= 16) a.who = codec::load64(b.data() + off + 8, o);
        if (sz == 48) {
            std::memcpy(a.objectType.data(), b.data() + off + 16, 16);
            std::memcpy(a.inheritedObjectType.data(), b.data() + off + 32, 16);
        }
        out.push_back(a);
        off += sz;
    }
    return out;
}

std::vector<uint8_t> encodeFuidAces(const std::vector<Ace>& aces, ByteOrder o) {
    std::vector<uint8_t> out;
    for (const Ace& a : aces) {
        const size_t sz = aceSize(a), off = out.size();
        out.resize(off + sz, 0);
        codec::store16(out.data() + off, a.type, o);
        codec::store16(out.data() + off + 2, a.flags, o);
        codec::store32(out.data() + off + 4, a.mask, o);
        if (sz >= 16) codec::store64(out.data() + off + 8, a.who, o);
        if (sz == 48) {
            std::memcpy(out.data() + off + 16, a.objectType.data(), 16);
            std::memcpy(out.data() + off + 32, a.inheritedObjectType.data(), 16);
        }
    }
    return out;
}

std::vector<Ace> parseV0Aces(std::span<const uint8_t> b, uint64_t count, ByteOrder o) {
    std::vector<Ace> out;
    for (uint64_t i = 0; i < count && (i + 1) * 12 <= b.size(); ++i) {   // S36 §2.2
        const uint8_t* p = b.data() + i * 12;
        Ace a;
        a.who = codec::load32(p, o);
        a.mask = codec::load32(p + 4, o);
        a.flags = codec::load16(p + 8, o);
        a.type = codec::load16(p + 10, o);
        if (a.abstractKind()) a.who = 0;
        out.push_back(a);
    }
    return out;
}

namespace {

struct ModeMasks {
    uint32_t allow0 = 0, deny1 = 0, deny2 = 0, owner = 0, group = 0, everyone = 0;
};

ModeMasks masksFor(uint64_t m, bool isDir) {   // S36 §4.3
    ModeMasks k;
    const uint32_t R = kReadData, W = kWriteData | kAppendData | (isDir ? kDeleteChild : 0), X = kExecute;
    const struct { uint32_t perm; unsigned shift; } ps[3] = {{R, 2}, {W, 1}, {X, 0}};
    k.owner = 0x001E0198;
    k.group = k.everyone = 0x00120088;
    for (const auto& p : ps) {
        const bool u = (m >> (6 + p.shift)) & 1, g = (m >> (3 + p.shift)) & 1, o = (m >> p.shift) & 1;
        if (u && !g && o) k.allow0 |= p.perm;
        if (!u && (g || o)) k.deny1 |= p.perm;
        if (!g && o) k.deny2 |= p.perm;
        if (u) k.owner |= p.perm;
        if (g) k.group |= p.perm;
        if (o) k.everyone |= p.perm;
    }
    return k;
}

Ace abstractAce(uint16_t type, uint16_t kind, uint32_t mask) {
    Ace a;
    a.type = type;
    a.flags = kind;
    a.mask = mask;
    return a;
}

} // namespace

uint32_t modeAclGroupMask(uint64_t mode, bool isDir) { return masksFor(mode, isDir).group; }

std::vector<Ace> modeAcl(uint64_t mode, bool isDir, const std::vector<Ace>& preserved) {
    const ModeMasks k = masksFor(mode, isDir);
    std::vector<Ace> out;
    if (k.allow0) out.push_back(abstractAce(kAllow, kKindOwner, k.allow0));
    if (k.deny1) out.push_back(abstractAce(kDeny, kKindOwner, k.deny1));
    if (k.deny2) out.push_back(abstractAce(kDeny, kKindGroup, k.deny2));
    out.insert(out.end(), preserved.begin(), preserved.end());
    out.push_back(abstractAce(kAllow, kKindOwner, k.owner));
    out.push_back(abstractAce(kAllow, kKindGroup, k.group));
    out.push_back(abstractAce(kAllow, kKindEveryone, k.everyone));
    return out;
}

bool aclTrivial(const std::vector<Ace>& aces) {   // S36 §4.3 "Trivial"
    for (const Ace& a : aces) {
        if (!a.abstractKind()) return false;
        if (a.flags & kInheritBits) return false;
        if (a.type == kDeny && (a.mask & (kReadAcl | kReadAttributes))) return false;
        if (a.mask & kDelete) return false;
        if ((a.mask & kDeleteChild) && !(a.mask & kWriteData)) return false;
        if (a.type == kAllow && a.kind() != kKindOwner &&
            (a.mask & (kWriteOwner | kWriteAcl | kWriteAttributes | kWriteNamedAttrs)))
            return false;
        if (a.type != kAllow && a.type != kDeny) return false;
    }
    return true;
}

DerivedMode modeFromAcl(const std::vector<Ace>& aces, uint64_t owner, uint64_t group, uint64_t mode) {
    DerivedMode d;   // S36 §4.4
    d.mode = mode & (0170000 | 07000);
    unsigned seen = 0;
    bool namedExecDenied = false;
    for (const Ace& a : aces) {
        if (!aceValid(a) || (a.flags & kInheritOnly)) continue;
        bool cls[3] = {false, false, false};   // owner, group, other
        const uint16_t k = a.kind();
        if (k == kKindOwner || (k == kKindUser && a.who == owner)) cls[0] = true;
        else if (k == kKindGroup || (k == kKindNamedGroup && a.who == group)) cls[1] = true;
        else if (k == kKindEveryone) cls[0] = cls[1] = cls[2] = true;
        else {
            if (a.type == kDeny && (a.mask & kExecute)) namedExecDenied = true;
            continue;
        }
        const struct { uint32_t bit; unsigned shift; } ps[3] = {{kReadData, 2}, {kWriteData, 1}, {kExecute, 0}};
        for (int c = 0; c < 3; ++c) {
            if (!cls[c]) continue;
            for (const auto& p : ps) {
                if (!(a.mask & p.bit)) continue;
                const unsigned bit = 1u << ((2 - c) * 3 + p.shift);
                if (seen & bit) continue;
                seen |= bit;
                if (a.type == kAllow) d.mode |= bit;
            }
        }
    }
    const unsigned execs = 0111;
    d.noExecsDenied = !namedExecDenied && (seen & execs) == execs && (d.mode & execs) == execs;
    return d;
}

uint64_t aclFlags(const std::vector<Ace>& aces, bool isDir, uint64_t keep, bool noExecsDenied) {
    uint64_t f = keep & (pflag::kAclProtected | pflag::kAclDefaulted | pflag::kAclAutoInherit);
    for (const Ace& a : aces) {
        if (isDir && (a.flags & (kFileInherit | kDirInherit))) f |= pflag::kInheritAce;
        if (a.type >= 5 && a.type <= 8) f |= pflag::kAclObjAce;
    }
    if (aclTrivial(aces)) f |= pflag::kAclTrivial;
    if (noExecsDenied) f |= pflag::kNoExecsDenied;
    return f;
}

NewAcl inheritAcl(const std::vector<Ace>& parent, uint64_t parentFlags, bool parentIsXattrDir, ObjKind kind, uint64_t mode,
                  unsigned I, unsigned A, uint64_t owner, uint64_t group) {
    NewAcl out;   // S36 §4.6
    const bool isDir = kind == ObjKind::Directory;
    if (!(parentFlags & pflag::kInheritAce) || parentIsXattrDir) {   // step 1
        out.aces = modeAcl(mode, isDir);
        auto dm = modeFromAcl(out.aces, owner, group, mode);
        out.mode = mode;
        out.flags = pflag::kAclTrivial | (dm.noExecsDenied ? pflag::kNoExecsDenied : 0);
        return out;
    }
    bool needModeAcl = true;
    std::vector<Ace> copied;
    if (I != 0 && kind != ObjKind::Symlink) {   // step 2
        for (const Ace& e : parent) {
            if (!aceValid(e)) continue;
            if (I == 1 && e.type == kAllow) continue;
            const bool usable = (isDir && (e.flags & kDirInherit)) ||
                                ((e.flags & kFileInherit) && !(isDir && (e.flags & kNoPropagate)));
            if (!usable) continue;
            if ((I == 3 || I == 5) && e.abstractKind() &&
                (kind == ObjKind::Regular || (isDir && (e.flags & kDirInherit))))
                needModeAcl = false;
            Ace c = e;
            if (c.type == kAllow) {
                if (I == 5 && !isDir && !(mode & 0111)) c.mask &= ~kExecute;
                if (I == 4) c.mask &= ~(kWriteAcl | kWriteOwner);
            }
            if (!isDir || (e.flags & kNoPropagate)) {
                c.flags = uint16_t((e.flags & ~0x8F) | kInherited);
            } else {
                c.flags = uint16_t(e.flags | kInherited);
                if ((e.flags & kFileInherit) && !(e.flags & kDirInherit)) c.flags |= kInheritOnly;
                else c.flags &= uint16_t(~kInheritOnly);
            }
            copied.push_back(c);
        }
        if (A == 4 && !copied.empty()) needModeAcl = false;
    }
    uint64_t flags = 0;
    if (needModeAcl && isDir) flags |= pflag::kAclAutoInherit;   // step 3
    if (needModeAcl) {   // step 4
        if (A == 2 && I != 3 && I != 5) {
            const uint32_t gm = modeAclGroupMask(mode, isDir);
            for (Ace& p : copied)
                if (p.type == kAllow && !(p.flags & kInheritOnly)) p.mask &= gm;
        }
        out.aces = modeAcl(mode, isDir, copied);
    } else {
        out.aces = std::move(copied);
    }
    auto dm = modeFromAcl(out.aces, owner, group, mode);   // step 5
    out.mode = dm.mode;
    out.flags = aclFlags(out.aces, isDir, flags, dm.noExecsDenied);
    return out;
}

NewAcl suppliedAcl(const std::vector<Ace>& aces, uint64_t wide, bool isDir, uint64_t mode, uint64_t owner, uint64_t group) {
    NewAcl out;
    out.aces = aces;
    auto dm = modeFromAcl(aces, owner, group, mode);
    out.mode = dm.mode;
    out.flags = aclFlags(aces, isDir, wide, dm.noExecsDenied);
    return out;
}

Result<std::vector<Ace>> chmodAcl(const std::vector<Ace>& aces, uint64_t trivialFlag, uint64_t m, bool isDir, unsigned A) {
    if (A == 4 && !trivialFlag) return makeError(UZFS_EPERM, "aclmode=restricted: chmod of an object with a non-trivial ACL");
    if (A == 0) return modeAcl(m, isDir);
    std::vector<Ace> kept;
    const uint32_t gm = modeAclGroupMask(m, isDir);
    for (const Ace& a : aces) {
        Ace k = a;
        if (a.abstractKind()) {
            if (!(isDir && (a.flags & (kFileInherit | kDirInherit)))) continue;
            k.flags |= kInheritOnly;
        }
        if (A == 2 && k.type == kAllow && !(k.flags & kInheritOnly)) k.mask &= gm;
        kept.push_back(k);
    }
    return modeAcl(m, isDir, kept);
}

Result<void> validateAcl(const std::vector<Ace>& aces) {
    if (aces.empty() || aces.size() > 1024) return makeError(UZFS_EINVAL, "an ACL has 1 to 1024 entries (S36 §3.6)");
    for (const Ace& a : aces) {
        if (!aceValid(a)) return makeError(UZFS_EINVAL, "invalid ACE (S36 §4.2)");
        if ((a.flags & (kInheritOnly | kNoPropagate)) && !(a.flags & (kFileInherit | kDirInherit)))
            return makeError(UZFS_EINVAL, "inherit-only or no-propagate without an inherit flag (S36 §4.2)");
        if (a.abstractKind() && a.type > kDeny)
            return makeError(UZFS_EINVAL, "owner@/group@/everyone@ entries of types 2-16 are not written (S36 §2.5, Q3)");
        if (a.kind() == kKindGroup && !(a.flags & kIdentifierGroup))
            return makeError(UZFS_EINVAL, "group@ needs the identifier-group flag (S36 §6)");
    }
    return {};
}

} // namespace userzfs::zpl
