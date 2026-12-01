#!/usr/bin/env bash
# covers: ZFS-010 ZFS-011
#
# rename.sh — zfs rename (volumes in place and moved, -p, -f, -u, snapshots
# single and -r) and zfs promote through userzfsd: names after each step,
# refusals (busy served volume, existing names, other pools), silent
# success like the stock tools, and the state after export and re-import.

source "$(dirname "$0")/../lib.sh"
trap case_cleanup EXIT

DEV="$WORK/dev"
mkdir -p "$DEV/rn" "$WORK/run" "$WORK/state"
SOCK="$WORK/run/u.sock"
c() { "$CLI" -s "$SOCK" "$@"; }

start_daemon() {   # start_daemon <yaml>
    "$DAEMON" -c "$1" > "$WORK/daemon.log" 2>&1 &
    DAEMON_PID=$!
    track_pid "$DAEMON_PID"
    wait_for 15 "$CLI" -s "$SOCK" daemon ping || bad "daemon started" "$(tail -20 "$WORK/daemon.log")"
}
stop_daemon() {
    expect "daemon shutdown" 0 c daemon shutdown
    wait_for 15 bash -c "! kill -0 $DAEMON_PID 2>/dev/null" && ok "daemon stopped" || bad "daemon stopped"
}
base_yaml() { echo "daemon: {control_socket: $SOCK, pid_file: $WORK/run/u.pid, state_dir: $WORK/state}"; }
names() { c zfs list -H -o name -t all -r rn 2>&1; }
has() {      # has <description> <name>
    OUT=$(names)
    if grep -qx -- "$2" <<< "$OUT"; then ok "$1"; else bad "$1" "missing $2 in: $OUT"; fi
}
hasnt() {    # hasnt <description> <name>
    OUT=$(names)
    if grep -qx -- "$2" <<< "$OUT"; then bad "$1" "$2 still listed: $OUT"; else ok "$1"; fi
}
silent() {   # silent <description> <command...>: exit 0 and no output
    local desc=$1
    shift
    OUT=$("$@" 2>&1)
    local rc=$?
    if [[ $rc -eq 0 && -z "$OUT" ]]; then ok "$desc"; else bad "$desc" "exit $rc: $OUT"; fi
}

# --- 1. Renames and promotion ------------------------------------------------
base_yaml > "$WORK/empty.yaml"
start_daemon "$WORK/empty.yaml"
c mkfile 256M "$DEV/rn/d0.img" > /dev/null
expect "zpool create" 0 c zpool create rn "$DEV/rn/d0.img"
expect "zfs create -V vol" 0 c zfs create -V 16M rn/vol
expect "zfs create -V other" 0 c zfs create -V 8M rn/other
expect "snapshot vol@a" 0 c zfs snapshot rn/vol@a
expect "snapshot vol@b" 0 c zfs snapshot rn/vol@b
expect "snapshot of the root" 0 c zfs snapshot rn@base
expect "filesystem clone of the root" 0 c zfs clone rn@base rn/fs

silent "zfs rename (in place) is silent" c zfs rename rn/vol rn/vol2
has "renamed volume listed" "rn/vol2"
has "its snapshots follow" "rn/vol2@a"
hasnt "old name gone" "rn/vol"
silent "zfs rename -f -u moves a volume under a filesystem" c zfs rename -f -u rn/other rn/fs/other
has "moved volume listed" "rn/fs/other"
expect "zfs rename to an existing name" 1 c zfs rename rn/vol2 rn/fs/other
expect "zfs rename into another pool" 1 c zfs rename rn/vol2 zz/vol2
expect "zfs rename under a missing parent" 1 c zfs rename rn/vol2 rn/nope/vol2
expect "zfs rename -p would create a filesystem (not yet)" 1 c zfs rename -p rn/vol2 rn/nope/vol2
contains "-p refusal names the filesystem" "rn/nope"
silent "zfs rename -p with an existing parent" c zfs rename -p rn/fs/other rn/other
has "-p rename done" "rn/other"
expect "zfs rename -r of a filesystem is refused" 1 c zfs rename -r rn/vol2 rn/vol3
expect "zfs rename of the root is refused" 1 c zfs rename rn rn/x

silent "zfs rename of a snapshot" c zfs rename rn/vol2@a rn/vol2@first
has "renamed snapshot" "rn/vol2@first"
expect "snapshot rename to another dataset is refused" 1 c zfs rename rn/vol2@b rn/other@b
expect "snapshot rename to an existing name is refused" 1 c zfs rename rn/vol2@b rn/vol2@first
expect "zfs snapshot -r rn@r" 0 c zfs snapshot -r rn@r
silent "zfs rename -r of snapshots" c zfs rename -r rn@r rn@r2
has "root snapshot renamed" "rn@r2"
has "volume snapshot renamed" "rn/vol2@r2"
has "filesystem snapshot renamed" "rn/fs@r2"
hasnt "no @r left" "rn/other@r"

expect "zfs clone vol2@b" 0 c zfs clone rn/vol2@b rn/cl
expect "zfs promote of a non-clone is refused" 1 c zfs promote rn/vol2
silent "zfs promote is silent" c zfs promote rn/cl
has "origin snapshot moved to the clone" "rn/cl@b"
has "older snapshot moved too" "rn/cl@first"
hasnt "origin's dataset lost them" "rn/vol2@b"
expect "origin of the old parent" 0 c zfs get -H -o value origin rn/vol2
contains "vol2 is now a clone of cl@b" "rn/cl@b"
silent "promote back" c zfs promote rn/vol2
has "snapshots back" "rn/vol2@b"
expect "zfs get origin of the clone" 0 c zfs get -H -o value origin rn/cl
contains "clone origin restored" "rn/vol2@b"
expect "zpool export" 0 c zpool export rn
expect "zpool import" 0 c zpool import -d "$DEV/rn" rn
has "names survive export and import" "rn/fs@r2"
has "clone survives" "rn/cl"
stop_daemon

# --- 2. A served volume cannot be renamed --------------------------------------
PORT=$((20000 + RANDOM % 20000))
{
    base_yaml
    echo "pools:"
    echo "  - {name: rn, devices: [$DEV/rn]}"
    echo "nbd:"
    echo "  enabled: true"
    echo "  listen: {address: 127.0.0.1, port: $PORT}"
    echo "  exports:"
    echo "    - {name: rn-vol, backend: volume, volume: rn/vol2}"
} > "$WORK/served.yaml"
start_daemon "$WORK/served.yaml"
expect "rename of a served volume is refused" 1 c zfs rename rn/vol2 rn/vol3
contains "busy" "busy"
expect "rename of an unserved volume still works" 0 c zfs rename rn/other rn/other2
has "unserved rename done" "rn/other2"
stop_daemon

case_finish
