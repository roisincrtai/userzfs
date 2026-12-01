// fs_internal.h — helpers shared by the zpl sources.
#pragma once

#include "zpl.h"
#include "zapio.h"

#include "../codec/byteorder.h"
#include "../codec/nvlist.h"

namespace userzfs::zpl {

using codec::NvList;
using codec::NvType;

struct Filesystem::Znode {
    uint64_t obj = 0;
    dmu::DnodeInfo dn;
    bool legacy = false;
    ByteOrder order = ByteOrder::Little;
    SaList attrs;                 // SA: bonus attributes, then spill attributes
    size_t spillSize = 0;         // current spill block size, 0 = none
    std::vector<uint8_t> raw;     // legacy: the whole bonus
};

inline Error zcorrupt(uint64_t obj, const std::string& m) {
    return makeError(UZFS_ECORRUPT, "object " + std::to_string(obj) + ": " + m);
}

// Attribute access by name through the table.
inline const SaItem* zfind(const SaTable& t, const Filesystem::Znode& z, A a) {
    auto n = t.num(a);
    if (!n) return nullptr;
    for (const SaItem& it : z.attrs)
        if (it.num == *n) return &it;
    return nullptr;
}
inline SaItem* zfindMut(const SaTable& t, Filesystem::Znode& z, A a) {
    return const_cast<SaItem*>(zfind(t, z, a));
}
inline std::optional<uint64_t> zget64(const SaTable& t, const Filesystem::Znode& z, A a) {
    const SaItem* it = zfind(t, z, a);
    if (!it || it->bytes.size() < 8) return std::nullopt;
    return codec::load64(it->bytes.data(), z.order);
}
inline uint64_t zu64(const SaTable& t, const Filesystem::Znode& z, A a) { return zget64(t, z, a).value_or(0); }
inline Timespec zgetTime(const SaTable& t, const Filesystem::Znode& z, A a) {
    const SaItem* it = zfind(t, z, a);
    Timespec ts;
    if (it && it->bytes.size() >= 16) {
        ts.sec = int64_t(codec::load64(it->bytes.data(), z.order));
        ts.nsec = uint32_t(codec::load64(it->bytes.data() + 8, z.order));
    }
    return ts;
}

constexpr uint64_t kMaxZplObject = (uint64_t(1) << 48) - (uint64_t(1) << 40);   // S33 §5.6.1, Q4
constexpr unsigned kDirTypeShift = 60;
constexpr uint64_t kMaxObjectMask = (uint64_t(1) << 48) - 1;

inline unsigned entryType(uint64_t mode) { return unsigned((mode & kIfMt) >> 12); }

} // namespace userzfs::zpl
