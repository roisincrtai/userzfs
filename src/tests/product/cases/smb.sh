#!/usr/bin/env bash
# covers: SMB-001 SMB-002 SMB-003 SMB-005 SMB-007 SMB-008 SMB-010 SMB-021 SMB-027 SMB-028 SMB-029 SMB-030 SMB-031
#
# smb.sh — the SMB2/3 server in userzfsd with in-memory (mem:) shares:
# configuration, status, and a full client session driven by the
# smbprotocol Python client (tests/product/smb_client.py) when it is
# installed: every dialect, NTLMv2, signing and encryption algorithms, file,
# directory, stream, xattr, lock, notify, security and srvsvc operations,
# guest and require-encryption policies. Set SMB_PYTHON to a Python with
# smbprotocol; without one the client part is skipped. With
# SMB_MACOS_MOUNT=1 on macOS the system client is also exercised
# (mount_smbfs on the high port, cp/rsync, xattrs).

source "$(dirname "$0")/../lib.sh"
trap case_cleanup EXIT

PORT=$((20000 + RANDOM % 20000))
mkdir -p "$WORK/run" "$WORK/state"
SOCK="$WORK/run/userzfsd.sock"
HERE=$(cd "$(dirname "$0")/.." && pwd)

# The "tank" share serves a real filesystem dataset (zpl.sh covers it in depth).
mkdir -p "$WORK/dev"
echo "daemon: {control_socket: $SOCK, pid_file: $WORK/run/userzfsd.pid, state_dir: $WORK/state}" > "$WORK/mk.yaml"
"$DAEMON" -c "$WORK/mk.yaml" > "$WORK/mk.log" 2>&1 &
MK_PID=$!
track_pid "$MK_PID"
if wait_for 10 "$CLI" -s "$SOCK" daemon ping &&
   "$CLI" -s "$SOCK" mkfile 256M "$WORK/dev/tank.img" > /dev/null &&
   "$CLI" -s "$SOCK" zpool create tank "$WORK/dev/tank.img" > /dev/null &&
   "$CLI" -s "$SOCK" zfs create -o casesensitivity=mixed tank/data > /dev/null &&
   "$CLI" -s "$SOCK" zpool export tank > /dev/null; then
    ok "pool tank with filesystem tank/data made"
else
    bad "pool tank with filesystem tank/data made" "$(cat "$WORK/mk.log")"
fi
"$CLI" -s "$SOCK" daemon shutdown > /dev/null 2>&1
wait "$MK_PID" 2>/dev/null

write_config() {  # write_config <file> <port> <extra smb keys>
    cat > "$1" <<EOF
daemon:
  control_socket: $SOCK
  pid_file: $WORK/run/userzfsd.pid
  log_level: debug
  state_dir: $WORK/state
pools:
  - name: tank
    devices: [$WORK/dev/tank.img]
smb:
  enabled: true
  bonjour: false
  listen: {address: 127.0.0.1, port: $2}
  server_name: UZTEST
  min_dialect: "2.0.2"
$3
  users:
    - name: alice
      password: Secret123
    - name: bob
      nt_hash: a4f49c406510bdcab6824ee7c30fd852
  shares:
    - name: share
      dataset: mem:smbcase
      comment: memory share
    - name: ro
      dataset: mem:smbcase-ro
      readonly: true
    - name: tank
      dataset: tank/data
EOF
}

start_daemon() {  # start_daemon <config> <description>
    "$DAEMON" -c "$1" > "$WORK/daemon.log" 2>&1 &
    DAEMON_PID=$!
    track_pid "$DAEMON_PID"
    if wait_for 10 "$CLI" -s "$SOCK" daemon ping; then ok "$2"; else bad "$2" "$(cat "$WORK/daemon.log")"; fi
    wait_for 5 port_open "$PORT"
}

stop_daemon() {
    kill -TERM "$DAEMON_PID" 2>/dev/null
    wait "$DAEMON_PID" 2>/dev/null
}

# --- configuration -----------------------------------------------------------
write_config "$WORK/smb.yaml" "$PORT" ""
expect "config with smb users and mem: shares passes -t" 0 "$DAEMON" -t -c "$WORK/smb.yaml"
cat > "$WORK/bad1.yaml" <<EOF
smb:
  users:
    - name: carol
EOF
expect "user without password or nt_hash is rejected" 1 "$DAEMON" -t -c "$WORK/bad1.yaml"
contains "error names the rule" "exactly one of password and nt_hash"
cat > "$WORK/bad2.yaml" <<EOF
smb:
  users:
    - name: carol
      nt_hash: 1234
EOF
expect "malformed nt_hash is rejected" 1 "$DAEMON" -t -c "$WORK/bad2.yaml"
cat > "$WORK/bad3.yaml" <<EOF
smb:
  shares:
    - name: "a/b"
      dataset: mem:x
EOF
expect "invalid share name is rejected" 1 "$DAEMON" -t -c "$WORK/bad3.yaml"
cat > "$WORK/bad4.yaml" <<EOF
smb:
  guest_ok: maybe
EOF
expect "non-boolean guest_ok is rejected" 1 "$DAEMON" -t -c "$WORK/bad4.yaml"

# --- service status ----------------------------------------------------------
start_daemon "$WORK/smb.yaml" "daemon with SMB starts"
if port_open "$PORT"; then ok "SMB port accepts connections"; else bad "SMB port accepts connections"; fi
expect "smb status" 0 "$CLI" -s "$SOCK" smb status
contains "service running" "running"
contains "mem share online" "mem:smbcase"
contains "dataset share online" "tank/data"
if [[ "$OUT" == *"not imported"* || "$OUT" == *"not available"* ]]; then bad "dataset share has no error" "$OUT"; else ok "dataset share has no error"; fi
expect "smb status as JSON" 0 "$CLI" -s "$SOCK" --json smb status
contains "JSON has sessions" "\"sessions\""

# --- client session ----------------------------------------------------------
PY=${SMB_PYTHON:-python3}
if "$PY" -c "import smbprotocol, smbclient" 2>/dev/null; then
    expect "smbprotocol client: full session suite" 0 "$PY" -I "$HERE/smb_client.py" 127.0.0.1 "$PORT" alice Secret123
    echo "$OUT" | grep -E "^(FAIL|# smb_client)" | sed 's/^/       /'
    expect "smbprotocol client: full session suite on the dataset share tank" 0 "$PY" -I "$HERE/smb_client.py" 127.0.0.1 "$PORT" alice Secret123 tank ro
    echo "$OUT" | grep -E "^(FAIL|# smb_client)" | sed 's/^/       /'
    expect "account given by NT hash logs on" 0 "$PY" -I -c "
import uuid
from smbprotocol.connection import Connection
from smbprotocol.session import Session
c = Connection(uuid.uuid4(), '127.0.0.1', $PORT); c.connect()
s = Session(c, 'bob', 'Password'); s.connect()"
    if [[ "$(uname)" == Darwin && "${SMB_MACOS_MOUNT:-0}" == 1 ]]; then
        MNT="$WORK/mnt"
        mkdir -p "$MNT"
        if mount_smbfs "//alice:Secret123@127.0.0.1:$PORT/share" "$MNT" 2>"$WORK/mount.err"; then
            ok "mount_smbfs on the high port"
            head -c 5000000 /dev/urandom > "$WORK/blob"
            cp "$WORK/blob" "$MNT/blob" && cmp -s "$WORK/blob" "$MNT/blob" && ok "cp into the mount" || bad "cp into the mount"
            mkdir -p "$WORK/tree/sub" && echo hi > "$WORK/tree/sub/a.txt"
            rsync -a "$WORK/tree/" "$MNT/tree/" && diff -r "$WORK/tree" "$MNT/tree" >/dev/null && ok "rsync into the mount" || bad "rsync into the mount"
            xattr -w com.example.k v "$MNT/blob" && [[ "$(xattr -p com.example.k "$MNT/blob")" == v ]] && ok "xattr on the mount" || bad "xattr on the mount"
            umount "$MNT" && ok "umount" || bad "umount"
        else
            bad "mount_smbfs on the high port" "$(cat "$WORK/mount.err")"
        fi
    fi
    stop_daemon

    # Guest policy.
    write_config "$WORK/guest.yaml" "$PORT" "  guest_ok: true"
    start_daemon "$WORK/guest.yaml" "daemon with guest_ok starts"
    expect "guest and anonymous sessions" 0 "$PY" -I "$HERE/smb_client.py" 127.0.0.1 "$PORT" alice Secret123 --guest
    stop_daemon

    # Encryption required.
    write_config "$WORK/enc.yaml" "$PORT" "  require_encryption: true"
    start_daemon "$WORK/enc.yaml" "daemon with require_encryption starts"
    expect "require_encryption policy" 0 "$PY" -I "$HERE/smb_client.py" 127.0.0.1 "$PORT" alice Secret123 --encrypt
    stop_daemon
else
    echo "skip - smbprotocol not installed for $PY (set SMB_PYTHON); client checks skipped"
fi

case_finish
