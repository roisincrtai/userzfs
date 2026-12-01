#!/usr/bin/env bash
# covers: ZPOO-001 ZPOO-002 ZPOO-003 ZPOO-004 ZPOO-005 ZPOO-006 ZFS-001 ZFS-002 INTP-001
#
# golden.sh — userzfsd and userzfs_cli against the golden pools made by stock
# OpenZFS (the gold reference): import read-only from -d folders, by name and
# by GUID, then compare `zfs list` with what native ZFS recorded; status,
# degraded imports, startup import from the configuration, export.

source "$(dirname "$0")/../lib.sh"
trap case_cleanup EXIT

if [[ -z "${GOLDEN_UNPACK:-}" || ! -x "$GOLDEN_UNPACK" || ! -d "${GOLDEN_POOLS:-}" ]]; then
    bad "golden tools available" "GOLDEN_UNPACK / GOLDEN_POOLS not set"
    case_finish
    exit 1
fi

IMG="$WORK/img"
for d in "$GOLDEN_POOLS"/g-*; do
    "$GOLDEN_UNPACK" "$d" "$IMG/$(basename "$d")" > /dev/null || bad "unpack $(basename "$d")"
done

mkdir -p "$WORK/run" "$WORK/state"
SOCK="$WORK/run/u.sock"
cat > "$WORK/u.yaml" <<YAML
daemon:
  control_socket: $SOCK
  pid_file: $WORK/run/u.pid
  state_dir: $WORK/state
pools:
  - name: g-stripe
    devices: [$IMG/g-stripe]
YAML
"$DAEMON" -c "$WORK/u.yaml" > "$WORK/daemon.log" 2>&1 &
DAEMON_PID=$!
track_pid "$DAEMON_PID"
wait_for 10 "$CLI" -s "$SOCK" daemon ping || bad "daemon started" "$(cat "$WORK/daemon.log")"
c() { "$CLI" -s "$SOCK" "$@"; }

# Startup import of a configured pool (read-only).
expect "configured pool imported at startup" 0 c zpool list -H -o name
contains "g-stripe listed" "g-stripe"

# zpool import without a name lists the candidates of a folder.
expect "zpool import -d lists importable pools" 0 c zpool import -d "$IMG/g-raidz2"
contains "candidate g-raidz2" "pool: g-raidz2"

# Read-write import: allowed when every active feature is supported as a
# writer (on a separate copy, so the compared images stay as native wrote
# them); refused with readonly=off when one is not (large_blocks on g-single).
mkdir -p "$WORK/rw"
"$GOLDEN_UNPACK" "$GOLDEN_POOLS/g-mirror" "$WORK/rw/g-mirror" > /dev/null
expect "read-write import of a pool with supported features" 0 c zpool import -d "$WORK/rw/g-mirror" -o readonly=off g-mirror
expect "zpool get readonly is off" 0 c zpool get -H -o value readonly g-mirror
contains "writable" "off"
expect "export of the read-write import" 0 c zpool export g-mirror
expect "read-write import refused for an unsupported active feature" 1 c zpool import -d "$IMG/g-single" -o readonly=off g-single
contains "names the feature" "large_blocks"

for d in "$IMG"/g-*; do
    p=$(basename "$d")
    [[ "$p" == g-stripe ]] && continue
    if [[ "$p" == g-raidz1 ]]; then
        # By GUID: take it from the candidate listing.
        guid=$(c --json zpool import -d "$d" | sed -n 's/.*"guid": "\([0-9]*\)".*/\1/p' | head -1)
        expect "import $p by guid" 0 c zpool import -d "$d" -o readonly=on "$guid"
    else
        expect "import $p" 0 c zpool import -d "$d" -o readonly=on "$p"
    fi
done

expect "zpool list" 0 c zpool list
for p in g-dnode g-mirror g-raidz1 g-raidz2 g-raidz3 g-single g-stripe g-v28; do
    contains "$p ONLINE in zpool list" "$p"
done
expect "zpool list -H -p" 0 c zpool list -H -p -o name,size,health
if [[ "$OUT" == *$'\t'* ]]; then ok "zpool list -H is tab-separated"; else bad "zpool list -H is tab-separated" "$OUT"; fi

expect "zpool status g-raidz3" 0 c zpool status g-raidz3
contains "raidz3 vdev in status" "raidz3-0"
contains "no data errors" "No known data errors"
expect "zpool get" 0 c zpool get health,guid g-mirror
contains "zpool get health" "ONLINE"

# zfs list against native ZFS: name, type, used, refer, volsize, volblocksize, origin.
for d in "$GOLDEN_POOLS"/g-*; do
    p=$(basename "$d")
    awk -F'\t' '{print $1"\t"$2"\t"$3"\t"$5"\t"$6"\t"$7"\t"$10}' "$d/zfs-list.tsv" | sort > "$WORK/native-$p"
    c zfs list -H -p -t all -o name,type,used,refer,volsize,volblocksize,origin -r "$p" | sort > "$WORK/ours-$p"
    if cmp -s "$WORK/native-$p" "$WORK/ours-$p"; then
        ok "zfs list $p matches native ZFS ($(wc -l < "$WORK/ours-$p" | tr -d ' ') datasets)"
    else
        bad "zfs list $p matches native ZFS" "$(diff "$WORK/native-$p" "$WORK/ours-$p" | head -10)"
    fi
done

expect "zfs list -d 1 -t filesystem" 0 c zfs list -H -o name -d 1 -t filesystem g-single
contains "child filesystem listed" "g-single/fs"
if [[ "$OUT" != *"g-single/fs@"* ]]; then ok "snapshots not listed without -t snapshot"; else bad "snapshots not listed without -t snapshot" "$OUT"; fi
expect "zfs get volsize" 0 c zfs get -H -p -o value volsize g-single/vol-zstd
expect "zfs get all" 0 c zfs get all g-single/fs-clone
contains "clone origin" "g-single/fs@one"
expect "zfs list of a missing dataset fails" 1 c zfs list g-single/nope

expect "zpool export" 0 c zpool export g-mirror
expect "exported pool gone" 0 c zpool list -H -o name
if [[ "$OUT" != *g-mirror* ]]; then ok "g-mirror no longer listed"; else bad "g-mirror no longer listed" "$OUT"; fi

# Degraded: a mirror with one side missing, raidz2 with two devices missing.
mkdir -p "$WORK/half" "$WORK/raidz2-3of5"
ln -s "$IMG/g-mirror/d1.img" "$WORK/half/d1.img"
for i in 0 1 2; do ln -s "$IMG/g-raidz2/d$i.img" "$WORK/raidz2-3of5/d$i.img"; done
expect "import mirror with one device missing" 0 c zpool import -d "$WORK/half" -o readonly=on g-mirror
expect "status of degraded mirror" 0 c zpool status g-mirror
contains "mirror is DEGRADED" "DEGRADED"
c zpool export g-raidz2 > /dev/null
expect "import raidz2 with two devices missing" 0 c zpool import -d "$WORK/raidz2-3of5" -o readonly=on g-raidz2
c zfs list -H -p -t all -o name,type,used,refer,volsize,volblocksize,origin -r g-raidz2 | sort > "$WORK/ours-degraded"
if cmp -s "$WORK/native-g-raidz2" "$WORK/ours-degraded"; then ok "degraded raidz2 still matches native zfs list"
else bad "degraded raidz2 still matches native zfs list" "$(diff "$WORK/native-g-raidz2" "$WORK/ours-degraded" | head)"; fi

expect "daemon shutdown" 0 c daemon shutdown
wait_for 10 bash -c "! kill -0 $DAEMON_PID 2>/dev/null" && ok "daemon exported pools and stopped" || bad "daemon stopped"

case_finish
