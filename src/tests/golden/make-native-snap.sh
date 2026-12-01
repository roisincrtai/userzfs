#!/bin/bash
# make-native-snap.sh — stock OpenZFS makes pools without features whose
# volumes have snapshots, for libuserzfs to write into (deadlist path, S16
# §5.9.3 case B).  Run as root in the zfs-ref guest.
#
#   make-native-snap.sh OUTDIR
#
# Writes OUTDIR/<pool>/*.img and OUTDIR/<pool>.snaps (SHA-256 of every
# snapshot, which must never change).
set -euo pipefail
OUT=${1:?usage: make-native-snap.sh OUTDIR}
mkdir -p "$OUT"
SCRATCH=$(mktemp -d /var/tmp/nsnap.XXXXXX)
trap 'for p in n-snap n-snapm; do zpool export -f $p 2>/dev/null || true; done; rm -rf "$SCRATCH"' EXIT

make_pool() {   # make_pool NAME LAYOUT COUNT
    local p=$1 layout=$2 n=$3 devs=()
    mkdir -p "$SCRATCH/$p"
    for i in $(seq 0 $((n - 1))); do truncate -s 256M "$SCRATCH/$p/d$i.img"; devs+=("$SCRATCH/$p/d$i.img"); done
    if [[ $layout == stripe ]]; then zpool create -d -o ashift=9 "$p" "${devs[@]}"
    else zpool create -d -o ashift=9 "$p" "$layout" "${devs[@]}"; fi
    zfs create -V 32M -b 16K -o snapdev=visible "$p/vol"
    udevadm settle
    dd if=/dev/urandom of=/dev/zvol/$p/vol bs=1M count=32 status=none
    sync
    zfs snapshot "$p/vol@a"
    dd if=/dev/urandom of=/dev/zvol/$p/vol bs=64k count=64 seek=40 conv=notrunc status=none
    sync
    zfs snapshot "$p/vol@b"
    dd if=/dev/urandom of=/dev/zvol/$p/vol bs=16k count=100 seek=900 conv=notrunc status=none
    sync
    udevadm settle
    : > "$OUT/$p.snaps"
    for s in a b; do
        for _ in $(seq 1 50); do [[ -e /dev/zvol/$p/vol@$s ]] && break; sleep 0.2; done
        echo "$(sha256sum < /dev/zvol/$p/vol@$s | cut -d' ' -f1)  $p/vol@$s" >> "$OUT/$p.snaps"
    done
    zfs list -H -p -t all -o name,used,refer,usedbysnapshots -r "$p" > "$OUT/$p.list"
    zpool export "$p"
    mkdir -p "$OUT/$p"
    cp --sparse=always "$SCRATCH/$p"/*.img "$OUT/$p/"
    echo "made $p"
}

make_pool n-snap stripe 2
make_pool n-snapm raidz1 3
echo "make-native-snap done"
