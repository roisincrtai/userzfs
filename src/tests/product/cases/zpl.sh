#!/usr/bin/env bash
# covers: ZFS-019 ZFS-020 ZFS-021 FILE-001 FILE-002 FILE-003 FILE-004 FILE-005 SMB-011 PROP-025 PROP-026 PROP-027 PROP-047 PROP-051
#
# zpl.sh — filesystems (milestone M7) through userzfsd: zfs create of
# filesystems (-p, -o casesensitivity, recordsize, dnodesize), destroy, an
# SMB share of a real dataset driven by the smbprotocol client suite
# (tests/product/smb_client.py; SMB_PYTHON = a Python with smbprotocol),
# a snapshot served read-only as a share and under .zfs/snapshot, security
# descriptors stored as NFSv4 ACLs with FUIDs, and after export the
# filesystem invariants checked by mkpool --fs-manifest (MKPOOL, or found
# next to the daemon's build tree).

source "$(dirname "$0")/../lib.sh"
trap case_cleanup EXIT

DEV="$WORK/dev"
mkdir -p "$DEV" "$WORK/run" "$WORK/state"
SOCK="$WORK/run/u.sock"
HERE=$(cd "$(dirname "$0")/.." && pwd)
PORT=$((20000 + RANDOM % 20000))
c() { "$CLI" -s "$SOCK" "$@"; }

start_daemon() {   # start_daemon <yaml> <description>
    "$DAEMON" -c "$1" > "$WORK/daemon.log" 2>&1 &
    DAEMON_PID=$!
    track_pid "$DAEMON_PID"
    if wait_for 15 "$CLI" -s "$SOCK" daemon ping; then ok "$2"; else bad "$2" "$(tail -20 "$WORK/daemon.log")"; fi
}
stop_daemon() {
    expect "daemon shutdown" 0 c daemon shutdown
    wait_for 20 bash -c "! kill -0 $DAEMON_PID 2>/dev/null" && ok "daemon stopped" || bad "daemon stopped"
}
base_yaml() { echo "daemon: {control_socket: $SOCK, pid_file: $WORK/run/u.pid, state_dir: $WORK/state, log_level: debug}"; }

# --- 1. zfs create / destroy of filesystems ---------------------------------
base_yaml > "$WORK/empty.yaml"
start_daemon "$WORK/empty.yaml" "daemon starts"
c mkfile 512M "$DEV/zt.img" > /dev/null
expect "zpool create" 0 c zpool create zt "$DEV/zt.img"
expect "zfs create of a filesystem" 0 c zfs create zt/plain
expect "zfs create -o casesensitivity=mixed -o recordsize=64K" 0 c zfs create -o casesensitivity=mixed -o recordsize=64K zt/data
expect "zfs create without -p and a missing parent fails" 1 c zfs create zt/x/y/z
expect "zfs create -p creates the parents" 0 c zfs create -p zt/x/y/z
expect "zfs create of an existing filesystem fails" 1 c zfs create zt/plain
expect "zfs create -o casesensitivity=bogus fails" 1 c zfs create -o casesensitivity=bogus zt/bad
expect "zpool upgrade (large_dnode, userobj_accounting, project_quota)" 0 c zpool upgrade zt
expect "zfs create -o dnodesize=auto after the upgrade" 0 c zfs create -o dnodesize=auto -o casesensitivity=mixed zt/dn
expect "zfs list filesystems" 0 c zfs list -H -o name,type -t filesystem
for f in zt zt/plain zt/data zt/x zt/x/y zt/x/y/z zt/dn; do contains "$f listed" "$f"$'\t'"filesystem"; done
expect "zfs destroy of a filesystem with children fails" 1 c zfs destroy zt/x/y
expect "zfs destroy of a leaf filesystem" 0 c zfs destroy zt/x/y/z
expect "zfs destroy of its parent" 0 c zfs destroy zt/x/y
expect "zfs get casesensitivity,normalization,utf8only,version" 0 c zfs get -H -o property,value casesensitivity,normalization,utf8only,version zt/data
contains "casesensitivity reported" $'casesensitivity\tmixed'
contains "version reported" $'version\t5'
expect "zfs set userquota@1000 and groupobjquota@50" 0 c zfs set userquota@1000=1M groupobjquota@50=10 zt/data
expect "zfs get userquota@1000" 0 c zfs get -H -p -o value userquota@1000 zt/data
contains "user quota stored" "1048576"
expect "zfs set userquota@1000=none" 0 c zfs set userquota@1000=none zt/data
expect "zfs get userused@0" 0 c zfs get -H -p -o value userused@0 zt/data
expect "zfs snapshot of a filesystem" 0 c zfs snapshot zt/data@empty
expect "zpool export" 0 c zpool export zt
stop_daemon

# --- 2. SMB shares of the datasets ------------------------------------------
cat > "$WORK/smb.yaml" <<EOF
$(base_yaml)
pools:
  - name: zt
    devices: [$DEV/zt.img]
smb:
  enabled: true
  bonjour: false
  listen: {address: 127.0.0.1, port: $PORT}
  server_name: UZZPL
  min_dialect: "2.0.2"
  users:
    - name: alice
      password: Secret123
  shares:
    - name: data
      dataset: zt/data
    - name: dn
      dataset: zt/dn
    - name: snap
      dataset: zt/data@empty
    - name: ro
      dataset: zt/plain
      readonly: true
EOF
start_daemon "$WORK/smb.yaml" "daemon with dataset shares starts"
wait_for 5 port_open "$PORT"
expect "smb status" 0 c smb status
contains "dataset share online" "zt/data"
if [[ "$OUT" == *"not available"* || "$OUT" == *"cannot"* ]]; then bad "every share online" "$OUT"; else ok "every share online"; fi

PY=${SMB_PYTHON:-python3}
if "$PY" -c "import smbprotocol, smbclient" 2>/dev/null; then
    expect "smbprotocol suite on a ZFS dataset share" 0 "$PY" -I "$HERE/smb_client.py" 127.0.0.1 "$PORT" alice Secret123 data ro
    echo "$OUT" | grep -E "^(FAIL|# smb_client)" | sed 's/^/       /'
    expect "smbprotocol suite on a share with 1K dnodes" 0 "$PY" -I "$HERE/smb_client.py" 127.0.0.1 "$PORT" alice Secret123 dn snap
    echo "$OUT" | grep -E "^(FAIL|# smb_client)" | sed 's/^/       /'
    # A file written over SMB, a snapshot, then the snapshot's view.
    expect "file, snapshot and .zfs/snapshot over SMB" 0 "$PY" -I - 127.0.0.1 "$PORT" "$CLI" "$SOCK" <<'PYEOF'
import subprocess, sys, smbclient
host, port, cli, sock = sys.argv[1], int(sys.argv[2]), sys.argv[3], sys.argv[4]
smbclient.register_session(host, username="alice", password="Secret123", port=port)
K = {"port": port}
root = r"\\%s\data" % host
with smbclient.open_file(root + r"\kept.txt", mode="w", **K) as f:
    f.write("before the snapshot\n")
subprocess.run([cli, "-s", sock, "zfs", "snapshot", "zt/data@s2"], check=True, capture_output=True)
with smbclient.open_file(root + r"\kept.txt", mode="w", **K) as f:
    f.write("after the snapshot\n")
with smbclient.open_file(root + r"\.zfs\snapshot\s2\kept.txt", mode="r", **K) as f:
    old = f.read()
assert old == "before the snapshot\n", old
assert "s2" in smbclient.listdir(root + r"\.zfs\snapshot", **K)
assert ".zfs" not in smbclient.listdir(root, **K)   # snapdir=hidden
try:
    with smbclient.open_file(root + r"\.zfs\snapshot\s2\new.txt", mode="w", **K) as f:
        f.write("x")
    raise SystemExit("write into a snapshot succeeded")
except OSError:
    pass
print("ok")
PYEOF
    smb_ran=1
else
    echo "skip - smbprotocol not installed for $PY (set SMB_PYTHON); client checks skipped"
fi
expect "zfs list after the SMB session" 0 c zfs list -H -p -o name,used -t all
# The snapshot is taken by the client script; without a client there is none.
[[ -n "${smb_ran:-}" ]] && contains "snapshot made during the session" "zt/data@s2"
stop_daemon

# --- 3. invariants after export ----------------------------------------------
MK=${MKPOOL:-$(cd "$(dirname "$DAEMON")/../.." 2>/dev/null && pwd)/tests/mkpool}
if [[ -x "$MK" ]]; then
    mkdir -p "$WORK/check" && cp "$DEV/zt.img" "$WORK/check/d0.img"
    expect "filesystem invariants hold after export (mkpool --fs-manifest)" 0 "$MK" --fs-manifest zt "$WORK/check"
    contains "files written over SMB are in the manifest" "zt/data:/kept.txt"
else
    echo "skip - mkpool not found (set MKPOOL); invariant check skipped"
fi

case_finish
