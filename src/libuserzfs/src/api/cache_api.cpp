// cache_api.cpp — the cache part of the C ABI: tunables, arcstats, cache
// devices (cache/arc.h, cache/tunables.h).

#include "userzfs.h"

#include "../cache/arc.h"
#include "../cache/prefetch.h"
#include "../cache/tunables.h"
#include "../dsl/pool_view.h"
#include "../dsl/writable_pool.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

int uzfsFail(int code, std::string detail);
bool uzfsInitialized();
void uzfsLog(int level, const char* subsystem, const std::string& msg);
userzfs::dsl::WritablePool* uzfsPoolWriter(uzfs_pool_t* p);
userzfs::dsl::PoolView* uzfsPoolView(uzfs_pool_t* p);
std::mutex* uzfsPoolMutex(uzfs_pool_t* p);

using namespace userzfs;

namespace {

std::string quote(const std::string& s) {
    std::string o = "\"";
    for (unsigned char c : s) {
        if (c == '"' || c == '\\') o += '\\', o += char(c);
        else if (c < 0x20) {
            char b[8];
            std::snprintf(b, sizeof b, "\\u%04x", c);
            o += b;
        } else o += char(c);
    }
    return o + "\"";
}

int give(const std::string& s, char** out) {
    if (!out) return uzfsFail(UZFS_EINVAL, "out_json missing");
    *out = static_cast<char*>(std::malloc(s.size() + 1));
    if (!*out) return uzfsFail(UZFS_ENOMEM, "out of memory");
    std::memcpy(*out, s.c_str(), s.size() + 1);
    return UZFS_OK;
}

std::string statsObject(const std::vector<std::pair<std::string, uint64_t>>& v) {
    std::string o = "{";
    for (size_t i = 0; i < v.size(); ++i) o += (i ? "," : "") + quote(v[i].first) + ":" + std::to_string(v[i].second);
    return o + "}";
}

cache::Domain* domainOf(uzfs_pool_t* pool) {
    if (auto* w = uzfsPoolWriter(pool)) return w->cacheDomain();
    if (auto* v = uzfsPoolView(pool)) return v->blocks().cache();
    return nullptr;
}

std::string deviceArray(cache::Domain* d) {
    std::string o = "[";
    bool first = true;
    if (d)
        for (const auto& i : d->cacheDevices()) {
            o += first ? "" : ",";
            first = false;
            o += "{\"path\":" + quote(i.path) + ",\"state\":" + quote(i.state) + ",\"size\":" + std::to_string(i.size) +
                 ",\"allocated\":" + std::to_string(i.allocated) + ",\"entries\":" + std::to_string(i.entries) +
                 ",\"hits\":" + std::to_string(i.hits) + ",\"misses\":" + std::to_string(i.misses) +
                 ",\"writes\":" + std::to_string(i.writes) + ",\"bytes_written\":" + std::to_string(i.bytesWritten) +
                 ",\"bytes_read\":" + std::to_string(i.bytesRead) + ",\"checksum_errors\":" +
                 std::to_string(i.checksumErrors) + ",\"io_errors\":" + std::to_string(i.ioErrors) +
                 ",\"wrapped\":" + (i.wrapped ? "true" : "false") + ",\"guid\":" + quote(std::to_string(i.guid)) +
                 ",\"log_entries\":" + std::to_string(i.logEntries) + ",\"log_blocks\":" + std::to_string(i.logBlocks) +
                 ",\"rebuilt\":" + std::to_string(i.rebuilt) + ",\"rebuild\":" + quote(i.rebuild) +
                 ",\"persistent\":" + (i.logEntries > 0 ? "true" : "false") + "}";
        }
    return o + "]";
}

} // namespace

extern "C" {

int uzfs_tunable_get(const char* name, uint64_t* value) {
    if (!name || !value) return uzfsFail(UZFS_EINVAL, "name and value are required");
    auto r = cache::getTunable(name);
    if (!r) return uzfsFail(r.error().code, r.error().message);
    *value = *r;
    return UZFS_OK;
}

int uzfs_tunable_set(const char* name, uint64_t value) {
    if (!name) return uzfsFail(UZFS_EINVAL, "name missing");
    auto r = cache::setTunable(name, value);
    if (!r) return uzfsFail(r.error().code, r.error().message);
    uzfsLog(UZFS_LOG_INFO, "cache", std::string("tunable ") + name + " = " + std::to_string(value));
    return UZFS_OK;
}

int uzfs_tunables(char** out_json) {
    std::string o = "{\"tunables\":[";
    bool first = true;
    for (const auto& e : cache::listTunables()) {
        o += first ? "" : ",";
        first = false;
        o += "{\"name\":" + quote(std::string(e.info->name)) + ",\"value\":" + std::to_string(e.value) +
             ",\"effective\":" + std::to_string(e.effective) + ",\"default\":" + std::to_string(e.info->def) +
             ",\"min\":" + std::to_string(e.info->min) + ",\"max\":" + std::to_string(e.info->max) +
             ",\"size\":" + (e.info->size ? "true" : "false") +
             ",\"description\":" + quote(std::string(e.info->description)) + "}";
    }
    return give(o + "]}", out_json);
}

int uzfs_arc_stats(char** out_json) {
    std::string o = "{\"arcstats\":" + statsObject(cache::Arc::global().stats()) +
                    ",\"zfetchstats\":" + statsObject(cache::PrefetchPool::instance().stats()) + "}";
    return give(o, out_json);
}

int uzfs_arc_flush(void) {
    cache::flushAll();
    return UZFS_OK;
}

int uzfs_pool_cache_add(uzfs_pool_t* pool, const char* const* devices, size_t n, int force) {
    if (!pool || (!devices && n)) return uzfsFail(UZFS_EINVAL, "pool and devices are required");
    auto* w = uzfsPoolWriter(pool);
    if (!w) return uzfsFail(UZFS_EROFS, "pool is imported read-only");
    std::vector<std::string> specs;
    for (size_t i = 0; i < n; ++i) {
        if (!devices[i] || !*devices[i]) return uzfsFail(UZFS_EINVAL, "empty device name");
        specs.emplace_back(devices[i]);
    }
    auto r = w->addCacheDevices(specs, force != 0);
    if (!r) return uzfsFail(r.error().code, r.error().message);
    for (const auto& s : specs) uzfsLog(UZFS_LOG_INFO, "cache", "added cache device " + s + " to " + w->name());
    return UZFS_OK;
}

int uzfs_pool_cache_remove(uzfs_pool_t* pool, const char* device) {
    if (!pool || !device) return uzfsFail(UZFS_EINVAL, "pool and device are required");
    auto* w = uzfsPoolWriter(pool);
    if (!w) return uzfsFail(UZFS_EROFS, "pool is imported read-only");
    auto r = w->removeCacheDevice(device);
    if (!r) return uzfsFail(r.error().code, r.error().message);
    uzfsLog(UZFS_LOG_INFO, "cache", "removed cache device " + std::string(device) + " from " + w->name());
    return UZFS_OK;
}

int uzfs_pool_cache_devices(uzfs_pool_t* pool, char** out_json) {
    if (!pool) return uzfsFail(UZFS_EINVAL, "pool handle missing");
    return give("{\"cache\":" + deviceArray(domainOf(pool)) + "}", out_json);
}

} // extern "C"
