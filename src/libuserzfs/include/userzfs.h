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
 * Pools.  Results that describe pools and datasets
 * are JSON documents returned in *out_json; free them with uzfs_free().
 * GUIDs are 64-bit values and are given as decimal strings.
 */
typedef struct uzfs_pool uzfs_pool_t;
typedef struct uzfs_volume uzfs_volume_t;

/* Reads the labels of the given device specifications (files, /dev paths,
 * ram:NAME) and describes every pool found: {"pools":[{name, guid, state,
 * txg, devices:[...], problems:[...]}], "devices":[{path, readable, labels, error}]}. */
UZFS_API int uzfs_pool_scan(const char *const *specs, size_t nspecs, char **out_json);

/* Imports the pool `name` (a name, or a decimal GUID; NULL = the only pool on
 * the devices) found on `device_paths`.  readonly = 0 imports for writing
 * (pools at version 5000 without enabled features). */
UZFS_API int uzfs_pool_import_paths(const char *name, const char *const *device_paths,
                                    size_t ndevices, int readonly, uzfs_pool_t **out);
/* Closes an imported pool.  A writable pool is synced and its labels are
 * marked exported.  The handle is freed even when an error is returned. */
UZFS_API int uzfs_pool_export(uzfs_pool_t *pool);

/* zpool create: `vdevs` in zpool syntax (devices, "mirror a b", "raidz2 a b c
 * d", ...; device specs are files, /dev paths or ram:NAME).  ashift 0 = from
 * the devices.  force != 0 overwrites devices that belong to another pool.
 * The pool is created at version 5000 with no features enabled and returned
 * imported for writing. */
UZFS_API int uzfs_pool_create(const char *name, const char *const *vdevs, size_t nvdevs,
                              uint32_t ashift, int force, uzfs_pool_t **out);
/* zpool destroy: syncs, marks the labels destroyed and closes the pool.  The
 * handle is freed even when an error is returned. */
UZFS_API int uzfs_pool_destroy(uzfs_pool_t *pool);
/* Writes and commits everything changed so far (one txg). */
UZFS_API int uzfs_pool_sync(uzfs_pool_t *pool);
/* zfs create -V: a volume `name` (pool/.../vol) of `volsize` bytes with
 * `volblocksize`-byte blocks (power of two, 512 - 131072; 0 = 16384). */
UZFS_API int uzfs_volume_create(uzfs_pool_t *pool, const char *name, uint64_t volsize, uint32_t volblocksize);

/* The pool's status: {name, guid, state, txg, version, readonly, timestamp,
 * features:{name:refcount}, vdevs:{type, guid, path, state, error, children:[...]},
 * warnings:[...], read_stats:{blocks, bytes, checksum_errors, ...}}. */
UZFS_API int uzfs_pool_info(uzfs_pool_t *pool, char **out_json);

/* Every filesystem, volume and snapshot: {"datasets":[{name, type, used,
 * referenced, compressed, uncompressed, creation, createtxg, guid, objsetid,
 * origin, volsize, volblocksize, inconsistent}]}. */
UZFS_API int uzfs_pool_datasets(uzfs_pool_t *pool, char **out_json);

/* Opens a volume (or a volume snapshot) for reading. */
UZFS_API int uzfs_volume_open(uzfs_pool_t *pool, const char *name, uzfs_volume_t **out,
                              uint64_t *size, uint32_t *block_size);
/* zfs snapshot dataset@name (S18 §6.10). */
UZFS_API int uzfs_snapshot_create(uzfs_pool_t *pool, const char *name);
/* Several snapshots (of different datasets) created atomically in one txg. */
UZFS_API int uzfs_snapshots_create(uzfs_pool_t *pool, const char *const *names, size_t count);
/* zfs destroy dataset@name: a snapshot without clones or holds. */
UZFS_API int uzfs_snapshot_destroy(uzfs_pool_t *pool, const char *name);
/* zfs destroy -d: destroys now, or marks for deferred destroy when held or cloned. */
UZFS_API int uzfs_snapshot_destroy_deferred(uzfs_pool_t *pool, const char *name);
/* zfs hold / zfs release / zfs holds ({"holds":[{"tag":…, "time":…}]}). */
UZFS_API int uzfs_snapshot_hold(uzfs_pool_t *pool, const char *snapshot, const char *tag);
UZFS_API int uzfs_snapshot_release(uzfs_pool_t *pool, const char *snapshot, const char *tag);
UZFS_API int uzfs_snapshot_holds(uzfs_pool_t *pool, const char *snapshot, char **out_json);
/* zfs rollback to the newest snapshot of its dataset. */
UZFS_API int uzfs_rollback(uzfs_pool_t *pool, const char *snapshot);
/* zfs clone snapshot target (a volume snapshot gives a volume). */
UZFS_API int uzfs_clone(uzfs_pool_t *pool, const char *snapshot, const char *target);
/* zfs rename: a filesystem or volume to a new name in the same pool (also
 * under another parent), or a snapshot (from and to both dataset@name);
 * recursive != 0 renames that snapshot of every descendant too, all or
 * nothing.  Open volume handles follow the new names. */
UZFS_API int uzfs_rename(uzfs_pool_t *pool, const char *from, const char *to, int recursive);
/* zfs promote: the clone takes over its origin snapshot and the older ones. */
UZFS_API int uzfs_promote(uzfs_pool_t *pool, const char *clone);
/* zfs destroy of a volume (one without snapshots); no handle may be open. */
UZFS_API int uzfs_volume_destroy(uzfs_pool_t *pool, const char *name);
/* Opens a volume of a writable pool for reading and writing. */
UZFS_API int uzfs_volume_open_rw(uzfs_pool_t *pool, const char *name, uzfs_volume_t **out,
                                 uint64_t *size, uint32_t *block_size);
/* Writes `len` bytes at `offset` (within the volume size).  Data is durable
 * after uzfs_volume_flush (or a pool sync). */
UZFS_API int uzfs_volume_write(uzfs_volume_t *vol, uint64_t offset, const void *buf, size_t len);
UZFS_API int uzfs_volume_flush(uzfs_volume_t *vol);
/* Reads `len` bytes at `offset` (within the volume size). Thread-safe per volume. */
UZFS_API int uzfs_volume_read(uzfs_volume_t *vol, uint64_t offset, void *buf, size_t len);
UZFS_API void uzfs_volume_close(uzfs_volume_t *vol);

/*
 * Scrub, trim, history, events (scan_api.cpp; specs S22, S23, S08 3.6).
 */
enum { UZFS_SCRUB_START = 0, UZFS_SCRUB_PAUSE = 1, UZFS_SCRUB_STOP = 2 };
/* zpool scrub [-p|-s]: START starts a scrub or resumes a paused one. */
UZFS_API int uzfs_pool_scrub(uzfs_pool_t *pool, int action);
enum { UZFS_TRIM_START = 0, UZFS_TRIM_SUSPEND = 1, UZFS_TRIM_CANCEL = 2 };
/* zpool trim [-s|-c] [-d] [-r rate] pool [device...]: devices are leaf paths
 * (or their last component, or guids); none = every leaf.  rate in bytes per
 * second, 0 = unlimited; secure != 0 asks for a secure trim. */
UZFS_API int uzfs_pool_trim(uzfs_pool_t *pool, int action, const char *const *devices, size_t ndevices,
                            uint64_t rate, int secure);
/* zpool wait: activity "scrub", "trim" or NULL (both).  UZFS_OK once idle,
 * UZFS_EBUSY when timeout_ms (0 = no limit) passed first. */
UZFS_API int uzfs_pool_wait(uzfs_pool_t *pool, const char *activity, uint64_t timeout_ms);
/* zpool clear [device]: resets the in-memory error counters (S23 5.8). */
UZFS_API int uzfs_pool_clear(uzfs_pool_t *pool, const char *device);
/* zpool history: {"records":[{"history time":…, "history command":…, …}]},
 * one object per record with the record's keys (S08 3.6). */
UZFS_API int uzfs_pool_history(uzfs_pool_t *pool, char **out_json);
/* Appends a command record ("zpool scrub tank") to a writable pool's history. */
UZFS_API int uzfs_pool_log_command(uzfs_pool_t *pool, const char *command);
/* Scan record and pass statistics, error log, per-vdev error counters and
 * trim state: {"scan":{…}, "errlog":{"count":n, "entries":[…]},
 * "vdevs":{"<guid>":{"read","write","cksum","trim_state",…}}, "trim_active"}. */
UZFS_API int uzfs_pool_scan_status(uzfs_pool_t *pool, char **out_json);
/* zpool events [-c]: {"events":[{"eid","time","nsec","class","pool","fields":{…}}]};
 * clear != 0 empties the list after reading it. */
UZFS_API int uzfs_events(char **out_json, int clear);

/*
 * Properties, features and upgrade (props_api.cpp; specs S20, S03).
 * Property documents: {"properties":[{"name", "property", "value",
 * "parsable", "source"}]} with values as zfs/zpool print them (value) and
 * with -p (parsable); source is "-", "default", "local", "received",
 * "temporary" or "inherited from NAME".
 */
/* zfs get: props = "all" (or NULL) or a comma-separated list. */
UZFS_API int uzfs_dataset_props_get(uzfs_pool_t *pool, const char *dataset, const char *props, char **out_json);
/* zfs set: n "property=value" assignments, all checked before any is applied. */
UZFS_API int uzfs_dataset_props_set(uzfs_pool_t *pool, const char *dataset, const char *const *assignments, size_t n);
/* zfs inherit [-r] [-S]: received != 0 reverts to the received value. */
UZFS_API int uzfs_dataset_prop_inherit(uzfs_pool_t *pool, const char *dataset, const char *prop, int recursive,
                                       int received);
/* zpool get: props = "all" (or NULL) or a comma-separated list (feature@name too). */
UZFS_API int uzfs_pool_props_get(uzfs_pool_t *pool, const char *props, char **out_json);
/* zpool set: n "property=value" assignments (feature@name=enabled enables a feature). */
UZFS_API int uzfs_pool_props_set(uzfs_pool_t *pool, const char *const *assignments, size_t n);
/* Every feature this library knows: {"features":[{"name","guid","state","upgrade"}]},
 * state "disabled", "enabled" or "active"; upgrade = enabled by zpool upgrade. */
UZFS_API int uzfs_pool_features(uzfs_pool_t *pool, char **out_json);
/* zpool upgrade: enables every known feature (S03 5.1); {"enabled":[names]}. */
UZFS_API int uzfs_pool_upgrade(uzfs_pool_t *pool, char **out_json);
/* zfs create -V with options: sparse = 0 gives refreservation = auto (S20
 * 6.11); props are "property=value" assignments stored as local values. */
UZFS_API int uzfs_volume_create_ex(uzfs_pool_t *pool, const char *name, uint64_t volsize, uint32_t volblocksize,
                                   int sparse, const char *const *props, size_t nprops);

#ifdef __cplusplus
}
#endif

#endif /* USERZFS_H */
