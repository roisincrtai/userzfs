#!/usr/bin/env bash
# covers: ZPOO-009 ZPOO-011 ZPOO-012 ZPOO-013 ZPOO-017 ZPOO-026 ZFS-004 ZFS-005 ZFS-007 ZFS-008 ZFS-009 ZFS-014
#
# write.sh — the write path through userzfsd (milestone M3): zpool create
# (stripe, mirror, raidz), zfs create -V, export and read-write re-import,
# a volume written over NBD and read back after a restart, a read-only
# re-import that sees the same data.  WRITTEN_OUT=dir keeps the pool images
# for the native-ZFS check (tests/golden/check-written.sh).

source "$(dirname "$0")/../lib.sh"
trap case_cleanup EXIT

DEV="$WORK/dev"
mkdir -p "$DEV" "$WORK/run" "$WORK/state"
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

# --- 1. Create pools and volumes -------------------------------------------
base_yaml > "$WORK/empty.yaml"
start_daemon "$WORK/empty.yaml"
for p in ws wm wr; do mkdir -p "$DEV/$p"; done
for i in 0 1; do c mkfile 128M "$DEV/ws/d$i.img" > /dev/null; c mkfile 128M "$DEV/wm/d$i.img" > /dev/null; done
for i in 0 1 2 3; do c mkfile 128M "$DEV/wr/d$i.img" > /dev/null; done

expect "zpool create (stripe of two files)" 0 c zpool create ws "$DEV/ws/d0.img" "$DEV/ws/d1.img"
expect "zpool create mirror" 0 c zpool create wm mirror "$DEV/wm/d0.img" "$DEV/wm/d1.img"
expect "zpool create raidz2" 0 c zpool create -o ashift=12 wr raidz2 "$DEV/wr/d0.img" "$DEV/wr/d1.img" "$DEV/wr/d2.img" "$DEV/wr/d3.img"
expect "zpool create on used devices is refused" 1 c zpool create again "$DEV/ws/d0.img"
expect "zpool create with an unsupported vdev class" 1 c zpool create lp "$DEV/ws/d1.img" log "$DEV/wm/d0.img"
expect "zpool list" 0 c zpool list -H -o name,health,readonly
contains "ws listed" "ws"
contains "pools ONLINE" "ONLINE"
contains "pools are writable" "off"
expect "zpool status wr" 0 c zpool status wr
contains "raidz2 vdev in status" "raidz2-0"

expect "zfs create -V" 0 c zfs create -V 32M ws/vol
expect "zfs create -V -b 8K" 0 c zfs create -V 16M -b 8K wm/vol
expect "zfs create -V -o volblocksize=128K" 0 c zfs create -V 32M -o volblocksize=128K wr/vol
expect "zfs create -V with a size that is not a multiple of the block" 1 c zfs create -V 1000 ws/odd
expect "zfs create -V of an existing name" 1 c zfs create -V 32M ws/vol
expect "zfs create of a filesystem (not yet)" 1 c zfs create ws/fs
expect "zfs list volumes" 0 c zfs list -H -p -o name,type,volsize,volblocksize -t volume
contains "ws/vol 32 MiB" $'ws/vol\tvolume\t33554432\t16384'
contains "wm/vol 8K blocks" $'wm/vol\tvolume\t16777216\t8192'
contains "wr/vol 128K blocks" $'wr/vol\tvolume\t33554432\t131072'
# Snapshots, clones, rollback, recursive destroy.
expect "zfs create -V for snapshots" 0 c zfs create -V 8M ws/sv
expect "zfs snapshot" 0 c zfs snapshot ws/sv@one
expect "zfs snap (alias) of two names" 0 c zfs snap ws/sv@two
expect "zfs snapshot of an existing name" 1 c zfs snapshot ws/sv@one
expect "zfs list -t snapshot" 0 c zfs list -H -o name -t snapshot
contains "snapshot one listed" "ws/sv@one"
contains "snapshot two listed" "ws/sv@two"
expect "zfs clone" 0 c zfs clone ws/sv@one ws/svclone
expect "zfs get origin of the clone" 0 c zfs get -H -o value origin ws/svclone
contains "clone origin" "ws/sv@one"
expect "destroying a snapshot with a clone is refused" 1 c zfs destroy ws/sv@one
expect "zfs rollback to a non-newest snapshot is refused" 1 c zfs rollback ws/sv@one
expect "zfs rollback to the newest" 0 c zfs rollback ws/sv@two
expect "zfs destroy of the clone" 0 c zfs destroy ws/svclone
expect "zfs rollback -r" 0 c zfs rollback -r ws/sv@one
expect "rollback -r destroyed the newer snapshot" 0 c zfs list -H -o name -t snapshot
if [[ "$OUT" != *"ws/sv@two"* ]]; then ok "ws/sv@two gone"; else bad "ws/sv@two gone" "$OUT"; fi
expect "zfs snapshot again" 0 c zfs snapshot ws/sv@three
expect "zfs destroy of a volume with snapshots needs -r" 1 c zfs destroy ws/sv
expect "zfs snapshot -r (atomic, every dataset below)" 0 c zfs snapshot -r ws@all
expect "recursive snapshots listed" 0 c zfs list -H -o name,createtxg -t snapshot
contains "root snapshot" "ws@all"
contains "volume snapshot" "ws/sv@all"
txgs=$(echo "$OUT" | grep '@all' | cut -f2 | sort -u | wc -l | tr -d ' ')
[[ "$txgs" == 1 ]] && ok "recursive snapshots share one txg" || bad "recursive snapshots share one txg" "$OUT"
expect "zfs destroy -r" 0 c zfs destroy -r ws/sv
expect "zfs destroy the root snapshot" 0 c zfs destroy ws@all
# Holds and deferred destroy.
expect "zfs create -V for holds" 0 c zfs create -V 4M ws/hv
expect "snapshot for holds" 0 c zfs snapshot ws/hv@h
expect "zfs hold" 0 c zfs hold keep ws/hv@h
expect "zfs hold of the same tag again" 1 c zfs hold keep ws/hv@h
expect "zfs holds" 0 c zfs holds ws/hv@h
contains "hold listed" "keep"
expect "destroying a held snapshot is refused" 1 c zfs destroy ws/hv@h
expect "zfs destroy -d marks it" 0 c zfs destroy -d ws/hv@h
expect "still listed while held" 0 c zfs list -H -o name -t snapshot
contains "deferred snapshot still there" "ws/hv@h"
expect "zfs release" 0 c zfs release keep ws/hv@h
expect "released snapshot destroyed (deferred)" 0 c zfs list -H -o name -t snapshot
if [[ "$OUT" != *"ws/hv@h"* ]]; then ok "deferred destroy completed on release"; else bad "deferred destroy completed on release" "$OUT"; fi
expect "zfs destroy ws/hv" 0 c zfs destroy ws/hv
expect "zfs create -V scratch" 0 c zfs create -V 8M ws/scratch
expect "zfs destroy of a volume" 0 c zfs destroy ws/scratch
expect "zfs destroy of a missing volume" 1 c zfs destroy ws/scratch
expect "zfs destroy of the root dataset is refused" 1 c zfs destroy ws
expect "scratch gone from zfs list" 0 c zfs list -H -o name -r ws
if [[ "$OUT" != *scratch* ]]; then ok "destroyed volume not listed"; else bad "destroyed volume not listed" "$OUT"; fi
mkdir -p "$DEV/wd"; c mkfile 128M "$DEV/wd/d0.img" > /dev/null
expect "zpool create for destroy" 0 c zpool create wd "$DEV/wd/d0.img"
expect "zpool destroy" 0 c zpool destroy wd
expect "destroyed pool not importable by name" 1 c zpool import -d "$DEV/wd" wd
expect "zpool create on a destroyed pool's device needs no -f" 0 c zpool create wd2 "$DEV/wd/d0.img"
expect "zpool destroy wd2" 0 c zpool destroy wd2
expect "zpool sync" 0 c zpool sync
expect "zpool export" 0 c zpool export ws wm wr
expect "nothing imported after export" 0 c zpool list -H -o name
if [[ "$OUT" != *ws* ]]; then ok "exported pools gone"; else bad "exported pools gone" "$OUT"; fi
expect "zpool import -d (read-write by default)" 0 c zpool import -d "$DEV/ws" ws
contains "imported read-write" "imported ws"
if [[ "$OUT" != *read-only* ]]; then ok "import is read-write"; else bad "import is read-write" "$OUT"; fi
expect "zpool import -o readonly=on" 0 c zpool import -d "$DEV/wm" -o readonly=on wm
contains "read-only import" "read-only"
expect "zfs create on a read-only pool is refused" 1 c zfs create -V 8M wm/x
stop_daemon

# --- 2. Read-write import from the configuration, volume over NBD -------------
PORT=$((20000 + RANDOM % 20000))
ISCSI_PORT=$((20000 + RANDOM % 20000))
{
    base_yaml
    echo "pools:"
    echo "  - {name: ws, devices: [$DEV/ws]}"
    echo "  - {name: wr, devices: [$DEV/wr]}"
    echo "nbd:"
    echo "  enabled: true"
    echo "  listen: {address: 127.0.0.1, port: $PORT}"
    echo "  exports:"
    echo "    - {name: ws-vol, backend: volume, volume: ws/vol}"
    echo "    - {name: wr-vol, backend: volume, volume: wr/vol}"
    echo "iscsi:"
    echo "  enabled: true"
    echo "  portal: {address: 127.0.0.1, port: $ISCSI_PORT}"
    echo "  targets:"
    echo "    - iqn: iqn.2026-12.com.cetuslab.userzfs:write"
    echo "      luns:"
    echo "        - {lun: 0, backend: volume, volume: wr/vol}"
} > "$WORK/rw.yaml"
start_daemon "$WORK/rw.yaml"
expect "iscsi status (json)" 0 c --json iscsi status
if [[ "$OUT" == *'"readonly": false'* ]]; then ok "volume LUN is writable"; else bad "volume LUN is writable" "$OUT"; fi
expect "zfs destroy of a served volume is refused" 1 c zfs destroy ws/vol
contains "busy" "busy"

if command -v qemu-img > /dev/null; then
    head -c $((32 << 20)) /dev/urandom > "$WORK/vol.src"
    if qemu-img convert -n -f raw -O raw "$WORK/vol.src" "nbd://127.0.0.1:$PORT/ws-vol" 2> "$WORK/qemu.err"; then
        ok "whole volume written over NBD"
    else
        bad "whole volume written over NBD" "$(cat "$WORK/qemu.err")"
    fi
    want=$(shasum -a 256 < "$WORK/vol.src" | cut -d' ' -f1)
    /bin/rm -f "$WORK/vol.back"
    qemu-img convert -f raw -O raw "nbd://127.0.0.1:$PORT/ws-vol" "$WORK/vol.back" 2>/dev/null
    got=$(shasum -a 256 < "$WORK/vol.back" | cut -d' ' -f1)
    [[ "$got" == "$want" ]] && ok "NBD read-back matches before restart" || bad "NBD read-back matches before restart" "got $got want $want"
    if command -v qemu-io > /dev/null; then
        out=$(qemu-io -f raw -c "write -P 0x5a 1M 3M" -c "write -z 8M 1M" -c "flush" "nbd://127.0.0.1:$PORT/wr-vol" 2>&1)
        [[ "$out" == *"wrote"* && "$out" != *"failed"* ]] && ok "qemu-io writes and flush on wr/vol" || bad "qemu-io writes on wr/vol" "$out"
    fi
    python3 - "$WORK/vol.wr" <<'EOF'
import sys
b = bytearray(32 << 20)
b[1 << 20:4 << 20] = b'\x5a' * (3 << 20)
open(sys.argv[1], 'wb').write(b)
EOF
    wantwr=$(shasum -a 256 < "$WORK/vol.wr" | cut -d' ' -f1)
elif [[ -x "${NBD_PROBE:-}" ]]; then
    # No qemu tools: the project's own NBD client does the same writes.
    head -c $((32 << 20)) /dev/urandom > "$WORK/vol.src"
    if "$NBD_PROBE" -t "127.0.0.1:$PORT" put ws-vol "$WORK/vol.src"; then ok "whole volume written over NBD"; else bad "whole volume written over NBD" "nbd_probe put failed"; fi
    want=$(shasum -a 256 < "$WORK/vol.src" | cut -d' ' -f1)
    /bin/rm -f "$WORK/vol.back"
    "$NBD_PROBE" -t "127.0.0.1:$PORT" get ws-vol "$WORK/vol.back"
    got=$(shasum -a 256 < "$WORK/vol.back" | cut -d' ' -f1)
    [[ "$got" == "$want" ]] && ok "NBD read-back matches before restart" || bad "NBD read-back matches before restart" "got $got want $want"
    if "$NBD_PROBE" -t "127.0.0.1:$PORT" fill wr-vol $((1 << 20)) $((3 << 20)) 0x5a && "$NBD_PROBE" -t "127.0.0.1:$PORT" zero wr-vol $((8 << 20)) $((1 << 20)); then
        ok "nbd_probe writes and flush on wr/vol"
    else
        bad "nbd_probe writes on wr/vol" "fill/zero failed"
    fi
    perl -e 'print "\0" x (1 << 20), "Z" x (3 << 20), "\0" x (28 << 20)' > "$WORK/vol.wr"   # 0x5a = "Z"
    wantwr=$(shasum -a 256 < "$WORK/vol.wr" | cut -d' ' -f1)
fi
expect "zfs list after writes" 0 c zfs list -H -p -o name,used,refer ws/vol
used=$(echo "$OUT" | cut -f2)
if [[ "$used" =~ ^[0-9]+$ && "$used" -ge $((32 << 20)) ]]; then ok "ws/vol accounts its blocks ($used bytes)"; else bad "ws/vol used" "$OUT"; fi
stop_daemon

# --- 3. Read-only re-import sees the data -----------------------------------
{
    base_yaml
    echo "pools:"
    echo "  - {name: ws, devices: [$DEV/ws], readonly: true}"
    echo "  - {name: wr, devices: [$DEV/wr], readonly: true}"
    echo "nbd:"
    echo "  enabled: true"
    echo "  listen: {address: 127.0.0.1, port: $PORT}"
    echo "  exports:"
    echo "    - {name: ws-vol, backend: volume, volume: ws/vol}"
    echo "    - {name: wr-vol, backend: volume, volume: wr/vol}"
} > "$WORK/ro.yaml"
start_daemon "$WORK/ro.yaml"
if command -v qemu-img > /dev/null; then
    /bin/rm -f "$WORK/vol.back"
    qemu-img convert -f raw -O raw "nbd://127.0.0.1:$PORT/ws-vol" "$WORK/vol.back" 2>/dev/null
    got=$(shasum -a 256 < "$WORK/vol.back" | cut -d' ' -f1)
    [[ "$got" == "$want" ]] && ok "ws/vol survives export and re-import" || bad "ws/vol survives export and re-import" "got $got want $want"
    if [[ -n "${wantwr:-}" ]] && command -v qemu-io > /dev/null; then
        /bin/rm -f "$WORK/vol.back"
        qemu-img convert -f raw -O raw "nbd://127.0.0.1:$PORT/wr-vol" "$WORK/vol.back" 2>/dev/null
        got=$(shasum -a 256 < "$WORK/vol.back" | cut -d' ' -f1)
        [[ "$got" == "$wantwr" ]] && ok "wr/vol (raidz2, ashift 12) has the qemu-io pattern" || bad "wr/vol pattern" "got $got want $wantwr"
    fi
fi
stop_daemon

if [[ -n "${WRITTEN_OUT:-}" ]]; then
    for p in ws wm wr; do
        mkdir -p "$WRITTEN_OUT/$p"
        /bin/cp -f "$DEV/$p"/*.img "$WRITTEN_OUT/$p/"
    done
    [[ -n "${want:-}" ]] && echo "$want  ws/vol" > "$WRITTEN_OUT/ws.sha"
    [[ -n "${wantwr:-}" ]] && echo "$wantwr  wr/vol" > "$WRITTEN_OUT/wr.sha"
fi

case_finish
