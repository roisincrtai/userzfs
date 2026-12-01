// scrub.cpp — see scrub.h (spec S22; error logs S08 §3.7).
//
// Lock order: the pool lock first, then the engine lock m_mu.  The scan
// thread never waits for the pool lock while it holds m_mu, and nobody joins
// the thread while holding either lock.

#include "scrub.h"

#include "events.h"
#include "verify.h"
#include "../codec/checksum.h"
#include "../codec/compress.h"
#include "../dmu/block_reader.h"
#include "../dmu/objset.h"
#include "../dsl/dsl_records.h"
#include "../dsl/writable_pool.h"
#include "../format/objtype.h"
#include "../zap/zap.h"
#include "../zap/zap_writer.h"

#include <cstdlib>
#include <algorithm>
#include <cstdio>
#include <ctime>
#include <set>
#include <chrono>
#include <tuple>

namespace userzfs::scan {

using format::BlockPointer;

namespace {

constexpr uint64_t kObjDir = 1;
constexpr uint8_t kTypeScanQueue = 38;   // S22 §3.5
constexpr uint8_t kTypeErrorLog = 28;    // S08 §3.7
constexpr uint64_t kAllTraversed = ~uint64_t(0);
const char* const kLegacy[] = {"scrub_func",          "scrub_queue",    "scrub_min_txg", "scrub_max_txg",
                               "scrub_bookmark",      "scrub_ddt_bookmark", "scrub_ddt_class_max", "scrub_errors"};
constexpr int kStopCode = UZFS_EBUSY;     // a traversal interrupted on purpose

uint64_t now() { return static_cast<uint64_t>(std::time(nullptr)); }

std::string hex(uint64_t v) {
    char b[24];
    std::snprintf(b, sizeof b, "%llx", static_cast<unsigned long long>(v));
    return b;
}

Result<zap::Zap> zapOn(write::ObjectWriter& os, uint64_t obj) {
    auto info = os.info(obj);
    if (!info) return info.error();
    const uint32_t bs = info->dataBlockSize;
    const ByteOrder order = info->order;
    zap::BlockFetcher fetch = [&os, obj, bs, order](uint64_t blockId) -> Result<dmu::BlockData> {
        auto buf = std::make_shared<std::vector<uint8_t>>(bs);
        if (auto r = os.read(obj, blockId * bs, *buf); !r) return r.error();
        dmu::BlockData d;
        d.bytes = buf;
        d.order = order;
        return d;
    };
    zap::ZapOpenOptions opts;
    opts.maxMicroBlock = zap::kMosMicroMaxBlock;
    return zap::Zap::open(std::move(fetch), bs, opts);
}

// A uint64 directory value, 0 when absent.
uint64_t dirValue(write::ObjectWriter& mos, const std::string& name) {
    auto z = zapOn(mos, kObjDir);
    if (!z) return 0;
    auto v = z->lookupUint64(name);
    return v ? *v : 0;
}

// The vdev tree as a DvaSource for the traversal's own reads.
class TreeSource final : public dmu::DvaSource {
public:
    explicit TreeSource(vdev::Vdev& root) : m_root(root) {}
    dmu::TopLevelInfo topLevel(uint32_t id) override {
        dmu::TopLevelInfo info;
        const auto& c = m_root.children();
        if (id >= c.size()) return info;
        vdev::Vdev& v = *c[id];
        info.exists = true;
        info.hole = v.kind() == vdev::VdevKind::Hole;
        info.sizeKnown = v.kind() != vdev::VdevKind::Missing && v.asize() > 0;
        info.ashift = v.ashift();
        info.asize = v.asize();
        info.nparity = v.kind() == vdev::VdevKind::Raidz ? v.nparity() : 0;
        return info;
    }
    Result<void> readDva(const format::Dva& dva, std::span<uint8_t> out, int variant) override {
        return m_root.readDva(dva, out, variant);
    }

private:
    vdev::Vdev& m_root;
};

} // namespace

bool ErrorBookmark::operator<(const ErrorBookmark& o) const {
    return std::tie(objset, object, level, blkid, birth) < std::tie(o.objset, o.object, o.level, o.blkid, o.birth);
}

// ---------------------------------------------------------------------------
// One traversal pass over a frozen tree (S22 §5.3).

struct ScanEngine::Pass {
    ScanEngine& eng;
    dsl::WritablePool& pool;
    uint64_t L = 0, U = 0;
    BlockPointer mosRoot;
    uint64_t frozenTxg = 0;
    std::unique_ptr<TreeSource> source;
    std::unique_ptr<dmu::BlockReader> reader;
    bool invalid = false;          // the reuse hold was lost: start over
    // Current dataset.
    uint64_t objset = 0, head = 0, curLower = 0, curUpper = 0;

    Pass(ScanEngine& e, dsl::WritablePool& p) : eng(e), pool(p) {}

    Result<void> stopIfAsked() {
        if (eng.stopRequested()) return makeError(kStopCode, "scan stopped");
        if (invalid) return makeError(kStopCode, "scan restarts");
        return {};
    }

    void count(uint64_t examined, uint64_t skipped, uint64_t issued) {
        std::lock_guard<std::mutex> l(eng.m_mu);
        eng.m_phys.examined() += examined;
        eng.m_phys.skipped() += skipped;
        eng.m_passExamined += examined;
        eng.m_passIssued += issued;
    }

    void logError(uint64_t object, int64_t level, uint64_t blkid, uint64_t birth) {
        ErrorBookmark b{objset, object, level, blkid, birth, head};
        std::lock_guard<std::mutex> l(eng.m_mu);
        eng.m_phys.errors() += 1;
        if (eng.m_seenErrors.emplace(b, true).second) eng.m_pendingErrors.push_back(b);
    }

    // S22 §5.5 for one block: every copy; repairs (§5.6) applied under the pool lock.
    BlockOutcome verify(const BlockPointer& bp, bool wantLogical) {
        VerifyContext ctx;
        ctx.root = &pool.root();
        ctx.reader = reader.get();
        ctx.countError = [this](uint64_t guid, const std::string& path, ErrorKind k, uint64_t offset, uint64_t size) {
            {
                std::lock_guard<std::mutex> l(eng.m_mu);
                auto& c = eng.m_counters[guid];
                if (k == ErrorKind::Read) ++c.read;
                else if (k == ErrorKind::Write) ++c.write;
                else ++c.cksum;
            }
            events::post(pool.name(), k == ErrorKind::Checksum ? "ereport.fs.zfs.checksum" : "ereport.fs.zfs.io",
                         {{"vdev_guid", std::to_string(guid)}, {"vdev_path", path}, {"zio_offset", std::to_string(offset)},
                          {"zio_size", std::to_string(size)}, {"zio_objset", std::to_string(objset)}});
        };
        ctx.applyRepairs = [this](std::vector<RepairWrite>& writes) { return eng.applyRepairs(*this, writes); };
        BlockOutcome out = verifyBlock(ctx, bp, wantLogical);
        if (ctx.holdLost) invalid = true;
        return out;
    }

    Result<void> visitBp(const BlockPointer& bp, uint64_t object, int64_t level, uint64_t blkid);
    Result<void> visitDnode(const dmu::DnodeInfo& d, uint64_t object);
    Result<void> descend(const BlockPointer& bp, std::span<const uint8_t> data, ByteOrder order, uint64_t object,
                         int64_t level, uint64_t blkid);
    Result<void> traverse();
};

Result<void> ScanEngine::Pass::visitBp(const BlockPointer& bp, uint64_t object, int64_t level, uint64_t blkid) {
    if (auto s = stopIfAsked(); !s) return s;
    if (bp.isHole() || bp.embedded) return {};          // nothing to read (S22 §5.4)
    if (bp.logicalBirth <= curLower) return {};          // seen through an older snapshot
    const bool meta = bp.level > 0 || bp.type == format::objtype::kDnode || bp.type == format::objtype::kObjset;
    const uint64_t p = bp.effectivePhysicalBirth();
    const bool passed = p <= curUpper;
    const bool inRange = L < p && p < U;
    const uint64_t total = bp.totalAsize();
    std::shared_ptr<const std::vector<uint8_t>> logical;
    ByteOrder order = bp.contentOrder;
    if (passed && inRange) {
        BlockOutcome v = verify(bp, meta);
        if (invalid) return makeError(kStopCode, "scan restarts");
        count(total, 0, total);
        if (const uint64_t us = eng.m_blockDelayUs.load())
            std::this_thread::sleep_for(std::chrono::microseconds(us));
        if (!v.good) {
            logError(object, level, blkid, p);
            return {};   // subtree skipped
        }
        if (meta) logical = std::make_shared<const std::vector<uint8_t>>(std::move(v.logical));
    } else {
        if (passed) count(total, total, 0);
        if (meta) {
            auto r = reader->read(bp);
            if (!r) {
                logError(object, level, blkid, p);
                return {};
            }
            logical = r->bytes;
            order = r->order;
        }
    }
    if (!meta || !logical) return {};
    return descend(bp, *logical, order, object, level, blkid);
}

Result<void> ScanEngine::Pass::visitDnode(const dmu::DnodeInfo& d, uint64_t object) {
    if (!d.allocated()) return {};
    for (size_t i = 0; i < d.blkptr.size(); ++i)
        if (auto r = visitBp(d.blkptr[i], object, int64_t(d.levels) - 1, i); !r) return r;
    if (d.spill)
        if (auto r = visitBp(*d.spill, object, 0, ~uint64_t(0) - 1); !r) return r;   // S22 §4.5
    return {};
}

Result<void> ScanEngine::Pass::descend(const BlockPointer& bp, std::span<const uint8_t> b, ByteOrder order,
                                       uint64_t object, int64_t level, uint64_t blkid) {
    if (bp.level > 0) {
        const size_t n = b.size() / format::kBlockPointerSize;
        for (size_t i = 0; i < n; ++i) {
            auto c = format::decodeBlockPointer(
                std::span<const uint8_t, format::kBlockPointerSize>(b.data() + i * format::kBlockPointerSize,
                                                                    format::kBlockPointerSize),
                order);
            if (!c) {
                logError(object, level - 1, blkid * n + i, 0);   // S07 §4.10 failure counts (S22 §5.7)
                continue;
            }
            if (auto r = visitBp(*c, object, level - 1, blkid * n + i); !r) return r;
        }
        return {};
    }
    if (bp.type == format::objtype::kDnode) {
        auto slots = dmu::dnodeSlotMap(b);
        if (!slots) {
            logError(object, level, blkid, bp.effectivePhysicalBirth());
            return {};
        }
        const uint64_t perBlock = b.size() / dmu::kDnodeSlotSize;
        for (size_t i = 0; i < slots->size(); ++i) {
            const int n = (*slots)[i];
            if (n <= 0) continue;
            const uint64_t obj = blkid * perBlock + i;
            auto d = dmu::decodeDnode(b.subspan(i * dmu::kDnodeSlotSize, size_t(n) * dmu::kDnodeSlotSize), order, obj);
            if (!d) {
                logError(obj, 0, 0, 0);
                continue;
            }
            if (auto r = visitDnode(*d, obj); !r) return r;
        }
        return {};
    }
    // Object-set root: the meta-dnode, then the accounting objects (S09, S22 §4.5).
    const std::pair<size_t, uint64_t> parts[] = {{0, 0},
                                                 {1024, dmu::kUserUsedObject},
                                                 {1536, dmu::kGroupUsedObject},
                                                 {2048, dmu::kProjectUsedObject}};
    for (const auto& [off, obj] : parts) {
        if (off + dmu::kDnodeSlotSize > b.size()) break;
        if (off != 0 && std::all_of(b.begin() + off, b.begin() + off + dmu::kDnodeSlotSize, [](uint8_t x) { return x == 0; }))
            continue;
        auto d = dmu::decodeDnode(b.subspan(off, dmu::kDnodeSlotSize), order, obj);
        if (!d) {
            logError(obj, 0, 0, 0);
            continue;
        }
        if (auto r = visitDnode(*d, obj); !r) return r;
    }
    return {};
}

Result<void> ScanEngine::Pass::traverse() {
    source = std::make_unique<TreeSource>(pool.root());
    reader = std::make_unique<dmu::BlockReader>(*source);
    // 1. The MOS (no dedup phase: pools with dedup tables are not writable here).
    objset = 0;
    head = 0;
    curLower = L;
    curUpper = U;
    if (auto r = visitBp(mosRoot, 0, -1, 0); !r) return r;

    // 2. Datasets from $ORIGIN@$ORIGIN along the snapshot chains and clones.
    auto mos = dmu::ObjectSet::open(*reader, mosRoot);
    if (!mos) return mos.error();
    auto zapOf = [&](uint64_t obj) -> Result<zap::Zap> {
        auto d = (*mos)->dnode(obj);
        if (!d) return d.error();
        return zap::Zap::open(*d);
    };
    auto bonusOf = [&](uint64_t obj) -> Result<std::pair<std::vector<uint8_t>, ByteOrder>> {
        auto d = (*mos)->dnode(obj);
        if (!d) return d.error();
        return std::make_pair(d->info().bonus, d->info().order);
    };
    auto dsRec = [&](uint64_t obj) -> Result<dsl::DatasetRecord> {
        auto b = bonusOf(obj);
        if (!b) return b.error();
        return dsl::DatasetRecord::decode(b->first, b->second);
    };
    auto dirRec = [&](uint64_t obj) -> Result<dsl::DirRecord> {
        auto b = bonusOf(obj);
        if (!b) return b.error();
        return dsl::DirRecord::decode(b->first, b->second);
    };
    auto od = zapOf(kObjDir);
    if (!od) return od.error();
    auto rootDir = od->lookupUint64("root_dataset");
    if (!rootDir) return rootDir.error();
    auto rd = dirRec(*rootDir);
    if (!rd) return rd.error();
    auto childMap = zapOf(rd->childMap);
    if (!childMap) return childMap.error();
    auto originDir = childMap->lookupUint64("$ORIGIN");
    if (!originDir) return originDir.error();
    auto odr = dirRec(*originDir);
    if (!odr) return odr.error();
    auto d0 = dsRec(odr->headDataset);
    if (!d0) return d0.error();

    std::map<uint64_t, uint64_t> queue;   // dataset -> queue value (S22 §3.5)
    std::set<uint64_t> done;
    queue[d0->prevSnap ? d0->prevSnap : odr->headDataset] = 0;
    while (!queue.empty()) {
        if (auto s = stopIfAsked(); !s) return s;
        const auto [x, value] = *queue.begin();
        queue.erase(queue.begin());
        if (!done.insert(x).second) continue;
        auto rec = dsRec(x);
        if (!rec) return rec.error();
        const bool snapshot = rec->nextSnap != 0;
        auto dr = dirRec(rec->directory);
        objset = x;
        head = dr ? dr->headDataset : x;
        curLower = std::max(L, value ? value : rec->prevSnapTxg);
        curUpper = snapshot ? std::min(U, rec->creationTxg) : U;
        if (!rec->rootBp.isHole())
            if (auto r = visitBp(rec->rootBp, 0, -1, 0); !r) return r;
        if (snapshot && !done.count(rec->nextSnap)) queue.emplace(rec->nextSnap, rec->creationTxg);
        if (rec->nextClones) {
            auto nc = zapOf(rec->nextClones);
            if (!nc) return nc.error();
            std::vector<uint64_t> clones;
            if (auto r = nc->forEach([&](const zap::ZapEntry& e) {
                    if (!e.values.empty()) clones.push_back(e.values[0]);
                    return true;
                });
                !r)
                return r;
            for (uint64_t c : clones)
                if (!done.count(c)) queue.emplace(c, rec->creationTxg);
        }
    }
    // Intent logs (S22 §5.3 step 4) are not traversed: this writer never
    // claims a log, and pools are imported with unclaimed logs only.
    return {};
}

// ---------------------------------------------------------------------------
// Engine

ScanEngine::ScanEngine(dsl::WritablePool& pool) : m_pool(pool) {}

ScanEngine::~ScanEngine() { stopThread(); }

bool ScanEngine::applyRepairs(Pass& ps, std::vector<RepairWrite>& writes) {
    std::lock_guard<std::mutex> lock(m_pool.m_mutex);
    // S22 §5.6 rule 6: only while the location still belongs to the block.
    if (m_pool.m_exported || !m_pool.m_space->reuseHoldActive()) {
        ps.invalid = true;
        return false;
    }
    uint64_t bytes = 0;
    for (auto& w : writes) {
        Result<void> r = w.viaDva ? w.target->writeDva(w.dva, w.data) : w.target->writeLeaf(w.offset, w.data);
        std::lock_guard<std::mutex> l(m_mu);
        if (r) {
            bytes += w.bytes;
            m_counters[w.guid].repaired += w.bytes;
        } else {
            ++m_counters[w.guid].write;   // rule 7: nothing recorded on disk
        }
    }
    std::lock_guard<std::mutex> l(m_mu);
    m_phys.repaired() += bytes;
    return true;
}

Result<void> ScanEngine::loadLocked() {
    if (m_loaded) return {};
    write::ObjectWriter& mos = *m_pool.m_mos;
    auto z = zapOn(mos, kObjDir);
    if (!z) return z.error();
    ScanPhys phys;
    auto e = z->lookup("scan");
    if (e) {
        // S22 §3.2 readers: missing words are 0; 25 words = flags in word 24.
        const auto& v = e->values;
        for (size_t i = 0; i < 24 && i < v.size(); ++i) phys.w[i] = v[i];
        if (v.size() == 25) phys.w[23] = v[24];
    }
    uint64_t last = 0;
    if (auto l = z->lookupUint64("last_scrubbed_txg")) last = *l;
    std::lock_guard<std::mutex> l(m_mu);
    m_phys = phys;
    m_lastScrubbed = last;
    m_loaded = true;
    return {};
}

Result<void> ScanEngine::writePhysLocked() {
    std::vector<uint64_t> words;
    {
        std::lock_guard<std::mutex> l(m_mu);
        words.assign(std::begin(m_phys.w), std::end(m_phys.w));
    }
    return zap::ZapWriter(*m_pool.m_mos, kObjDir).setArray("scan", 8, words);
}

Result<void> ScanEngine::removeLegacyLocked() {
    zap::ZapWriter od(*m_pool.m_mos, kObjDir);
    for (const char* n : kLegacy) {
        auto r = od.remove(n);
        if (!r && r.error().code != UZFS_ENOENT) return r;
    }
    return {};
}

bool ScanEngine::headErrlogLocked() const {
    const auto* info = codec::featureByName("head_errlog");
    return info && m_pool.m_features.count(std::string(info->guid));   // enabled (S08 §3.7.2)
}

Result<void> ScanEngine::flushErrorsLocked() {
    std::vector<ErrorBookmark> pending;
    {
        std::lock_guard<std::mutex> l(m_mu);
        pending.swap(m_pendingErrors);
    }
    return appendErrorsLocked("errlog_scrub", pending);
}

// Adds `pending` to the log named by directory entry `entry` (errlog_scrub
// or errlog_last), creating it when needed, and writes both entries (S22
// §5.12 rule 1).
Result<void> ScanEngine::appendErrorsLocked(const char* entry, const std::vector<ErrorBookmark>& pending) {
    if (pending.empty()) return {};
    write::ObjectWriter& mos = *m_pool.m_mos;
    zap::ZapWriter od(mos, kObjDir);
    const bool toScrubLog = std::string(entry) == "errlog_scrub";
    uint64_t scrubLog = dirValue(mos, entry);
    if (!scrubLog) {
        auto z = zap::ZapWriter::create(mos, kTypeErrorLog);
        if (!z) return z.error();
        scrubLog = *z;
    }
    const bool perDataset = headErrlogLocked();
    for (const auto& e : pending) {
        if (!perDataset) {
            const std::string name = hex(e.objset) + ":" + hex(e.object) + ":" + hex(uint64_t(e.level)) + ":" + hex(e.blkid);
            if (auto r = zap::ZapWriter(mos, scrubLog).setString(name, ""); !r) return r;
            continue;
        }
        // S08 §3.7.2: filed under the head dataset of the directory.
        const std::string key = dsl::hexKey(e.head);
        uint64_t perDs = 0;
        if (auto z = zapOn(mos, scrubLog))
            if (auto v = z->lookupUint64(key)) perDs = *v;
        if (!perDs) {
            auto z = zap::ZapWriter::create(mos, kTypeErrorLog);
            if (!z) return z.error();
            perDs = *z;
            if (auto r = zap::ZapWriter(mos, scrubLog).setUint64(key, perDs); !r) return r;
        }
        const std::string name = hex(e.object) + ":" + hex(uint64_t(e.level)) + ":" + hex(e.blkid) + ":" + hex(e.birth);
        if (auto r = zap::ZapWriter(mos, perDs).setString(name, ""); !r) return r;
    }
    // S22 §5.12 rule 1: both entries in the same txg.
    if (toScrubLog) {
        if (auto r = od.setUint64("errlog_scrub", scrubLog); !r) return r;
        return od.setUint64("errlog_last", dirValue(mos, "errlog_last"));
    }
    if (auto r = od.setUint64("errlog_last", scrubLog); !r) return r;
    return od.setUint64("errlog_scrub", dirValue(mos, "errlog_scrub"));
}

Result<void> ScanEngine::destroyErrorLogLocked(uint64_t obj) {
    if (!obj) return {};
    write::ObjectWriter& mos = *m_pool.m_mos;
    if (headErrlogLocked()) {
        std::vector<uint64_t> inner;
        if (auto z = zapOn(mos, obj))
            (void)z->forEach([&](const zap::ZapEntry& e) {
                if (e.intSize == 8 && e.values.size() == 1 && e.values[0]) inner.push_back(e.values[0]);
                return true;
            });
        for (uint64_t o : inner)
            if (auto r = mos.destroyObject(o); !r) return r;
    }
    return mos.destroyObject(obj);
}

Result<void> ScanEngine::rotateErrorLogsLocked() {
    // S22 §5.12 rule 2.
    write::ObjectWriter& mos = *m_pool.m_mos;
    const uint64_t last = dirValue(mos, "errlog_last"), scrub = dirValue(mos, "errlog_scrub");
    if (auto r = destroyErrorLogLocked(last); !r) return r;
    zap::ZapWriter od(mos, kObjDir);
    if (auto r = od.setUint64("errlog_last", scrub); !r) return r;
    return od.setUint64("errlog_scrub", 0);
}

void ScanEngine::errlogEntriesLocked(std::vector<ErrorBookmark>& out) {
    write::ObjectWriter& mos = *m_pool.m_mos;
    const bool perDataset = headErrlogLocked();
    auto parse = [](const std::string& name, std::vector<uint64_t>& f) {
        f.clear();
        size_t s = 0;
        while (s <= name.size()) {
            size_t c = name.find(':', s);
            f.push_back(std::strtoull(name.substr(s, c == std::string::npos ? std::string::npos : c - s).c_str(), nullptr, 16));
            if (c == std::string::npos) break;
            s = c + 1;
        }
    };
    std::set<ErrorBookmark> seen;
    for (const char* entry : {"errlog_last", "errlog_scrub"}) {
        const uint64_t obj = dirValue(mos, entry);
        if (!obj) continue;
        auto z = zapOn(mos, obj);
        if (!z) continue;
        std::vector<std::pair<std::string, uint64_t>> top;
        (void)z->forEach([&](const zap::ZapEntry& e) {
            top.emplace_back(e.name, e.intSize == 8 && !e.values.empty() ? e.values[0] : 0);
            return true;
        });
        std::vector<uint64_t> f;
        for (const auto& [name, value] : top) {
            if (!perDataset) {
                parse(name, f);
                if (f.size() == 4) seen.insert({f[0], f[1], int64_t(f[2]), f[3], 0, 0});
                continue;
            }
            const uint64_t headDs = std::strtoull(name.c_str(), nullptr, 16);
            auto inner = zapOn(mos, value);
            if (!inner) continue;
            (void)inner->forEach([&](const zap::ZapEntry& e) {
                parse(e.name, f);
                if (f.size() == 4) seen.insert({headDs, f[0], int64_t(f[1]), f[2], f[3], headDs});
                return true;
            });
        }
    }
    {
        std::lock_guard<std::mutex> l(m_mu);
        for (const auto& e : m_pendingReadErrors) seen.insert(perDataset ? ErrorBookmark{e.head, e.object, e.level, e.blkid, e.birth, e.head} : ErrorBookmark{e.objset, e.object, e.level, e.blkid, 0, 0});
        for (const auto& e : m_pendingErrors) seen.insert(perDataset ? ErrorBookmark{e.head, e.object, e.level, e.blkid, e.birth, e.head} : ErrorBookmark{e.objset, e.object, e.level, e.blkid, 0, 0});
    }
    out.assign(seen.begin(), seen.end());
}

Result<bool> ScanEngine::dtlsEmptyLocked() {
    // S22 §5.2 step 3, §5.13: a writer that does not resilver starts no
    // scrub while some leaf lacks txgs.
    bool empty = true;
    std::function<void(const codec::NvList&)> walk = [&](const codec::NvList& v) {
        if (auto dtl = v.getUint64("DTL"); dtl && *dtl) {
            auto b = m_pool.m_mos->bonus(*dtl);
            if (b && b->size() >= 24 && codec::load64(b->data() + 16, m_pool.m_mos->order()) != 0) empty = false;
        }
        if (const auto* ch = v.getNvListArray("children"))
            for (const auto& c : *ch) walk(c);
    };
    walk(m_pool.m_vdevTree);
    return empty;
}

Result<void> ScanEngine::completeLocked() {
    // S22 §5.9, all in one txg e.
    std::vector<ErrorBookmark> entries;
    errlogEntriesLocked(entries);
    uint64_t queue, function, upper, errors;
    {
        std::lock_guard<std::mutex> l(m_mu);
        m_phys.state() = kStateFinished;
        m_phys.endTime() = now();
        m_phys.w[15] = 3;   // DDT walk finished (S22 §3.4)
        m_phys.w[16] = m_phys.w[17] = m_phys.w[18] = 0;
        m_phys.w[19] = kAllTraversed;
        m_phys.w[20] = m_phys.w[21] = m_phys.w[22] = 0;
        m_phys.flags() &= ~kFlagPaused;
        queue = m_phys.queue();
        m_phys.queue() = 0;
        function = m_phys.function();
        upper = m_phys.upper();
        errors = m_phys.errors();
    }
    write::ObjectWriter& mos = *m_pool.m_mos;
    if (queue)
        if (auto r = mos.destroyObject(queue); !r) return r;
    if (function == kFuncScrub) {
        if (auto r = zap::ZapWriter(mos, kObjDir).setUint64("last_scrubbed_txg", upper); !r) return r;
        std::lock_guard<std::mutex> l(m_mu);
        m_lastScrubbed = upper;
    }
    if (auto r = removeLegacyLocked(); !r) return r;
    if (auto r = flushErrorsLocked(); !r) return r;
    if (auto r = rotateErrorLogsLocked(); !r) return r;
    if (auto r = m_pool.logInternalLocked("scan done", "errors=" + std::to_string(entries.size())); !r) return r;
    if (auto r = writePhysLocked(); !r) return r;
    events::post(m_pool.name(), "sysevent.fs.zfs.scrub_finish", {{"errors", std::to_string(errors)}});
    return {};
}

void ScanEngine::startThread() {
    stopThread();
    m_stop = false;
    {
        std::lock_guard<std::mutex> l(m_mu);
        m_threadRunning = true;
        m_pausedSince = 0;
    }
    m_thread = std::thread([this] { threadMain(); });
}

void ScanEngine::stopThread() {
    m_stop = true;
    if (m_thread.joinable()) m_thread.join();
    std::lock_guard<std::mutex> l(m_mu);
    m_threadRunning = false;
    m_cv.notify_all();
}

void ScanEngine::threadMain() {
    for (;;) {
        Pass ps(*this, m_pool);
        {
            std::lock_guard<std::mutex> lock(m_pool.m_mutex);
            if (m_pool.m_exported || stopRequested()) break;
            // The frozen tree: everything written so far is committed first.
            if (auto r = m_pool.syncLocked(); !r) {
                m_pool.m_space->releaseReuseHold();
                break;
            }
            ps.frozenTxg = m_pool.m_lastTxg;
            ps.mosRoot = m_pool.m_mos->rootBp();
            m_pool.m_space->setReuseHold(ps.frozenTxg);
            std::lock_guard<std::mutex> l(m_mu);
            ps.L = m_phys.lower();
            ps.U = m_phys.upper();
            // Restart semantics (S22 §5.8): examined and skipped start at 0.
            m_phys.examined() = 0;
            m_phys.skipped() = 0;
            m_passStart = now();
            m_passExamined = m_passIssued = 0;
        }
        auto r = ps.traverse();
        if (stopRequested()) break;   // the requester records the state
        if (ps.invalid || !m_pool.m_space->reuseHoldActive()) continue;   // start over (hold lost)
        if (!r && r.error().code != kStopCode) {
            // The MOS or the DSL could not be read: counted as one error.
            std::lock_guard<std::mutex> l(m_mu);
            m_phys.errors() += 1;
        }
        {
            std::lock_guard<std::mutex> lock(m_pool.m_mutex);
            if (m_pool.m_exported) break;
            m_pool.m_space->releaseReuseHold();
            if (auto c = completeLocked(); !c) break;
            (void)m_pool.syncLocked();
        }
        break;
    }
    if (!stopRequested()) m_pool.m_space->releaseReuseHold();
    std::lock_guard<std::mutex> l(m_mu);
    m_threadRunning = false;
    m_cv.notify_all();
}

Result<void> ScanEngine::start() {
    bool resumed = false;
    {
        std::lock_guard<std::mutex> lock(m_pool.m_mutex);
        if (m_pool.m_exported) return makeError(UZFS_ESTATE, "pool was exported");
        if (auto r = loadLocked(); !r) return r;
        ScanPhys cur;
        bool threadRunning;
        {
            std::lock_guard<std::mutex> l(m_mu);
            cur = m_phys;
            threadRunning = m_threadRunning;
        }
        if (cur.state() == kStateScanning) {
            if (cur.function() != kFuncScrub)
                return makeError(UZFS_EBUSY, "currently resilvering; a scrub cannot start until it is done");
            if (!(cur.flags() & kFlagPaused) || threadRunning)
                return makeError(UZFS_EBUSY, "currently scrubbing; use 'zpool scrub -s' to cancel the current scrub");
            {
                std::lock_guard<std::mutex> l(m_mu);
                m_phys.flags() &= ~kFlagPaused;
            }
            if (auto r = writePhysLocked(); !r) return r;
            resumed = true;
        } else {
            auto empty = dtlsEmptyLocked();
            if (!empty) return empty.error();
            if (!*empty)
                return makeError(UZFS_ENOTSUP, "some device lacks data (dirty-time log); a resilver is needed first");
            write::ObjectWriter& mos = *m_pool.m_mos;
            auto queue = zap::ZapWriter::create(mos, kTypeScanQueue);
            if (!queue) return queue.error();
            const uint64_t s = m_pool.m_openTxg;
            ScanPhys p;
            p.function() = kFuncScrub;
            p.state() = kStateScanning;
            p.queue() = *queue;
            p.lower() = 0;
            p.upper() = s;
            p.startTime() = now();
            p.toExamine() = m_pool.m_space->stats().allocated;   // no log vdevs (S22 §5.7)
            p.w[14] = 1;   // DDT class limit for L ≤ 4 (S22 §4.4)
            {
                std::lock_guard<std::mutex> l(m_mu);
                m_phys = p;
                m_seenErrors.clear();
                m_pendingErrors.clear();
            }
            std::vector<uint64_t> zeros(9, 0);
            if (auto r = zap::ZapWriter(mos, kObjDir).setArray("error_scrub", 8, zeros); !r) return r;
            if (auto r = writePhysLocked(); !r) return r;
            if (auto r = m_pool.logInternalLocked("scan setup", "func=1 mintxg=0 maxtxg=" + std::to_string(s)); !r) return r;
        }
        if (auto r = m_pool.syncLocked(); !r) return r;
    }
    events::post(m_pool.name(), resumed ? "sysevent.fs.zfs.scrub_resume" : "sysevent.fs.zfs.scrub_start");
    startThread();
    return {};
}

Result<void> ScanEngine::pause() {
    {
        std::lock_guard<std::mutex> lock(m_pool.m_mutex);
        if (auto r = loadLocked(); !r) return r;
        std::lock_guard<std::mutex> l(m_mu);
        if (m_phys.state() != kStateScanning || m_phys.function() != kFuncScrub)
            return makeError(UZFS_ESTATE, "there is no active scrub");
        if (m_phys.flags() & kFlagPaused) return makeError(UZFS_ESTATE, "scrub is already paused");
    }
    stopThread();
    std::lock_guard<std::mutex> lock(m_pool.m_mutex);
    {
        std::lock_guard<std::mutex> l(m_mu);
        if (m_phys.state() != kStateScanning) return makeError(UZFS_ESTATE, "there is no active scrub");
        m_phys.flags() |= kFlagPaused;
        m_phys.examined() = 0;   // restart resume point (S22 §5.8)
        m_phys.skipped() = 0;
        m_pausedSince = now();
    }
    m_pool.m_space->releaseReuseHold();
    if (auto r = flushErrorsLocked(); !r) return r;
    if (auto r = writePhysLocked(); !r) return r;
    events::post(m_pool.name(), "sysevent.fs.zfs.scrub_paused");
    return m_pool.syncLocked();
}

Result<void> ScanEngine::cancel() {
    {
        std::lock_guard<std::mutex> lock(m_pool.m_mutex);
        if (auto r = loadLocked(); !r) return r;
        std::lock_guard<std::mutex> l(m_mu);
        if (m_phys.state() != kStateScanning) return makeError(UZFS_ESTATE, "there is no active scrub");
        if (m_phys.function() != kFuncScrub) return makeError(UZFS_ENOTSUP, "a resilver cannot be canceled");
    }
    stopThread();
    std::lock_guard<std::mutex> lock(m_pool.m_mutex);
    uint64_t queue = 0, errors = 0;
    {
        std::lock_guard<std::mutex> l(m_mu);
        if (m_phys.state() != kStateScanning) return makeError(UZFS_ESTATE, "there is no active scrub");
        m_phys.state() = kStateCanceled;
        m_phys.endTime() = now();
        m_phys.flags() &= ~kFlagPaused;
        queue = m_phys.queue();
        m_phys.queue() = 0;
        errors = m_phys.errors();
    }
    m_pool.m_space->releaseReuseHold();
    std::vector<ErrorBookmark> entries;
    errlogEntriesLocked(entries);
    if (queue)
        if (auto r = m_pool.m_mos->destroyObject(queue); !r) return r;
    if (auto r = removeLegacyLocked(); !r) return r;
    if (auto r = flushErrorsLocked(); !r) return r;
    if (auto r = rotateErrorLogsLocked(); !r) return r;
    if (auto r = m_pool.logInternalLocked("scan cancelled", "errors=" + std::to_string(entries.size())); !r) return r;
    if (auto r = writePhysLocked(); !r) return r;
    events::post(m_pool.name(), "sysevent.fs.zfs.scrub_abort", {{"errors", std::to_string(errors)}});
    return m_pool.syncLocked();
}

bool ScanEngine::running() const {
    std::lock_guard<std::mutex> l(m_mu);
    return m_threadRunning;
}

bool ScanEngine::wait(uint64_t timeoutMs) {
    std::unique_lock<std::mutex> l(m_mu);
    auto idle = [&] { return !m_threadRunning; };
    if (timeoutMs == 0) {
        m_cv.wait(l, idle);
        return true;
    }
    return m_cv.wait_for(l, std::chrono::milliseconds(timeoutMs), idle);
}

ScanStatus ScanEngine::status() {
    ScanStatus s;
    std::vector<ErrorBookmark> entries;
    std::map<uint64_t, std::string> names;   // dataset object -> name
    {
        std::lock_guard<std::mutex> lock(m_pool.m_mutex);
        if (!m_pool.m_exported) {
            (void)loadLocked();
            errlogEntriesLocked(entries);
            for (const auto& [n, d] : m_pool.m_datasets) names[d->dsObj] = n;
        }
    }
    std::lock_guard<std::mutex> l(m_mu);
    s.phys = m_phys;
    s.present = m_phys.function() != kFuncNone;
    s.active = m_phys.state() == kStateScanning;
    s.paused = s.active && (m_phys.flags() & kFlagPaused);
    s.pausedSince = m_pausedSince;
    s.passStart = m_passStart;
    s.passExamined = m_passExamined;
    s.passIssued = m_passIssued;
    s.issued = m_passIssued;
    s.lastScrubbedTxg = m_lastScrubbed;
    s.errlogEntries = entries.size();
    for (const auto& e : entries) {
        std::string ds = e.objset == 0 ? "<metadata>" : names.count(e.objset) ? names[e.objset] : "<0x" + hex(e.objset) + ">";
        s.errlog.push_back(ds + ":<0x" + hex(e.object) + ">");
    }
    std::sort(s.errlog.begin(), s.errlog.end());
    s.errlog.erase(std::unique(s.errlog.begin(), s.errlog.end()), s.errlog.end());
    return s;
}

std::map<uint64_t, VdevCounters> ScanEngine::counters() const {
    std::lock_guard<std::mutex> l(m_mu);
    return m_counters;
}

void ScanEngine::clearCounters(uint64_t guid) {
    std::lock_guard<std::mutex> l(m_mu);
    if (guid == 0) m_counters.clear();
    else m_counters.erase(guid);
}

void ScanEngine::countError(uint64_t guid, bool checksum) {
    std::lock_guard<std::mutex> l(m_mu);
    auto& c = m_counters[guid];
    if (checksum) ++c.cksum;
    else ++c.read;
}

Result<void> ScanEngine::resumeAfterImport() {
    bool run = false;
    {
        std::lock_guard<std::mutex> lock(m_pool.m_mutex);
        if (auto r = loadLocked(); !r) return r;
        std::lock_guard<std::mutex> l(m_mu);
        if (m_phys.state() == kStateScanning && m_phys.function() == kFuncScrub) {
            if (m_phys.flags() & kFlagPaused) m_pausedSince = now();   // S22 §5.16: the import time
            else run = true;
        }
    }
    if (run) startThread();
    return {};
}

void ScanEngine::shutdown() {
    stopThread();
    std::lock_guard<std::mutex> lock(m_pool.m_mutex);
    if (m_pool.m_exported || !m_loaded) return;
    bool scanning;
    {
        std::lock_guard<std::mutex> l(m_mu);
        scanning = m_phys.state() == kStateScanning;
        if (scanning) {
            m_phys.examined() = 0;   // restart resume point (S22 §5.8)
            m_phys.skipped() = 0;
        }
    }
    m_pool.m_space->releaseReuseHold();
    if (!scanning) return;
    (void)flushErrorsLocked();
    (void)writePhysLocked();
}

} // namespace userzfs::scan
