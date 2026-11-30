// library.cpp — library lifetime, versions and error reporting.

#include "userzfs.h"

#include <atomic>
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

int fail(int code, std::string detail) {
    setLastError(std::move(detail));
    return code;
}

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
    logMessage(UZFS_LOG_INFO, "core",
               std::string("libuserzfs ") + USERZFS_VERSION_STRING + " initialised");
    return UZFS_OK;
}

void uzfs_fini(void) {
    std::lock_guard<std::mutex> lock(g_initMutex);
    if (!g_initialized.load()) return;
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
    default: return "unknown error";
    }
}

const char* uzfs_last_error(void) { return t_lastError.c_str(); }

void uzfs_free(void* ptr) { std::free(ptr); }

int uzfs_pool_import_paths(const char* name, const char* const* device_paths, size_t ndevices,
                           int readonly, uzfs_pool_t** out) {
    (void)device_paths;
    (void)ndevices;
    (void)readonly;
    if (out) *out = nullptr;
    if (!g_initialized.load()) return fail(UZFS_ESTATE, "library not initialised");
    if (!name || !*name) return fail(UZFS_EINVAL, "pool name missing");
    return fail(UZFS_ENOTSUP, "pool engine not implemented yet");
}

int uzfs_pool_export(uzfs_pool_t* pool) {
    if (!pool) return fail(UZFS_EINVAL, "pool handle missing");
    return fail(UZFS_ENOTSUP, "pool engine not implemented yet");
}

} // extern "C"
