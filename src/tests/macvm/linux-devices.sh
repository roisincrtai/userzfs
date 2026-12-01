#!/bin/bash
# Linux block-device test (run on the uzfs-linux console).
set -u
B=~/uz-build
D=$(find $B -maxdepth 4 -type f -name userzfsd -perm -u+x | head -1)
CLI=$(find $B -maxdepth 4 -type f -name userzfs_cli -perm -u+x | head -1)
echo "== rawdisk_exercise on /dev/vde (scratch)"
sudo $(find $B -maxdepth 3 -type f -name rawdisk_exercise | head -1) --erase /dev/vde | grep -E "^# /dev|FAIL|identically|sequential|failure"
echo "== userzfsd as user macvm (group disk), pool on raw block devices /dev/vdb-vdd"
sudo usermod -aG disk macvm
W=/tmp/uzdev; mkdir -p $W/run $W/state
cat > $W/u.yaml <<YAML
daemon: {control_socket: $W/run/u.sock, pid_file: $W/run/u.pid, state_dir: $W/state}
scan: [/dev/vdb, /dev/vdc, /dev/vdd]
YAML
sg disk -c "$D -c $W/u.yaml > $W/d.log 2>&1 &"
sleep 2
c() { $CLI -s $W/run/u.sock "$@"; }
echo "userzfsd runs as: $(ps -o user= -C userzfsd)"
c zpool import
c zpool import -o readonly=on g-raidz1
c zpool status g-raidz1
N=/mnt/macvm/userzfs/src/tests/golden/pools/g-raidz1/zfs-list.tsv
awk -F'\t' '{print $1"\t"$2"\t"$3"\t"$5"\t"$6"\t"$7"\t"$10}' $N | sort > $W/native
c zfs list -H -p -t all -o name,type,used,refer,volsize,volblocksize,origin -r g-raidz1 | sort > $W/ours
if cmp -s $W/native $W/ours; then echo "RESULT: zfs list from raw block devices matches native ZFS ($(wc -l < $W/ours) datasets)"; else echo "RESULT: MISMATCH"; diff $W/native $W/ours; fi
c daemon shutdown
echo LINUX-DEV-DONE
