#!/usr/bin/env bash
# covers: UI-001 UI-002 UI-007 UI-008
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
contains "console works" "console runs"

if [[ -x "$APP/Contents/MacOS/UserZFS" ]]; then ok "UserZFS.app built"; else bad "UserZFS.app built" "$APP"; fi
if [[ -x "$APP/Contents/MacOS/userzfsd" ]]; then ok "app bundles userzfsd"; else bad "app bundles userzfsd"; fi
if ls "$APP"/Contents/Frameworks/libuserzfs.*dylib >/dev/null 2>&1; then ok "app bundles libuserzfs"; else bad "app bundles libuserzfs"; fi
if [[ -f "$APP/Contents/Resources/userzfs.yaml" ]]; then ok "app bundles the configuration template"; else bad "app bundles the configuration template"; fi
expect "bundled userzfsd runs from inside the app" 0 "$APP/Contents/MacOS/userzfsd" -V

# The app's way of running the daemon: subprocess mode (-s).
# The support directory must be short enough for a Unix socket path.
SUP=$(mktemp -d /tmp/uzsup.XXXXXX)
expect "managed child daemon: start, status, stop, restart" 0 "$UI_PROBE" --managed "$APP/Contents/MacOS/userzfsd" "$SUP"
contains "runs in subprocess mode" "subprocess mode, not detached"
contains "watches its parent" "watches its parent"
OUT=$("$UI_PROBE" --orphan "$APP/Contents/MacOS/userzfsd" "$SUP" 2>&1)
CHILD=$(echo "$OUT" | sed -n 's/^pid //p')
if [[ -n "$CHILD" ]] && wait_for 10 bash -c "! kill -0 $CHILD 2>/dev/null"; then
    ok "child daemon stops when its parent dies (app crash)"
else
    bad "child daemon stops when its parent dies (app crash)" "pid '$CHILD' still alive: $OUT"
    [[ -n "$CHILD" ]] && kill -9 "$CHILD" 2>/dev/null
fi
if [[ ! -e "$SUP/run/userzfsd.sock" ]]; then ok "orphaned daemon cleaned up its socket"; else bad "orphaned daemon cleaned up its socket"; fi
rm -rf "$SUP"
ID=$(/usr/libexec/PlistBuddy -c "Print :CFBundleIdentifier" "$APP/Contents/Info.plist" 2>/dev/null)
if [[ "$ID" == "com.cetuslab.userzfs.ui" ]]; then ok "bundle identifier com.cetuslab.userzfs.ui"; else bad "bundle identifier" "got '$ID'"; fi
NAME=$(/usr/libexec/PlistBuddy -c "Print :CFBundleName" "$APP/Contents/Info.plist" 2>/dev/null)
if [[ "$NAME" == "UserZFS" ]]; then ok "bundle name UserZFS"; else bad "bundle name" "got '$NAME'"; fi
if codesign --verify "$APP" 2>/dev/null; then ok "app bundle signature verifies"; else bad "app bundle signature verifies"; fi

case_finish
