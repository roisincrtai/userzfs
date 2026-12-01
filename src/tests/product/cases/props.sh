#!/usr/bin/env bash
# covers: ZPOO-014 ZFS-006 ZFS-016 PROP-003 PROP-004 PROP-005 PROP-006 PROP-007 PROP-008 PROP-009 PROP-010 PROP-038 PROP-057 PROP-062 PROP-063 PROP-064 PROP-073
#
# props.sh — properties through userzfsd (S20): zfs get (all, -H, -p, -o,
# -s, -r), zfs set (native, several at once, user properties, snapshots),
# zfs inherit (-r, -S), volsize with the automatic reservation of thick
# volumes, quota / reservation / refquota / refreservation, compression,
# checksum and copies seen in the space numbers, zpool get / set, feature
# enable and zpool upgrade; everything still there after export and a
# read-only and a read-write import.

source "$(dirname "$0")/../lib.sh"
trap case_cleanup EXIT

DEV="$WORK/dev"
mkdir -p "$DEV" "$WORK/run" "$WORK/state"
SOCK="$WORK/run/u.sock"
c() { "$CLI" -s "$SOCK" "$@"; }
echo "daemon: {control_socket: $SOCK, pid_file: $WORK/run/u.pid, state_dir: $WORK/state}" > "$WORK/u.yaml"
"$DAEMON" -c "$WORK/u.yaml" > "$WORK/daemon.log" 2>&1 &
DAEMON_PID=$!
track_pid "$DAEMON_PID"
wait_for 15 "$CLI" -s "$SOCK" daemon ping || bad "daemon started" "$(tail -20 "$WORK/daemon.log")"

getv() { c zfs get -H -p -o value "$1" "$2"; }      # getv prop dataset
gets() { c zfs get -H -o source "$1" "$2"; }
pgetv() { c zpool get -H -p -o value "$1" "$2"; }

c mkfile 256M "$DEV/p0.img" > /dev/null
expect "zpool create" 0 c zpool create pp "$DEV/p0.img"

# --- volumes: thick and sparse --------------------------------------------
expect "zfs create -V (thick)" 0 c zfs create -V 32M pp/thick
expect "zfs create -s -V with -o properties" 0 c zfs create -s -V 32M -o compression=gzip-9 -o checksum=sha256 -o org.test:owner=ops pp/sparse
expect "thick volume too large for the pool is refused" 1 c zfs create -V 2G pp/huge
expect "refused thick volume left nothing" 1 c zfs get type pp/huge
R=$(getv refreservation pp/thick)
[[ "$R" -gt 33554432 ]] && ok "thick volume has refreservation auto(V,B) ($R)" || bad "thick refreservation" "$R"
[[ "$(gets refreservation pp/thick)" == local ]] && ok "refreservation source local" || bad "refreservation source"
[[ "$(getv refreservation pp/sparse)" == 0 ]] && ok "sparse volume has no refreservation" || bad "sparse refreservation"
[[ "$(getv usedbyrefreservation pp/thick)" -gt 0 ]] && ok "usedbyrefreservation reported" || bad "usedbyrefreservation"

# --- zfs get ----------------------------------------------------------------
expect "zfs get all" 0 c zfs get all pp/thick
contains "NAME PROPERTY VALUE SOURCE header" "PROPERTY"
contains "volsize row" "volsize"
contains "compression row" "compression"
expect "zfs get -H -p -o property,value,source" 0 c zfs get -H -p -o property,value,source volsize,volblocksize pp/sparse
contains "volsize parsable" $'volsize\t33554432\tlocal'
contains "volblocksize" $'volblocksize\t16384'
expect "zfs get -s local" 0 c zfs get -H -s local -o property all pp/sparse
contains "local compression listed" "compression"
contains "local user property listed" "org.test:owner"
if [[ "$OUT" != *volblocksize* && "$OUT" != *guid* ]]; then ok "-s local hides other sources"; else bad "-s local filter" "$OUT"; fi
expect "zfs get -r" 0 c zfs get -H -o name type -r pp
contains "-r lists the volume" "pp/thick"
contains "-r lists the root" "pp"
expect "zfs get of a missing dataset" 1 c zfs get all pp/nope
expect "zfs get of a bad property" 1 c zfs get nosuchprop pp
[[ "$(c zfs get -H -o value compression pp/sparse)" == gzip-9 ]] && ok "compression=gzip-9 reported" || bad "gzip-9"
[[ "$(getv org.test:owner pp/sparse)" == ops ]] && ok "user property at creation" || bad "user property at creation"

# --- zfs set / inherit ------------------------------------------------------
expect "zfs set several properties" 0 c zfs set compression=zle copies=2 org.test:site=lab pp
[[ "$(gets compression pp/thick)" == "inherited from pp" ]] && ok "compression inherited from pp" || bad "inherited" "$(gets compression pp/thick)"
[[ "$(getv copies pp/thick)" == 2 ]] && ok "copies inherited" || bad "copies inherited"
[[ "$(getv org.test:site pp/thick)" == lab ]] && ok "user property inherited" || bad "user property inherited"
expect "zfs set on a volume overrides" 0 c zfs set compression=off pp/thick
[[ "$(gets compression pp/thick)" == local ]] && ok "local overrides inherited" || bad "local override"
expect "zfs inherit" 0 c zfs inherit compression pp/thick
[[ "$(gets compression pp/thick)" == "inherited from pp" ]] && ok "zfs inherit restores inheritance" || bad "zfs inherit"
expect "zfs inherit -r" 0 c zfs inherit -r compression pp
[[ "$(gets compression pp/sparse)" == default ]] && ok "zfs inherit -r clears descendants" || bad "inherit -r" "$(gets compression pp/sparse)"
expect "zfs inherit of a local-only property needs -S" 1 c zfs inherit refreservation pp/thick
expect "zfs set of a read-only property" 1 c zfs set used=1 pp/thick
expect "zfs set quota on a volume (filesystems only)" 1 c zfs set quota=1G pp/thick
expect "zfs set lz4 without the feature" 1 c zfs set compression=lz4 pp/thick
expect "zfs set dedup (not supported)" 1 c zfs set dedup=on pp/thick
expect "zfs set redundant_metadata=some" 0 c zfs set redundant_metadata=some pp/sparse
[[ "$(c zfs get -H -o value redundant_metadata pp/sparse)" == some ]] && ok "redundant_metadata=some" || bad "redundant_metadata"
expect "zfs inherit redundant_metadata" 0 c zfs inherit redundant_metadata pp/sparse
expect "zfs inherit copies" 0 c zfs inherit -r copies pp

# --- space properties -----------------------------------------------------
expect "reservation on a volume" 0 c zfs set reservation=16M pp/sparse
[[ "$(getv reservation pp/sparse)" == 16777216 ]] && ok "reservation stored" || bad "reservation"
expect "reservation larger than the pool" 1 c zfs set reservation=10G pp/sparse
expect "refreservation larger than the pool" 1 c zfs set refreservation=10G pp/sparse
used=$(getv used pp)
expect "quota below used is refused" 1 c zfs set quota=1M pp
expect "quota on the root filesystem" 0 c zfs set quota=$((used + 64 * 1048576)) pp
[[ "$(getv available pp)" -le $((64 * 1048576)) ]] && ok "quota limits available" || bad "quota available" "$(getv available pp)"
expect "refquota" 0 c zfs set refquota=1G pp
expect "zfs inherit -S quota" 0 c zfs inherit -S quota pp
[[ "$(getv quota pp)" == 0 ]] && ok "quota reverted to none" || bad "inherit -S quota"
expect "zfs inherit -S reservation" 0 c zfs inherit -S reservation pp/sparse

# --- volsize --------------------------------------------------------------
expect "grow a thick volume" 0 c zfs set volsize=48M pp/thick
[[ "$(getv volsize pp/thick)" == 50331648 ]] && ok "volsize grown" || bad "volsize"
R2=$(getv refreservation pp/thick)
[[ "$R2" -gt "$R" ]] && ok "automatic refreservation followed the size ($R2)" || bad "refreservation after grow" "$R2"
expect "shrink a sparse volume" 0 c zfs set volsize=16M pp/sparse
[[ "$(getv refreservation pp/sparse)" == 0 ]] && ok "sparse volume stays unreserved" || bad "sparse after shrink"
expect "volsize not a multiple of volblocksize" 1 c zfs set volsize=1000 pp/thick

# --- data through compression, checksum and copies ------------------------
expect "compression gzip-9 for data" 0 c zfs set compression=gzip-9 checksum=sha256 pp/sparse
expect "copies=2 for data" 0 c zfs set copies=2 pp/thick

# --- snapshots ------------------------------------------------------------
expect "zfs snapshot" 0 c zfs snapshot pp/thick@one
expect "zfs set a user property on a snapshot" 0 c zfs set org.test:note=first pp/thick@one
[[ "$(gets org.test:note pp/thick@one)" == local ]] && ok "snapshot user property local" || bad "snapshot user property"
expect "native property on a snapshot is refused" 1 c zfs set compression=off pp/thick@one
expect "zfs get all of a snapshot" 0 c zfs get -H -o property all pp/thick@one
contains "snapshot has userrefs" "userrefs"
contains "snapshot has defer_destroy" "defer_destroy"
expect "zfs inherit on a snapshot" 0 c zfs inherit org.test:note pp/thick@one
[[ "$(getv org.test:note pp/thick@one)" == - ]] && ok "snapshot user property removed" || bad "snapshot inherit"

# --- pool properties ------------------------------------------------------
expect "zpool get all" 0 c zpool get all pp
contains "zpool get header" "PROPERTY"
contains "zpool get health" "ONLINE"
contains "zpool get features listed" "feature@lz4_compress"
expect "zpool set comment" 0 c zpool set comment=props-test pp
expect "zpool set autotrim" 0 c zpool set autotrim=on pp
expect "zpool set bootfs" 0 c zpool set bootfs=pp pp
expect "zpool set cachefile" 0 c zpool set cachefile=none pp
expect "zpool set org.test user property" 0 c zpool set org.test:rack=r1 pp
expect "zpool set multihost=on refused" 1 c zpool set multihost=on pp
expect "zpool set of a read-only property" 1 c zpool set size=1 pp
expect "zpool set bad value" 1 c zpool set failmode=maybe pp
[[ "$(pgetv comment pp)" == props-test ]] && ok "comment set" || bad "comment"
[[ "$(c zpool get -H -o value,source autotrim pp)" == $'on\tlocal' ]] && ok "autotrim local" || bad "autotrim"
[[ "$(pgetv bootfs pp)" == pp ]] && ok "bootfs" || bad "bootfs"
expect "zpool get -p size" 0 c zpool get -H -p -o value size,free,allocated,capacity pp
[[ "$(echo "$OUT" | head -1)" -gt 0 ]] && ok "size is a number" || bad "size" "$OUT"

# --- features and upgrade -------------------------------------------------
expect "zpool upgrade lists the pool" 0 c zpool upgrade
contains "pool with disabled features" "pp"
expect "zpool upgrade -v" 0 c zpool upgrade -v
contains "upgrade -v lists features" "zstd_compress"
expect "zpool set feature@lz4_compress=enabled" 0 c zpool set feature@lz4_compress=enabled pp
[[ "$(pgetv feature@lz4_compress pp)" == active ]] && ok "lz4_compress active" || bad "lz4 state"
expect "zpool upgrade pp" 0 c zpool upgrade pp
contains "upgrade enabled features" "Enabled the following features"
[[ "$(pgetv feature@zstd_compress pp)" == enabled ]] && ok "zstd_compress enabled, not active" || bad "zstd state"
expect "zpool upgrade again" 0 c zpool upgrade pp
contains "nothing left to enable" "already has all"
expect "zfs set compression=zstd" 0 c zfs set compression=zstd pp/sparse
[[ "$(pgetv feature@zstd_compress pp)" == active ]] && ok "zstd_compress active after a local zstd value" || bad "zstd active"
expect "zfs set checksum=sha512" 0 c zfs set checksum=sha512 pp/thick
expect "zfs set checksum=skein (not implemented)" 1 c zfs set checksum=skein pp/thick

# --- persistence ----------------------------------------------------------
expect "zpool export" 0 c zpool export pp
expect "zpool import -o readonly=on" 0 c zpool import -d "$DEV" -o readonly=on pp
[[ "$(c zfs get -H -o value,source readonly pp/thick)" == $'on\ttemporary' ]] && ok "readonly temporary on a read-only import" || bad "readonly temporary"
[[ "$(c zfs get -H -o value compression pp/sparse)" == zstd ]] && ok "compression read back read-only" || bad "compression read-only"
[[ "$(pgetv comment pp)" == props-test ]] && ok "comment read back read-only" || bad "comment read-only"
[[ "$(getv volsize pp/thick)" == 50331648 ]] && ok "volsize read back" || bad "volsize read-only"
expect "zfs set on a read-only pool" 1 c zfs set compression=off pp/thick
expect "zpool export (read-only)" 0 c zpool export pp
expect "zpool import (read-write)" 0 c zpool import -d "$DEV" pp
[[ "$(pgetv autotrim pp)" == on ]] && ok "autotrim after re-import" || bad "autotrim re-import"
[[ "$(pgetv cachefile pp)" == - ]] && ok "cachefile is not stored" || bad "cachefile"
[[ "$(getv org.test:site pp/thick)" == lab ]] && ok "user property after re-import" || bad "user property re-import"
[[ "$(c zpool get -H -o value org.test:rack pp)" == r1 ]] && ok "pool user property after re-import" || bad "pool user property"
expect "zfs snapshot after upgrade" 0 c zfs snapshot pp/sparse@two
expect "zfs destroy -r of the thick volume" 0 c zfs destroy -r pp/thick

expect "daemon shutdown" 0 c daemon shutdown
case_finish
