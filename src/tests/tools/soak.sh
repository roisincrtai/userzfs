#!/usr/bin/env bash
# soak.sh — long-running userzfsd soak test: a mirror and a raidz1 pool on
# files export volumes over NBD; for MINUTES the volumes take continuous
# writes, snapshots are taken and destroyed, scrubs run, and the daemon's
# resident set size is sampled.  Prints the RSS curve (CSV) and fails when
# the RSS of the last quarter exceeds the first sample after warm-up by more
# than LIMIT_MB (default 64).  zfs_arc_max is ARC_MAX (default 32 MiB).
#
#   soak.sh BUILD_DIR MINUTES [CSV_OUT]
set -u
BUILD=$(cd "${1:?usage: soak.sh BUILD_DIR MINUTES [CSV_OUT]}" && pwd)
MINUTES=${2:?usage: soak.sh BUILD_DIR MINUTES [CSV_OUT]}
CSV=${3:-$BUILD/soak-rss.csv}
LIMIT_MB=${LIMIT_MB:-64}
# The ARC is held small so that its growth to zfs_arc_max is not taken for a leak.
ARC_MAX=${ARC_MAX:-33554432}
DAEMON=$BUILD/userzfs/bin/userzfsd
CLI=$BUILD/userzfs/bin/userzfs_cli
PROBE=$BUILD/tests/nbd_probe
WORK=$(mktemp -d "${TMPDIR:-/tmp}/uzfs-soak.XXXXXX")
DEV=$WORK/dev
mkdir -p "$DEV/m" "$DEV/r" "$WORK/run" "$WORK/state"
SOCK=$WORK/run/u.sock
PORT=$((20000 + RANDOM % 20000))
c() { "$CLI" -s "$SOCK" "$@" > /dev/null 2>&1; }
cleanup() {
    "$CLI" -s "$SOCK" daemon shutdown > /dev/null 2>&1
    [[ -n "${DPID:-}" ]] && wait "$DPID" 2>/dev/null
    rm -rf "$WORK"
}
trap cleanup EXIT
base() { echo "daemon: {control_socket: $SOCK, pid_file: $WORK/run/u.pid, state_dir: $WORK/state}"; }
start() {
    "$DAEMON" -c "$1" > "$WORK/daemon.log" 2>&1 &
    DPID=$!
    for _ in $(seq 1 150); do "$CLI" -s "$SOCK" daemon ping > /dev/null 2>&1 && return 0; sleep 0.1; done
    echo "userzfsd did not start"; exit 2
}
rss_kb() { ps -o rss= -p "$DPID" | tr -d ' '; }

base > "$WORK/empty.yaml"
start "$WORK/empty.yaml"
for i in 0 1; do c mkfile 512M "$DEV/m/d$i.img"; done
for i in 0 1 2; do c mkfile 512M "$DEV/r/d$i.img"; done
c zpool create sm mirror "$DEV/m/d0.img" "$DEV/m/d1.img" || { echo "create sm failed"; exit 2; }
c zpool create sr raidz1 "$DEV/r/d0.img" "$DEV/r/d1.img" "$DEV/r/d2.img" || { echo "create sr failed"; exit 2; }
c zfs create -s -V 128M sm/vol
c zfs create -s -V 128M -b 8K sr/vol
"$CLI" -s "$SOCK" daemon shutdown > /dev/null 2>&1; wait "$DPID"
{
    base
    echo "tunables: {zfs_arc_max: $ARC_MAX}"
    echo "pools:"
    echo "  - {name: sm, devices: [$DEV/m]}"
    echo "  - {name: sr, devices: [$DEV/r]}"
    echo "nbd:"
    echo "  enabled: true"
    echo "  listen: {address: 127.0.0.1, port: $PORT}"
    echo "  exports:"
    echo "    - {name: sm-vol, backend: volume, volume: sm/vol}"
    echo "    - {name: sr-vol, backend: volume, volume: sr/vol}"
} > "$WORK/serve.yaml"
start "$WORK/serve.yaml"

echo "seconds,rss_kb,writes,snapshots,scrubs" > "$CSV"
t0=$SECONDS
end=$((t0 + MINUTES * 60))
writes=0; snaps=0; scrubs=0; next_sample=$t0; snapno=0
vol=$((128 << 20))
while (( SECONDS < end )); do
    for v in sm-vol sr-vol; do
        off=$(( (RANDOM * 32768 + RANDOM) % (vol / 65536) * 65536 ))
        len=$(( (1 + RANDOM % 16) * 65536 ))
        (( off + len > vol )) && len=$((vol - off))
        "$PROBE" -t "127.0.0.1:$PORT" fill "$v" "$off" "$len" $((RANDOM % 256)) > /dev/null 2>&1 && writes=$((writes + 1))
    done
    if (( writes % 40 == 0 )); then
        snapno=$((snapno + 1))
        c zfs snapshot "sm/vol@k$snapno" && snaps=$((snaps + 1))
        c zfs snapshot "sr/vol@k$snapno" && snaps=$((snaps + 1))
        old=$((snapno - 4))
        if (( old > 0 )); then c zfs destroy "sm/vol@k$old"; c zfs destroy "sr/vol@k$old"; fi
    fi
    if (( writes % 400 == 0 )); then
        c zpool scrub sm; c zpool scrub sr; scrubs=$((scrubs + 2))
    fi
    if (( SECONDS >= next_sample )); then
        echo "$((SECONDS - t0)),$(rss_kb),$writes,$snaps,$scrubs" >> "$CSV"
        next_sample=$((SECONDS + 10))
    fi
done
c zpool scrub -w sm sr
echo "$((SECONDS - t0)),$(rss_kb),$writes,$snaps,$scrubs" >> "$CSV"
cat "$CSV"

# Growth: mean RSS of the last quarter against the first sample after a
# fifth of the run (caches warm up first).
awk -F, -v limit="$LIMIT_MB" 'NR > 1 { t[n] = $1; r[n] = $2; n++ }
END {
    if (n < 4) { print "too few samples"; exit 0 }
    w = int(n / 5); base = r[w]
    s = 0; k = 0; for (i = int(3 * n / 4); i < n; i++) { s += r[i]; k++ }
    last = s / k; grow = (last - base) / 1024
    printf "RSS after warm-up %.1f MB, mean of last quarter %.1f MB, growth %.1f MB (limit %d MB)\n", base / 1024, last / 1024, grow, limit
    exit (grow > limit) ? 1 : 0
}' "$CSV"
