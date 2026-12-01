#!/usr/bin/env bash
# covers: FAUL-001 FAUL-002 FAUL-003
#
# corruption.sh — damaged and missing devices under a serving userzfsd: a
# mirror and a raidz1 pool on files export volumes over NBD; file vdevs are
# overwritten with garbage while the volumes are served.  Reads over NBD
# stay correct (and heal what they read), zpool status shows the CKSUM
# counts, zpool scrub repairs the rest, zpool clear resets the counters and
# a second scrub is clean.  A raidz1 device that is missing at import gives
# a DEGRADED pool whose volume still reads back correctly.

source "$(dirname "$0")/../lib.sh"
trap case_cleanup EXIT

DEV="$WORK/dev"
mkdir -p "$DEV/m" "$DEV/r" "$WORK/run" "$WORK/state"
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
garbage() {   # garbage <file> <first MiB> <MiB count>: random bytes inside the data area
    dd if=/dev/urandom of="$1" bs=1048576 seek="$2" count="$3" conv=notrunc 2>/dev/null
}
cksum_of() {  # cksum_of <pool> <device file name>: the CKSUM column of zpool status
    c zpool status "$1" | grep "$2" | awk '{print $5}'
}
same_file() { cmp -s "$1" "$2"; }

if [[ ! -x "${NBD_PROBE:-}" ]]; then
    bad "nbd_probe available" "NBD_PROBE not set"
    case_finish
    exit
fi

# --- pools and volumes --------------------------------------------------------
base_yaml > "$WORK/empty.yaml"
start_daemon "$WORK/empty.yaml"
for i in 0 1; do c mkfile 128M "$DEV/m/d$i.img" > /dev/null; done
for i in 0 1 2; do c mkfile 128M "$DEV/r/d$i.img" > /dev/null; done
expect "zpool create mirror" 0 c zpool create cm mirror "$DEV/m/d0.img" "$DEV/m/d1.img"
expect "zpool create raidz1" 0 c zpool create cr raidz1 "$DEV/r/d0.img" "$DEV/r/d1.img" "$DEV/r/d2.img"
expect "zfs create -V (mirror)" 0 c zfs create -V 16M -b 8K cm/vol
expect "zfs create -V (raidz1)" 0 c zfs create -V 16M -b 8K cr/vol
stop_daemon

PORT=$((20000 + RANDOM % 20000))
{
    base_yaml
    echo "pools:"
    echo "  - {name: cm, devices: [$DEV/m]}"
    echo "  - {name: cr, devices: [$DEV/r]}"
    echo "nbd:"
    echo "  enabled: true"
    echo "  listen: {address: 127.0.0.1, port: $PORT}"
    echo "  exports:"
    echo "    - {name: cm-vol, backend: volume, volume: cm/vol}"
    echo "    - {name: cr-vol, backend: volume, volume: cr/vol}"
} > "$WORK/serve.yaml"
start_daemon "$WORK/serve.yaml"
wait_for 10 port_open "$PORT" || bad "NBD port open"
dd if=/dev/urandom of="$WORK/vol.src" bs=1048576 count=16 2>/dev/null
for v in cm-vol cr-vol; do
    if "$NBD_PROBE" -t "127.0.0.1:$PORT" put "$v" "$WORK/vol.src"; then ok "$v written over NBD"; else bad "$v written over NBD"; fi
done
expect "zpool sync" 0 c zpool sync cm cr
expect "zpool scrub -w (clean, both pools)" 0 c zpool scrub -w cm cr

nbd_check() {  # nbd_check <export> <what>
    /bin/rm -f "$WORK/vol.back"
    "$NBD_PROBE" -t "127.0.0.1:$PORT" get "$1" "$WORK/vol.back"
    if same_file "$WORK/vol.src" "$WORK/vol.back"; then ok "$2"; else bad "$2" "volume read over NBD differs"; fi
}

# --- mirror: the side ordinary reads use is damaged while it is served -----------
garbage "$DEV/m/d0.img" 4 60
nbd_check cm-vol "mirror volume reads back correctly over NBD with d0 damaged"
# What was just written may be answered from the ARC; a restart reads the disk.
stop_daemon
start_daemon "$WORK/serve.yaml"
wait_for 10 port_open "$PORT" || bad "NBD port open (restart)"
nbd_check cm-vol "mirror volume read from the damaged disk is correct"
n=$(cksum_of cm d0.img)
if [[ -n "$n" && "$n" != "0" ]]; then ok "zpool status counts CKSUM errors on d0 ($n)"; else bad "CKSUM on d0" "$(c zpool status cm)"; fi
expect "zpool status -v (mirror)" 0 c zpool status -v cm
contains "no data errors (mirror)" "errors: No known data errors"
expect "zpool scrub -w (mirror, d0 damaged)" 0 c zpool scrub -w cm
expect "zpool status after the d0 scrub" 0 c zpool status cm
contains "d0 scrub found no unrecoverable block" "with 0 errors on"
expect "zpool clear (mirror)" 0 c zpool clear cm
n=$(cksum_of cm d0.img)
if [[ "$n" == "0" ]]; then ok "zpool clear resets the counters"; else bad "counters after clear" "$(c zpool status cm)"; fi

# --- mirror: the other side; only a scrub sees it -------------------------------
garbage "$DEV/m/d1.img" 4 60
expect "zpool scrub -w (mirror, d1 damaged)" 0 c zpool scrub -w cm
expect "zpool status after the repair (mirror)" 0 c zpool status cm
if [[ "$OUT" == *"scan: scrub repaired "* && "$OUT" != *"scrub repaired 0B"* ]]; then ok "scrub repaired d1"; else bad "scrub repaired d1" "$OUT"; fi
contains "scrub found no unrecoverable block" "with 0 errors on"
n=$(cksum_of cm d1.img)
if [[ -n "$n" && "$n" != "0" ]]; then ok "CKSUM counted on d1 ($n)"; else bad "CKSUM on d1" "$OUT"; fi
nbd_check cm-vol "mirror volume still correct after the repair"
expect "zpool clear (mirror, again)" 0 c zpool clear cm
expect "second scrub (mirror)" 0 c zpool scrub -w cm
expect "zpool status after the second scrub (mirror)" 0 c zpool status cm
contains "second scrub repaired nothing (mirror)" "scan: scrub repaired 0B in "
n=$(cksum_of cm d1.img)
if [[ "$n" == "0" ]]; then ok "no CKSUM errors in the second scrub (mirror)"; else bad "clean second scrub (mirror)" "$OUT"; fi

# --- raidz1: one column device damaged while served ------------------------------
garbage "$DEV/r/d1.img" 4 60
nbd_check cr-vol "raidz1 volume reads back correctly over NBD with d1 damaged"
stop_daemon
start_daemon "$WORK/serve.yaml"
wait_for 10 port_open "$PORT" || bad "NBD port open (restart)"
nbd_check cr-vol "raidz1 volume read from the damaged disk is correct"
n=$(cksum_of cr d1.img)
if [[ -n "$n" && "$n" != "0" ]]; then ok "ordinary reads counted CKSUM errors on raidz1 d1 ($n)"; else bad "read CKSUM on raidz1 d1" "$(c zpool status cr)"; fi
expect "zpool scrub -w (raidz1)" 0 c zpool scrub -w cr
expect "zpool status after the repair (raidz1)" 0 c zpool status cr
if [[ "$OUT" == *"scan: scrub repaired "* && "$OUT" != *"scrub repaired 0B"* ]]; then ok "scrub repaired the raidz1 columns"; else bad "scrub repaired the raidz1 columns" "$OUT"; fi
contains "raidz1 scrub found no unrecoverable block" "with 0 errors on"
n=$(cksum_of cr d1.img)
if [[ -n "$n" && "$n" != "0" ]]; then ok "CKSUM counted on raidz1 d1 ($n)"; else bad "CKSUM on raidz1 d1" "$OUT"; fi
expect "zpool clear (raidz1)" 0 c zpool clear cr
expect "second scrub (raidz1)" 0 c zpool scrub -w cr
expect "zpool status after the second scrub (raidz1)" 0 c zpool status cr
contains "second scrub repaired nothing (raidz1)" "scan: scrub repaired 0B in "
contains "raidz1 has no data errors" "errors: No known data errors"
nbd_check cr-vol "raidz1 volume correct after the repair"
expect "zpool events show checksum ereports" 0 c zpool events
contains "checksum ereport" "ereport.fs.zfs.checksum"
stop_daemon

# --- raidz1 with a device missing at import: DEGRADED, data intact ------------------
mv "$DEV/r/d2.img" "$WORK/d2.away"
start_daemon "$WORK/serve.yaml"
wait_for 10 port_open "$PORT" || bad "NBD port open (degraded)"
expect "zpool status (degraded)" 0 c zpool status cr
contains "pool is DEGRADED" "DEGRADED"
nbd_check cr-vol "degraded raidz1 volume reads back correctly over NBD"
expect "zpool scrub -w (degraded)" 0 c zpool scrub -w cr
expect "zpool status after the degraded scrub" 0 c zpool status cr
contains "degraded scrub found no unrecoverable block" "with 0 errors on"
stop_daemon
mv "$WORK/d2.away" "$DEV/r/d2.img"
start_daemon "$WORK/serve.yaml"
expect "zpool status (device back)" 0 c zpool status cr
if [[ "$OUT" != *DEGRADED* ]]; then ok "pool ONLINE with the device back"; else bad "pool ONLINE with the device back" "$OUT"; fi
nbd_check cr-vol "raidz1 volume correct with the device back"
expect "scrub with the device back" 0 c zpool scrub -w cr
expect "zpool status after it" 0 c zpool status cr
contains "no errors with the device back" "with 0 errors on"
stop_daemon
case_finish
