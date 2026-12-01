// selfheal.cpp — self-healing of ordinary reads (spec S22 §5.6, last rule;
// error logs §3.8, §5.12; counters §5.16).
//
// The pool's block reader reads only as many copies as it needs.  When one
// of them fails its checksum or cannot be read, it calls
// ScanEngine::healAfterReadLocked under the pool lock.  The block is then
// verified as a scan verifies it (verify.cpp: every DVA, mirror child and
// raidz column), every damaged copy is rewritten in place from a good one,
// and the errors are counted per vdev.  The block is reachable from the
// live tree, so its locations stay allocated while the pool lock is held:
// the repair writes may be issued at once (S22 §5.6 rule 6).

#include "scrub.h"

#include "events.h"
#include "verify.h"
#include "../dsl/writable_pool.h"

#include <bit>

namespace userzfs::scan {

namespace {

bool anyLeafClosed(const vdev::Vdev& v) {
    if (v.isLeaf()) return !v.state().open;
    if (v.kind() == vdev::VdevKind::Missing) return true;
    for (const auto& c : v.children())
        if (anyLeafClosed(*c)) return true;
    return false;
}

} // namespace

void ScanEngine::healAfterReadLocked(const format::BlockPointer& bp, bool recovered, bool checksumSeen) {
    if (m_healing || m_pool.m_exported) return;   // gang assembly inside the verification reads again
    vdev::Vdev& root = m_pool.root();

    // A copy that is only unreadable because a device is absent (a degraded
    // mirror or raidz) has nothing to heal: the device cannot be written.
    // Re-verifying every such read would double the I/O of a degraded pool.
    if (recovered && !checksumSeen) {
        bool closed = false;
        for (int d = 0; d < bp.dvaSlots(); ++d) {
            const format::Dva& dva = bp.dva[size_t(d)];
            if (dva.asize == 0) continue;
            if (dva.vdev >= root.children().size() || anyLeafClosed(*root.children()[dva.vdev])) closed = true;
        }
        if (closed) return;
    }

    m_healing = true;
    VerifyContext ctx;
    ctx.root = &root;
    ctx.reader = m_pool.m_blocks.get();
    const uint64_t objset = m_origin.objset;
    ctx.countError = [this, objset](uint64_t guid, const std::string& path, ErrorKind k, uint64_t offset, uint64_t size) {
        {
            std::lock_guard<std::mutex> l(m_mu);
            auto& c = m_counters[guid];
            if (k == ErrorKind::Read) ++c.read;
            else if (k == ErrorKind::Write) ++c.write;
            else ++c.cksum;
        }
        events::post(m_pool.name(), k == ErrorKind::Checksum ? "ereport.fs.zfs.checksum" : "ereport.fs.zfs.io",
                     {{"vdev_guid", std::to_string(guid)}, {"vdev_path", path}, {"zio_offset", std::to_string(offset)},
                      {"zio_size", std::to_string(size)}, {"zio_objset", std::to_string(objset)}});
    };
    // The pool lock is held: the writes go out directly.
    ctx.applyRepairs = [this](std::vector<RepairWrite>& writes) {
        for (auto& w : writes) {
            Result<void> r = w.viaDva ? w.target->writeDva(w.dva, w.data) : w.target->writeLeaf(w.offset, w.data);
            std::lock_guard<std::mutex> l(m_mu);
            if (r) {
                m_counters[w.guid].repaired += w.bytes;
                m_selfHealed += w.bytes;
            } else {
                ++m_counters[w.guid].write;   // rule 7: nothing recorded on disk
            }
        }
        if (!writes.empty()) (void)m_pool.root().flush();
        return true;
    };
    const BlockOutcome out = verifyBlock(ctx, bp, false);
    m_healing = false;
    if (out.good) return;

    // Unrecoverable: one error-log entry per bookmark (S22 §3.8).
    ErrorBookmark b;
    b.objset = m_origin.objset;
    b.object = m_origin.object;
    b.level = bp.level;
    b.blkid = m_origin.objset ? m_origin.blkid : 0;
    if (bp.level > 0 && bp.lsize >= 256) {
        // Block pointers are 128 bytes: an indirect block of 2^s bytes maps
        // 2^(s-7) children (S10), so the level-L id is blkid >> L(s-7).
        const unsigned perLevel = unsigned(std::countr_zero(uint64_t(bp.lsize))) - 7;
        const unsigned shift = perLevel * unsigned(bp.level);
        b.blkid = shift >= 64 ? 0 : b.blkid >> shift;
    }
    b.birth = bp.effectivePhysicalBirth();
    b.head = m_origin.objset;
    if (m_origin.dirObj)
        if (auto d = m_pool.dir(m_origin.dirObj); d && d->headDataset) b.head = d->headDataset;
    std::lock_guard<std::mutex> l(m_mu);
    const bool scanning = m_threadRunning && m_phys.state() == kStateScanning;
    if (scanning) {
        if (m_seenErrors.emplace(b, true).second) m_pendingErrors.push_back(b);
        return;
    }
    for (const auto& e : m_pendingReadErrors)
        if (!(e < b) && !(b < e)) return;
    m_pendingReadErrors.push_back(b);
}

Result<void> ScanEngine::flushReadErrorsLocked() {
    std::vector<ErrorBookmark> pending;
    {
        std::lock_guard<std::mutex> l(m_mu);
        if (m_pendingReadErrors.empty()) return {};
        pending.swap(m_pendingReadErrors);
    }
    auto r = appendErrorsLocked("errlog_last", pending);
    if (!r) {
        std::lock_guard<std::mutex> l(m_mu);   // kept for the next txg
        m_pendingReadErrors.insert(m_pendingReadErrors.end(), pending.begin(), pending.end());
    }
    return r;
}

uint64_t ScanEngine::selfHealedBytes() const {
    std::lock_guard<std::mutex> l(m_mu);
    return m_selfHealed;
}

} // namespace userzfs::scan
