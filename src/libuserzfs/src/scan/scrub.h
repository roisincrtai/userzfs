// scrub.h — scrub of a writable pool (spec S22): the persistent scan record,
// a background traversal that reads and verifies every copy of every block
// (DVAs, mirror children, raidz columns with parity, gang headers), self-
// healing repair writes, error logs, pause / cancel / resume, and the
// in-memory per-vdev error counters (S22 §5.16, S23 §5.8).
//
// Concurrency model.  The traversal runs on its own thread over the tree
// committed in the txg it starts from (the "frozen" tree).  The space
// manager's reuse hold keeps every range freed after that txg unallocatable,
// so the frozen blocks keep their contents while the pool goes on writing.
// Repair writes are issued under the pool lock and only while the hold is
// intact.  If the allocator needs the held space, the hold is released and
// the traversal starts over from a new frozen tree.
//
// Persistent progress is always the "restart" resume point of S22 §5.8:
// stock software and userzfs both resume an interrupted scrub from the start.
#pragma once

#include "../format/blkptr.h"
#include "../util/result.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace userzfs::dsl { class WritablePool; }

namespace userzfs::scan {

struct RepairWrite;   // verify.h

// S22 §4.1, §4.2, §4.3.
enum : uint64_t { kFuncNone = 0, kFuncScrub = 1, kFuncResilver = 2 };
enum : uint64_t { kStateNone = 0, kStateScanning = 1, kStateFinished = 2, kStateCanceled = 3 };
enum : uint64_t { kFlagVisitAgain = 1, kFlagPaused = 2, kFlagThorough = 4 };

// The 24-word scan record (S22 §3.2).
struct ScanPhys {
    uint64_t w[24] = {};
    uint64_t& function() { return w[0]; }
    uint64_t& state() { return w[1]; }
    uint64_t& queue() { return w[2]; }
    uint64_t& lower() { return w[3]; }
    uint64_t& upper() { return w[4]; }
    uint64_t& startTime() { return w[7]; }
    uint64_t& endTime() { return w[8]; }
    uint64_t& toExamine() { return w[9]; }
    uint64_t& examined() { return w[10]; }
    uint64_t& skipped() { return w[11]; }
    uint64_t& repaired() { return w[12]; }
    uint64_t& errors() { return w[13]; }
    uint64_t& flags() { return w[23]; }
};

// What `zpool status` needs: the record plus the pass statistics of this
// session (S22 §5.1, §5.16).
struct ScanStatus {
    bool present = false;          // a scan record exists
    ScanPhys phys;
    bool active = false;           // state scanning (running or paused)
    bool paused = false;
    uint64_t pausedSince = 0;      // time; import time for a scrub found paused
    uint64_t passStart = 0;        // time the current pass began
    uint64_t passExamined = 0;     // bytes examined in this pass
    uint64_t passIssued = 0;       // bytes verified in this pass
    uint64_t issued = 0;           // bytes verified of the whole scan (S22 §5.1 "issued")
    uint64_t lastScrubbedTxg = 0;
    uint64_t errlogEntries = 0;    // entries of both error logs plus unwritten ones
    std::vector<std::string> errlog;   // "<dataset>:<0xobject>" per damaged block (zpool status -v)
};

// In-memory error counters of one vdev (READ / WRITE / CKSUM columns).
struct VdevCounters {
    uint64_t read = 0, write = 0, cksum = 0, repaired = 0;
};

// One damaged block (S22 §3.8, S08 §3.7).
struct ErrorBookmark {
    uint64_t objset = 0, object = 0;
    int64_t level = 0;
    uint64_t blkid = 0;
    uint64_t birth = 0;            // physical birth (head_errlog layout)
    uint64_t head = 0;             // head dataset of the objset's directory (head_errlog layout)
    bool operator<(const ErrorBookmark& o) const;
};

class ScanEngine {
public:
    explicit ScanEngine(dsl::WritablePool& pool);
    ~ScanEngine();
    ScanEngine(const ScanEngine&) = delete;
    ScanEngine& operator=(const ScanEngine&) = delete;

    // zpool scrub: starts a scrub, or resumes a paused one (S22 §5.2, §5.8).
    Result<void> start();
    // zpool scrub -p (S22 §5.8): UZFS_ESTATE when no scrub is running.
    Result<void> pause();
    // zpool scrub -s (S22 §5.10): UZFS_ESTATE when no scrub is recorded running.
    Result<void> cancel();
    // Blocks until no scrub is running (a paused scrub does not count), at
    // most `timeoutMs` (0 = forever).  True when none is running.
    bool wait(uint64_t timeoutMs);
    bool running() const;

    ScanStatus status();
    std::map<uint64_t, VdevCounters> counters() const;    // by vdev guid
    void clearCounters(uint64_t guid);                    // 0 = every vdev
    // Called by the read paths of the pool for errors found outside a scan.
    void countError(uint64_t guid, bool checksum);

    // --- self-healing of ordinary reads (selfheal.cpp; S22 §5.6 last rule) ---
    // Where the current ordinary read comes from, for the error-log entry of
    // a block found unrecoverable (S22 §3.8): set by the volume read path
    // through ReadOriginScope.  objset 0 = the MOS.
    struct ReadOrigin {
        uint64_t objset = 0, dirObj = 0, object = 0, blkid = 0;   // blkid of the first level-0 block read
    };
    // The pool's block reader calls this under the pool lock after a read
    // met a damaged or unreadable copy: every copy of `bp` is verified again
    // (verify.cpp), bad copies are rewritten in place from a good one, and
    // the per-vdev READ / CKSUM counters count the errors.  A block without
    // a good copy goes to the error log: the scrub log while a scrub runs,
    // else the last log, written by flushReadErrorsLocked.
    void healAfterReadLocked(const format::BlockPointer& bp, bool recovered, bool checksumSeen);
    // Sync path, open txg: errors found by ordinary reads into `errlog_last`
    // (S22 §5.12 rule 1).  Takes nothing when there is nothing pending.
    Result<void> flushReadErrorsLocked();
    // Bytes rewritten by self-healing reads since import (in memory only).
    uint64_t selfHealedBytes() const;

    // After import: loads the record and resumes a running scrub.
    Result<void> resumeAfterImport();
    // Export: stops the thread and records a valid resume point.
    void shutdown();
    // Tests: a pause after every verified block, in microseconds.
    void setBlockDelayForTesting(uint64_t us) { m_blockDelayUs = us; }

private:
    friend class ReadOriginScope;
    struct Pass;
    void threadMain();
    void startThread();
    void stopThread();
    bool stopRequested() const { return m_stop.load(); }
    // Members ending in Locked run under the pool lock.
    Result<void> loadLocked();
    Result<void> writePhysLocked();
    Result<void> flushErrorsLocked();
    Result<void> rotateErrorLogsLocked();
    Result<void> destroyErrorLogLocked(uint64_t obj);
    Result<void> removeLegacyLocked();
    Result<void> completeLocked();
    Result<bool> dtlsEmptyLocked();
    bool headErrlogLocked() const;
    void errlogEntriesLocked(std::vector<ErrorBookmark>& out);
    bool applyRepairs(Pass& pass, std::vector<RepairWrite>& writes);

    dsl::WritablePool& m_pool;
    mutable std::mutex m_mu;                 // the fields below (taken after the pool lock, never before)
    std::condition_variable m_cv;
    ScanPhys m_phys;
    bool m_loaded = false;
    uint64_t m_lastScrubbed = 0;
    std::thread m_thread;
    std::atomic<bool> m_stop{false};
    std::atomic<uint64_t> m_blockDelayUs{0};
    bool m_threadRunning = false;
    uint64_t m_pausedSince = 0, m_passStart = 0, m_passExamined = 0, m_passIssued = 0;
    std::map<uint64_t, VdevCounters> m_counters;
    std::vector<ErrorBookmark> m_pendingErrors;   // found, not yet in the scrub log
    std::map<ErrorBookmark, bool> m_seenErrors;   // this scan
    // Self-healing reads (under the pool lock, except the counters).
    Result<void> appendErrorsLocked(const char* entry, const std::vector<ErrorBookmark>& errors);
    ReadOrigin m_origin;
    bool m_healing = false;
    std::vector<ErrorBookmark> m_pendingReadErrors;   // for the last log (guarded by m_mu)
    uint64_t m_selfHealed = 0;                        // guarded by m_mu
};

// Sets the origin of ordinary reads for one scope (under the pool lock).
class ReadOriginScope {
public:
    ReadOriginScope(ScanEngine* engine, const ScanEngine::ReadOrigin& origin) : m_engine(engine) {
        if (m_engine) {
            m_prev = m_engine->m_origin;
            m_engine->m_origin = origin;
        }
    }
    ~ReadOriginScope() {
        if (m_engine) m_engine->m_origin = m_prev;
    }
    ReadOriginScope(const ReadOriginScope&) = delete;
    ReadOriginScope& operator=(const ReadOriginScope&) = delete;

private:
    ScanEngine* m_engine;
    ScanEngine::ReadOrigin m_prev;
};

} // namespace userzfs::scan
