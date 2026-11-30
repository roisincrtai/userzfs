# UserZFS app

`src/ui/` is **UserZFS** (bundle identifier `com.cetuslab.userzfs.ui`), a
standalone macOS app written in pure Swift (SwiftUI, Swift Package Manager).

## The app owns its daemon

- **Bundled:** libuserzfsd (the daemon runtime) and libuserzfs are in
  `Contents/Frameworks/`. There is no separate daemon executable.
- **Launch:** at launch the app relaunches its own executable as a child
  process, `UserZFS --start-userzfs CONFIG` (`ManagedDaemon` in UserZFSKit).
  `DaemonEntry` in that child loads libuserzfsd and calls `start_userzfs()` in
  subprocess mode. The child never opens a window. The child's configuration,
  control socket and state live in `~/Library/Application Support/UserZFS/`.
  The configuration is created from the bundled template on first launch and
  then belongs to the user.
- **Talking to it:** the app uses the same control socket and protocol as
  `userzfs_cli` ([daemon.md](daemon.md)).
- **Quit:** the app sends `daemon.shutdown`, waits up to 10 s, then sends
  SIGTERM, then SIGKILL.
- **Crash:** if the app crashes or is killed, the child notices its parent's
  exit and stops by itself (subprocess mode).
- **Development:** Settings can switch to an externally started userzfsd.

## Layout

| Path | Contents |
|---|---|
| `Package.swift` | SwiftPM manifest (macOS 14+) |
| `Sources/UserZFSKit/` | control client (framing, JSON, Unix socket) and typed models of every command result |
| `Sources/UserZFS/` | the SwiftUI app: model (`AppModel`) and views |
| `Sources/UserZFSProbe/` | `userzfs-ui-probe`, used by the product tests to exercise UserZFSKit against a real daemon |
| `Tests/UserZFSKitTests/` | unit tests, including a fake daemon |
| `Resources/Info.plist.in` | bundle metadata |
| `bundle.cmake` | assembles and ad-hoc signs `UserZFS.app` |

## Panes

| Pane | Shows | Actions |
|---|---|---|
| Overview | daemon version, pid, uptime, config, socket, engine, services, pools | change log level |
| Pools | configured and imported pools | (M3) create, import, export, scrub |
| Datasets | datasets and volumes | (M6) create, snapshot, clone, properties |
| iSCSI | portal, targets, LUNs, sessions | (M5) configure targets and LUNs |
| NBD | listeners, exports, connections, traffic | (M5) configure exports |
| SMB | listener and shares | (M8) configure shares |
| Performance | live plots of read/write MB/s and IOPS for iSCSI, NBD or devices (from `daemon.stats`) | choose source |
| Daemon Log | the child userzfsd's output and state | restart, stop |

The app refreshes every 2 seconds (configurable in Settings). The control
socket path is set in Settings (default `/var/run/userzfs/userzfsd.sock`).

## Build

On macOS, `scripts/macos/build.sh` builds the app by default (`-DUSERZFS_BUILD_UI=OFF`
disables it). The output is `build/userzfs/UserZFS.app`; the SwiftPM scratch
directory is `build/userzfs/cmake/ui`.

## Tests

- `ui-unit` (CTest): UserZFSKit unit tests.
- `src/tests/product/cases/ui.sh`: covers
  - the Swift client against a real daemon;
  - the bundle's contents (daemon, library, template), name, identifier and
    signature;
  - the subprocess lifecycle: start, status, stop and restart, and the child
    stopping when its parent dies.
