#!/usr/bin/env bash
# run.sh — product-level tests: run userzfsd and userzfs_cli as an
# administrator would, and check the observable behaviour.
#
#   run.sh <path/to/userzfsd> <path/to/userzfs_cli>
#
# Everything happens in a private temporary directory; nothing outside it is
# touched. The iSCSI portal listens on 127.0.0.1 only.

set -u

DAEMON=${1:?usage: run.sh <userzfsd> <userzfs_cli>}
CLI=${2:?usage: run.sh <userzfsd> <userzfs_cli>}
SRC_DIR=$(cd "$(dirname "$0")/../../.." && pwd)

WORK=$(mktemp -d "${TMPDIR:-/tmp}/userzfs-product.XXXXXX")
PASS=0
FAIL=0
DAEMON_PID=""

cleanup() {
    if [[ -n "$DAEMON_PID" ]] && kill -0 "$DAEMON_PID" 2>/dev/null; then
        kill -TERM "$DAEMON_PID" 2>/dev/null
        wait "$DAEMON_PID" 2>/dev/null
    fi
    if [[ -f "$WORK/run/userzfsd.pid" ]]; then
        kill -TERM "$(cat "$WORK/run/userzfsd.pid")" 2>/dev/null
    fi
    rm -rf "$WORK"
}
trap cleanup EXIT

ok()   { PASS=$((PASS + 1)); echo "ok   - $1"; }
bad()  { FAIL=$((FAIL + 1)); echo "FAIL - $1"; [[ $# -gt 1 ]] && echo "       $2"; }

# expect <description> <expected-exit> <command...>; output is in $OUT
expect() {
    local desc=$1 want=$2
    shift 2
    OUT=$("$@" 2>&1)
    local got=$?
    if [[ $got -eq $want ]]; then ok "$desc"; else bad "$desc" "exit $got (want $want): $OUT"; fi
}

contains() {  # contains <description> <needle>   (checks $OUT)
    if [[ "$OUT" == *"$2"* ]]; then ok "$1"; else bad "$1" "missing '$2' in: $OUT"; fi
}

wait_for() {  # wait_for <seconds> <command...>
    local deadline=$((SECONDS + $1))
    shift
    while (( SECONDS < deadline )); do
        "$@" >/dev/null 2>&1 && return 0
        sleep 0.1
    done
    return 1
}

port_open() { (exec 3<>"/dev/tcp/127.0.0.1/$1") 2>/dev/null; }

PORT=$((20000 + RANDOM % 20000))
mkdir -p "$WORK/run" "$WORK/state"
SOCK="$WORK/run/userzfsd.sock"

write_config() {  # write_config <file> <log_file>
    cat > "$1" <<EOF
daemon:
  control_socket: $SOCK
  pid_file: $WORK/run/userzfsd.pid
  log_file: "$2"
  log_level: debug
  state_dir: $WORK/state
pools:
  - name: tank
    devices: [$WORK/tank-0.img]
iscsi:
  enabled: true
  portal: {address: 127.0.0.1, port: $PORT}
  targets:
    - iqn: iqn.2026-11.io.userzfs:product
      alias: product-test
      luns:
        - lun: 0
          backend: ram
          size: 16M
        - lun: 1
          backend: file
          path: $WORK/state/disks/lun1.img
          size: 8M
          block_size: 4096
        - lun: 2
          backend: volume
          volume: tank/vols/v1
smb:
  enabled: true
  shares:
    - name: data
      dataset: tank/data
EOF
}

echo "# userzfs product tests (work dir $WORK, iSCSI port $PORT)"

# --- 1. command-line basics -------------------------------------------------
expect "userzfsd -V prints the version" 0 "$DAEMON" -V
contains "version string" "userzfsd "
expect "userzfsd -h shows usage" 0 "$DAEMON" -h
contains "usage lists -d" "-d"
expect "userzfsd rejects unknown options" 2 "$DAEMON" -x
expect "shipped userzfs.yaml passes -t" 0 "$DAEMON" -t -c "$SRC_DIR/share/etc/userzfs.yaml"
contains "-t reports OK" "configuration OK"
printf 'daemon:\n  log_level: loud\n' > "$WORK/bad.yaml"
expect "invalid config is rejected" 1 "$DAEMON" -t -c "$WORK/bad.yaml"
contains "error names file and line" "bad.yaml: line 2"
expect "missing config is reported" 1 "$DAEMON" -t -c "$WORK/none.yaml"
expect "userzfs_cli without a daemon fails cleanly" 1 "$CLI" -s "$SOCK" daemon ping
contains "cli explains the failure" "cannot reach userzfsd"
expect "userzfs_cli rejects unknown groups" 2 "$CLI" -s "$SOCK" frobnicate
expect "userzfs_cli help" 0 "$CLI" --help

# --- 2. foreground daemon -----------------------------------------------------
write_config "$WORK/fg.yaml" ""
"$DAEMON" -c "$WORK/fg.yaml" > "$WORK/fg.log" 2>&1 &
DAEMON_PID=$!
if wait_for 10 "$CLI" -s "$SOCK" daemon ping; then ok "foreground daemon answers"; else bad "foreground daemon answers" "$(cat "$WORK/fg.log")"; fi

expect "daemon ping" 0 "$CLI" -s "$SOCK" daemon ping
contains "ping reply" "alive"
expect "cli finds the socket through -c" 0 "$CLI" -c "$WORK/fg.yaml" daemon ping
expect "daemon version" 0 "$CLI" -s "$SOCK" daemon version
contains "pool version 5000" "pool version 5000"
expect "zfs version (zfs syntax)" 0 "$CLI" -s "$SOCK" zfs version
contains "zfs version names userzfs" "userzfs-"
expect "daemon status" 0 "$CLI" -s "$SOCK" daemon status
contains "status shows foreground mode" "foreground"
contains "status lists configured pool" "tank"
contains "status shows iSCSI running" "running on 127.0.0.1:$PORT"
expect "status as JSON" 0 "$CLI" -s "$SOCK" --json daemon status
contains "JSON has ok:true" '"ok": true'

expect "iscsi status" 0 "$CLI" -s "$SOCK" iscsi status
contains "target listed" "iqn.2026-11.io.userzfs:product"
contains "ram LUN online" "ram     16.0M"
contains "file LUN online" "lun1.img"
contains "volume LUN offline with reason" "pool engine"
if [[ -f "$WORK/state/disks/lun1.img" ]] && [[ $(wc -c < "$WORK/state/disks/lun1.img") -eq 8388608 ]]; then
    ok "file LUN image created with configured size"
else
    bad "file LUN image created with configured size"
fi
if port_open "$PORT"; then ok "iSCSI portal accepts TCP connections"; else bad "iSCSI portal accepts TCP connections"; fi

expect "smb status" 0 "$CLI" -s "$SOCK" smb status
contains "share listed" "data"
contains "smb reports not implemented" "not implemented"

expect "zpool list with no imported pools" 0 "$CLI" -s "$SOCK" zpool list
contains "zpool list wording" "no pools available"
expect "zpool status with no imported pools" 0 "$CLI" -s "$SOCK" zpool status
expect "zfs list with no datasets" 0 "$CLI" -s "$SOCK" zfs list
contains "zfs list wording" "no datasets available"
expect "zpool create reports not implemented" 1 "$CLI" -s "$SOCK" zpool create tank "$WORK/tank-0.img"
contains "not implemented message" "not implemented yet"
expect "zfs snap alias maps to snapshot" 1 "$CLI" -s "$SOCK" zfs snap tank@a
contains "alias resolved" "zfs snapshot"
expect "unknown zpool subcommand" 1 "$CLI" -s "$SOCK" zpool frob
contains "unknown subcommand message" "unknown zpool command"

expect "log level change" 0 "$CLI" -s "$SOCK" daemon log-level warn
contains "log level reply" "WARN"
expect "bad log level rejected" 1 "$CLI" -s "$SOCK" daemon log-level loud

expect "second daemon on the same socket is refused" 1 "$DAEMON" -c "$WORK/fg.yaml"
contains "refusal explains why" "another userzfsd"

# Concurrent clients.
CLIENT_PIDS=()
for i in $(seq 1 20); do "$CLI" -s "$SOCK" daemon ping > /dev/null 2>&1 & CLIENT_PIDS+=($!); done
CLIENTS_OK=1
for p in "${CLIENT_PIDS[@]}"; do wait "$p" || CLIENTS_OK=0; done
if (( CLIENTS_OK )); then ok "20 concurrent clients"; else bad "20 concurrent clients"; fi
if kill -0 "$DAEMON_PID" 2>/dev/null; then ok "daemon survives concurrent clients"; else bad "daemon survives concurrent clients"; fi

kill -TERM "$DAEMON_PID"
wait "$DAEMON_PID"
rc=$?
DAEMON_PID=""
if [[ $rc -eq 0 ]]; then ok "SIGTERM stops the daemon cleanly"; else bad "SIGTERM stops the daemon cleanly" "exit $rc"; fi
if [[ ! -e "$SOCK" ]]; then ok "control socket removed on exit"; else bad "control socket removed on exit"; fi
if [[ ! -e "$WORK/run/userzfsd.pid" ]]; then ok "pid file removed on exit"; else bad "pid file removed on exit"; fi
if grep -q "portal listening on 127.0.0.1:$PORT" "$WORK/fg.log"; then ok "foreground log goes to stderr"; else bad "foreground log goes to stderr"; fi

# --- 3. daemon mode (-d) ------------------------------------------------------
write_config "$WORK/bg.yaml" "$WORK/run/userzfsd.log"
expect "userzfsd -d returns after startup" 0 "$DAEMON" -d -c "$WORK/bg.yaml"
if [[ -f "$WORK/run/userzfsd.pid" ]]; then
    BGPID=$(cat "$WORK/run/userzfsd.pid")
    if kill -0 "$BGPID" 2>/dev/null; then ok "pid file names a live daemon"; else bad "pid file names a live daemon"; fi
else
    bad "pid file written"
    BGPID=""
fi
expect "daemon-mode ping" 0 "$CLI" -s "$SOCK" daemon ping
expect "daemon-mode status" 0 "$CLI" -s "$SOCK" daemon status
contains "status shows daemon mode" "daemon,"
expect "shutdown over the control socket" 0 "$CLI" -s "$SOCK" daemon shutdown
if [[ -n "$BGPID" ]] && wait_for 10 bash -c "! kill -0 $BGPID 2>/dev/null"; then ok "daemon exits after shutdown"; else bad "daemon exits after shutdown"; fi
if [[ ! -e "$SOCK" ]]; then ok "socket removed after shutdown"; else bad "socket removed after shutdown"; fi
if grep -q "stopping: shutdown requested" "$WORK/run/userzfsd.log"; then ok "daemon log file written"; else bad "daemon log file written"; fi

# --- 4. port conflict ---------------------------------------------------------
# A daemon whose iSCSI portal cannot listen keeps running and reports the error.
"$DAEMON" -c "$WORK/fg.yaml" > "$WORK/fg2.log" 2>&1 &
DAEMON_PID=$!
wait_for 10 "$CLI" -s "$SOCK" daemon ping
SOCK2="$WORK/run/second.sock"
sed -e "s#$SOCK#$SOCK2#" -e "s#$WORK/run/userzfsd.pid#$WORK/run/second.pid#" "$WORK/fg.yaml" > "$WORK/second.yaml"
"$DAEMON" -c "$WORK/second.yaml" > "$WORK/second.log" 2>&1 &
SECOND_PID=$!
if wait_for 10 "$CLI" -s "$SOCK2" daemon ping; then
    expect "second daemon reports portal conflict" 0 "$CLI" -s "$SOCK2" iscsi status
    contains "conflict reason" "cannot listen"
else
    bad "second daemon starts despite portal conflict" "$(cat "$WORK/second.log")"
fi
kill -TERM "$SECOND_PID" 2>/dev/null; wait "$SECOND_PID" 2>/dev/null
kill -TERM "$DAEMON_PID" 2>/dev/null; wait "$DAEMON_PID" 2>/dev/null
DAEMON_PID=""

echo
echo "# $PASS passed, $FAIL failed"
if (( FAIL > 0 )); then
    echo "# --- foreground log ---"; cat "$WORK/fg.log" 2>/dev/null | tail -40
    exit 1
fi
exit 0
