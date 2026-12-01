// background.cpp — the WritablePool members that own the scrub and trim
// engines (scan/scrub.h, scan/trim.h).

#include "scrub.h"
#include "trim.h"
#include "../dsl/writable_pool.h"

namespace userzfs::dsl {

void WritablePool::EngineDeleter::operator()(scan::ScanEngine* e) const { delete e; }
void WritablePool::EngineDeleter::operator()(scan::TrimEngine* e) const { delete e; }

void WritablePool::startBackgroundWork(bool resume) {
    (void)resume;   // a new pool has nothing recorded; the same calls apply
    if (!m_scan) m_scan.reset(new scan::ScanEngine(*this));
    if (!m_trim) m_trim.reset(new scan::TrimEngine(*this));
    // Ordinary reads that meet a damaged copy heal it (S22 §5.6, selfheal.cpp).
    if (m_blocks)
        m_blocks->setDamageHandler([this](const format::BlockPointer& bp, bool recovered, bool checksumSeen) {
            if (m_scan) m_scan->healAfterReadLocked(bp, recovered, checksumSeen);
        });
    (void)m_scan->resumeAfterImport();
    (void)m_trim->resumeAfterImport();
}

void WritablePool::stopBackgroundWork() {
    if (m_trim) m_trim->shutdown();
    if (m_scan) m_scan->shutdown();
}

} // namespace userzfs::dsl
