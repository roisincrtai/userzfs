#!/bin/bash
# Stock ZFS: a mirror pool with a 1.2 GiB cache device, a volume read until
# the cache device holds it, then export.  Writes /mnt/macvm/gold/l2arc/nc/*.img and nc.sha.
set -euo pipefail
D=/mnt/macvm/gold/l2arc; W=$(mktemp -d /var/tmp/nc.XXXXXX)
truncate -s 512M $W/d0.img $W/d1.img; truncate -s 1200M $W/c0.img
echo 1 > /sys/module/zfs/parameters/l2arc_noprefetch 2>/dev/null || true
old_max=$(cat /sys/module/zfs/parameters/zfs_arc_max); echo $((96<<20)) > /sys/module/zfs/parameters/zfs_arc_max
for p in l2arc_write_max l2arc_write_boost; do echo $((64<<20)) > /sys/module/zfs/parameters/$p; done
zpool create -f -o ashift=12 nc mirror $W/d0.img $W/d1.img cache $W/c0.img
zfs create -V 160M -b 16K -o compression=off nc/vol; udevadm settle
dd if=/dev/urandom of=/dev/zvol/nc/vol bs=1M count=160 status=none conv=fsync
for i in 1 2 3 4; do dd if=/dev/zvol/nc/vol of=/dev/null bs=1M status=none; sleep 3; done
zpool iostat -v nc | sed -n '/cache/,$p'
echo "$(sha256sum < /dev/zvol/nc/vol | cut -d' ' -f1)  nc/vol" > $D/nc.sha
sleep 5; for _ in 1 2 3 4 5; do udevadm settle; zpool export nc 2>/dev/null && break; sleep 1; done
echo $old_max > /sys/module/zfs/parameters/zfs_arc_max
rm -rf $D/nc; mkdir -p $D/nc; cp --sparse=always $W/*.img $D/nc/; rm -rf $W
echo make-native-l2arc done
