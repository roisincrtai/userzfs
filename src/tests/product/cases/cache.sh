#!/usr/bin/env bash
# covers: CACH-001 CACH-002 CACH-003 CACH-004 CACH-005 CACH-006 ZPOO-039 PROP-017 PROP-018 PROP-044
#
# cache.sh — the ARC, its tunables and statistics, prefetch and cache
# devices through userzfsd: tunables in userzfs.yaml (bad names stop the
# start with the line), tunable get/set/list at run time, arcstat (-a,
# interval/count, flush), the cache section of daemon status, volume reads
# over NBD that stay identical with primarycache=all/metadata/none, with a
# tiny ARC, with prefetch off and with a cache device fed from evictions
# (zpool add/remove cache, zpool status, kept across a restart), and the properties
# primarycache, secondarycache and prefetch.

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
stat_of() { c arcstat -a | awk -v k="$1" '$1 == k { print $2; exit }'; }   # stat_of NAME (arcstats)

# --- 1. tunables in userzfs.yaml ------------------------------------------
{ base_yaml; echo "tunables:"; echo "  zfs_arc_max: 64M"; echo "  no_such_tunable: 1"; } > "$WORK/bad.yaml"
"$DAEMON" -c "$WORK/bad.yaml" > "$WORK/bad.log" 2>&1 &
BADPID=$!
track_pid "$BADPID"
if wait_for 15 bash -c "! kill -0 $BADPID 2>/dev/null"; then
    wait "$BADPID"; rc=$?
    [[ $rc -ne 0 ]] && ok "unknown tunable stops the start" || bad "unknown tunable stops the start" "exit 0"
    grep -q "line 4.*no_such_tunable" "$WORK/bad.log" && ok "error names the line and the tunable" || bad "error names the line" "$(cat "$WORK/bad.log")"
else
    bad "unknown tunable stops the start" "daemon still running"
fi
{ base_yaml; echo "tunables: {zfs_arc_meta_balance: 0}"; } > "$WORK/bad2.yaml"
"$DAEMON" -c "$WORK/bad2.yaml" > "$WORK/bad2.log" 2>&1
[[ $? -ne 0 ]] && ok "out-of-range tunable stops the start" || bad "out-of-range tunable stops the start"

{ base_yaml; echo "engine: {memory_limit: 512M}"; echo "tunables:"; echo "  zfs_arc_max: 64M"; echo "  zfs_arc_meta_balance: 400"; } > "$WORK/t.yaml"
start_daemon "$WORK/t.yaml"
expect "tunable get zfs_arc_max" 0 c tunable get zfs_arc_max
contains "value from the config" "zfs_arc_max 67108864"
expect "tunable get zfs_arc_meta_balance" 0 c tunable get zfs_arc_meta_balance
contains "meta balance from the config" "400"
expect "tunable set zfs_arc_max 0 (automatic)" 0 c tunable set zfs_arc_max 0
expect "tunable get shows the effective value" 0 c tunable get zfs_arc_max
contains "automatic arc max is bounded by engine.memory_limit" "effective 536870912"
expect "tunable set with a size suffix" 0 c tunable set zfs_arc_max 128M
expect "tunable get after set" 0 c tunable get zfs_arc_max
contains "new value" "134217728"
expect "tunable list" 0 c tunable list
for t in zfs_arc_max zfs_arc_min zfs_arc_meta_balance zfs_arc_sys_free zfs_prefetch_disable zfs_arc_evict_batch_limit l2arc_write_max; do
    contains "tunable list has $t" "$t"
done
expect "unknown tunable is refused" 1 c tunable set no_such_tunable 1
expect "out-of-range value is refused" 1 c tunable set zfs_arc_meta_balance 0
expect "zfs_arc_min above zfs_arc_max is refused" 1 c tunable set zfs_arc_min 1G
expect "tunable list --json" 0 c --json tunable list
contains "json has descriptions" '"description"'

# --- 2. a pool, a volume, NBD --------------------------------------------
mkdir -p "$DEV/cp"
c mkfile 256M "$DEV/cp/d0.img" > /dev/null
c mkfile 256M "$DEV/cp/d1.img" > /dev/null
c mkfile 1100M "$DEV/c0.img" > /dev/null   # sparse; >= 1 GiB carries log blocks (S27 §5.3)
expect "zpool create" 0 c zpool create cp mirror "$DEV/cp/d0.img" "$DEV/cp/d1.img"
expect "zfs create -V 48M with compression" 0 c zfs create -V 48M -o compression=gzip cp/vol
stop_daemon

PORT=$((20000 + RANDOM % 20000))
{
    base_yaml
    echo "tunables: {zfs_arc_max: 256M}"
    echo "pools:"
    echo "  - {name: cp, devices: [$DEV/cp]}"
    echo "nbd:"
    echo "  enabled: true"
    echo "  listen: {address: 127.0.0.1, port: $PORT}"
    echo "  exports:"
    echo "    - {name: cvol, backend: volume, volume: cp/vol}"
} > "$WORK/nbd.yaml"
start_daemon "$WORK/nbd.yaml"

if [[ ! -x "${NBD_PROBE:-}" ]]; then
    bad "nbd_probe available" "NBD_PROBE not set; run through ctest"
    case_finish
    exit
fi
# 48 MiB, part random and part compressible (perl ships with macOS; python
# may not be installed on a clean system).
perl -e 'open(R,"<","/dev/urandom"); binmode R; binmode STDOUT;
         for (my $o = 0; $o < (48 << 20); $o += 16384) {
             read(R, my $r, 4096); print $r, chr(int($o / 65536) % 256) x 12288 }' > "$WORK/vol.src"
want=$(shasum -a 256 < "$WORK/vol.src" | cut -d' ' -f1)
nbd() { "$NBD_PROBE" -t "127.0.0.1:$PORT" "$@"; }
readback() {   # readback <description>
    /bin/rm -f "$WORK/vol.back"
    nbd get cvol "$WORK/vol.back"
    local got
    got=$(shasum -a 256 < "$WORK/vol.back" | cut -d' ' -f1)
    [[ "$got" == "$want" ]] && ok "$1" || bad "$1" "got $got want $want"
}
nbd put cvol "$WORK/vol.src" && ok "volume written over NBD" || bad "volume written over NBD"
h0=$(stat_of hits)
readback "read-back (writes populated the cache)"
readback "read-back again (warm cache)"
h1=$(stat_of hits)
[[ "$h1" -gt "$h0" ]] && ok "ARC hits grew ($h0 -> $h1)" || bad "ARC hits grew" "$h0 -> $h1"
expect "arcstat" 0 c arcstat
contains "arcstat header" "ddh%"
expect "arcstat 1 2" 0 c arcstat 1 2
[[ $(echo "$OUT" | wc -l) -eq 3 ]] && ok "arcstat interval/count prints header and two samples" || bad "arcstat 1 2" "$OUT"
expect "arcstat -f" 0 c arcstat -f time,hit%,size,c,mfu,mru
contains "arcstat -f columns" "hit%"
expect "arcstat -f with an unknown field" 2 c arcstat -f nope
expect "arcstat -a" 0 c arcstat -a
for k in hits misses demand_data_hits mru_ghost_hits mfu_ghost_hits c_max size evictions; do contains "arcstats has $k" "$k"; done
cmax=$(stat_of c_max)
[[ "$cmax" -eq $((256 << 20)) ]] && ok "c_max follows zfs_arc_max" || bad "c_max" "$cmax"
size=$(stat_of size)
[[ "$size" -le "$cmax" ]] && ok "size within c_max ($size)" || bad "size within c_max" "$size > $cmax"
expect "daemon status --json" 0 c --json daemon status
contains "status has a cache section" '"cache"'
contains "cache section has the hit ratio" '"hit_ratio"'
expect "arcstat --json" 0 c --json arcstat
contains "json arcstats" '"arcstats"'

# --- 3. policies and limits ---------------------------------------------
expect "zfs get primarycache (default)" 0 c zfs get -H -o value,source primarycache cp/vol
contains "primarycache default all" "all"
for v in metadata none all; do
    expect "zfs set primarycache=$v" 0 c zfs set primarycache=$v cp/vol
    expect "zfs get primarycache=$v" 0 c zfs get -H -o value primarycache cp/vol
    contains "primarycache is $v" "$v"
    expect "arcstat flush" 0 c arcstat flush
    readback "read-back with primarycache=$v"
done
expect "zfs set secondarycache=metadata" 0 c zfs set secondarycache=metadata cp/vol
expect "zfs inherit secondarycache" 0 c zfs inherit secondarycache cp/vol
expect "zfs set prefetch=none" 0 c zfs set prefetch=none cp/vol
readback "read-back with prefetch=none"
expect "zfs inherit prefetch" 0 c zfs inherit prefetch cp/vol
expect "tunable set zfs_prefetch_disable 1" 0 c tunable set zfs_prefetch_disable 1
readback "read-back with zfs_prefetch_disable=1"
expect "tunable set zfs_prefetch_disable 0" 0 c tunable set zfs_prefetch_disable 0
pf0=$(stat_of demand_hit_predictive_prefetch)
expect "arcstat flush before the prefetch check" 0 c arcstat flush
readback "read-back with prefetch"
pf1=$(stat_of demand_hit_predictive_prefetch)
[[ "$pf1" -gt "$pf0" ]] && ok "sequential reads used prefetched blocks ($pf0 -> $pf1)" || bad "prefetch used" "$pf0 -> $pf1"
expect "tunable set zfs_arc_max 4M (evicts at once)" 0 c tunable set zfs_arc_max 4M
size=$(stat_of size)
[[ "$size" -le $((4 << 20)) ]] && ok "size dropped under the new zfs_arc_max ($size)" || bad "size after shrink" "$size"
readback "read-back with a 4 MiB ARC"
ev=$(stat_of evictions)
[[ "$ev" -gt 0 ]] && ok "evictions counted ($ev)" || bad "evictions" "$ev"

# --- 4. cache devices ---------------------------------------------------
expect "zpool add cache" 0 c zpool add cp cache "$DEV/c0.img"
expect "zpool status shows the cache device" 0 c zpool status cp
contains "cache section" "cache"
contains "cache device listed" "c0.img"
expect "adding it twice is refused" 1 c zpool add cp cache "$DEV/c0.img"
expect "a pool member is refused as cache device" 1 c zpool add cp cache "$DEV/cp/d0.img"
expect "zpool add of other vdev kinds is not supported" 1 c zpool add cp "$DEV/c0.img"
expect "tunable set l2arc_noprefetch 0" 0 c tunable set l2arc_noprefetch 0
expect "tunable set l2arc_write_max 64M" 0 c tunable set l2arc_write_max 64M
readback "read-back feeding the cache device"
sleep 3
readback "read-back feeding the cache device (2)"
sleep 3
l2h0=$(stat_of l2_hits)
readback "read-back served partly by the cache device"
l2h1=$(stat_of l2_hits)
[[ "$l2h1" -gt "$l2h0" ]] && ok "L2ARC hits ($l2h0 -> $l2h1)" || bad "L2ARC hits" "$l2h0 -> $l2h1"
expect "arcstat -a lists the cache device" 0 c arcstat -a
contains "cache device line" "cache device"
# The cache device is part of the pool (MOS l2cache list, S27): it comes
# back when the daemon imports the pool again.
stop_daemon
start_daemon "$WORK/nbd.yaml"
expect "zpool status after restart" 0 c zpool status cp
contains "cache device back after import" "c0.img"
expect "zpool status --json" 0 c --json zpool status cp
contains "cache device guid reported" '"guid"'
expect "arcstat -a after restart" 0 c arcstat -a
contains "cache index rebuilt from the device's log blocks" "rebuild: successful, restored"
l2h0=$(stat_of l2_hits)
readback "read-back after restart"
l2h1=$(stat_of l2_hits)
[[ "$l2h1" -gt "$l2h0" ]] && ok "rebuilt cache device serves reads at once ($l2h0 -> $l2h1)" || bad "rebuilt cache serves reads" "$l2h0 -> $l2h1"
expect "zpool remove of the cache device" 0 c zpool remove cp c0.img
expect "zpool status without cache" 0 c zpool status cp
if [[ "$OUT" != *c0.img* ]]; then ok "cache device gone"; else bad "cache device gone" "$OUT"; fi
expect "zpool remove of a pool member is not supported" 1 c zpool remove cp "$DEV/cp/d0.img"
readback "read-back after removing the cache device"
stop_daemon
case_finish
