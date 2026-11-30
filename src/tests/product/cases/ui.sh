#!/usr/bin/env bash
# covers: UI-001 UI-002 UI-005 UI-007 UI-008 UI-009 UI-010
#
# ui.sh — the UserZFS app: its Swift control client against the real
# daemon, and the app bundle produced by the build (macOS only).

source "$(dirname "$0")/../lib.sh"
trap case_cleanup EXIT

if [[ "$(uname -s)" != Darwin ]]; then
    echo "# not macOS; the UserZFS app is not built here"
    exit 0
fi
APP="$(dirname "$DAEMON")/../UserZFS.app"
if [[ -z "${UI_PROBE:-}" || ! -x "$UI_PROBE" ]]; then
    bad "userzfs-ui-probe available" "UI_PROBE not set or not built (USERZFS_BUILD_UI=OFF?)"
    case_finish
    exit 1
fi

mkdir -p "$WORK/run" "$WORK/state"
SOCK="$WORK/run/userzfsd.sock"
cat > "$WORK/ui.yaml" <<YAML
daemon:
  control_socket: $SOCK
  pid_file: $WORK/run/userzfsd.pid
  state_dir: $WORK/state
pools:
  - name: tank
    devices: [$WORK/tank.img]
nbd:
  enabled: true
  listen: {address: 127.0.0.1, port: $((20000 + RANDOM % 20000))}
  exports:
    - {name: e0, backend: ram, size: 8M}
YAML
"$DAEMON" -c "$WORK/ui.yaml" > "$WORK/daemon.log" 2>&1 &
DAEMON_PID=$!
track_pid "$DAEMON_PID"
if wait_for 10 "$CLI" -s "$SOCK" daemon ping; then ok "daemon started for the app tests"; else bad "daemon started for the app tests" "$(cat "$WORK/daemon.log")"; fi

expect "UserZFSKit probe against userzfsd" 0 "$UI_PROBE" "$SOCK"
contains "status decodes" "daemon status decodes"
contains "zpool request round trip" "zpool command request round trip"

if [[ -x "$APP/Contents/MacOS/UserZFS" ]]; then ok "UserZFS.app built"; else bad "UserZFS.app built" "$APP"; fi
if [[ ! -e "$APP/Contents/MacOS/userzfsd" ]]; then ok "app has no separate daemon executable"; else bad "app has no separate daemon executable"; fi
if [[ -f "$APP/Contents/Frameworks/libuserzfsd.0.dylib" ]]; then ok "app bundles libuserzfsd (start_userzfs)"; else bad "app bundles libuserzfsd"; fi
if [[ -f "$APP/Contents/Frameworks/libuserzfs.0.dylib" ]]; then ok "app bundles libuserzfs"; else bad "app bundles libuserzfs"; fi
if [[ -f "$APP/Contents/Resources/userzfs.yaml" ]]; then ok "app bundles the configuration template"; else bad "app bundles the configuration template"; fi

# The app's way of running the daemon: it relaunches itself with
# --start-userzfs, and that subprocess calls start_userzfs() (subprocess mode).
# The app is sandboxed, and so is that subprocess: its support directory must
# be inside the app's container (made on first launch).
CONTAINER="$HOME/Library/Containers/com.cetuslab.userzfs.ui/Data"
if [[ ! -d "$CONTAINER" ]]; then
    "$APP/Contents/MacOS/UserZFS" --start-userzfs /nonexistent/userzfs.yaml > /dev/null 2>&1
fi
if [[ -d "$CONTAINER/tmp" ]]; then ok "app sandbox container exists"; else bad "app sandbox container exists" "$CONTAINER"; fi
if codesign -d --entitlements - "$APP" 2>/dev/null | grep -q "com.apple.security.app-sandbox"; then
    ok "app is signed with the App Sandbox entitlement"
else
    bad "app is signed with the App Sandbox entitlement"
fi
SUP=$(mktemp -d "$CONTAINER/tmp/t.XXXXXX")
expect "managed child daemon: start, status, stop, restart" 0 "$UI_PROBE" --managed "$APP/Contents/MacOS/UserZFS" "$SUP"
contains "runs in subprocess mode" "subprocess mode, not detached"
contains "watches its parent" "watches its parent"
OUT=$("$UI_PROBE" --orphan "$APP/Contents/MacOS/UserZFS" "$SUP" 2>&1)
CHILD=$(echo "$OUT" | sed -n 's/^pid //p')
if [[ -n "$CHILD" ]] && wait_for 10 bash -c "! kill -0 $CHILD 2>/dev/null"; then
    ok "child daemon stops when its parent dies (app crash)"
else
    bad "child daemon stops when its parent dies (app crash)" "pid '$CHILD' still alive: $OUT"
    [[ -n "$CHILD" ]] && kill -9 "$CHILD" 2>/dev/null
fi
if [[ ! -e "$SUP/run/userzfsd.sock" && ! -e "$CONTAINER/tmp/userzfs-run/userzfsd.sock" ]]; then ok "orphaned daemon cleaned up its socket"; else bad "orphaned daemon cleaned up its socket"; fi
/bin/rm -rf "$SUP"

# The app's own configuration: every section the app edits, written as YAML
# by the app model, checked by userzfsd -t and run by the app's daemon.
SUP=$(mktemp -d "$CONTAINER/tmp/c.XXXXXX")
expect "app configuration runs in the app's daemon" 0 "$UI_PROBE" --app-config "$APP/Contents/MacOS/UserZFS" "$SUP"
contains "configuration validates" "sample configuration validates"
contains "RAM disks created" "RAM disks from the app configuration exist"
contains "NBD exports" "NBD exports from the app configuration"
contains "iSCSI LUNs" "iSCSI target and LUNs from the app configuration"
contains "scan finds pool file" "scan finds the pool file in the scan folder"
contains "daemon is sandboxed" "cannot open a file outside the container"
expect "userzfsd -t accepts the YAML the app wrote" 0 "$DAEMON" -t -c "$SUP/userzfs.yaml"
/bin/rm -rf "$SUP"
ID=$(/usr/libexec/PlistBuddy -c "Print :CFBundleIdentifier" "$APP/Contents/Info.plist" 2>/dev/null)
if [[ "$ID" == "com.cetuslab.userzfs.ui" ]]; then ok "bundle identifier com.cetuslab.userzfs.ui"; else bad "bundle identifier" "got '$ID'"; fi
NAME=$(/usr/libexec/PlistBuddy -c "Print :CFBundleName" "$APP/Contents/Info.plist" 2>/dev/null)
if [[ "$NAME" == "UserZFS" ]]; then ok "bundle name UserZFS"; else bad "bundle name" "got '$NAME'"; fi
if codesign --verify "$APP" 2>/dev/null; then ok "app bundle signature verifies"; else bad "app bundle signature verifies"; fi

case_finish
