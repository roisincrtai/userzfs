// tunables.cpp — the tunable table, memory probes and resolved limits.

#include "tunables.h"

#include "arc.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <fstream>
#include <mutex>
#include <sstream>
#include <unistd.h>

#if defined(__APPLE__)
#include <mach/mach.h>
#include <sys/sysctl.h>
#endif

namespace userzfs::cache {
namespace {

constexpr uint64_t KiB = 1024, MiB = 1024 * KiB, GiB = 1024 * MiB;
constexpr uint64_t kNoMax = ~uint64_t(0);

const std::array<TunableInfo, size_t(Tunable::Count)> kTable = {{
    {"zfs_arc_max", 0, 0, kNoMax, true,
     "Maximum ARC size in bytes; 0 = automatic (half of physical memory, at most engine.memory_limit)"},
    {"zfs_arc_min", 0, 0, kNoMax, true,
     "Minimum ARC size in bytes: memory pressure never shrinks the target below it; 0 = automatic"},
    {"zfs_arc_meta_balance", 500, 1, 100000, false,
     "Balance between metadata and data on ghost hits; above 100 favours metadata by damping data ghost hits"},
    {"zfs_arc_sys_free", 0, 0, kNoMax, true,
     "Free system memory the ARC tries to leave; 0 = automatic (1/64 of physical memory, at least 512 KiB)"},
    {"zfs_arc_evict_batch_limit", 10, 1, 1u << 20, false,
     "Buffers evicted from one sublist before moving to the next"},
    {"zfs_arc_shrink_shift", 7, 1, 31, false,
     "Under memory pressure the target shrinks by at least c >> shift"},
    {"zfs_arc_grow_retry", 5, 1, 3600, false,
     "Seconds after a shrink before the ARC target may grow again"},
    {"zfs_arc_min_prefetch_ms", 1000, 0, 3600000, false,
     "Milliseconds a prefetched, not yet used buffer is protected from eviction"},
    {"zfs_compressed_arc_enabled", 0, 0, 1, false,
     "Keep compressed blocks compressed in the ARC (decompressed on every hit); 0 keeps them decompressed"},
    {"zfs_prefetch_disable", 0, 0, 1, false, "Disable predictive (sequential) prefetch"},
    {"zfetch_max_distance", 64 * MiB, 128 * KiB, 1 * GiB, true,
     "Maximum bytes a prefetch stream reads ahead of the demand reads"},
    {"zfetch_min_distance", 4 * MiB, 0, 1 * GiB, true,
     "Prefetch distance doubles on every stream hit up to this; beyond it grows only while prefetch is late"},
    {"zfetch_max_streams", 8, 1, 1024, false, "Prefetch streams tracked per object"},
    {"zfetch_max_sec_reap", 2, 1, 3600, false, "Seconds an idle prefetch stream is kept"},
    {"zfetch_array_rd_sz", 1 * MiB, 4 * KiB, 1 * GiB, true,
     "Reads larger than this do not drive prefetch"},
    {"l2arc_write_max", 8 * MiB, 64 * KiB, 1 * GiB, true, "Bytes written to cache devices per feed interval"},
    {"l2arc_write_boost", 8 * MiB, 0, 1 * GiB, true,
     "Extra bytes per feed while a cache device has not yet been filled once"},
    {"l2arc_headroom", 2, 1, 1024, false,
     "Eviction candidates kept for the next feed, as a multiple of l2arc_write_max"},
    {"l2arc_feed_secs", 1, 1, 3600, false, "Seconds between cache-device feeds"},
    {"l2arc_feed_min_ms", 200, 1, 60000, false, "Shortest interval between feeds when l2arc_feed_again is set"},
    {"l2arc_feed_again", 1, 0, 1, false, "Feed again sooner when the last feed wrote its whole budget"},
    {"l2arc_noprefetch", 1, 0, 1, false, "Do not write prefetched buffers that were never used to cache devices"},
    {"l2arc_mfuonly", 0, 0, 1, false, "Write only most-frequently-used buffers to cache devices"},
    {"l2arc_rebuild_enabled", 1, 0, 1, false,
     "Rebuild the cache-device index from its log blocks at import (S27)"},
}};

std::array<std::atomic<uint64_t>, size_t(Tunable::Count)>& values() {
    static auto* v = [] {
        auto* a = new std::array<std::atomic<uint64_t>, size_t(Tunable::Count)>();
        for (size_t i = 0; i < kTable.size(); ++i) (*a)[i].store(kTable[i].def);
        return a;
    }();
    return *v;
}

std::atomic<uint64_t> g_memoryLimit{0};
std::mutex g_probeMutex;
std::function<uint64_t()> g_probe;

std::string normalise(std::string_view in) {
    std::string s(in);
    for (const char* prefix : {"vfs.zfs.", "zfs."})
        if (s.rfind(prefix, 0) == 0) s = s.substr(std::string_view(prefix).size());
    for (char& c : s) c = c == '.' ? '_' : char(std::tolower(static_cast<unsigned char>(c)));
    // FreeBSD spells zfs_arc_max as vfs.zfs.arc.max -> arc_max
    if (s.rfind("zfs_", 0) != 0 && s.rfind("zfetch_", 0) != 0 && s.rfind("l2arc_", 0) != 0) s = "zfs_" + s;
    return s;
}

int indexOf(std::string_view name) {
    const std::string n = normalise(name);
    for (size_t i = 0; i < kTable.size(); ++i)
        if (kTable[i].name == n || kTable[i].name == name) return int(i);
    return -1;
}

uint64_t systemAvailable() {
#if defined(__APPLE__)
    vm_statistics64_data_t vm{};
    mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
    if (host_statistics64(mach_host_self(), HOST_VM_INFO64, reinterpret_cast<host_info64_t>(&vm), &count) != KERN_SUCCESS)
        return physicalMemory() / 2;
    vm_size_t page = 0;
    host_page_size(mach_host_self(), &page);
    return (uint64_t(vm.free_count) + vm.inactive_count + vm.purgeable_count + vm.speculative_count) * uint64_t(page);
#else
    std::ifstream in("/proc/meminfo");
    std::string key;
    uint64_t v = 0;
    std::string unit;
    while (in >> key >> v >> unit)
        if (key == "MemAvailable:") return v * 1024;
    const long pages = sysconf(_SC_AVPHYS_PAGES), page = sysconf(_SC_PAGESIZE);
    return pages > 0 && page > 0 ? uint64_t(pages) * uint64_t(page) : physicalMemory() / 2;
#endif
}

} // namespace

const TunableInfo& tunableInfo(Tunable t) { return kTable[size_t(t)]; }
uint64_t tunable(Tunable t) { return values()[size_t(t)].load(std::memory_order_relaxed); }

Result<uint64_t> getTunable(std::string_view name) {
    const int i = indexOf(name);
    if (i < 0) return makeError(UZFS_ENOENT, "unknown tunable '" + std::string(name) + "'");
    return values()[size_t(i)].load();
}

Result<void> setTunable(std::string_view name, uint64_t value) {
    const int i = indexOf(name);
    if (i < 0) return makeError(UZFS_ENOENT, "unknown tunable '" + std::string(name) + "'");
    const TunableInfo& t = kTable[size_t(i)];
    if (value < t.min || value > t.max)
        return makeError(UZFS_EINVAL, std::string(t.name) + ": " + std::to_string(value) + " is outside " +
                                          std::to_string(t.min) + " … " + std::to_string(t.max));
    const auto id = Tunable(i);
    // Cross checks of the size limits (ZFS ignores such values; refusing says why).
    if (id == Tunable::ArcMax && value != 0) {
        if (value < 1 * MiB) return makeError(UZFS_EINVAL, "zfs_arc_max must be at least 1 MiB (or 0 for automatic)");
        const uint64_t mn = tunable(Tunable::ArcMin);
        if (mn != 0 && value < mn) return makeError(UZFS_EINVAL, "zfs_arc_max must not be below zfs_arc_min");
    }
    if (id == Tunable::ArcMin && value != 0) {
        const uint64_t mx = effectiveArcMax();
        if (value > mx) return makeError(UZFS_EINVAL, "zfs_arc_min must not exceed zfs_arc_max (" + std::to_string(mx) + ")");
    }
    if (id == Tunable::ZfetchMinDistance && value > tunable(Tunable::ZfetchMaxDistance))
        return makeError(UZFS_EINVAL, "zfetch_min_distance must not exceed zfetch_max_distance");
    if (id == Tunable::ZfetchMaxDistance && value < tunable(Tunable::ZfetchMinDistance))
        return makeError(UZFS_EINVAL, "zfetch_max_distance must not be below zfetch_min_distance");
    values()[size_t(i)].store(value);
    Arc::global().reconfigure();
    return {};
}

void resetTunables() {
    for (size_t i = 0; i < kTable.size(); ++i) values()[i].store(kTable[i].def);
    Arc::global().reconfigure();
}

std::vector<TunableEntry> listTunables() {
    std::vector<TunableEntry> out;
    for (size_t i = 0; i < kTable.size(); ++i) {
        const auto id = Tunable(i);
        uint64_t v = values()[i].load(), eff = v;
        if (id == Tunable::ArcMax) eff = effectiveArcMax();
        if (id == Tunable::ArcMin) eff = effectiveArcMin();
        if (id == Tunable::ArcSysFree) eff = effectiveSysFree();
        out.push_back({&kTable[i], v, eff});
    }
    return out;
}

uint64_t physicalMemory() {
#if defined(__APPLE__)
    uint64_t mem = 0;
    size_t len = sizeof mem;
    if (sysctlbyname("hw.memsize", &mem, &len, nullptr, 0) == 0 && mem) return mem;
    return 8 * GiB;
#else
    const long pages = sysconf(_SC_PHYS_PAGES), page = sysconf(_SC_PAGESIZE);
    return pages > 0 && page > 0 ? uint64_t(pages) * uint64_t(page) : 8 * GiB;
#endif
}

uint64_t availableMemory() {
    {
        std::lock_guard<std::mutex> lock(g_probeMutex);
        if (g_probe) return g_probe();
    }
    return systemAvailable();
}

void setAvailableMemoryProbe(std::function<uint64_t()> probe) {
    std::lock_guard<std::mutex> lock(g_probeMutex);
    g_probe = std::move(probe);
}

void setMemoryLimit(uint64_t bytes) {
    g_memoryLimit.store(bytes);
    Arc::global().reconfigure();
}
uint64_t memoryLimit() { return g_memoryLimit.load(); }

uint64_t effectiveArcMax() {
    const uint64_t t = tunable(Tunable::ArcMax);
    if (t) return t;
    uint64_t m = physicalMemory() / 2;
    if (const uint64_t lim = g_memoryLimit.load()) m = std::min(m, lim);
    return std::max<uint64_t>(m, 64 * MiB);
}

uint64_t effectiveArcMin() {
    const uint64_t mx = effectiveArcMax();
    const uint64_t t = tunable(Tunable::ArcMin);
    if (t) return std::min(t, mx);
    return std::min(mx, std::max<uint64_t>(32 * MiB, mx / 32));
}

uint64_t effectiveSysFree() {
    const uint64_t t = tunable(Tunable::ArcSysFree);
    if (t) return t;
    return std::max<uint64_t>(physicalMemory() / 64, 512 * KiB);
}

} // namespace userzfs::cache
