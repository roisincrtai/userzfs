#!/bin/bash
# make-native-shared.sh — stock OpenZFS (default features) makes a raidz1
# pool on four real disks that another guest will import with userzfs:
# a written volume with a snapshot, a filesystem with files, then export.
# Run as root in the zfs-ref guest.
#
#   make-native-shared.sh OUTDIR DISK1 DISK2 DISK3 DISK4
#
# Writes OUTDIR/nz.sha (volume and snapshot SHA-256) and OUTDIR/nz.list.
set -euo pipefail
OUT=${1:?usage: make-native-shared.sh OUTDIR DISK...}; shift
[[ $# -eq 4 ]] || { echo "name four disks"; exit 2; }
mkdir -p "$OUT"
zpool list nz > /dev/null 2>&1 && zpool export -f nz
for d in "$@"; do wipefs -a "$d" > /dev/null; done
zpool create -f -o ashift=12 nz raidz1 "$@"
zfs create -V 128M -b 16K nz/vol
zfs set snapdev=visible nz/vol
udevadm settle
dd if=/dev/urandom of=/dev/zvol/nz/vol bs=1M count=96 status=none conv=fsync
zfs snapshot nz/vol@n1
dd if=/dev/urandom of=/dev/zvol/nz/vol bs=1M seek=32 count=16 status=none conv=fsync
zfs create nz/fs
cp -a /usr/share/doc /nz/fs/doc 2>/dev/null || true
head -c 5000000 /dev/urandom > /nz/fs/random.bin
zfs snapshot nz/fs@f1
sync; udevadm settle
{
    echo "$(sha256sum < /dev/zvol/nz/vol | cut -d' ' -f1)  nz/vol"
    echo "$(sha256sum < /dev/zvol/nz/vol@n1 | cut -d' ' -f1)  nz/vol@n1"
} > "$OUT/nz.sha"
zfs list -H -p -t all -o name,type,used,refer -r nz > "$OUT/nz.list"
zpool get -H -o property,value all nz | grep feature@ | grep -v disabled > "$OUT/nz.features"
for _ in 1 2 3 4 5 6 7 8 9 10; do zpool export nz 2>/dev/null && break; sleep 1; udevadm settle; done
zpool list nz > /dev/null 2>&1 && { echo "export failed"; exit 1; }
echo "native-shared done"
