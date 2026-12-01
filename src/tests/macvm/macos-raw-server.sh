#!/bin/bash
# macos-raw-server.sh — userzfsd as an ordinary user on a macOS guest creates
# a raidz1 pool on four blank raw disks (opened through authopen: the user
# authorizes each disk in the system dialog, the daemon never runs as root),
# makes two volumes, re-imports from the configuration and serves them
# writable: mz/lun as an iSCSI LUN (3260) and mz/nbd over NBD (10809), both
# advertised with Bonjour.  Run in Terminal in the logged-in user's session.
#
#   DEVS="/dev/rdiskA /dev/rdiskB /dev/rdiskC /dev/rdiskD" macos-raw-server.sh STAGE OUT
#   macos-raw-server.sh stop
set -uo pipefail
W=/tmp/uzm
CLI_SOCK=$W/run/u.sock
if [[ "${1:-}" == stop ]]; then
    "$W/bin/userzfs_cli" -s "$CLI_SOCK" daemon shutdown
    sleep 3
    pgrep -u "$USER" userzfsd > /dev/null && echo "userzfsd still running" || echo "SERVER-STOPPED"
    exit 0
fi
STAGE=${1:?usage: DEVS=... macos-raw-server.sh STAGE OUT}
OUT=${2:?usage: DEVS=... macos-raw-server.sh STAGE OUT}
: "${DEVS:?name the four blank disks in DEVS}"
[[ $(id -u) -ne 0 ]] || { echo "run as an ordinary user"; exit 2; }
pkill -u "$USER" userzfsd; sleep 1
rm -rf "$W"; mkdir -p "$W/run" "$W/state" "$OUT"
cp -R "$STAGE/bin" "$STAGE/lib" "$W/"
export DYLD_LIBRARY_PATH="$W/lib"
D="$W/bin/userzfsd"
c() { "$W/bin/userzfs_cli" -s "$CLI_SOCK" "$@"; }
echo "== devices (owner, mode)"
for d in $DEVS; do echo "$d $(stat -f '%Su:%Sg %Sp' "$d") $(diskutil info "$d" | awk -F: '/Disk Size/{print $2}' | cut -c1-30)"; done

# Phase 1: create the pool and the volumes.
echo "daemon: {control_socket: $CLI_SOCK, pid_file: $W/run/u.pid, state_dir: $W/state}" > "$W/create.yaml"
"$D" -c "$W/create.yaml" > "$W/create.log" 2>&1 &
sleep 2
echo "userzfsd runs as: $(ps -o user= -p "$(cat "$W/run/u.pid")")"
c zpool create -f mz raidz1 $DEVS && echo "zpool create: ok"
c zfs create -V 256M mz/lun && echo "zfs create mz/lun: ok"
c zfs create -V 64M -b 4K mz/nbd && echo "zfs create mz/nbd: ok"
c zpool status mz
c zfs list -r mz
c zpool export mz && echo "zpool export: ok"
c daemon shutdown; sleep 2

# Phase 2: import read-write from the configuration and serve.
{
    echo "daemon: {control_socket: $CLI_SOCK, pid_file: $W/run/u.pid, state_dir: $W/state}"
    echo "pools:"
    echo "  - {name: mz, devices: [$(echo $DEVS | sed 's/ /, /g')]}"
    echo "iscsi:"
    echo "  enabled: true"
    echo "  portal: {address: 0.0.0.0, port: 3260}"
    echo "  targets:"
    echo "    - iqn: iqn.2026-12.com.cetuslab.userzfs:macos"
    echo "      alias: userzfs macOS"
    echo "      luns:"
    echo "        - {lun: 0, backend: volume, volume: mz/lun}"
    echo "nbd:"
    echo "  enabled: true"
    echo "  listen: {address: 0.0.0.0, port: 10809}"
    echo "  exports:"
    echo "    - {name: nbd, backend: volume, volume: mz/nbd}"
} > "$W/u.yaml"
"$D" -c "$W/u.yaml" > "$W/d.log" 2>&1 &
sleep 3
c zpool list
c iscsi status
c nbd status
c daemon status | sed -n '/iscsi/,$p'
echo "server address: $(ipconfig getifaddr en0)"
echo SERVER-READY | tee "$OUT/server-ready.txt"
