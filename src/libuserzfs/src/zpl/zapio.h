// zapio.h — ZAP objects of a filesystem read through an ObjectWriter (dirty
// state included).  Internal to the zpl sources.
#pragma once

#include "../write/object_writer.h"
#include "../zap/zap.h"

#include <memory>
#include <string>

namespace userzfs::zpl {

inline Result<zap::Zap> openZap(write::ObjectWriter& os, uint64_t obj) {
    auto info = os.info(obj);
    if (!info) return info.error();
    const uint32_t bs = info->dataBlockSize;
    write::ObjectWriter* w = &os;
    const ByteOrder order = os.order();
    zap::BlockFetcher fetch = [w, obj, bs, order](uint64_t blockId) -> Result<dmu::BlockData> {
        auto buf = std::make_shared<std::vector<uint8_t>>(bs);
        if (auto r = w->read(obj, blockId * bs, *buf); !r) return r.error();
        dmu::BlockData d;
        d.bytes = buf;
        d.order = order;
        return d;
    };
    return zap::Zap::open(std::move(fetch), bs);
}

// A single uint64 entry; nullopt when absent.
inline Result<std::optional<uint64_t>> zapGet(write::ObjectWriter& os, uint64_t obj, const std::string& name) {
    auto z = openZap(os, obj);
    if (!z) return z.error();
    auto v = z->lookupUint64(name);
    if (v) return std::optional<uint64_t>(*v);
    if (v.error().code == UZFS_ENOENT) return std::optional<uint64_t>();
    return v.error();
}

inline std::string hex64(uint64_t v) {
    static const char* d = "0123456789abcdef";
    if (v == 0) return "0";
    std::string s;
    while (v) {
        s.insert(s.begin(), d[v & 15]);
        v >>= 4;
    }
    return s;
}

} // namespace userzfs::zpl
