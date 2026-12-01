#!/usr/bin/env bash
# covers: NBD-012 ISCS-007
#
# volumes.sh — ZFS volumes served read-only (milestone M2): every volume of
# the golden pools (made by stock OpenZFS) exported over NBD reads back with
# the SHA-256 native ZFS recorded; writes are refused; a volume LUN comes
# online in the iSCSI target with the volume's size; a pool whose volumes are
# being served cannot be exported.

source "$(dirname "$0")/../lib.sh"
trap case_cleanup EXIT

if [[ -z "${GOLDEN_UNPACK:-}" || ! -x "$GOLDEN_UNPACK" || ! -d "${GOLDEN_POOLS:-}" ]]; then
    bad "golden tools available" "GOLDEN_UNPACK / GOLDEN_POOLS not set"
    case_finish
    exit 1
fi
if ! command -v qemu-img > /dev/null; then
    echo "# qemu-img not installed; skipping"
    case_finish
    exit 0
fi

IMG="$WORK/img"
POOLS=(g-single g-mirror g-raidz1 g-raidz2 g-raidz3 g-stripe g-v28)
for p in "${POOLS[@]}"; do "$GOLDEN_UNPACK" "$GOLDEN_POOLS/$p" "$IMG/$p" > /dev/null || bad "unpack $p"; done

# One NBD export per golden volume, named after it ("/" -> "-").
PORT=$((20000 + RANDOM % 20000))
ISCSI_PORT=$((20000 + RANDOM % 20000))
mkdir -p "$WORK/run" "$WORK/state"
SOCK="$WORK/run/u.sock"
{
    echo "daemon: {control_socket: $SOCK, pid_file: $WORK/run/u.pid, state_dir: $WORK/state}"
    echo "pools:"
    for p in "${POOLS[@]}"; do echo "  - {name: $p, devices: [$IMG/$p], readonly: true}"; done
    echo "nbd:"
    echo "  enabled: true"
    echo "  listen: {address: 127.0.0.1, port: $PORT}"
    echo "  exports:"
    for p in "${POOLS[@]}"; do
        while read -r sum vol; do
            [[ -n "$vol" ]] && echo "    - {name: ${vol//\//-}, backend: volume, volume: $vol}"
        done < "$GOLDEN_POOLS/$p/volumes.sha256"
    done
    echo "    - {name: missing, backend: volume, volume: g-nope/vol}"
    echo "iscsi:"
    echo "  enabled: true"
    echo "  portal: {address: 127.0.0.1, port: $ISCSI_PORT}"
    echo "  targets:"
    echo "    - iqn: iqn.2026-12.com.cetuslab.userzfs:golden"
    echo "      luns:"
    echo "        - {lun: 0, backend: volume, volume: g-raidz1/vol}"
    echo "        - {lun: 1, backend: volume, volume: g-single/vol-zstd, block_size: 4096}"
} > "$WORK/u.yaml"
"$DAEMON" -c "$WORK/u.yaml" > "$WORK/daemon.log" 2>&1 &
DAEMON_PID=$!
track_pid "$DAEMON_PID"
wait_for 15 "$CLI" -s "$SOCK" daemon ping || bad "daemon started" "$(tail -20 "$WORK/daemon.log")"
c() { "$CLI" -s "$SOCK" "$@"; }

expect "nbd status" 0 c nbd status
contains "unknown pool reported" "g-nope"
for p in "${POOLS[@]}"; do
    while read -r sum vol; do
        [[ -z "$vol" ]] && continue
        name=${vol//\//-}
        /bin/rm -f "$WORK/vol.raw"
        qemu-img convert -f raw -O raw "nbd://127.0.0.1:$PORT/$name" "$WORK/vol.raw" 2>/dev/null
        got=$(shasum -a 256 < "$WORK/vol.raw" | cut -d' ' -f1)
        if [[ "$got" == "$sum" ]]; then ok "NBD $vol matches native SHA-256"
        else bad "NBD $vol matches native SHA-256" "got $got want $sum"; fi
    done < "$GOLDEN_POOLS/$p/volumes.sha256"
done

if command -v qemu-io > /dev/null; then
    out=$(qemu-io -f raw -c "write -P 0xaa 0 4096" "nbd://127.0.0.1:$PORT/g-raidz1-vol" 2>&1)
    if [[ "$out" == *"failed"* || "$out" == *"read-only"* || "$out" == *"ermission"* || "$out" == *"not permitted"* ]]; then
        ok "NBD write to a volume export is refused"
    else
        bad "NBD write to a volume export is refused" "$out"
    fi
fi
expect "qemu-img info reports the volume size" 0 qemu-img info -f raw "nbd://127.0.0.1:$PORT/g-single-vol-lba"
contains "volume size 8 MiB" "8 MiB"

expect "iscsi status" 0 c iscsi status
contains "volume LUN online" "online"
expect "iscsi status (json)" 0 c --json iscsi status
if [[ "$OUT" == *'"size": 2097152'* ]]; then ok "LUN 0 has the volume's size (2 MiB)"; else bad "LUN 0 has the volume's size" "$OUT"; fi
if [[ "$OUT" == *'"block_size": 4096'* ]]; then ok "LUN 1 uses its configured 4096-byte blocks"; else bad "LUN 1 block size" "$OUT"; fi
if [[ "$OUT" == *'"readonly": true'* ]]; then ok "volume LUNs are read-only"; else bad "volume LUNs are read-only" "$OUT"; fi

expect "pool with served volumes cannot be exported" 1 c zpool export g-raidz1
contains "busy" "busy"

expect "daemon shutdown" 0 c daemon shutdown
wait_for 10 bash -c "! kill -0 $DAEMON_PID 2>/dev/null" && ok "daemon stopped" || bad "daemon stopped"

case_finish
