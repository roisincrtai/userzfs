# UserZFS app

`src/ui/` is **UserZFS** (bundle identifier `com.cetuslab.userzfs.ui`), a
macOS administration app written in pure Swift (SwiftUI, Swift Package
Manager). It talks to userzfsd over the same control socket and protocol as
`userzfs_cli` ([daemon.md](daemon.md)); it does not link libuserzfs.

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
| Console | runs any `zpool …` / `zfs …` command line and shows the reply | — |

The app refreshes every 2 seconds (configurable in Settings). The control
socket path is set in Settings (default `/var/run/userzfs/userzfsd.sock`).

## Build

On macOS, CMake builds the app by default (`-DUSERZFS_BUILD_UI=OFF`
disables it). The output is `build/userzfs/UserZFS.app`. On its own:

```sh
swift build -c release --package-path src/ui
swift test --package-path src/ui
```

## Tests

- `ui-unit` (CTest): UserZFSKit unit tests.
- `src/tests/product/cases/ui.sh`: the Swift client against a real daemon,
  plus the bundle's name, identifier and signature.
