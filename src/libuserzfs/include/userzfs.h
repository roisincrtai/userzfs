/*
 * userzfs.h — public C ABI of libuserzfs.
 *
 * Every exported symbol starts with uzfs_. Functions return 0 on success or a
 * negative UZFS_E* code. See doc/api.md.
 */
#ifndef USERZFS_H
#define USERZFS_H

#include <stddef.h>
#include <stdint.h>

#if defined(_WIN32)
#  define UZFS_API __declspec(dllexport)
#else
#  define UZFS_API __attribute__((visibility("default")))
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* Error codes (negative return values). */
enum {
    UZFS_OK = 0,
    UZFS_EINVAL = -1,     /* invalid argument */
    UZFS_ENOMEM = -2,     /* out of memory */
    UZFS_ENOENT = -3,     /* no such pool, dataset or object */
    UZFS_EEXIST = -4,     /* already exists */
    UZFS_EIO = -5,        /* device I/O error */
    UZFS_ECKSUM = -6,     /* checksum mismatch, no good copy */
    UZFS_ENOTSUP = -7,    /* not supported (yet) */
    UZFS_EBUSY = -8,      /* resource busy */
    UZFS_ENOSPC = -9,     /* out of space */
    UZFS_EROFS = -10,     /* read-only */
    UZFS_EPERM = -11,     /* not permitted */
    UZFS_ESTATE = -12,    /* library not initialised, or wrong state */
    UZFS_EFEATURE = -13,  /* pool uses a feature this library does not support */
    UZFS_ECORRUPT = -14   /* on-disk structure is invalid */
};

/* Log levels for the log callback. */
enum {
    UZFS_LOG_TRACE = 0,
    UZFS_LOG_DEBUG = 1,
    UZFS_LOG_INFO = 2,
    UZFS_LOG_WARN = 3,
    UZFS_LOG_ERROR = 4
};

typedef void (*uzfs_log_cb)(int level, const char *subsystem, const char *message, void *ctx);

typedef struct uzfs_init_opts {
    size_t size;               /* sizeof(uzfs_init_opts_t) */
    uint64_t memory_limit;     /* bytes for cache + dirty data; 0 = automatic */
    uint32_t io_threads;       /* 0 = automatic */
    uint32_t cpu_threads;      /* 0 = automatic */
    int log_level;             /* minimum level passed to log_cb */
    uzfs_log_cb log_cb;        /* may be NULL */
    void *log_ctx;
} uzfs_init_opts_t;

/* Library lifetime. uzfs_init may be called again after uzfs_fini. */
UZFS_API int uzfs_init(const uzfs_init_opts_t *opts);
UZFS_API void uzfs_fini(void);
UZFS_API int uzfs_is_initialized(void);

/* Versions. */
UZFS_API const char *uzfs_version(void);      /* e.g. "0.1.0" */
UZFS_API uint32_t uzfs_abi_version(void);
UZFS_API uint64_t uzfs_pool_version(void);    /* on-disk pool version written: 5000 */

/* Errors. */
UZFS_API const char *uzfs_strerror(int code);
UZFS_API const char *uzfs_last_error(void);   /* per-thread detail of the last failure */

/* Memory returned by the library. */
UZFS_API void uzfs_free(void *ptr);

/*
 * Block devices used as vdevs. A device specification is "ram:NAME" (a RAM
 * disk created below), a path under /dev (a raw disk) or a file path.
 */
enum { UZFS_DEVICE_MEMORY = 0, UZFS_DEVICE_FILE = 1, UZFS_DEVICE_DISK = 2 };

typedef struct uzfs_device_info {
    uint32_t size;              /* sizeof(uzfs_device_info_t), set by the caller */
    char name[1024];            /* RAM disk name or path */
    int32_t kind;               /* UZFS_DEVICE_* */
    uint64_t bytes;             /* capacity */
    uint32_t logical_sector;
    uint32_t physical_sector;
    int32_t read_only;
    int32_t supports_discard;
    uint64_t reads, writes, bytes_read, bytes_written;
} uzfs_device_info_t;

/* RAM disks live in this process until destroyed or uzfs_fini(). */
UZFS_API int uzfs_ramdisk_create(const char *name, uint64_t bytes, uint32_t sector_size);
UZFS_API int uzfs_ramdisk_destroy(const char *name);
/* Fills up to `capacity` entries (each with .size set) and stores the total in *count. */
UZFS_API int uzfs_ramdisk_list(uzfs_device_info_t *out, size_t capacity, size_t *count);
/* Creates a sparse file of `bytes` for use as a file vdev (fails if it exists). */
UZFS_API int uzfs_device_create_file(const char *path, uint64_t bytes);
/* Opens a device specification read-only and describes it. */
UZFS_API int uzfs_device_probe(const char *spec, uzfs_device_info_t *out);

/*
 * Pools. The pool engine is under construction: these entry points exist so
 * callers can be written against the final API; they return UZFS_ENOTSUP
 * until the engine lands.
 */
typedef struct uzfs_pool uzfs_pool_t;

UZFS_API int uzfs_pool_import_paths(const char *name, const char *const *device_paths,
                                    size_t ndevices, int readonly, uzfs_pool_t **out);
UZFS_API int uzfs_pool_export(uzfs_pool_t *pool);

#ifdef __cplusplus
}
#endif

#endif /* USERZFS_H */
