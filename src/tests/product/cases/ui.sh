#!/usr/bin/env bash
# covers: UI-001 UI-002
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
ID=$(/usr/libexec/PlistBuddy -c "Print :CFBundleIdentifier" "$APP/Contents/Info.plist" 2>/dev/null)
if [[ "$ID" == "com.cetuslab.userzfs.ui" ]]; then ok "bundle identifier com.cetuslab.userzfs.ui"; else bad "bundle identifier" "got '$ID'"; fi
NAME=$(/usr/libexec/PlistBuddy -c "Print :CFBundleName" "$APP/Contents/Info.plist" 2>/dev/null)
if [[ "$NAME" == "UserZFS" ]]; then ok "bundle name UserZFS"; else bad "bundle name" "got '$NAME'"; fi
if codesign --verify "$APP" 2>/dev/null; then ok "app bundle signature verifies"; else bad "app bundle signature verifies"; fi

case_finish
