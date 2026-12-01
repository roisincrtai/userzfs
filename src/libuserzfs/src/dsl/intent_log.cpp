// intent_log.cpp — intent logs of the heads of a writable pool (S17):
// claim at import (§5.4), replay at the first modification (§5.5), destroy
// (§5.6), and the log handling of rollback and clone creation (S18 §6.14.2,
// §6.15).  This writer never writes a log of its own (§5.7).
#include "writable_pool.h"

#include "history.h"
#include "../codec/features.h"
#include "../zap/zap_writer.h"
#include "../zpl/zil.h"

#include <cstdio>
#include <cstdlib>
#include <random>
#include <set>

namespace userzfs::dsl {

namespace {

uint64_t randomWord() {
    static std::mt19937_64 rng{std::random_device{}() ^ (uint64_t(std::random_device{}()) << 32)};
    uint64_t v;
    do v = rng(); while (v == 0);
    return v;
}

constexpr uint64_t kZvolData = 1;   // S12 volume data object

} // namespace

zpl::RawBlockReader WritablePool::rawLogReader() {
    return [this](const format::BlockPointer& bp) -> Result<std::vector<uint8_t>> {
        const format::Dva& dva = bp.dva[0];
        if (dva.empty()) return makeError(UZFS_EIO, "log block without a DVA");
        const auto& kids = m_root->children();
        if (dva.vdev >= kids.size()) return makeError(UZFS_EIO, "log block on an unknown vdev");
        std::vector<uint8_t> out(bp.lsize);
        if (auto r = kids[dva.vdev]->readDva(dva, out, 0); !r) return r.error();
        return out;
    };
}

// The writer platform's TX_SETATTR convention, from the newest "uts" text
// of the pool history (S17 Q3, S08 §3.6).
zpl::SetattrConvention WritablePool::setattrConventionLocked() {
    auto obj = historyObjectLocked(false);
    if (!obj) return zpl::SetattrConvention::Unknown;
    auto recs = history::read(*m_mos, *obj);
    if (!recs) return zpl::SetattrConvention::Unknown;
    for (auto it = recs->rbegin(); it != recs->rend(); ++it) {
        auto s = it->getString(history::kInternalStr);
        if (!s) continue;
        const auto u = s->find("uts ");
        if (u == std::string::npos || s->find("software version userzfs") != std::string::npos) continue;
        // "uts NODENAME RELEASE VERSION MACHINE"
        std::string rest = s->substr(u + 4);
        const auto sp = rest.find(' ');
        if (sp == std::string::npos) continue;
        rest = rest.substr(sp + 1);
        const std::string release = rest.substr(0, rest.find(' '));
        for (const char* bsd : {"-RELEASE", "-STABLE", "-CURRENT", "-BETA", "-RC", "5.11"})
            if (release.find(bsd) != std::string::npos) return zpl::SetattrConvention::Bsd;
        if (!release.empty() && std::isdigit(static_cast<unsigned char>(release[0]))) return zpl::SetattrConvention::Linux;
        return zpl::SetattrConvention::Unknown;
    }
    return zpl::SetattrConvention::Unknown;
}

// S17 §5.4: in the first txg, before anything else is allocated.
Result<uint64_t> WritablePool::claimIntentLogsLocked() {
    const uint64_t first = m_lastTxg + 1, F = m_openTxg;
    uint64_t maxBirth = 0;
    const auto readRaw = rawLogReader();
    for (auto& [name, d] : m_datasets) {
        if (d->snapshot) continue;
        auto rec = ds(d->dsObj);
        if (!rec || rec->rootBp.isHole()) continue;
        auto os = objsetFor(*d);
        if (!os) return os.error();
        auto h = zpl::ZilHeader::decode((*os)->intentLogHeader(), (*os)->order());
        if (!h) return h.error();
        if (h->allZero || !h->hasChain() || h->claimTxg != 0) continue;   // empty, or claimed by an earlier import
        std::set<std::pair<uint32_t, uint64_t>> claimed;
        auto claimDva = [&](const format::Dva& dva) -> bool {
            if (dva.empty()) return true;
            if (!claimed.insert({dva.vdev, dva.offset}).second) return true;
            return bool(m_space->claim(dva, F));
        };
        auto w = zpl::walkIntentLog(
            readRaw, *h, false,
            [&](const format::BlockPointer& bp, uint64_t) {
                if (bp.logicalBirth < first) return true;   // allocated already
                if (!claimDva(bp.dva[0])) return false;      // the range is not free: the chain ends here
                maxBirth = std::max(maxBirth, bp.logicalBirth);
                return true;
            },
            [&](const zpl::ZilRecord& r) {
                if (r.type == zpl::tx::kCloneRange) return false;   // block cloning: not supported (S26)
                if (r.type != zpl::tx::kWrite || r.bytes.size() != 192) return true;
                auto bp = format::decodeBlockPointer(std::span<const uint8_t, format::kBlockPointerSize>(r.bytes.data() + 64, format::kBlockPointerSize), r.order);
                if (!bp || bp->isHole() || bp->embedded || allocBirth(*bp) < first) return true;
                if (!m_blocks->read(*bp)) return false;   // never acknowledged: the log ends before it
                for (const auto& dva : bp->dva)
                    if (!claimDva(dva)) return false;
                maxBirth = std::max(maxBirth, bp->logicalBirth);
                return true;
            });
        if (!w) return w.error();
        zpl::ZilHeader n = *h;
        n.claimTxg = first;
        n.claimBlockSeq = w->lastBlockSeq;
        n.claimRecordSeq = w->lastRecordSeq;
        n.flags |= zpl::ZilHeader::kClaimRecordSeqValid;
        if (w->recordsVisited > 0 || w->blocksVisited > 1) n.flags |= zpl::ZilHeader::kReplayNeeded;
        auto raw = n.encode((*os)->order());
        if (!raw) return raw.error();
        (*os)->setIntentLogHeader(*raw);
        d->zilDetail = std::to_string(w->recordsVisited) + " record(s) in " + std::to_string(w->blocksVisited) + " log block(s)";
    }
    return maxBirth;
}

// The blocks an intent log owns (S17 §5.6 steps 1–2), freed in the open txg
// without dataset accounting.
Result<void> WritablePool::freeIntentLogBlocksLocked(const zpl::ZilHeader& h) {
    if (h.allZero || !h.hasChain()) return {};
    const uint64_t t = m_openTxg;
    std::set<std::pair<uint32_t, uint64_t>> freed;
    std::vector<format::BlockPointer> toFree;
    auto w = zpl::walkIntentLog(
        rawLogReader(), h, true,
        [&](const format::BlockPointer& bp, uint64_t) {
            // Unclaimed logs: blocks born after the last synced txg were
            // never allocated, and the chain beyond them is not ours.
            if (h.claimTxg == 0 && bp.logicalBirth > m_lastTxg) return false;
            toFree.push_back(bp);
            return true;
        },
        [&](const zpl::ZilRecord& r) {
            if (h.claimTxg == 0 || r.type != zpl::tx::kWrite || r.bytes.size() != 192) return true;
            auto bp = format::decodeBlockPointer(std::span<const uint8_t, format::kBlockPointerSize>(r.bytes.data() + 64, format::kBlockPointerSize), r.order);
            if (bp && !bp->isHole() && !bp->embedded && allocBirth(*bp) >= h.claimTxg) toFree.push_back(*bp);
            return true;
        });
    if (!w) return w.error();
    for (const auto& bp : toFree) {
        if (!freed.insert({bp.dva[0].vdev, bp.dva[0].offset}).second) continue;
        m_writer->free(bp, t);
    }
    return {};
}

Result<void> WritablePool::deactivateZilSaXattrLocked(uint64_t dsObj) {
    const auto* f = codec::featureByName("zilsaxattr");
    if (!f) return {};
    auto e = datasetFeatureEntries(dsObj);
    if (!e || !e->count(std::string(f->guid))) return {};
    if (auto r = zap::ZapWriter(*m_mos, dsObj).remove(std::string(f->guid)); !r) return r;
    m_adminDirty = true;
    return featureAdd("zilsaxattr", -1);
}

// S17 §5.6: full destroy (keepFirst = false) or the reset that keeps the
// first block.
Result<void> WritablePool::destroyIntentLogLocked(Dataset& d, bool keepFirst) {
    auto os = objsetFor(d);
    if (!os) return os.error();
    auto h = zpl::ZilHeader::decode((*os)->intentLogHeader(), (*os)->order());
    if (!h) return h.error();
    if (h->allZero) return {};
    zpl::ZilHeader n;
    if (keepFirst && h->hasChain()) {
        n.log = h->log;
        n.log.cksum.w[0] = randomWord();
        n.log.cksum.w[1] = randomWord();
        n.log.cksum.w[2] = d.dsObj;
        n.log.cksum.w[3] = 1;
    } else {
        if (auto r = freeIntentLogBlocksLocked(*h); !r) return r;
        if (auto r = deactivateZilSaXattrLocked(d.dsObj); !r) return r;
    }
    auto raw = n.encode((*os)->order());
    if (!raw) return raw.error();
    std::vector<uint8_t> bytes = keepFirst ? *raw : std::vector<uint8_t>(192, 0);
    (*os)->setIntentLogHeader(bytes);
    d.zilBlocked = false;
    return {};
}

// S17 §5.5: replay at the first modification after a claim; then destroy.
Result<void> WritablePool::replayIntentLogLocked(Dataset& d, zpl::Filesystem* fs) {
    auto os = objsetFor(d);
    if (!os) return os.error();
    auto h = zpl::ZilHeader::decode((*os)->intentLogHeader(), (*os)->order());
    if (!h) return h.error();
    if (h->allZero || h->claimTxg == 0) return {};   // empty or live (a preallocated block is left as it is, §5.7)
    if (!(h->flags & zpl::ZilHeader::kReplayNeeded)) return destroyIntentLogLocked(d, true);   // step 1
    // Gather the records to apply (bounded walk) and decide the mode.
    struct Rec {
        zpl::ZilRecord r;
        std::vector<uint8_t> bytes;
    };
    std::vector<Rec> recs;
    bool wholeBlock = false;
    auto w = zpl::walkIntentLog(rawLogReader(), *h, true, [](const format::BlockPointer&, uint64_t) { return true; },
                                [&](const zpl::ZilRecord& r) {
                                    if (r.type == zpl::tx::kWrite2 && r.txg >= h->claimTxg) wholeBlock = true;
                                    if (r.seq <= h->replaySeq || r.txg < h->claimTxg) return true;   // step 3.1
                                    Rec x;
                                    x.r = r;
                                    x.bytes.assign(r.bytes.begin(), r.bytes.end());
                                    recs.push_back(std::move(x));
                                    return true;
                                });
    if (!w) return w.error();
    if (w->recordError) wholeBlock = true;   // step 2
    for (auto& x : recs) x.r.bytes = x.bytes;
    const bool volume = d.objsetType == dmu::kObjsetTypeZvol;
    const auto conv = setattrConventionLocked();
    // Records this replayer cannot apply keep the dataset unmodified (§5.5:
    // a dataset with flag 0x1 is not modified before replay or destroy).
    for (const auto& x : recs) {
        Result<void> ok;
        if (volume) {
            if (x.r.type != zpl::tx::kWrite && x.r.type != zpl::tx::kTruncate)
                ok = makeError(UZFS_ENOTSUP, "intent log: record type " + std::to_string(x.r.type) + " in a volume log");
        } else {
            ok = zpl::FsReplayer::supported(x.r, conv);
        }
        if (!ok) {
            d.zilBlocked = true;
            d.zilDetail = ok.error().message;
            return makeError(UZFS_EROFS, d.name + ": " + ok.error().message);
        }
    }
    auto readBlock = [this](const format::BlockPointer& bp) { return m_blocks->read(bp); };
    Result<void> replayed;
    if (volume) {
        for (const auto& x : recs) {
            const uint64_t off = x.r.u64(40), len = x.r.u64(48);
            if (x.r.type == zpl::tx::kTruncate) {
                if (auto r = (*os)->freeRange(kZvolData, off, len); !r) { replayed = r; break; }
                continue;
            }
            if (x.r.bytes.size() == 192) {   // indirect: the whole block at the rounded-down offset
                auto bp = format::decodeBlockPointer(std::span<const uint8_t, format::kBlockPointerSize>(x.r.bytes.data() + 64, format::kBlockPointerSize), x.r.order);
                if (!bp) { replayed = bp.error(); break; }
                if (bp->isHole()) continue;
                auto blk = readBlock(*bp);
                if (!blk) { replayed = blk.error(); break; }
                const uint64_t start = off / bp->lsize * bp->lsize;
                if (auto r = (*os)->write(kZvolData, start, std::span<const uint8_t>(blk->data(), blk->size())); !r) { replayed = r; break; }
            } else {
                if (len > x.r.bytes.size() - 192) { replayed = makeError(UZFS_ECORRUPT, "intent log: embedded write longer than its record"); break; }
                if (auto r = (*os)->write(kZvolData, off, x.r.bytes.subspan(192, size_t(len))); !r) { replayed = r; break; }
            }
        }
    } else {
        if (!fs) return makeError(UZFS_EINVAL, "filesystem replay needs the file layer");
        zpl::FsReplayer rp(*fs, conv, wholeBlock, readBlock);
        for (const auto& x : recs) {
            auto r = rp.apply(x.r);
            if (!r) {   // step 6: one retry after committing is not possible inside one operation
                replayed = r;
                break;
            }
        }
        (void)rp.finish();
    }
    if (!replayed)   // step 4: a replay error ends replay; the log is destroyed
        (void)logInternalLocked("zil replay", "replay stopped: " + replayed.error().message, d.name, d.dsObj);
    return destroyIntentLogLocked(d, false);   // step 5
}

// Datasets with claimed logs: replay (or reset) before the first change.
Result<void> WritablePool::prepareForWriteLocked(Dataset& d, zpl::Filesystem* fs) {
    if (d.snapshot) return {};
    auto os = objsetFor(d);
    if (!os) return os.error();
    auto h = zpl::ZilHeader::decode((*os)->intentLogHeader(), (*os)->order());
    if (!h) return h.error();
    if (h->allZero || h->claimTxg == 0) return {};
    if (d.zilBlocked) return makeError(UZFS_EROFS, d.name + ": intent log cannot be replayed here (" + d.zilDetail + ")");
    return replayIntentLogLocked(d, fs);
}

// S18 §6.14.2 / §6.15: an object-set root whose log header is not zero is
// rewritten with a zero header (the head's old blocks are not touched here).
Result<void> WritablePool::resetIntentLogHeaderLocked(Dataset& d) {
    auto os = objsetFor(d);
    if (!os) return os.error();
    auto raw = (*os)->intentLogHeader();
    if (std::all_of(raw.begin(), raw.end(), [](uint8_t b) { return b == 0; })) return {};
    (*os)->setIntentLogHeader(std::vector<uint8_t>(192, 0));
    return {};
}

// The intent log of an object-set root that is about to be dropped (head
// destroy, rollback): its blocks are freed in the open txg.
Result<void> WritablePool::freeLogOfRootLocked(const format::BlockPointer& rootBp) {
    if (rootBp.isHole()) return {};
    auto os = dmu::ObjectSet::open(*m_blocks, rootBp);
    if (!os) return os.error();
    auto h = zpl::ZilHeader::decode((*os)->intentLogHeader(), (*os)->order());
    if (!h) return h.error();
    return freeIntentLogBlocksLocked(*h);
}

} // namespace userzfs::dsl
