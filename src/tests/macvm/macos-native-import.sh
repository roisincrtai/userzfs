#!/bin/bash
# macos-native-import.sh — userzfs on a macOS guest, as an ordinary user,
# finds and imports a pool that stock OpenZFS made on real disks in a Linux
# guest (make-native-shared.sh), checks the volume and snapshot contents
# against what Linux recorded, writes into the volume, takes a snapshot,
# scrubs and exports — for check-written.sh to verify natively afterwards.
#
#   DEVS="/dev/rdiskA ..." macos-native-import.sh STAGE OUT SHAFILE
#
# SHAFILE is nz.sha from make-native-shared.sh.  Writes OUT/nz.sha (what
# native ZFS must now find) and OUT/import.txt.
set -uo pipefail
STAGE=${1:?usage: DEVS=... macos-native-import.sh STAGE OUT SHAFILE}
OUT=${2:?}; SHAS=${3:?}
: "${DEVS:?name the disks of the pool in DEVS}"
[[ $(id -u) -ne 0 ]] || { echo "run as an ordinary user"; exit 2; }
pass=0; fail=0
ok()  { pass=$((pass+1)); echo "ok   - $1"; }
bad() { fail=$((fail+1)); echo "FAIL - $1"; }
W=/tmp/uzn
pkill -u "$USER" userzfsd; sleep 1
rm -rf "$W"; mkdir -p "$W/run" "$W/state" "$OUT"
cp -R "$STAGE/bin" "$STAGE/lib" "$STAGE/tests" "$W/"
export DYLD_LIBRARY_PATH="$W/lib"
SOCK=$W/run/u.sock
c() { "$W/bin/userzfs_cli" -s "$SOCK" "$@"; }
P="$W/tests/nbd_probe"
want_vol=$(awk '$2=="nz/vol"{print $1}' "$SHAS")
want_snap=$(awk '$2=="nz/vol@n1"{print $1}' "$SHAS")

# Discovery first: a daemon with no pools lists what the disks hold.
echo "daemon: {control_socket: $SOCK, pid_file: $W/run/u.pid, state_dir: $W/state}" > "$W/scan.yaml"
"$W/bin/userzfsd" -c "$W/scan.yaml" > "$W/scan.log" 2>&1 &
sleep 2
args=(); for d in $DEVS; do args+=(-d "$d"); done
out=$(c zpool import "${args[@]}" 2>&1); echo "$out"
[[ "$out" == *"pool: nz"* || "$out" == *"nz"* ]] && ok "zpool import lists the native pool nz" || bad "native pool not found"
c daemon shutdown > /dev/null; sleep 2

# Import read-write from the configuration and serve the volume and snapshot.
{
    echo "daemon: {control_socket: $SOCK, pid_file: $W/run/u.pid, state_dir: $W/state}"
    echo "pools:"
    echo "  - {name: nz, devices: [$(echo $DEVS | sed 's/ /, /g')]}"
    echo "nbd:"
    echo "  enabled: true"
    echo "  bonjour: false"
    echo "  listen: {address: 127.0.0.1, port: 10819}"
    echo "  exports:"
    echo "    - {name: vol, backend: volume, volume: nz/vol}"
    echo "    - {name: snap, backend: volume, volume: nz/vol@n1, readonly: true}"
} > "$W/u.yaml"
"$W/bin/userzfsd" -c "$W/u.yaml" > "$W/d.log" 2>&1 &
sleep 3
st=$(c zpool status nz 2>&1); echo "$st"
[[ "$st" == *"read-write"* ]] && ok "imported read-write" || bad "not imported read-write"
c zfs list -t all -r nz
c zfs list -H -o name -t all -r nz | grep -q '^nz/fs@f1$' && ok "filesystem and its snapshot listed" || bad "filesystem not listed"
"$P" -t 127.0.0.1:10819 get vol "$W/vol.img" && got=$(shasum -a 256 < "$W/vol.img" | cut -d' ' -f1)
[[ "${got:-}" == "$want_vol" ]] && ok "nz/vol matches what Linux wrote" || bad "nz/vol $got != $want_vol"
"$P" -t 127.0.0.1:10819 get snap "$W/snap.img" && got=$(shasum -a 256 < "$W/snap.img" | cut -d' ' -f1)
[[ "${got:-}" == "$want_snap" ]] && ok "nz/vol@n1 matches what Linux wrote" || bad "nz/vol@n1 $got != $want_snap"

# Write with userzfs, snapshot, write again.
"$P" -t 127.0.0.1:10819 fill vol $((8 << 20)) $((4 << 20)) 0x6b && ok "4 MiB written into nz/vol" || bad "write into nz/vol"
c zfs snapshot nz/vol@u1 && ok "zfs snapshot nz/vol@u1" || bad "snapshot"
"$P" -t 127.0.0.1:10819 zero vol $((64 << 20)) $((8 << 20)) && ok "8 MiB zeroed in nz/vol" || bad "zero nz/vol"
"$P" -t 127.0.0.1:10819 get vol "$W/vol2.img"
sha_vol=$(shasum -a 256 < "$W/vol2.img" | cut -d' ' -f1)
c zpool scrub -w nz && ok "zpool scrub -w" || bad "scrub"
st=$(c zpool status nz 2>&1); echo "$st" | grep -E "scan:|errors:"
[[ "$st" == *"repaired 0B"* && "$st" == *"0 errors"* ]] && ok "scrub clean" || bad "scrub not clean"
c zpool history nz | tail -5
c daemon shutdown; sleep 3
# The volume at u1 is the volume after the fill, before the zeroing.
perl -e 'open(F,"<",$ARGV[0]); binmode F; local $/; $d=<F>; substr($d, 8<<20, 4<<20) = "k" x (4<<20); print $d' "$W/vol.img" > "$W/u1.img"
sha_u1=$(shasum -a 256 < "$W/u1.img" | cut -d' ' -f1)
{
    echo "$sha_vol  nz/vol"
    echo "$want_snap  nz/vol@n1"
    echo "$sha_u1  nz/vol@u1"
} > "$OUT/nz.sha"
echo "# macos-native-import: $pass passed, $fail failed"
