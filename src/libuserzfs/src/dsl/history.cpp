// history.cpp — the pool history object (S08 §3.6, §6.2) and the
// WritablePool history members (logCommand, logInternal, history).

#include "history.h"

#include "writable_pool.h"
#include "../codec/byteorder.h"
#include "../dmu/objset.h"
#include "../write/object_writer.h"
#include "../zap/zap.h"
#include "../zap/zap_writer.h"

#include <algorithm>
#include <ctime>
#include <sys/utsname.h>
#include <unistd.h>

namespace userzfs::dsl {
namespace history {

namespace {

using ReadFn = std::function<Result<void>(uint64_t offset, std::span<uint8_t> out)>;

Offsets decodeOffsets(std::span<const uint8_t> b, ByteOrder order) {
    Offsets o;
    if (b.size() < kBonusLength) return o;
    o.createLength = codec::load64(b.data(), order);
    o.physicalSize = codec::load64(b.data() + 8, order);
    o.logicalStart = codec::load64(b.data() + 16, order);
    o.logicalEnd = codec::load64(b.data() + 24, order);
    o.recordsLost = codec::load64(b.data() + 32, order);
    return o;
}

std::vector<uint8_t> encodeOffsets(const Offsets& o, ByteOrder order) {
    std::vector<uint8_t> b(kBonusLength, 0);
    codec::store64(b.data(), o.createLength, order);
    codec::store64(b.data() + 8, o.physicalSize, order);
    codec::store64(b.data() + 16, o.logicalStart, order);
    codec::store64(b.data() + 24, o.logicalEnd, order);
    codec::store64(b.data() + 32, o.recordsLost, order);
    return b;
}

// phys(L) of S08 §3.6.
uint64_t phys(const Offsets& o, uint64_t L) {
    if (L < o.createLength) return L;
    const uint64_t ring = o.physicalSize - o.createLength;
    return (L - o.createLength) % ring + o.createLength;
}

// Bytes at logical offsets [L, L + out.size()) of the ring, wrapping at P.
Result<void> readLogical(const Offsets& o, const ReadFn& rd, uint64_t L, std::span<uint8_t> out) {
    size_t done = 0;
    while (done < out.size()) {
        const uint64_t p = phys(o, L + done);
        const uint64_t room = L + done < o.createLength ? o.createLength - p : o.physicalSize - p;
        const size_t n = size_t(std::min<uint64_t>(room, out.size() - done));
        if (n == 0) return makeError(UZFS_ECORRUPT, "history offsets are inconsistent");
        if (auto r = rd(p, out.subspan(done, n)); !r) return r;
        done += n;
    }
    return {};
}

uint64_t le64(const uint8_t* p) { return codec::load64(p, ByteOrder::Little); }

// Records in logical [from, to); stops quietly at a malformed record.
Result<void> readRecords(const Offsets& o, const ReadFn& rd, uint64_t from, uint64_t to, std::vector<NvList>& out) {
    uint64_t L = from;
    while (L + 8 <= to) {
        uint8_t lenBytes[8];
        if (auto r = readLogical(o, rd, L, lenBytes); !r) return r;
        const uint64_t n = le64(lenBytes);
        if (n == 0 || n > to - L - 8) break;
        std::vector<uint8_t> body(n);
        if (auto r = readLogical(o, rd, L + 8, body); !r) return r;
        auto nv = codec::nvUnpack(body);
        if (nv) out.push_back(std::move(*nv));
        L += 8 + n;
    }
    return {};
}

Result<std::vector<NvList>> readAll(std::span<const uint8_t> bonus, ByteOrder order, const ReadFn& rd) {
    const Offsets o = decodeOffsets(bonus, order);
    std::vector<NvList> out;
    if (o.physicalSize == 0 || o.createLength > o.physicalSize || o.logicalStart > o.logicalEnd ||
        o.logicalStart < o.createLength)
        return out;   // nothing readable (S08 §7 invariants)
    if (o.createLength)
        if (auto r = readRecords(o, rd, 0, o.createLength, out); !r) return r.error();
    if (auto r = readRecords(o, rd, o.logicalStart, o.logicalEnd, out); !r) return r.error();
    return out;
}

} // namespace

uint64_t initialPhysicalSize(uint64_t usable) {
    return std::min(std::max(usable / 1000, kMinPhysical), kMaxPhysical);
}

Result<uint64_t> create(write::ObjectWriter& mos, uint64_t usableSpace) {
    auto obj = mos.createObject(kTypeHistory, kBlockSize, kTypeHistoryOffsets, kBonusLength);
    if (!obj) return obj.error();
    Offsets o;
    o.physicalSize = initialPhysicalSize(usableSpace);
    if (auto r = mos.setBonus(*obj, encodeOffsets(o, mos.order())); !r) return r.error();
    return *obj;
}

Result<void> append(write::ObjectWriter& mos, uint64_t object, const NvList& record) {
    auto b = mos.bonus(object);
    if (!b) return b.error();
    Offsets o = decodeOffsets(*b, mos.order());
    if (o.physicalSize == 0 || o.createLength >= o.physicalSize) return makeError(UZFS_ECORRUPT, "history object has no ring");
    auto packed = codec::nvPack(record, codec::NvEncoding::Native);
    if (!packed) return packed.error();
    std::vector<uint8_t> bytes(8 + packed->size());
    codec::store64(bytes.data(), packed->size(), ByteOrder::Little);   // always little-endian
    std::copy(packed->begin(), packed->end(), bytes.begin() + 8);
    const uint64_t ring = o.physicalSize - o.createLength;
    if (bytes.size() > ring) return {};   // cannot be kept
    ReadFn rd = [&](uint64_t off, std::span<uint8_t> out) { return mos.read(object, off, out); };
    // Evict the oldest records until the new one fits.
    while (o.logicalEnd - o.logicalStart + bytes.size() > ring) {
        uint8_t lenBytes[8];
        if (auto r = readLogical(o, rd, o.logicalStart, lenBytes); !r) return r;
        const uint64_t n = le64(lenBytes);
        if (n == 0 || o.logicalStart + 8 + n > o.logicalEnd) {
            o.logicalStart = o.logicalEnd;   // damaged ring: start over
            break;
        }
        o.logicalStart += 8 + n;
        ++o.recordsLost;
    }
    size_t done = 0;
    while (done < bytes.size()) {
        const uint64_t L = o.logicalEnd + done;
        const uint64_t p = phys(o, L);
        const size_t n = size_t(std::min<uint64_t>(o.physicalSize - p, bytes.size() - done));
        if (auto r = mos.write(object, p, std::span<const uint8_t>(bytes.data() + done, n)); !r) return r;
        done += n;
    }
    o.logicalEnd += bytes.size();
    // The first command record ends the preserved region (pool creation).
    if (o.createLength == 0 && record.has(kCommand)) {
        o.createLength = o.logicalEnd;
        o.logicalStart = o.logicalEnd;
    }
    return mos.setBonus(object, encodeOffsets(o, mos.order()));
}

Result<std::vector<NvList>> read(write::ObjectWriter& mos, uint64_t object) {
    auto b = mos.bonus(object);
    if (!b) return b.error();
    ReadFn rd = [&](uint64_t off, std::span<uint8_t> out) { return mos.read(object, off, out); };
    return readAll(*b, mos.order(), rd);
}

Result<std::vector<NvList>> read(dmu::ObjectSet& mos, uint64_t object) {
    auto d = mos.dnode(object);
    if (!d) return d.error();
    ReadFn rd = [&](uint64_t off, std::span<uint8_t> out) { return d->read(off, out); };
    return readAll(d->info().bonus, d->info().order, rd);
}

} // namespace history

// ---------------------------------------------------------------------------
// WritablePool members

namespace {

constexpr uint64_t kObjectDirectory = 1;

uint64_t nowSeconds() { return static_cast<uint64_t>(std::time(nullptr)); }

} // namespace

Result<uint64_t> WritablePool::historyObjectLocked(bool createIfMissing) {
    auto z = zapLookup(kObjectDirectory, "history");
    if (z) return *z;
    if (z.error().code != UZFS_ENOENT || !createIfMissing) return z.error();
    // S08 §4.1: created at pool creation, or with the first record.
    auto obj = history::create(*m_mos, m_space->stats().size);
    if (!obj) return obj.error();
    if (auto r = zap::ZapWriter(*m_mos, kObjectDirectory).setUint64("history", *obj); !r) return r.error();
    return *obj;
}

Result<void> WritablePool::historyAppendLocked(const NvList& record) {
    if (m_exported) return makeError(UZFS_ESTATE, "pool was exported");
    auto obj = historyObjectLocked(true);
    if (!obj) return obj.error();
    return history::append(*m_mos, *obj, record);
}

Result<void> WritablePool::logInternalLocked(const std::string& operation, const std::string& detail,
                                             const std::string& dsname, uint64_t dsid) {
    NvList r;
    r.addString(history::kInternalName, operation);
    r.addString(history::kInternalStr, detail.empty() ? std::string(" ") : detail);
    r.addUint64(history::kTxg, m_openTxg);
    r.addUint64(history::kTime, nowSeconds());
    r.addString(history::kHost, m_hostname);
    if (!dsname.empty()) {
        r.addString(history::kDsName, dsname);
        r.addUint64(history::kDsId, dsid);
    }
    // The history is advisory: a log whose blocks cannot be read (no good
    // copy) loses the record instead of stopping the operation it records.
    auto a = historyAppendLocked(r);
    if (!a && (a.error().code == UZFS_ECKSUM || a.error().code == UZFS_EIO || a.error().code == UZFS_ECORRUPT)) return {};
    return a;
}

Result<void> WritablePool::logInternal(const std::string& operation, const std::string& detail,
                                       const std::string& dsname, uint64_t dsid) {
    std::lock_guard<std::mutex> lock(m_mutex);
    return logInternalLocked(operation, detail, dsname, dsid);
}

Result<void> WritablePool::logCommand(const std::string& command) {
    std::lock_guard<std::mutex> lock(m_mutex);
    NvList r;
    r.addString(history::kCommand, command);
    r.addUint64(history::kWho, uint64_t(::getuid()));
    r.addUint64(history::kTime, nowSeconds());
    r.addString(history::kHost, m_hostname);
    if (auto a = historyAppendLocked(r); !a) return a;
    m_adminDirty = true;
    return {};
}

Result<std::vector<NvList>> WritablePool::history() {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto obj = historyObjectLocked(false);
    if (!obj) {
        if (obj.error().code == UZFS_ENOENT) return std::vector<NvList>{};
        return obj.error();
    }
    return history::read(*m_mos, *obj);
}

std::string WritablePool::creationHistoryText() {
    std::string text = "pool version 5000; software version userzfs";
    struct utsname u {};
    if (::uname(&u) == 0)
        text += std::string("; uts ") + u.nodename + " " + u.release + " " + u.version + " " + u.machine;
    return text;
}

} // namespace userzfs::dsl
