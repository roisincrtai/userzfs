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
    UZFS_ECORRUPT = -14,  /* on-disk structure is invalid */
    /* filesystem operations (uzfs_fs_*) */
    UZFS_ENOTDIR = -15,   /* not a directory */
    UZFS_EISDIR = -16,    /* is a directory */
    UZFS_ENOTEMPTY = -17, /* directory not empty */
    UZFS_ENAMETOOLONG = -18, /* name too long */
    UZFS_EXDEV = -19,     /* cross-namespace or cross-project link or rename */
    UZFS_EILSEQ = -20,    /* illegal byte sequence in a name */
    UZFS_EDQUOT = -21     /* quota exceeded */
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

/*
 * Cache: ARC, prefetch and cache devices (cache_api.cpp; doc/design/cache.md).
 * Tunables have the names and meanings of the ZFS module parameters
 * (zfs_arc_max, zfs_arc_min, zfs_arc_meta_balance, zfs_arc_sys_free,
 * zfs_prefetch_disable, l2arc_write_max, ...); 0 means automatic where it
 * does in ZFS.
 */
UZFS_API int uzfs_tunable_get(const char *name, uint64_t *value);
/* Applies at once (a lower zfs_arc_max evicts before returning). */
UZFS_API int uzfs_tunable_set(const char *name, uint64_t value);
/* {"tunables":[{"name","value","effective","default","min","max","size","description"}]} */
UZFS_API int uzfs_tunables(char **out_json);
/* {"arcstats":{hits, misses, demand_data_hits, ..., c, p, size, ...},
 *  "zfetchstats":{hits, misses, ...}} */
UZFS_API int uzfs_arc_stats(char **out_json);
/* Drops every cached buffer of every pool (testing, like zinject -a). */
UZFS_API int uzfs_arc_flush(void);
/* zpool add POOL cache DEV...: cache devices (L2ARC) of a writable pool,
 * recorded in the MOS l2cache list with auxiliary labels and written in the
 * persistent L2ARC format (spec S27), so they come back at import.
 * force != 0 takes a device that carries another pool's label. */
UZFS_API int uzfs_pool_cache_add(uzfs_pool_t *pool, const char *const *devices, size_t n, int force);
/* zpool remove POOL DEV for a cache device. */
UZFS_API int uzfs_pool_cache_remove(uzfs_pool_t *pool, const char *device);
/* {"cache":[{"path","state","size","allocated","entries","hits","misses",...}]} */
UZFS_API int uzfs_pool_cache_devices(uzfs_pool_t *pool, char **out_json);

/*
 * Filesystems (fs_api.cpp; specs S33-S38).  Objects are named by their
 * object number ("ino"); uzfs_fs_root() gives the root directory.  Every
 * modifying call is one operation in the pool's open transaction group;
 * uzfs_fs_sync() makes everything durable (no intent log is written).
 * Snapshots (fs@snap) open read-only.  Names are UTF-8, without '/'.
 */
typedef struct uzfs_fs uzfs_fs_t;

/* zfs create [-p] [-o prop=value]... pool/fs (normalization, utf8only and
 * casesensitivity included). */
UZFS_API int uzfs_fs_create(uzfs_pool_t *pool, const char *name, const char *const *props, size_t nprops, int parents);
/* zfs destroy of a filesystem or volume without snapshots or children. */
UZFS_API int uzfs_dataset_destroy(uzfs_pool_t *pool, const char *name);
/* Opens a filesystem (readonly != 0, or a snapshot, gives a read-only handle). */
UZFS_API int uzfs_fs_open(uzfs_pool_t *pool, const char *name, int readonly, uzfs_fs_t **out);
UZFS_API void uzfs_fs_close(uzfs_fs_t *fs);
UZFS_API uint64_t uzfs_fs_root(uzfs_fs_t *fs);
/* {"version","root","casesensitivity","normalization","utf8only","readonly","xattr","recordsize",...} */
UZFS_API int uzfs_fs_info(uzfs_fs_t *fs, char **out_json);

typedef struct uzfs_timespec { int64_t sec; uint32_t nsec; } uzfs_timespec_t;

typedef struct uzfs_fs_attr {
    uint32_t size;              /* sizeof(uzfs_fs_attr_t), set by the caller */
    uint64_t ino, gen, mode, nlink, uid, gid, bytes, used, rdev, flags, projid, parent, xattr_dir;
    uint32_t blksize;
    uzfs_timespec_t atime, mtime, ctime, crtime;
} uzfs_fs_attr_t;

/* Lookup flags. */
enum { UZFS_LOOKUP_CASE_INSENSITIVE = 1, UZFS_LOOKUP_EXACT_CASE = 2 };
/* stored (optional) receives the name as stored, NUL-terminated. */
UZFS_API int uzfs_fs_lookup(uzfs_fs_t *fs, uint64_t dir, const char *name, int flags, uint64_t *ino,
                            char *stored, size_t stored_cap);
/* A '/'-separated path relative to the root (no symbolic links followed). */
UZFS_API int uzfs_fs_resolve(uzfs_fs_t *fs, const char *path, int flags, uint64_t *ino);
UZFS_API int uzfs_fs_getattr(uzfs_fs_t *fs, uint64_t ino, uzfs_fs_attr_t *out);
/* Return non-zero from the callback to stop.  type: S35 entry type (mode >> 12). */
typedef int (*uzfs_fs_dirent_cb)(void *ctx, const char *name, uint64_t ino, uint32_t type, uint64_t cookie);
UZFS_API int uzfs_fs_readdir(uzfs_fs_t *fs, uint64_t dir, uint64_t cookie, uzfs_fs_dirent_cb cb, void *ctx);
UZFS_API int uzfs_fs_read(uzfs_fs_t *fs, uint64_t ino, uint64_t offset, void *buf, size_t len, size_t *got);
UZFS_API int uzfs_fs_write(uzfs_fs_t *fs, uint64_t ino, uint64_t offset, const void *buf, size_t len, size_t *written);
UZFS_API int uzfs_fs_truncate(uzfs_fs_t *fs, uint64_t ino, uint64_t size);
UZFS_API int uzfs_fs_punch(uzfs_fs_t *fs, uint64_t ino, uint64_t offset, uint64_t len);
UZFS_API int uzfs_fs_readlink(uzfs_fs_t *fs, uint64_t ino, char *buf, size_t cap, size_t *len);

typedef struct uzfs_ace { uint16_t type, flags; uint32_t mask; uint64_t who; } uzfs_ace_t;

typedef struct uzfs_fs_create_args {
    uint32_t size;              /* sizeof(uzfs_fs_create_args_t) */
    uint64_t mode;              /* file type and permissions, e.g. 0100644, 040755, 0120777 */
    uint32_t uid, gid;
    uint64_t rdev;
    const char *target;         /* symbolic links */
    const uzfs_ace_t *aces;     /* supplied ACL (NULL: inherited) */
    size_t naces;
    uint64_t acl_flags;         /* protected/defaulted/auto-inherit of a supplied ACL (S36 3.4) */
    uint64_t dos_flags;         /* ZPL_FLAGS bits 32-46 (S34 4.4) */
    int has_crtime;
    uzfs_timespec_t crtime;
} uzfs_fs_create_args_t;
UZFS_API int uzfs_fs_create_node(uzfs_fs_t *fs, uint64_t dir, const char *name, const uzfs_fs_create_args_t *args,
                                 uint64_t *ino);
UZFS_API int uzfs_fs_unlink(uzfs_fs_t *fs, uint64_t dir, const char *name, int flags);
UZFS_API int uzfs_fs_rmdir(uzfs_fs_t *fs, uint64_t dir, const char *name, int flags);
enum { UZFS_RENAME_NOREPLACE = 0x100 };   /* combined with the UZFS_LOOKUP_* flags */
UZFS_API int uzfs_fs_rename(uzfs_fs_t *fs, uint64_t sdir, const char *sname, uint64_t tdir, const char *tname,
                            int flags);
UZFS_API int uzfs_fs_link(uzfs_fs_t *fs, uint64_t dir, const char *name, uint64_t ino);

enum {
    UZFS_SET_MODE = 1, UZFS_SET_UID = 2, UZFS_SET_GID = 4, UZFS_SET_SIZE = 8, UZFS_SET_ATIME = 16,
    UZFS_SET_MTIME = 32, UZFS_SET_CTIME = 64, UZFS_SET_CRTIME = 128, UZFS_SET_FLAGS = 256, UZFS_SET_PROJID = 512
};
typedef struct uzfs_fs_setattr {
    uint32_t size;              /* sizeof(uzfs_fs_setattr_t) */
    uint32_t mask;              /* UZFS_SET_* */
    uint64_t mode, uid, gid, bytes, flags, projid;
    uzfs_timespec_t atime, mtime, ctime, crtime;
} uzfs_fs_setattr_t;
UZFS_API int uzfs_fs_setattr(uzfs_fs_t *fs, uint64_t ino, const uzfs_fs_setattr_t *set);

/* Extended attributes: names as stored (S38 4.5: bare names; a "user." name
 * is also found by its bare form).  *names: NUL-separated, freed with
 * uzfs_free; *value likewise.  setxattr flags: 1 create only, 2 replace only. */
UZFS_API int uzfs_fs_listxattr(uzfs_fs_t *fs, uint64_t ino, char **names, size_t *len);
UZFS_API int uzfs_fs_getxattr(uzfs_fs_t *fs, uint64_t ino, const char *name, void **value, size_t *len);
UZFS_API int uzfs_fs_setxattr(uzfs_fs_t *fs, uint64_t ino, const char *name, const void *value, size_t len, int flags);
UZFS_API int uzfs_fs_removexattr(uzfs_fs_t *fs, uint64_t ino, const char *name);

/* ACLs (S36): *count receives the number of entries (fill up to cap). */
UZFS_API int uzfs_fs_getacl(uzfs_fs_t *fs, uint64_t ino, uzfs_ace_t *out, size_t cap, size_t *count, uint64_t *acl_flags);
/* acl_flags < 0 keeps the object's protected/defaulted/auto-inherit bits. */
UZFS_API int uzfs_fs_setacl(uzfs_fs_t *fs, uint64_t ino, const uzfs_ace_t *aces, size_t n, int64_t acl_flags);
/* FUID domains (S36 5.2): index >= 1 <-> domain string (a SID prefix). */
UZFS_API int uzfs_fs_fuid_domain(uzfs_fs_t *fs, uint32_t index, char *buf, size_t cap);
UZFS_API int uzfs_fs_fuid_index(uzfs_fs_t *fs, const char *domain, int create, uint32_t *index);

/* Commits everything written so far (fsync). */
UZFS_API int uzfs_fs_sync(uzfs_fs_t *fs);
UZFS_API int uzfs_fs_statfs(uzfs_fs_t *fs, uint64_t *used, uint64_t *available, uint64_t *referenced);
/* Checks the filesystem's invariants: {"problems":[...], "objects":n, ...}. */
UZFS_API int uzfs_fs_check(uzfs_fs_t *fs, char **out_json);

#ifdef __cplusplus
}
#endif

#endif /* USERZFS_H */
