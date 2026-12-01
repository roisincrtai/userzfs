// trim.h — manual and automatic trim of a writable pool (spec S23 §3.7,
// §4.1, §5.2–5.5, §5.7): the trimmable ranges of each leaf, the per-leaf
// trim record in the leaf ZAP, suspend / cancel / resume, and autotrim.
//
// Ranges are taken out of the allocator while they are discarded (S23 §5.3
// rule 5), metaslab by metaslab in increasing offset order.  Leaves are
// discarded through platform::Device::discard: files punch holes, block
// devices discard or unmap, RAM disks drop their pages.
#pragma once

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
namespace userzfs::vdev { class Vdev; }

namespace userzfs::scan {

// S23 §4.1.
enum : uint64_t { kTrimNone = 0, kTrimActive = 1, kTrimCanceled = 2, kTrimSuspended = 3, kTrimComplete = 4 };

struct TrimOptions {
    uint64_t rate = 0;       // bytes per second, 0 = unlimited (-r)
    bool secure = false;     // -d
    bool partial = false;    // partial trim: skip metaslabs never allocated from
};

struct LeafTrimStatus {
    uint64_t guid = 0;
    std::string path;
    // The persistent record (S23 §3.7).
    uint64_t state = kTrimNone, actionTime = 0, nextOffset = 0, rate = 0;
    bool partial = false, secure = false;
    // In memory (S23 §6).
    bool unsupported = false;          // the device cannot trim
    uint64_t bytesDone = 0, bytesEstimated = 0;
};

class TrimEngine {
public:
    explicit TrimEngine(dsl::WritablePool& pool);
    ~TrimEngine();
    TrimEngine(const TrimEngine&) = delete;
    TrimEngine& operator=(const TrimEngine&) = delete;

    // zpool trim [-d] [-r rate] pool [device...]: `devices` are leaf paths,
    // their last path component, or guids; empty = every leaf.
    Result<void> start(const std::vector<std::string>& devices, const TrimOptions& options);
    Result<void> suspend(const std::vector<std::string>& devices);   // -s
    Result<void> cancel(const std::vector<std::string>& devices);    // -c
    // Blocks until no manual trim is active, at most `timeoutMs` (0 = forever).
    bool wait(uint64_t timeoutMs);
    bool running() const;
    std::vector<LeafTrimStatus> status();

    // After import: loads the records and resumes active trims (S23 §5.2);
    // starts the autotrim watcher.
    Result<void> resumeAfterImport();
    // Export: stops the work and records the progress (active trims resume
    // at the next import).
    void shutdown();

private:
    struct Leaf;
    void workerMain();
    void autoMain();
    void startWorker();
    void stopWorker();
    Result<void> loadLocked();
    Result<std::vector<uint64_t>> selectLocked(const std::vector<std::string>& devices, bool forStart);
    Result<void> persistLocked(const std::vector<uint64_t>& guids, const char* historyWord);
    Result<uint64_t> leafZapLocked(uint64_t guid);
    bool autotrimOnLocked();
    void autotrimRanges();
    Result<void> trimTop(vdev::Vdev& top, std::vector<uint64_t> leafGuids);

    dsl::WritablePool& m_pool;
    mutable std::mutex m_mu;           // the fields below (taken after the pool lock, never before)
    std::condition_variable m_cv;
    std::map<uint64_t, LeafTrimStatus> m_leaves;   // by leaf guid
    bool m_loaded = false;
    std::thread m_worker;
    std::atomic<bool> m_stopWorker{false};
    bool m_workerRunning = false;
    std::thread m_auto;
    std::atomic<bool> m_stopAuto{false};
    std::condition_variable m_autoCv;
};

} // namespace userzfs::scan
