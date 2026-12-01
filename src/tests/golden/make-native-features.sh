#!/bin/bash
# make-native-features.sh — stock OpenZFS pools created with default options
# (every feature enabled), each with a written volume, for the read-write
# import of featureful pools.  Run as root in the zfs-ref guest.
#
#   make-native-features.sh OUTDIR
#
# Writes OUTDIR/<pool>/*.img, OUTDIR/<pool>.sha (volume SHA-256),
# OUTDIR/<pool>.features (zpool get feature@* output) and the zdb -C config.
set -euo pipefail
OUT=${1:?usage: make-native-features.sh OUTDIR}
mkdir -p "$OUT"
SCRATCH=$(mktemp -d /var/tmp/nfeat.XXXXXX)
trap 'for p in f-default f-raidz; do zpool export -f $p 2>/dev/null || true; done; rm -rf "$SCRATCH"' EXIT
make_pool() {   # make_pool NAME LAYOUT COUNT
    local p=$1 layout=$2 n=$3 devs=()
    mkdir -p "$SCRATCH/$p"
    for i in $(seq 0 $((n - 1))); do truncate -s 256M "$SCRATCH/$p/d$i.img"; devs+=("$SCRATCH/$p/d$i.img"); done
    if [[ $layout == stripe ]]; then zpool create -o ashift=9 "$p" "${devs[@]}"
    else zpool create -o ashift=9 "$p" "$layout" "${devs[@]}"; fi
    zfs create -V 32M -b 16K "$p/vol"
    udevadm settle
    dd if=/dev/urandom of=/dev/zvol/$p/vol bs=1M count=32 status=none
    sync
    echo "$(sha256sum < /dev/zvol/$p/vol | cut -d' ' -f1)  $p/vol" > "$OUT/$p.sha"
    zpool get -H -o property,value all "$p" | grep feature@ > "$OUT/$p.features"
    zpool export "$p"
    zdb -e -p "$SCRATCH/$p" -C "$p" > "$OUT/$p.zdb-config.txt" 2>&1 || true
    mkdir -p "$OUT/$p"
    cp --sparse=always "$SCRATCH/$p"/*.img "$OUT/$p/"
    echo "made $p"
}
make_pool f-default stripe 2
make_pool f-raidz raidz1 3
echo "make-native-features done"
