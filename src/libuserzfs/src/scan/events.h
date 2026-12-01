// events.h — the in-memory event list behind `zpool events` (process-wide,
// lost at exit, like the kernel's event queue of the reference tools).
#pragma once

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace userzfs::scan::events {

struct Event {
    uint64_t eid = 0;              // increasing event id
    uint64_t timeSec = 0, timeNsec = 0;
    std::string cls;               // "sysevent.fs.zfs.scrub_start", "ereport.fs.zfs.checksum", ...
    std::string pool;
    std::vector<std::pair<std::string, std::string>> fields;   // shown by zpool events -v
};

void post(const std::string& pool, const std::string& cls, std::vector<std::pair<std::string, std::string>> fields = {});
std::vector<Event> list();
void clear();

} // namespace userzfs::scan::events
