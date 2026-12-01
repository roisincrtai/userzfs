# API

libuserzfs exports a **C ABI**. A C++ ABI across a shared-library boundary
breaks when the compiler or standard library changes; a C ABI does not. The C
ABI is also what Swift, the target's C++ core and other languages can call. A
header-only C++ wrapper gives C++ callers RAII and `Result<T>` on top.

## Conventions

- **Prefix:** every exported symbol starts with `uzfs_`. Types end in `_t`.
- **Handles:** opaque pointers (`uzfs_pool_t*`, `uzfs_dataset_t*`,
  `uzfs_volume_t*`, `uzfs_stream_t*`, ...). They are reference-counted: every
  `*_open`/`*_create` is matched by `*_close`.
- **Errors:** functions return `int` (`0` or a negative `UZFS_E*` code).
  `uzfs_last_error()` returns per-thread detail text. `uzfs_strerror()` maps codes to names.
- **Memory:** the caller owns buffers. Strings and arrays returned by the
  library are freed with `uzfs_free()`.
- **Structured values:** configuration, properties and status use a small
  key/value tree type, `uzfs_kv_t` (built and walked through accessors),
  rather than raw JSON or nvlists in the ABI. Helpers convert to and from JSON
  for tools and the UI.
- **Threads:** every function is thread-safe unless documented otherwise.
  Callbacks run on library threads and must not block for long.
- **ABI versioning:** `uzfs_abi_version()` returns the ABI version. Structs
  passed in begin with a `size` field, so they can grow compatibly.

## Library

```c
int         uzfs_init(const uzfs_init_opts_t *opts);   /* memory budget, threads, log sink */
void        uzfs_fini(void);
const char *uzfs_version(void);
uint32_t    uzfs_abi_version(void);
int         uzfs_subscribe(uzfs_event_mask_t mask, uzfs_event_cb cb, void *ctx, uzfs_sub_t **out);
void        uzfs_unsubscribe(uzfs_sub_t *);
```

## Pools

```c
int uzfs_pool_create(const char *name, const uzfs_kv_t *vdev_tree,
                     const uzfs_kv_t *pool_props, const uzfs_kv_t *root_ds_props,
                     uzfs_pool_t **out);
int uzfs_pool_scan_devices(const char *const *paths, size_t n, uzfs_kv_t **found); /* importable pools */
int uzfs_pool_import(const uzfs_kv_t *found_pool, const uzfs_import_opts_t *opts,
                     uzfs_pool_t **out);                      /* readonly, rewind, force */
int uzfs_pool_export(uzfs_pool_t *, int flags);
int uzfs_pool_destroy(uzfs_pool_t *);
int uzfs_pool_status(uzfs_pool_t *, uzfs_kv_t **status);      /* vdev tree, health, scan, errors */
int uzfs_pool_get_props(uzfs_pool_t *, const char *const *names, size_t n, uzfs_kv_t **out);
int uzfs_pool_set_props(uzfs_pool_t *, const uzfs_kv_t *props);
int uzfs_pool_features(uzfs_pool_t *, uzfs_kv_t **out);       /* per feature: disabled/enabled/active */
int uzfs_pool_enable_feature(uzfs_pool_t *, const char *name);
int uzfs_pool_upgrade(uzfs_pool_t *);                          /* enable every supported feature */
int uzfs_pool_history(uzfs_pool_t *, uzfs_kv_t **out);
int uzfs_pool_errors(uzfs_pool_t *, uzfs_kv_t **out);          /* persistent error log */
int uzfs_pool_sync(uzfs_pool_t *);                             /* force a txg sync and wait */
```

## Vdev operations

```c
int uzfs_vdev_add   (uzfs_pool_t *, const uzfs_kv_t *vdev_tree);   /* data, log, cache, spare, special, dedup */
int uzfs_vdev_attach(uzfs_pool_t *, const char *existing, const char *new_dev, int flags);
int uzfs_vdev_detach(uzfs_pool_t *, const char *dev);
int uzfs_vdev_replace(uzfs_pool_t *, const char *old_dev, const char *new_dev, int flags);
int uzfs_vdev_online (uzfs_pool_t *, const char *dev, int flags);  /* incl. expand */
int uzfs_vdev_offline(uzfs_pool_t *, const char *dev, int flags);  /* temporary or persistent */
int uzfs_vdev_remove (uzfs_pool_t *, const char *dev);             /* device removal */
int uzfs_vdev_clear  (uzfs_pool_t *, const char *dev);             /* clear error counters */
int uzfs_pool_split  (uzfs_pool_t *, const char *new_name, const uzfs_kv_t *opts);
```

## Background jobs

```c
int uzfs_job_start (uzfs_pool_t *, uzfs_job_kind_t kind, const uzfs_kv_t *opts); /* scrub, errorscrub, trim, initialize */
int uzfs_job_pause (uzfs_pool_t *, uzfs_job_kind_t kind);
int uzfs_job_cancel(uzfs_pool_t *, uzfs_job_kind_t kind);
int uzfs_pool_checkpoint(uzfs_pool_t *, int discard);
```

Resilver, rebuild, removal, raidz expansion and background destroy start
automatically when needed and report progress through status and events.

## Datasets

The C ABI calls a dataset path like `tank/vols/db` a "dataset" whatever its
type: filesystem, volume, snapshot or bookmark.

```c
int uzfs_ds_create  (uzfs_pool_t *, const char *name, uzfs_ds_type_t type, const uzfs_kv_t *props);
int uzfs_ds_open    (uzfs_pool_t *, const char *name, uzfs_dataset_t **out);
int uzfs_ds_destroy (uzfs_pool_t *, const char *name, int flags);       /* recursive, defer */
int uzfs_ds_rename  (uzfs_pool_t *, const char *from, const char *to, int flags);
int uzfs_ds_list    (uzfs_pool_t *, const char *root, int depth, uzfs_ds_type_t types, uzfs_kv_t **out);
int uzfs_ds_get_props(uzfs_dataset_t *, const char *const *names, size_t n, uzfs_kv_t **out); /* value + source */
int uzfs_ds_set_props(uzfs_dataset_t *, const uzfs_kv_t *props);
int uzfs_ds_inherit (uzfs_dataset_t *, const char *prop, int recursive);
int uzfs_snapshot   (uzfs_pool_t *, const char *const *snap_names, size_t n, const uzfs_kv_t *props); /* atomic */
int uzfs_clone      (uzfs_pool_t *, const char *snapshot, const char *target, const uzfs_kv_t *props);
int uzfs_promote    (uzfs_pool_t *, const char *clone);
int uzfs_rollback   (uzfs_pool_t *, const char *dataset, const char *snapshot, int flags);
int uzfs_bookmark   (uzfs_pool_t *, const char *source, const char *bookmark);
int uzfs_hold       (uzfs_pool_t *, const char *snapshot, const char *tag, int flags);
int uzfs_release    (uzfs_pool_t *, const char *snapshot, const char *tag);
int uzfs_space      (uzfs_dataset_t *, uzfs_kv_t **out);                 /* used, referenced, written, ... */
```

## Encryption keys

```c
int uzfs_key_load  (uzfs_pool_t *, const char *dataset, const uzfs_key_t *key);
int uzfs_key_unload(uzfs_pool_t *, const char *dataset);
int uzfs_key_change(uzfs_pool_t *, const char *dataset, const uzfs_kv_t *new_key_props, const uzfs_key_t *key);
```

The caller supplies key material in memory (a passphrase or raw key). The
library never reads key files or prompts by itself. Fetching keys from the
keychain is the application's job.

## Volumes

The volume API is the I/O surface for the iSCSI target. It is
zero-copy-friendly: the caller supplies buffers or scatter lists.

```c
int uzfs_vol_open  (uzfs_pool_t *, const char *name, int flags, uzfs_volume_t **out); /* snapshots: read-only */
int uzfs_vol_info  (uzfs_volume_t *, uzfs_vol_info_t *out);   /* size, volblocksize, readonly, ... */
int uzfs_vol_read  (uzfs_volume_t *, uint64_t off, const uzfs_iovec_t *iov, int iovcnt);
int uzfs_vol_write (uzfs_volume_t *, uint64_t off, const uzfs_iovec_t *iov, int iovcnt, int flags); /* UZFS_FUA */
int uzfs_vol_zero  (uzfs_volume_t *, uint64_t off, uint64_t len, int flags);  /* WRITE SAME zero; may free */
int uzfs_vol_unmap (uzfs_volume_t *, uint64_t off, uint64_t len);
int uzfs_vol_flush (uzfs_volume_t *);                         /* intent-log commit */
int uzfs_vol_copy  (uzfs_volume_t *src, uint64_t src_off,
                    uzfs_volume_t *dst, uint64_t dst_off, uint64_t len); /* clone blocks if possible */
int uzfs_vol_block_status(uzfs_volume_t *, uint64_t off, uint64_t len, uzfs_extent_t *out, size_t *n); /* mapped/hole */
int uzfs_vol_resize(uzfs_volume_t *, uint64_t new_size);
void uzfs_vol_close(uzfs_volume_t *);

/* asynchronous variants: same arguments plus a completion */
int uzfs_vol_read_async (uzfs_volume_t *, uint64_t off, const uzfs_iovec_t *, int, uzfs_done_cb, void *ctx);
int uzfs_vol_write_async(uzfs_volume_t *, uint64_t off, const uzfs_iovec_t *, int, int flags, uzfs_done_cb, void *ctx);
```

## Replication

```c
int uzfs_send_begin(uzfs_pool_t *, const char *snapshot, const char *from /* snap, bookmark or NULL */,
                    const uzfs_send_opts_t *opts, uzfs_stream_t **out); /* compressed, raw, large-block, embedded, resume token, redaction */
int uzfs_send_read (uzfs_stream_t *, void *buf, size_t len, size_t *got);  /* pull model */
int uzfs_send_estimate(uzfs_pool_t *, const char *snapshot, const char *from, const uzfs_send_opts_t *, uint64_t *bytes);
int uzfs_recv_begin(uzfs_pool_t *, const char *target, const uzfs_recv_opts_t *opts, uzfs_stream_t **out);
int uzfs_recv_write(uzfs_stream_t *, const void *buf, size_t len);         /* push model */
int uzfs_recv_end  (uzfs_stream_t *, uzfs_kv_t **result);                  /* or abort; resumable state is kept */
void uzfs_stream_close(uzfs_stream_t *);
```

## C++ wrapper

`userzfs.hpp` is header-only and calls only the C ABI:

```cpp
namespace userzfs {
  class Error;  template <class T> class Result;
  class Pool {
   public:
    static Result<Pool> create(std::string_view name, const VdevTree&, const Props& = {});
    static Result<std::vector<ImportCandidate>> scan(std::span<const std::string> paths);
    static Result<Pool> import(const ImportCandidate&, ImportOptions = {});
    Result<Volume> openVolume(std::string_view name, OpenFlags = {});
    Result<void> snapshot(std::span<const std::string> names);
    // ...
  };
  class Volume {
   public:
    Result<void> read(uint64_t off, std::span<std::byte> out);
    Result<void> write(uint64_t off, std::span<const std::byte> in, WriteFlags = {});
    Result<void> unmap(uint64_t off, uint64_t len);
    Result<void> flush();
    // ...
  };
}
```

## Cache

The ARC, prefetch and cache devices ([design/cache.md](design/cache.md)).

```c
int uzfs_tunable_get(const char *name, uint64_t *value);   /* zfs_arc_max, l2arc_write_max, ... */
int uzfs_tunable_set(const char *name, uint64_t value);    /* applies at once */
int uzfs_tunables(char **out_json);                         /* name, value, effective, default, range, description */
int uzfs_arc_stats(char **out_json);                        /* {"arcstats":{...}, "zfetchstats":{...}} */
int uzfs_arc_flush(void);                                   /* drop every cached buffer */
int uzfs_pool_cache_add(uzfs_pool_t *, const char *const *devices, size_t n, int force);
int uzfs_pool_cache_remove(uzfs_pool_t *, const char *device);
int uzfs_pool_cache_devices(uzfs_pool_t *, char **out_json);
```

`uzfs_init_opts_t.memory_limit` bounds an automatic `zfs_arc_max`;
`uzfs_fini()` drops the cache and restores the tunables' defaults.

## Administration

The engine API is used by userzfsd. Administrators use `userzfs_cli`, which
talks to userzfsd over the control socket with `zpool`, `zfs` and `zdb`
syntax. See [design/daemon.md](design/daemon.md) for the command set and the
control protocol.

Test-only tools live in `src/tests/`:

| Tool | Purpose |
|---|---|
| `userzfs_stress` | random operations against pools on `FaultDevice`s, with crash/re-import cycles and invariant checks |
| `userzfs_unit_tests` | unit tests of every component |
