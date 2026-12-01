// dsl_records.cpp — S18 §3.2–3.3 record layouts.

#include "dsl_records.h"

#include <cstdio>
#include <cstring>

namespace userzfs::dsl {

using codec::load64;
using codec::store64;

std::string hexKey(uint64_t v) {
    char buf[24];
    std::snprintf(buf, sizeof buf, "%llx", static_cast<unsigned long long>(v));
    return buf;
}

Result<DirRecord> DirRecord::decode(std::span<const uint8_t> b, ByteOrder o) {
    if (b.size() < kDirRecordSize) return makeError(UZFS_ECORRUPT, "DSL directory record too short");
    DirRecord r;
    const uint8_t* p = b.data();
    r.creationTime = load64(p + 0, o);
    r.headDataset = load64(p + 8, o);
    r.parent = load64(p + 16, o);
    r.origin = load64(p + 24, o);
    r.childMap = load64(p + 32, o);
    r.used = load64(p + 40, o);
    r.compressed = load64(p + 48, o);
    r.uncompressed = load64(p + 56, o);
    r.quota = load64(p + 64, o);
    r.reservation = load64(p + 72, o);
    r.props = load64(p + 80, o);
    r.delegations = load64(p + 88, o);
    r.flags = load64(p + 96, o);
    for (int i = 0; i < 5; ++i) r.breakdown[i] = load64(p + 104 + 8 * i, o);
    r.clones = load64(p + 144, o);
    return r;
}

std::vector<uint8_t> DirRecord::encode(ByteOrder o) const {
    std::vector<uint8_t> b(kDirRecordSize, 0);
    uint8_t* p = b.data();
    store64(p + 0, creationTime, o);
    store64(p + 8, headDataset, o);
    store64(p + 16, parent, o);
    store64(p + 24, origin, o);
    store64(p + 32, childMap, o);
    store64(p + 40, used, o);
    store64(p + 48, compressed, o);
    store64(p + 56, uncompressed, o);
    store64(p + 64, quota, o);
    store64(p + 72, reservation, o);
    store64(p + 80, props, o);
    store64(p + 88, delegations, o);
    store64(p + 96, flags, o);
    for (int i = 0; i < 5; ++i) store64(p + 104 + 8 * i, breakdown[i], o);
    store64(p + 144, clones, o);
    return b;
}

Result<DatasetRecord> DatasetRecord::decode(std::span<const uint8_t> b, ByteOrder o) {
    if (b.size() < kDatasetRecordSize) return makeError(UZFS_ECORRUPT, "DSL dataset record too short");
    DatasetRecord r;
    const uint8_t* p = b.data();
    r.directory = load64(p + 0, o);
    r.prevSnap = load64(p + 8, o);
    r.prevSnapTxg = load64(p + 16, o);
    r.nextSnap = load64(p + 24, o);
    r.snapMap = load64(p + 32, o);
    r.children = load64(p + 40, o);
    r.creationTime = load64(p + 48, o);
    r.creationTxg = load64(p + 56, o);
    r.deadlist = load64(p + 64, o);
    r.referenced = load64(p + 72, o);
    r.compressed = load64(p + 80, o);
    r.uncompressed = load64(p + 88, o);
    r.unique = load64(p + 96, o);
    r.fsid = load64(p + 104, o);
    r.guid = load64(p + 112, o);
    r.flags = load64(p + 120, o);
    bool zero = true;
    for (size_t i = 128; i < 256; ++i)
        if (p[i]) { zero = false; break; }
    if (!zero) {
        auto bp = format::decodeBlockPointer(std::span<const uint8_t, format::kBlockPointerSize>(p + 128, format::kBlockPointerSize), o);
        if (!bp) return bp.error();
        r.rootBp = *bp;
    }
    r.nextClones = load64(p + 256, o);
    r.snapProps = load64(p + 264, o);
    r.userHolds = load64(p + 272, o);
    return r;
}

Result<std::vector<uint8_t>> DatasetRecord::encode(ByteOrder o) const {
    std::vector<uint8_t> b(kDatasetRecordSize, 0);
    uint8_t* p = b.data();
    store64(p + 0, directory, o);
    store64(p + 8, prevSnap, o);
    store64(p + 16, prevSnapTxg, o);
    store64(p + 24, nextSnap, o);
    store64(p + 32, snapMap, o);
    store64(p + 40, children, o);
    store64(p + 48, creationTime, o);
    store64(p + 56, creationTxg, o);
    store64(p + 64, deadlist, o);
    store64(p + 72, referenced, o);
    store64(p + 80, compressed, o);
    store64(p + 88, uncompressed, o);
    store64(p + 96, unique, o);
    store64(p + 104, fsid, o);
    store64(p + 112, guid, o);
    store64(p + 120, flags, o);
    if (!rootBp.isHole() || rootBp.logicalBirth != 0) {
        auto enc = format::encodeBlockPointer(rootBp, o);
        if (!enc) return enc.error();
        std::memcpy(p + 128, enc->data(), enc->size());
    }
    store64(p + 256, nextClones, o);
    store64(p + 264, snapProps, o);
    store64(p + 272, userHolds, o);
    return b;
}

} // namespace userzfs::dsl
