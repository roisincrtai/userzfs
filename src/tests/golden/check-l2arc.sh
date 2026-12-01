#!/bin/bash
# Stock ZFS imports a userzfs pool with a cache device; reports the cache
# device state, the persistent L2ARC rebuild counters, the volume SHA-256 and zdb.
set -uo pipefail
D=/mnt/macvm/gold/l2arc; W=$(mktemp -d /var/tmp/l2.XXXXXX)
cp --sparse=always $D/lc/*.img $W/
k() { awk -v n="$1" '$1==n{print $3}' /proc/spl/kstat/zfs/arcstats; }
b_s=$(k l2_rebuild_success); b_b=$(k l2_rebuild_log_blks); b_bufs=$(k l2_rebuild_bufs)
zpool import -N -d $W lc || { echo "IMPORT FAILED"; exit 1; }
sleep 5
zpool status -v lc
echo "rebuild_success +$(( $(k l2_rebuild_success) - b_s ))  log_blks +$(( $(k l2_rebuild_log_blks) - b_b ))  bufs +$(( $(k l2_rebuild_bufs) - b_bufs ))"
for n in l2_rebuild_unsupported l2_rebuild_io_errors l2_rebuild_dh_errors l2_rebuild_cksum_lb_errors l2_rebuild_lowmem l2_rebuild_size l2_rebuild_asize; do echo "$n $(k $n)"; done
udevadm settle; sleep 1
echo "sha $(sha256sum < /dev/zvol/lc/vol | cut -d' ' -f1) want $(cut -d' ' -f1 $D/lc.sha)"
echo "l2_hits before reread $(k l2_hits)"; dd if=/dev/zvol/lc/vol of=/dev/null bs=1M iflag=direct status=none; echo "l2_hits after reread $(k l2_hits)"
zpool scrub -w lc; zpool status lc | grep -E "scan:|errors:"
for _ in 1 2 3 4 5; do udevadm settle; zpool export lc 2>/dev/null && break; sleep 1; done
zdb -e -p $W -bcc lc 2>&1 | grep -E "No leaks|leaked|error" | head -3
rm -rf $W
echo check-l2arc done
