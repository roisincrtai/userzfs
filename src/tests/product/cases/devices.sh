#!/usr/bin/env bash
# covers: DEV-001 DEV-002 DEV-003
#
# devices.sh — RAM disks and file devices for quick test pools.

source "$(dirname "$0")/../lib.sh"
trap case_cleanup EXIT

mkdir -p "$WORK/run" "$WORK/state"
SOCK="$WORK/run/userzfsd.sock"
cat > "$WORK/dev.yaml" <<EOF2
daemon:
  control_socket: $SOCK
  pid_file: $WORK/run/userzfsd.pid
  state_dir: $WORK/state
ramdisks:
  - {name: r0, size: 256M}
  - {name: r1, size: 128M, sector_size: 4096}
pools:
  - name: quick
    devices: [ram:r0, ram:r1, $WORK/vdev0.img, ram:missing]
EOF2

expect "config with ramdisks passes -t" 0 "$DAEMON" -t -c "$WORK/dev.yaml"
printf 'ramdisks:\n  - {name: "a b", size: 64M}\n' > "$WORK/bad.yaml"
expect "bad RAM disk name rejected" 1 "$DAEMON" -t -c "$WORK/bad.yaml"
printf 'ramdisks:\n  - {name: small, size: 1M}\n' > "$WORK/bad2.yaml"
expect "too-small RAM disk rejected" 1 "$DAEMON" -t -c "$WORK/bad2.yaml"

"$DAEMON" -c "$WORK/dev.yaml" > "$WORK/daemon.log" 2>&1 &
DAEMON_PID=$!
track_pid "$DAEMON_PID"
if wait_for 10 "$CLI" -s "$SOCK" daemon ping; then ok "daemon with RAM disks starts"; else bad "daemon with RAM disks starts" "$(cat "$WORK/daemon.log")"; fi

expect "ramdisk list" 0 "$CLI" -s "$SOCK" ramdisk list
contains "r0 from config" "r0"
contains "r1 from config" "r1"
contains "r0 size" "256M"
expect "ramdisk create" 0 "$CLI" -s "$SOCK" ramdisk create r2 1G
expect "ramdisk create with 4K sectors" 0 "$CLI" -s "$SOCK" ramdisk create r3 64M --sector 4096
expect "duplicate RAM disk refused" 1 "$CLI" -s "$SOCK" ramdisk create r2 1G
contains "duplicate reason" "already exists"
expect "RAM disk size must be valid" 1 "$CLI" -s "$SOCK" ramdisk create r4 12Q
expect "device probe ram:r2" 0 "$CLI" -s "$SOCK" device probe ram:r2
contains "probe reports memory, 1G" "memory  1.00G"
expect "device probe ram:r3 sector" 0 "$CLI" -s "$SOCK" --json device probe ram:r3
contains "4096-byte sectors" '"logical_sector": 4096'

expect "mkfile creates a file vdev" 0 "$CLI" -s "$SOCK" mkfile 512M "$WORK/vdev0.img"
if [[ $(wc -c < "$WORK/vdev0.img") -eq 536870912 ]]; then ok "file vdev has the requested size"; else bad "file vdev has the requested size"; fi
ALLOC=$(du -k "$WORK/vdev0.img" | cut -f1)
if (( ALLOC < 1024 )); then ok "file vdev is sparse (${ALLOC}K allocated)"; else bad "file vdev is sparse" "${ALLOC}K allocated"; fi
expect "mkfile refuses an existing file" 1 "$CLI" -s "$SOCK" mkfile 512M "$WORK/vdev0.img"
expect "device probe on the file" 0 "$CLI" -s "$SOCK" device probe "$WORK/vdev0.img"
contains "probe reports file" "file"
expect "device probe on a missing device" 1 "$CLI" -s "$SOCK" device probe ram:nope

expect "daemon status shows pool devices" 0 "$CLI" -s "$SOCK" daemon status
contains "ram:r0 available" "ram:r0"
contains "file vdev available" "vdev0.img"
contains "missing RAM disk unavailable" "unavailable"

expect "ramdisk destroy" 0 "$CLI" -s "$SOCK" ramdisk destroy r2
expect "destroy of a missing RAM disk" 1 "$CLI" -s "$SOCK" ramdisk destroy r2
expect "ramdisk list after destroy" 0 "$CLI" -s "$SOCK" ramdisk list
if [[ "$OUT" != *"r2 "* ]]; then ok "r2 is gone"; else bad "r2 is gone"; fi

kill -TERM "$DAEMON_PID"; wait "$DAEMON_PID"
case_finish
