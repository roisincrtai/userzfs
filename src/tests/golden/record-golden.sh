#!/bin/bash
# record-golden.sh — records what stock ZFS reports for each golden pool, from
# the exported images themselves.
#
#   record-golden.sh OUTDIR
#
# For each OUTDIR/<pool>/vdevs/*.img.xz the images are unpacked to a scratch
# folder and imported READ-ONLY (nothing on disk changes, so the record
# describes exactly the bytes userzfs reads), mounted under an alternate root.
# Writes, per pool: zpool-get.tsv, zfs-list.tsv, zfs-get.tsv, volumes.sha256,
# files.sha256, zdb-config.txt, made-by.txt.  Run as root with stock OpenZFS.
set -euo pipefail
OUT=${1:?usage: record-golden.sh OUTDIR}
SCRATCH=$(mktemp -d /var/tmp/golden-rec.XXXXXX)
ALT=$SCRATCH/alt
cleanup() {
    zpool list -H -o name 2>/dev/null | grep "^g-" | xargs -r -n1 zpool export -f || true
    rm -rf "$SCRATCH"
}
trap cleanup EXIT

for dir in "$OUT"/g-*/; do
    p=$(basename "$dir")
    img="$SCRATCH/$p"
    mkdir -p "$img" "$ALT"
    for f in "$dir"vdevs/*.img.xz; do xz -dc "$f" > "$img/$(basename "$f" .xz)"; done
    zdb -C -e -p "$img" "$p" > "$dir/zdb-config.txt" 2>&1 || true
    zpool import -o readonly=on -R "$ALT" -d "$img" "$p"
    zpool get -H -p all "$p" > "$dir/zpool-get.tsv"
    zfs list -H -p -t all -o name,type,used,avail,refer,volsize,volblocksize,recordsize,compression,origin -r "$p" > "$dir/zfs-list.tsv"
    zfs get -H -p -t all all -r "$p" > "$dir/zfs-get.tsv"
    udevadm settle
    : > "$dir/volumes.sha256"
    for v in $(zfs list -H -o name -t volume -r "$p"); do
        for _ in $(seq 1 50); do [ -e "/dev/zvol/$v" ] && break; sleep 0.2; done
        echo "$(sha256sum < "/dev/zvol/$v" | cut -d' ' -f1)  $v" >> "$dir/volumes.sha256"
    done
    : > "$dir/files.sha256"
    for fs in $(zfs list -H -o name -t filesystem -r "$p"); do
        mp=$(zfs get -H -o value mountpoint "$fs")
        [ -d "$mp" ] || continue
        (cd "$mp" && find . -xdev -type f -print0 | sort -z | xargs -0 -r sha256sum | sed "s#  \./#  $fs:/#") >> "$dir/files.sha256"
    done
    # Read-only import: forcing the export cannot change anything on disk.
    sleep 1; zpool export "$p" 2>/dev/null || zpool export -f "$p"
    { zfs version; uname -srm; date -u +%FT%TZ; echo "recorded from the exported images, imported read-only"; } > "$dir/made-by.txt"
    rm -rf "$img"
    echo "recorded: $p"
done
