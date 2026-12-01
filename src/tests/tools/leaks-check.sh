#!/usr/bin/env bash
# leaks-check.sh — memory leak check on macOS with leaks(1): the unit tests,
# then a userzfsd scenario (pools, volumes, NBD writes, snapshots, clone,
# scrub, damage and repair, export, import), each run under
# `leaks --atExit` with MallocStackLogging.  Fails on any leak.
#
#   leaks-check.sh BUILD_DIR [UNIT_TEST_FILTER]
#
# BUILD_DIR is an ordinary (non-sanitizer) build.  Reports are kept in
# BUILD_DIR/leaks/.
set -u
BUILD=$(cd "${1:?usage: leaks-check.sh BUILD_DIR [UNIT_TEST_FILTER]}" && pwd)
FILTER=${2:-}
OUT=$BUILD/leaks
mkdir -p "$OUT"
command -v leaks > /dev/null || { echo "leaks(1) not found (macOS developer tools)"; exit 2; }
UNIT=$BUILD/tests/userzfs_unit_tests
DAEMON=$BUILD/userzfs/bin/userzfsd
CLI=$BUILD/userzfs/bin/userzfs_cli
PROBE=$BUILD/tests/nbd_probe
status=0

# leaks exits 0 when no leak was found, 1 when some were.
summarise() {   # summarise <name> <report> <exit>
    local line
    line=$(grep -E "^Process [0-9]+: [0-9]+ leaks? for" "$2" | tail -1)
    if [[ $3 -eq 0 ]]; then
        echo "PASS  $1: ${line:-no leaks}"
    else
        echo "FAIL  $1: ${line:-leaks exited $3} (report: $2)"
        status=1
    fi
}

# --- unit tests -----------------------------------------------------------
if [[ -x "$UNIT" ]]; then
    MallocStackLogging=1 leaks --atExit -- "$UNIT" ${FILTER:+"$FILTER"} > "$OUT/unit.txt" 2>&1
    rc=$?
    grep -E "^[0-9]+ passed" "$OUT/unit.txt" | tail -1
    summarise "unit tests${FILTER:+ ($FILTER)}" "$OUT/unit.txt" $rc
fi

# --- userzfsd scenario ----------------------------------------------------
WORK=$(mktemp -d "${TMPDIR:-/tmp}/uzfs-leaks.XXXXXX")
trap 'rm -rf "$WORK"' EXIT
DEV=$WORK/dev
mkdir -p "$DEV/a" "$DEV/b" "$WORK/run" "$WORK/state"
SOCK=$WORK/run/u.sock
PORT=$((20000 + RANDOM % 20000))
c() { local o; o=$("$CLI" -s "$SOCK" "$@" 2>&1) || echo "  (command failed: $*: $o)"; }
yaml() {
    echo "daemon: {control_socket: $SOCK, pid_file: $WORK/run/u.pid, state_dir: $WORK/state}"
    if [[ ${1:-} == serve ]]; then
        echo "pools:"
        echo "  - {name: la, devices: [$DEV/a]}"
        echo "  - {name: lb, devices: [$DEV/b]}"
        echo "nbd:"
        echo "  enabled: true"
        echo "  listen: {address: 127.0.0.1, port: $PORT}"
        echo "  exports:"
        echo "    - {name: la-vol, backend: volume, volume: la/vol}"
        echo "    - {name: lb-vol, backend: volume, volume: lb/vol}"
    fi
}
run_daemon() {   # run_daemon <yaml> <report>: userzfsd under leaks, until shutdown
    MallocStackLogging=1 leaks --atExit -- "$DAEMON" -c "$1" > "$2" 2>&1 &
    LEAKS_PID=$!
    for _ in $(seq 1 300); do "$CLI" -s "$SOCK" daemon ping > /dev/null 2>&1 && return 0; sleep 0.1; done
    echo "userzfsd did not start: $(tail -5 "$2")"
    return 1
}
end_daemon() {   # end_daemon <name> <report>
    "$CLI" -s "$SOCK" daemon shutdown > /dev/null 2>&1
    wait "$LEAKS_PID"
    summarise "$1" "$2" $?
}

if [[ -x "$DAEMON" && -x "$CLI" ]]; then
    yaml > "$WORK/empty.yaml"
    yaml serve > "$WORK/serve.yaml"
    if run_daemon "$WORK/empty.yaml" "$OUT/daemon-admin.txt"; then
        for i in 0 1; do c mkfile 256M "$DEV/a/d$i.img"; done
        for i in 0 1 2; do c mkfile 256M "$DEV/b/d$i.img"; done
        c zpool create la mirror "$DEV/a/d0.img" "$DEV/a/d1.img"
        c zpool create lb raidz1 "$DEV/b/d0.img" "$DEV/b/d1.img" "$DEV/b/d2.img"
        c zfs create -V 16M la/vol
        c zfs create -V 16M -b 8K lb/vol
        c zfs snapshot -r la@s1
        c zfs clone la/vol@s1 la/clone
        c zfs set compression=lzjb lb/vol
        c zpool scrub -w la lb
        c zpool trim -w la
        c zpool status -v la
        c zfs list -t all
        c zpool history -il la
        c zpool events -v
        c zpool export la
        c zpool import -d "$DEV/a" la
        c zfs destroy la/clone
        c zfs destroy la/vol@s1
        c zpool export la
        c zpool export lb
        end_daemon "userzfsd (pool and dataset administration)" "$OUT/daemon-admin.txt"
    fi
    if run_daemon "$WORK/serve.yaml" "$OUT/daemon-nbd.txt"; then
        dd if=/dev/urandom of="$WORK/src" bs=1048576 count=16 2>/dev/null
        for round in 1 2 3; do
            for v in la-vol lb-vol; do "$PROBE" -t "127.0.0.1:$PORT" put "$v" "$WORK/src" > /dev/null 2>&1 || echo "  (put $v failed)"; done
            c zfs snapshot "la/vol@r$round"
            c zfs snapshot "lb/vol@r$round"
        done
        dd if=/dev/urandom of="$DEV/a/d1.img" bs=1048576 seek=4 count=40 conv=notrunc 2>/dev/null
        dd if=/dev/urandom of="$DEV/b/d0.img" bs=1048576 seek=4 count=40 conv=notrunc 2>/dev/null
        c zpool scrub -w la lb
        for v in la-vol lb-vol; do "$PROBE" -t "127.0.0.1:$PORT" get "$v" "$WORK/back" > /dev/null 2>&1; cmp -s "$WORK/src" "$WORK/back" || echo "  ($v read back differs)"; done
        c zfs create -V 8M lb/v2
        c zfs snapshot lb/v2@a
        c zfs rollback lb/v2@a
        c zfs destroy -r lb/v2
        c zfs destroy la/vol@r1
        c zpool clear la
        end_daemon "userzfsd (NBD writes, snapshots, damage, scrub)" "$OUT/daemon-nbd.txt"
    fi
fi
exit $status
