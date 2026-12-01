#!/usr/bin/env bash
# covers: NBD-001 NBD-002 NBD-003 NBD-004 NBD-005 NBD-006 NBD-007 NBD-008 NBD-009 NBD-010
#
# nbd.sh — the NBD server in userzfsd: negotiation, every transmission
# command in simple, structured and extended modes, read-only exports, the
# unix socket listener, status reporting, and standard clients if installed.

source "$(dirname "$0")/../lib.sh"
trap case_cleanup EXIT

if [[ -z "${NBD_PROBE:-}" || ! -x "$NBD_PROBE" ]]; then
    bad "nbd_probe available" "NBD_PROBE is not set (run through ctest)"
    case_finish
    exit 1
fi

PORT=$((20000 + RANDOM % 20000))
mkdir -p "$WORK/run" "$WORK/state"
SOCK="$WORK/run/userzfsd.sock"
NBDSOCK="$WORK/run/nbd.sock"

cat > "$WORK/nbd.yaml" <<EOF
daemon:
  control_socket: $SOCK
  pid_file: $WORK/run/userzfsd.pid
  log_level: debug
  state_dir: $WORK/state
nbd:
  enabled: true
  listen: {address: 127.0.0.1, port: $PORT}
  unix_socket: $NBDSOCK
  exports:
    - name: ram0
      description: memory export
      backend: ram
      size: 64M
    - name: file0
      backend: file
      path: $WORK/state/disks/file0.img
      size: 32M
      block_size: 4096
    - name: ro0
      backend: ram
      size: 8M
      readonly: true
    - name: vol0
      backend: volume
      volume: tank/vols/v0
EOF

expect "config with an nbd section passes -t" 0 "$DAEMON" -t -c "$WORK/nbd.yaml"
"$DAEMON" -c "$WORK/nbd.yaml" > "$WORK/daemon.log" 2>&1 &
DAEMON_PID=$!
track_pid "$DAEMON_PID"
if wait_for 10 "$CLI" -s "$SOCK" daemon ping; then ok "daemon with NBD starts"; else bad "daemon with NBD starts" "$(cat "$WORK/daemon.log")"; fi

T="127.0.0.1:$PORT"
expect "LIST shows the online exports" 0 "$NBD_PROBE" -t "$T" list
contains "ram0 listed" "ram0"
contains "file0 listed" "file0"
if [[ "$OUT" != *vol0* ]]; then ok "offline volume export not listed"; else bad "offline volume export not listed"; fi
expect "INFO on ram0" 0 "$NBD_PROBE" -t "$T" info ram0
contains "ram0 size" "size 67108864"
expect "GO on an unknown export" 0 "$NBD_PROBE" -t "$T" expect-unknown nope
expect "STARTTLS refused" 0 "$NBD_PROBE" -t "$T" expect-no-tls

expect "selftest: simple replies (ram)" 0 "$NBD_PROBE" -t "$T" selftest ram0 --simple
expect "selftest: structured replies (ram)" 0 "$NBD_PROBE" -t "$T" selftest ram0
expect "selftest: extended headers (ram)" 0 "$NBD_PROBE" -t "$T" selftest ram0 --extended
expect "selftest: EXPORT_NAME negotiation" 0 "$NBD_PROBE" -t "$T" selftest ram0 --export-name
expect "selftest: file export" 0 "$NBD_PROBE" -t "$T" selftest file0
expect "selftest: file export, extended" 0 "$NBD_PROBE" -t "$T" selftest file0 --extended
expect "selftest: read-only export" 0 "$NBD_PROBE" -t "$T" selftest ro0 --readonly
expect "selftest over the unix socket" 0 "$NBD_PROBE" -u "$NBDSOCK" selftest ram0

if [[ -f "$WORK/state/disks/file0.img" ]] && [[ $(wc -c < "$WORK/state/disks/file0.img") -eq 33554432 ]]; then
    ok "file export created with configured size"
else
    bad "file export created with configured size"
fi

expect "userzfs_cli nbd status" 0 "$CLI" -s "$SOCK" nbd status
contains "status shows ram0 online" "ram0"
contains "status shows unix socket" "$NBDSOCK"
contains "status shows volume export offline" "is not imported"
expect "daemon status lists nbd" 0 "$CLI" -s "$SOCK" daemon status
contains "nbd running" "running on 127.0.0.1:$PORT"

# Standard clients, when installed, check interoperability independently.
if command -v nbdinfo >/dev/null 2>&1; then
    expect "nbdinfo reads export size" 0 nbdinfo --size "nbd://127.0.0.1:$PORT/ram0"
    contains "nbdinfo size" "67108864"
else
    echo "# nbdinfo not installed; skipping"
fi
if command -v qemu-img >/dev/null 2>&1; then
    expect "qemu-img info over NBD" 0 qemu-img info "nbd://127.0.0.1:$PORT/file0"
    contains "qemu-img virtual size" "32 MiB"
    # Data written and read back by an independent client.
    dd if=/dev/urandom of="$WORK/src.raw" bs=1048576 count=64 2>/dev/null
    expect "qemu-img writes 64 MiB over NBD" 0 qemu-img convert -n -f raw -O raw "$WORK/src.raw" "nbd://127.0.0.1:$PORT/ram0"
    expect "qemu-img reads it back over NBD" 0 qemu-img convert -f raw -O raw "nbd://127.0.0.1:$PORT/ram0" "$WORK/back.raw"
    if cmp -s "$WORK/src.raw" "$WORK/back.raw"; then ok "data written by qemu-img reads back identically"; else bad "data written by qemu-img reads back identically"; fi
else
    echo "# qemu-img not installed; skipping"
fi

kill -TERM "$DAEMON_PID"
wait "$DAEMON_PID"
rc=$?
if [[ $rc -eq 0 ]]; then ok "daemon with NBD stops cleanly"; else bad "daemon with NBD stops cleanly" "exit $rc"; fi
if [[ ! -e "$NBDSOCK" ]]; then ok "nbd unix socket removed"; else bad "nbd unix socket removed"; fi

case_finish
