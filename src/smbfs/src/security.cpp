// security.cpp — SID and security descriptor encoding [MS-DTYP 2.4.2, 2.4.4–2.4.6].

#include "security.h"

#include <cstdlib>

namespace userzfs::smb {

namespace {
constexpr uint16_t kSeDaclPresent = 0x0004, kSeSaclPresent = 0x0010, kSeSelfRelative = 0x8000;

bool appendAcl(Bytes& out, const std::vector<VfsAce>& aces) {
    size_t start = out.size();
    Writer w(out);
    w.u8(2);  // ACL_REVISION
    w.u8(0);
    w.u16(0);  // size, patched
    w.u16(uint16_t(aces.size()));
    w.u16(0);
    for (const VfsAce& a : aces) {
        size_t as = out.size();
        w.u8(a.type);
        w.u8(a.flags);
        w.u16(0);
        w.u32(a.mask);
        if (!appendSid(out, a.sid)) return false;
        while ((out.size() - as) % 4) out.push_back(0);
        w.put16(as + 2, uint16_t(out.size() - as));
    }
    w.put16(start + 2, uint16_t(out.size() - start));
    return true;
}

bool parseAcl(const uint8_t* p, size_t len, std::vector<VfsAce>& aces) {
    if (len < 8) return false;
    size_t size = rd16(p + 2), count = rd16(p + 4);
    if (size > len || size < 8) return false;
    size_t off = 8;
    aces.clear();
    for (size_t i = 0; i < count; ++i) {
        if (off + 4 > size) return false;
        uint8_t type = p[off], flags = p[off + 1];
        size_t asz = rd16(p + off + 2);
        if (asz < 4 || off + asz > size) return false;
        // Basic ACE layouts: ALLOWED(0), DENIED(1), AUDIT(2), ALARM(3); other
        // types (object/callback ACEs) are not representable and are skipped.
        if (type <= 3 && asz >= 16) {
            VfsAce a;
            a.type = type;
            a.flags = flags;
            a.mask = rd32(p + off + 4);
            size_t used;
            if (!parseSid(p + off + 8, asz - 8, a.sid, used)) return false;
            aces.push_back(a);
        }
        off += asz;
    }
    return true;
}
} // namespace

bool appendSid(Bytes& out, const std::string& sid) {
    if (sid.size() < 4 || sid.compare(0, 2, "S-") != 0) return false;
    std::vector<uint64_t> parts;
    size_t i = 2;
    while (i <= sid.size()) {
        size_t j = sid.find('-', i);
        if (j == std::string::npos) j = sid.size();
        if (j == i) return false;
        char* end = nullptr;
        std::string part = sid.substr(i, j - i);
        unsigned long long v = std::strtoull(part.c_str(), &end, 10);
        if (!end || *end) return false;
        parts.push_back(v);
        i = j + 1;
    }
    if (parts.size() < 2 || parts.size() > 17 || parts[0] != 1) return false;
    Writer w(out);
    w.u8(1);
    w.u8(uint8_t(parts.size() - 2));
    uint64_t auth = parts[1];
    for (int k = 5; k >= 0; --k) w.u8(uint8_t(auth >> (8 * k)));
    for (size_t k = 2; k < parts.size(); ++k) {
        if (parts[k] > 0xffffffffULL) return false;
        w.u32(uint32_t(parts[k]));
    }
    return true;
}

bool parseSid(const uint8_t* p, size_t len, std::string& sid, size_t& used) {
    if (len < 8 || p[0] != 1) return false;
    size_t n = p[1];
    if (n > 15 || len < 8 + 4 * n) return false;
    uint64_t auth = 0;
    for (int k = 0; k < 6; ++k) auth = (auth << 8) | p[2 + k];
    sid = "S-1-" + std::to_string(auth);
    for (size_t k = 0; k < n; ++k) sid += "-" + std::to_string(rd32(p + 8 + 4 * k));
    used = 8 + 4 * n;
    return true;
}

Bytes encodeSecurityDescriptor(const VfsSecurity& sec, uint32_t which) {
    Bytes out(20, 0);
    uint16_t control = kSeSelfRelative;
    out[0] = 1;
    if ((which & vfssec::kOwner) && !sec.owner.empty()) {
        size_t at = out.size();
        if (appendSid(out, sec.owner)) wr32(out.data() + 4, uint32_t(at));
        else out.resize(at);
    }
    if ((which & vfssec::kGroup) && !sec.group.empty()) {
        size_t at = out.size();
        if (appendSid(out, sec.group)) wr32(out.data() + 8, uint32_t(at));
        else out.resize(at);
    }
    if ((which & vfssec::kSacl) && sec.hasSacl) {
        size_t at = out.size();
        if (appendAcl(out, sec.sacl)) {
            wr32(out.data() + 12, uint32_t(at));
            control |= kSeSaclPresent;
        } else {
            out.resize(at);
        }
    }
    if (which & vfssec::kDacl) {
        control |= kSeDaclPresent;
        if (sec.hasDacl) {
            size_t at = out.size();
            if (appendAcl(out, sec.dacl)) wr32(out.data() + 16, uint32_t(at));
            else out.resize(at);
        }
    }
    wr16(out.data() + 2, control);
    return out;
}

bool decodeSecurityDescriptor(const uint8_t* p, size_t len, VfsSecurity& sec, uint32_t& present) {
    if (len < 20 || p[0] != 1) return false;
    uint16_t control = rd16(p + 2);
    uint32_t oOwner = rd32(p + 4), oGroup = rd32(p + 8), oSacl = rd32(p + 12), oDacl = rd32(p + 16);
    present = 0;
    sec = {};
    size_t used;
    if (oOwner) {
        if (oOwner >= len || !parseSid(p + oOwner, len - oOwner, sec.owner, used)) return false;
        present |= vfssec::kOwner;
    }
    if (oGroup) {
        if (oGroup >= len || !parseSid(p + oGroup, len - oGroup, sec.group, used)) return false;
        present |= vfssec::kGroup;
    }
    if (control & kSeDaclPresent) {
        present |= vfssec::kDacl;
        if (oDacl) {
            if (oDacl >= len || !parseAcl(p + oDacl, len - oDacl, sec.dacl)) return false;
            sec.hasDacl = true;
        }
    }
    if (control & kSeSaclPresent) {
        present |= vfssec::kSacl;
        if (oSacl) {
            if (oSacl >= len || !parseAcl(p + oSacl, len - oSacl, sec.sacl)) return false;
            sec.hasSacl = true;
        }
    }
    return true;
}

} // namespace userzfs::smb
