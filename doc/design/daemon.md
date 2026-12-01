# userzfsd, userzfs.yaml and userzfs_cli

## libuserzfsd and userzfsd

The daemon runtime is a shared library, **libuserzfsd**, with one entry
point:

```c
#include <userzfsd.h>
start_userzfs_options o = { .size = sizeof o, .config_path = "/etc/userzfs/userzfs.yaml",
                            .mode = USERZFSD_MODE_SUBPROCESS };
int status = start_userzfs(&o);   /* returns when the daemon stops */
```

- The **`userzfsd`** executable is only `main()` and the option parser; it
  fills `start_userzfs_options` and calls `start_userzfs()`.
- The **UserZFS app** has no daemon executable. It relaunches itself as a
  subprocess (`UserZFS --start-userzfs CONFIG`), and that subprocess loads
  libuserzfsd and calls `start_userzfs()` in subprocess mode ([ui.md](ui.md)).

## userzfsd command line

```
userzfsd [-c config] [-d | -s] [-t] [-V] [-h]
```

### Modes

| Mode | Started with | Behaviour |
|---|---|---|
| foreground | (default) | stays attached to the terminal; logs to stderr unless `log_file` is set; stops on SIGINT/SIGTERM |
| daemon | `-d` | forks, `setsid`, `chdir /`, standard streams to `/dev/null`; logs to `log_file` or syslog; the parent exits once the daemon is ready |
| subprocess | `-s` | runs as a child of another program (the UserZFS app); like foreground, but exits on its own when the parent process exits (kqueue `NOTE_EXIT` on macOS, `PR_SET_PDEATHSIG` on Linux) |

`-d` and `-s` are mutually exclusive. `daemon status` reports the mode.

| Option | Meaning |
|---|---|
| `-c config` | configuration file (default `<prefix>/etc/userzfs/userzfs.yaml`; if that is missing, `../etc/userzfs.yaml` next to the executable, as in the build tree `build/userzfs/`) |
| `-d` | daemon mode |
| `-s` | subprocess mode |
| `-t` | validate the configuration and exit |
| `-V` | print the version |
| (none) | foreground mode |

### Startup order

1. Read and validate `userzfs.yaml`. Errors name the file and line.
2. Open the log file if one is configured.
3. Bind the control socket. If another daemon answers on it, refuse to
   start; a stale socket file is replaced.
4. With `-d`: fork. The parent waits on a pipe until the child reports
   success or failure, so `userzfsd -d` exits non-zero if startup fails.
   Without a log file, a daemon logs to syslog.
5. Write the pid file.
6. Initialise libuserzfs and import the configured pools.
7. Start the iSCSI and SMB services. A service that fails (port in use,
   unimplemented feature) reports its error in `status`; the daemon keeps
   running.
8. Serve the control socket.

Forking happens before any thread is created.

### Signals

| Signal | Effect |
|---|---|
| SIGTERM, SIGINT | orderly stop: services stop, pools export, socket and pid file are removed, exit 0 |
| SIGHUP | configuration reload (planned; logged and ignored for now) |
| SIGPIPE | ignored |

## userzfs.yaml

The sample with every key and its default is `share/etc/userzfs.yaml`.
Unknown keys are errors, so typos are caught.

| Section | Keys |
|---|---|
| `daemon` | `control_socket`, `pid_file`, `log_file` (empty: stderr or syslog), `log_level` (trace, debug, info, warn, error), `state_dir` |
| `engine` | `memory_limit` (size; 0 = automatic; also bounds an automatic `zfs_arc_max`), `io_threads`, `cpu_threads` |
| `tunables` | cache tunables by their ZFS names, `name: value` (numbers or sizes): `zfs_arc_max`, `zfs_arc_min`, `zfs_arc_meta_balance`, `zfs_arc_sys_free`, `zfs_arc_evict_batch_limit`, `zfs_prefetch_disable`, `zfs_compressed_arc_enabled`, `zfetch_*`, `l2arc_*` ([cache.md](cache.md)). Applied after the engine starts; an unknown name or a value out of range stops the start with the file and line |
| `ramdisks[]` | `name`, `size` (≥ 64M), `sector_size` (512 or 4096): RAM disks created at startup for quick tests |
| `scan[]` | device paths and folders of vdev files that the device scan may examine (nothing else is scanned) |
| `pools[]` | `name`, `devices` (files, raw disks under `/dev`, or `ram:NAME`), `import` (at startup), `readonly` |
| `iscsi` | `enabled`, `portal {address, port}`, `negotiation {max_recv_data_segment_length, max_burst_length, first_burst_length, initial_r2t, immediate_data, header_digest, data_digest}`, `targets[]` |
| `iscsi.targets[]` | `iqn`, `alias`, `auth {method: none, chap or mutual_chap; user, secret, mutual_user, mutual_secret}`, `luns[]` |
| `iscsi.targets[].luns[]` | `lun`, `backend` (ram, file, volume), `path`, `volume`, `size`, `block_size` (512 or 4096), `readonly`, `alias` |
| `nbd` | `enabled`, `listen {address, port}`, `unix_socket`, `exports[]` |
| `nbd.exports[]` | `name`, `description`, `backend` (ram, file, volume), `path`, `volume`, `size`, `block_size` (512 or 4096), `readonly` |
| `smb` | `enabled`, `listen {address, port}`, `server_name`, `workgroup`, `min_dialect`, `max_dialect` (1.0, 2.0.2, 2.1, 3.0, 3.0.2, 3.1.1), `require_signing`, `require_encryption`, `shares[]` |
| `smb.shares[]` | `name`, `dataset`, `comment`, `readonly`, `browseable` |

Sizes accept `K`, `M`, `G`, `T`, `P` (powers of 1024, optional `iB`/`B`).

The YAML reader supports the subset these files need: block mappings and
sequences, flow `[...]` and `{...}`, plain and quoted scalars, and comments.
It rejects anchors, aliases, tags, block scalars and multiple documents.

## Control protocol

| Item | Value |
|---|---|
| Transport | Unix-domain stream socket at `daemon.control_socket` (mode 0660) |
| Frame | 4-byte big-endian length (1 … 16 MiB), then UTF-8 JSON |
| Request | `{"cmd": "<name>", "args": {...}}` |
| Response | `{"ok": true, "result": ...}` or `{"ok": false, "error": "...", "code": <uzfs error>}` |

A connection may carry any number of request/response pairs. Clients are
served concurrently, one thread per connection.

### Commands

| Command | Arguments | Result |
|---|---|---|
| `daemon.ping` | — | `{pong: true}` |
| `daemon.version` | — | daemon, library and ABI versions, pool version |
| `daemon.status` | — | pid, uptime, mode, config, pools, service states, `cache` (ARC size, c, c_min, c_max, p, hits, misses, hit_ratio, data/metadata/MRU/MFU/ghost sizes, L2ARC size and hits) |
| `daemon.stats` | — | cumulative I/O counters (operations, bytes) for iSCSI, NBD and devices, plus `objects`: one entry per device, pool, dataset, target, LUN, export, share and service (`id` = `kind:name`, see [ui.md](ui.md)); with a timestamp; clients derive rates |
| `daemon.log_level` | `level` (optional) | current level |
| `daemon.shutdown` | — | stops the daemon after replying |
| `tunable.list` | — | every tunable: name, value, effective (resolved automatic) value, default, min, max, description |
| `tunable.get` | `name` | `{name, value, effective, default, description}` |
| `tunable.set` | `name`, `value` (number, or a size string such as `"4G"`) | applies at once (a lower `zfs_arc_max` evicts before the reply); the new state as for `tunable.get` |
| `arc.stats` | — | `{arcstats: {...}, zfetchstats: {...}, cache_devices: [...]}` with the arcstats names ([cache.md](cache.md)) |
| `arc.flush` | — | drops every cached buffer of every pool |
| `ramdisk.create` / `ramdisk.destroy` / `ramdisk.list` | `name`, `size`, `sector_size` | RAM disks of the daemon |
| `device.probe` | `spec` | size, sectors, kind, I/O counters of a device |
| `device.mkfile` | `path`, `size` | creates a sparse file vdev |
| `device.scan` | `paths` (optional) | probes the named devices and the vdev-sized files (≥ 64M, 512-byte multiple) in named folders; without paths, the config's `scan` list. `/dev` is never enumerated |
| `iscsi.status` | — | portal, targets, LUNs, sessions |
| `smb.status` | — | listener, shares, sessions |
| `nbd.status` | — | listeners, exports, connections, traffic |
| `zpool.<subcommand>` | `argv` (the arguments after the subcommand) | subcommand result |
| `zfs.<subcommand>` | `argv` | subcommand result |
| `zdb` (planned) | `argv` | read-only inspection output |

`zpool.*` and `zfs.*` accept every subcommand name of the official tools.
Those the engine cannot serve yet answer `ENOTSUP` with an explanation.

Served today (milestones M1–M3; `userzfsd/pools.cpp`):

| Command | Options | Notes |
|---|---|---|
| `zpool create` | `-f`, `-d`, `-o ashift=N`, `pool` `vdev`… | devices, `mirror`, `raidz1`–`raidz3`; version 5000 with no features enabled (`-o feature@…=enabled` is refused); log, cache, spare, special and dedup vdevs are refused |
| `zpool import` | `-d dir`…, `-o readonly=on\|off`, `-a`, `-D`, `pool` or GUID | read-write by default; a pool the writer cannot handle (enabled features) is imported read-only unless `readonly=off` was asked. No name: lists importable pools; without `-d` it looks at the `scan` list and the configured pools' devices (never a sweep of `/dev`) |
| `zpool export` | `pool`… | writable pools are synced and their labels marked exported; refused while volumes are served |
| `zpool destroy` | `-f`, `pool` | writable pools; the labels are marked destroyed; refused while volumes are served |
| `zpool sync` | `pool`… | commits a txg now (writable pools also sync every 5 s) |
| `zpool list` | `-H`, `-p`, `-o` | SIZE, ALLOC, FREE (writable pools), HEALTH, READONLY |
| `zpool status` | `pool`… | vdev tree with health (ONLINE / DEGRADED / UNAVAIL from the open devices and the redundancy), then the `cache` devices |
| `zpool add` | `[-f] pool cache device…` | cache devices (L2ARC) of a writable pool, recorded in the MOS `l2cache` list with auxiliary labels and written in the persistent format of spec S27 (the index is rebuilt at import); a device with a pool member label needs `-f`. Other vdev kinds: `ENOTSUP` |
| `zpool remove` | `pool device…` | cache devices (by path or last path component); other vdevs: `ENOTSUP` |
| `zpool get` | `prop,…\|all` | size, health, guid, version, readonly, txg |
| `zfs list` | `-H`, `-p`, `-r`, `-d`, `-t`, `-o` | name, type, used, refer, volsize, volblocksize, origin, guid, creation, … |
| `zfs get` | `prop,…\|all`, `-H`, `-p`, `-r` | the properties M1 can report; source `-` |
| `zfs destroy` | `-f`, `-r`, `-d`, `pool/volume`, `ds@snap[,snap…]` | volumes and clones (with `-r` their snapshots first, newest first), snapshots without clones or holds; refused while served |
| `zfs snapshot` | `-r`, `ds@name`…, `-o` (ignored) | all names of a request (and with `-r` every filesystem and volume below) in one txg, atomically |
| `zfs rollback` | `-r`, `ds@snap` | to the newest snapshot (`-r` destroys newer ones first) |
| `zfs clone` | `-p`, `snap target` | a volume snapshot gives a volume clone |
| `zfs hold` / `zfs release` / `zfs holds` | `tag snap…` | user holds; `zfs destroy -d` marks a held or cloned snapshot and it is destroyed with its last hold or clone |
| `zfs create -V` | `size`, `-b size`, `-o volblocksize=size`, `-s` | volumes (sparse: no refreservation yet); filesystems are refused until the ZPL exists |

Pools named in `pools:` with `import: true` are imported at startup,
read-write unless `readonly: true` (or the pool has enabled features).
Volumes of writable pools are served writable over iSCSI and NBD unless the
LUN or export says `readonly: true`; NBD FLUSH and SCSI SYNCHRONIZE CACHE
commit a txg. Results come from the library's pool API (`uzfs_pool_scan`,
`uzfs_pool_import_paths`, `uzfs_pool_create`, `uzfs_pool_sync`,
`uzfs_pool_info`, `uzfs_pool_datasets`, `uzfs_volume_create`, `uzfs_volume_*`), which returns JSON with GUIDs as decimal strings.

## userzfs_cli

```
userzfs_cli [-s socket | -c config] [--json] <group> <command> [args...]
```

| Group | Commands |
|---|---|
| `zpool` | every `zpool` subcommand, with the official syntax: `userzfs_cli zpool create tank mirror /dev/disk4 /dev/disk5`, `userzfs_cli zpool status -v`, … |
| `zfs` | every `zfs` subcommand, with the official syntax: `userzfs_cli zfs create -V 10G tank/vol`, `userzfs_cli zfs snapshot -r tank@daily`, … (aliases `snap`, `recv`, `umount` accepted) |
| `zdb` | (planned) read-only pool inspection |
| `daemon` | `ping`, `version`, `status`, `stats`, `log-level [LEVEL]`, `shutdown` |
| `iscsi` | `status` (runtime target/LUN management comes with M5) |
| `nbd` | `status` |
| `ramdisk` | `create NAME SIZE [--sector 4096]`, `destroy NAME`, `list` |
| `device` | `probe SPEC`, `scan [PATH…]` |
| `mkfile` | `SIZE PATH`: sparse file for a file vdev |
| `smb` | `status` (share management comes with M8) |
| `tunable` | `list`, `get NAME`, `set NAME VALUE` (VALUE may carry `K`/`M`/`G`/`T`): cache tunables, e.g. `userzfs_cli tunable set zfs_arc_max 4G` |
| `arcstat` | `[-f field,…] [interval [count]]` arcstat-style lines (first line: totals since start, then rates per interval); `-v` lists the fields; `-a` prints every arcstats and zfetchstats counter and the cache devices; `flush` drops every cached buffer |

Socket lookup: `-s`, then `daemon.control_socket` from `-c config`, then
`$USERZFS_SOCKET`, then the default config file, then
`/var/run/userzfs/userzfsd.sock`.

Output follows the official tools' formats: tables, `-H` (scripted), `-p`
(parsable numbers), `-o` (columns). `--json` prints the raw response.

Exit status: 0 on success, 1 when the daemon reports an error or cannot be
reached, 2 for usage errors. This matches the official tools.
