// library.cpp — library lifetime, versions and error reporting.

#include "userzfs.h"

#include "../cache/arc.h"
#include "../cache/tunables.h"
#include "../platform/device.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>

#ifndef USERZFS_VERSION_STRING
#define USERZFS_VERSION_STRING "0.0.0"
#endif

namespace {

constexpr uint32_t kAbiVersion = 1;
constexpr uint64_t kPoolVersion = 5000;

std::mutex g_initMutex;
std::atomic<bool> g_initialized{false};
uzfs_init_opts_t g_opts{};

thread_local std::string t_lastError;

void setLastError(std::string msg) { t_lastError = std::move(msg); }

void logMessage(int level, const char* subsystem, const std::string& msg) {
    if (g_opts.log_cb && level >= g_opts.log_level) {
        g_opts.log_cb(level, subsystem, msg.c_str(), g_opts.log_ctx);
    }
}

} // namespace

// Shared with the other api/*.cpp files.
int uzfsFail(int code, std::string detail) {
    setLastError(std::move(detail));
    return code;
}
bool uzfsInitialized() { return g_initialized.load(); }
void uzfsLog(int level, const char* subsystem, const std::string& msg) { logMessage(level, subsystem, msg); }

namespace {
int fail(int code, std::string detail) { return uzfsFail(code, std::move(detail)); }
} // namespace

extern "C" {

int uzfs_init(const uzfs_init_opts_t* opts) {
    std::lock_guard<std::mutex> lock(g_initMutex);
    if (g_initialized.load()) return fail(UZFS_ESTATE, "library already initialised");
    g_opts = uzfs_init_opts_t{};
    g_opts.size = sizeof(uzfs_init_opts_t);
    g_opts.log_level = UZFS_LOG_INFO;
    if (opts) {
        if (opts->size < offsetof(uzfs_init_opts_t, log_ctx) + sizeof(void*)) {
            return fail(UZFS_EINVAL, "uzfs_init_opts_t.size too small");
        }
        g_opts = *opts;
    }
    g_initialized.store(true);
    userzfs::cache::setMemoryLimit(g_opts.memory_limit);   // bounds zfs_arc_max when automatic
    logMessage(UZFS_LOG_INFO, "core",
               std::string("libuserzfs ") + USERZFS_VERSION_STRING + " initialised");
    return UZFS_OK;
}

void uzfs_fini(void) {
    std::lock_guard<std::mutex> lock(g_initMutex);
    if (!g_initialized.load()) return;
    userzfs::platform::DeviceRegistry::instance().clear();
    userzfs::cache::flushAll();
    userzfs::cache::resetTunables();
    userzfs::cache::setMemoryLimit(0);
    logMessage(UZFS_LOG_INFO, "core", "libuserzfs shut down");
    g_initialized.store(false);
    g_opts = uzfs_init_opts_t{};
}

int uzfs_is_initialized(void) { return g_initialized.load() ? 1 : 0; }

const char* uzfs_version(void) { return USERZFS_VERSION_STRING; }

uint32_t uzfs_abi_version(void) { return kAbiVersion; }

uint64_t uzfs_pool_version(void) { return kPoolVersion; }

const char* uzfs_strerror(int code) {
    switch (code) {
    case UZFS_OK: return "success";
    case UZFS_EINVAL: return "invalid argument";
    case UZFS_ENOMEM: return "out of memory";
    case UZFS_ENOENT: return "not found";
    case UZFS_EEXIST: return "already exists";
    case UZFS_EIO: return "I/O error";
    case UZFS_ECKSUM: return "checksum mismatch";
    case UZFS_ENOTSUP: return "not supported";
    case UZFS_EBUSY: return "busy";
    case UZFS_ENOSPC: return "out of space";
    case UZFS_EROFS: return "read-only";
    case UZFS_EPERM: return "not permitted";
    case UZFS_ESTATE: return "invalid state";
    case UZFS_EFEATURE: return "unsupported pool feature";
    case UZFS_ECORRUPT: return "corrupt on-disk structure";
    case UZFS_ENOTDIR: return "not a directory";
    case UZFS_EISDIR: return "is a directory";
    case UZFS_ENOTEMPTY: return "directory not empty";
    case UZFS_ENAMETOOLONG: return "name too long";
    case UZFS_EXDEV: return "cross-device link";
    case UZFS_EILSEQ: return "illegal byte sequence";
    case UZFS_EDQUOT: return "quota exceeded";
    default: return "unknown error";
    }
}

const char* uzfs_last_error(void) { return t_lastError.c_str(); }

void uzfs_free(void* ptr) { std::free(ptr); }

static int fillInfo(const userzfs::platform::Device& d, uzfs_device_info_t* out) {
    if (!out || out->size < sizeof(uzfs_device_info_t)) return fail(UZFS_EINVAL, "uzfs_device_info_t.size too small");
    const auto& i = d.info();
    auto st = d.stats();
    uint32_t size = out->size;
    *out = uzfs_device_info_t{};
    out->size = size;
    std::snprintf(out->name, sizeof(out->name), "%s", i.name.c_str());
    out->kind = int32_t(i.kind);
    out->bytes = i.size;
    out->logical_sector = i.logicalSector;
    out->physical_sector = i.physicalSector;
    out->read_only = i.readOnly ? 1 : 0;
    out->supports_discard = i.supportsDiscard ? 1 : 0;
    out->reads = st.reads;
    out->writes = st.writes;
    out->bytes_read = st.bytesRead;
    out->bytes_written = st.bytesWritten;
    return UZFS_OK;
}

int uzfs_ramdisk_create(const char* name, uint64_t bytes, uint32_t sector_size) {
    if (!g_initialized.load()) return fail(UZFS_ESTATE, "library not initialised");
    if (!name) return fail(UZFS_EINVAL, "name missing");
    auto r = userzfs::platform::DeviceRegistry::instance().createRamDisk(name, bytes, sector_size ? sector_size : 512);
    if (!r) return fail(r.error().code, r.error().message);
    logMessage(UZFS_LOG_INFO, "device", std::string("RAM disk ") + name + " created (" + std::to_string(bytes) + " bytes)");
    return UZFS_OK;
}

int uzfs_ramdisk_destroy(const char* name) {
    if (!g_initialized.load()) return fail(UZFS_ESTATE, "library not initialised");
    if (!name) return fail(UZFS_EINVAL, "name missing");
    auto r = userzfs::platform::DeviceRegistry::instance().destroyRamDisk(name);
    if (!r) return fail(r.error().code, r.error().message);
    logMessage(UZFS_LOG_INFO, "device", std::string("RAM disk ") + name + " destroyed");
    return UZFS_OK;
}

int uzfs_ramdisk_list(uzfs_device_info_t* out, size_t capacity, size_t* count) {
    if (!g_initialized.load()) return fail(UZFS_ESTATE, "library not initialised");
    auto& reg = userzfs::platform::DeviceRegistry::instance();
    auto list = reg.ramDisks();
    if (count) *count = list.size();
    for (size_t i = 0; i < list.size() && i < capacity && out; ++i) {
        auto d = reg.findRamDisk(list[i].name);
        if (d) {
            int rc = fillInfo(*d, &out[i]);
            if (rc != UZFS_OK) return rc;
        }
    }
    return UZFS_OK;
}

int uzfs_device_create_file(const char* path, uint64_t bytes) {
    if (!path || !*path) return fail(UZFS_EINVAL, "path missing");
    auto r = userzfs::platform::createFileDevice(path, bytes);
    if (!r) return fail(r.error().code, r.error().message);
    return UZFS_OK;
}

int uzfs_device_probe(const char* spec, uzfs_device_info_t* out) {
    if (!spec || !*spec) return fail(UZFS_EINVAL, "device specification missing");
    auto r = userzfs::platform::DeviceRegistry::instance().open(spec, true);
    if (!r) return fail(r.error().code, r.error().message);
    return fillInfo(**r, out);
}

} // extern "C"
