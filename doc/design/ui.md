# UserZFS app

`src/ui/` is **UserZFS** (bundle identifier `com.cetuslab.userzfs.ui`), a
standalone macOS app written in pure Swift (SwiftUI, Swift Package Manager).

Every operation is done in the UI. The app has no console and no command
line. userzfs never needs root, and neither does the app.

## The app owns its daemon

- **Bundled:** libuserzfsd (the daemon runtime) and libuserzfs are in
  `Contents/Frameworks/`. There is no separate daemon executable.
- **Launch:** at launch the app relaunches its own executable as a child
  process, `UserZFS --start-userzfs CONFIG` (`ManagedDaemon` in UserZFSKit).
  In that child, `DaemonEntry` loads libuserzfsd and calls `start_userzfs()` in
  subprocess mode. The child never opens a window.
- **Talking to it:** the app uses the same control socket and protocol as
  `userzfs_cli` ([daemon.md](daemon.md)).
- **Quit:** the app sends `daemon.shutdown`, waits up to 10 s, then sends
  SIGTERM, then SIGKILL.
- **Crash:** if the app crashes or is killed, the child notices its parent's
  exit and stops by itself.
- **Development:** Settings can switch to an externally started userzfsd.

## Its own configuration

The app does not use the shipped `userzfs.yaml`. Its configuration is
`AppConfig` (UserZFSKit), saved as `config.json` in the app's support
directory. **Apply** writes it out as `userzfs.yaml`, in the same format
userzfsd and `userzfs_cli` use, and restarts the daemon with it.

- **Live changes:** RAM disks and the log level are applied immediately and
  also kept in the configuration.
- **Validation:** `AppConfig.validate()` reports what userzfsd would reject
  before the daemon sees it.

## App Sandbox

The app is sandboxed (`Resources/UserZFS.entitlements`). Its daemon is the
same executable, so it runs in the same sandbox and container.

| Entitlement | Why |
|---|---|
| `app-sandbox` | the app and its daemon run sandboxed |
| `network.server`, `network.client` | iSCSI, NBD and SMB listeners |
| `files.user-selected.read-write` | pool files, scan folders and image files the user picks, in Documents or anywhere else |
| `files.bookmarks.app-scope` | keep that access across launches |
| `temporary-exception.files.absolute-path.read-write` `/dev/` | disks the user names as devices or scan locations |

- **Support directory:**
  `~/Library/Containers/com.cetuslab.userzfs.ui/Data/Library/Application Support/UserZFS/`.
- **Chosen folders:** every folder chosen in an open panel is stored as a
  security-scoped bookmark in `bookmarks.plist` (`FolderAccess`). Both the app
  and its daemon resolve these bookmarks when they start. Nothing outside the
  container that the user did not choose can be reached.
- **Control socket:** a Unix socket path is limited to 103 bytes, so the
  socket moves to the container's `tmp/userzfs-run/` when the support
  directory is too deep.
- **Raw disks:** access to a raw disk still depends on the user's own
  permissions on the device node. Raw disks are tested only inside macvm
  guests, never on a development Mac.

## Window

The sidebar follows the iSCSI target app. Every row is selectable, folders
included. The detail pane shows the selected object, with **its own** live
read and write MB/s and IOPS plots (there is no separate Performance pane).

```
UserZFS                         overview: daemon, services, pools, total I/O
  Pools                         all pools, RAM disks, scan locations, scan
    tank                        pool: layout, devices, health, its I/O, actions
      tank/data                 datasets nest by path …
        tank/data@monday        … with their snapshots
  Datasets                      table of all datasets
    Filesystems / Volumes / Snapshots
  Sharing                       the three services, total I/O
    iSCSI                       portal, digests, targets, service I/O
      demo                      target: LUNs, sessions, its I/O
        LUN 0                   backend, state, its I/O
    SMB                         listener, dialects, signing, shares
      data                      share: filesystem, its I/O
    NBD                         listeners, exports, service I/O
      e0                        export: backend, address, its I/O
```

| Object | Actions (toolbar, buttons, context menus) |
|---|---|
| Pools | new pool, import pool, new RAM disk, add a scan folder or device, scan |
| Pool | new filesystem, new volume, snapshot, check (scrub, pause, stop), trim, clear errors, enable features, status, history, properties, import or export, remove from configuration (optionally trashing its files), destroy |
| Filesystem, volume | new child, snapshot, rename, promote, set or inherit properties, share over SMB, export over iSCSI or NBD, destroy |
| Snapshot | roll back, clone, hold, release, destroy |
| Services | enable, listener, options; add, edit and remove targets, LUNs, exports and shares |

- **New file pool:** creating a pool on files asks where the pool lives with
  a folder picker. The app creates the files there, creates the pool, and adds
  the folder to the scan locations.
- **Scanning:** only the scan locations listed in the configuration are
  scanned (folders one level deep, and named device paths). Hardware is never
  swept.
- **Daemon log:** shown in its own window, opened from the toolbar.
- **Settings:** General (external daemon, refresh interval) and Daemon (log
  level, memory limit, restart, configuration location).

## Statistics

`daemon.stats` returns totals (`iscsi`, `nbd`, `devices`) plus an `objects`
array with one counter set per object. Each entry's `id` is `kind:name`:

| Key | Contents |
|---|---|
| `device:SPEC` | a device |
| `pool:NAME` | its devices |
| `pools` | all pools |
| `dataset:NAME` | volume-backed LUNs and exports, until the engine accounts I/O itself |
| `target:IQN` | a target's LUNs |
| `lun:IQN/N` | one LUN |
| `export:NAME` | one NBD export |
| `share:NAME` | one SMB share |
| `service:iscsi`, `service:nbd`, `service:smb` | a whole service |

The app samples every object at each refresh (every 2 s by default) and keeps
a history per object, so a selected object shows its history straight away.

## Layout

| Path | Contents |
|---|---|
| `Package.swift` | SwiftPM manifest (macOS 14+) |
| `Sources/UserZFSKit/` | control client, typed models, `AppConfig` (and its YAML writer), `ZfsOps` (zpool/zfs operation builders), `ManagedDaemon`, `DaemonEntry`, `FolderAccess` |
| `Sources/UserZFS/` | the SwiftUI app: `AppModel`, `Sidebar`, `Views`, `PoolViews`, `ConfigViews` |
| `Sources/UserZFSProbe/` | `userzfs-ui-probe`, used by the product tests |
| `Tests/UserZFSKitTests/` | unit tests, including a fake daemon |
| `Resources/` | `Info.plist.in`, `UserZFS.entitlements` |
| `bundle.cmake` | assembles `UserZFS.app` and signs it ad hoc with the entitlements |

## Build

On macOS, `scripts/macos/build.sh` builds the app by default
(`-DUSERZFS_BUILD_UI=OFF` disables it). The output is
`build/userzfs/UserZFS.app`. `scripts/macos/deploy.sh` signs it, with the
entitlements, using a real identity.

## Tests

- **`ui-unit` (CTest):** UserZFSKit unit tests covering framing, models,
  sizes, `AppConfig` validation and YAML, the dataset tree, and the operation
  builders.
- **`src/tests/product/cases/ui.sh`** covers:
  - the Swift client against a real daemon;
  - the bundle's contents, identifier, signature and sandbox entitlement;
  - the subprocess lifecycle, with the support directory inside the container:
    start, status, stop, restart, and the child stopping when its parent dies;
  - a full app configuration written by `AppConfig`, accepted by
    `userzfsd -t` and run by the sandboxed daemon: RAM disks, pools, scan,
    iSCSI, NBD and SMB;
  - the daemon being unable to open a file outside the container that the
    user did not choose.
