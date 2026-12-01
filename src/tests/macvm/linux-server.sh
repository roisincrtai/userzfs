#!/bin/bash
# M2 server on uzfs-linux: userzfsd (unprivileged, group disk) imports the
# native-ZFS raidz1 pool from /dev/vdb-vdd and serves its volumes over
# iSCSI (port 3260) and NBD (port 10809) on the guest network.
B=~/uz-build
cmake --build $B -j4 2>&1 | grep -E "error|Built target userzfsd$" 
D=$(find $B -maxdepth 4 -type f -name userzfsd -perm -u+x | head -1)
CLI=$(find $B -maxdepth 4 -type f -name userzfs_cli -perm -u+x | head -1)
W=/tmp/uzsrv; mkdir -p $W/run $W/state
cat > $W/u.yaml <<YAML
daemon: {control_socket: $W/run/u.sock, pid_file: $W/run/u.pid, state_dir: $W/state}
pools:
  - {name: g-raidz1, devices: [/dev/vdb, /dev/vdc, /dev/vdd]}
iscsi:
  enabled: true
  portal: {address: 0.0.0.0, port: 3260}
  targets:
    - iqn: iqn.2026-12.com.cetuslab.userzfs:raidz1
      luns:
        - {lun: 0, backend: volume, volume: g-raidz1/vol}
        - {lun: 1, backend: volume, volume: g-raidz1/vol-lba}
nbd:
  enabled: true
  listen: {address: 0.0.0.0, port: 10809}
  exports:
    - {name: vol, backend: volume, volume: g-raidz1/vol}
    - {name: vol-lba, backend: volume, volume: g-raidz1/vol-lba}
YAML
pkill userzfsd; sleep 1
sg disk -c "$D -c $W/u.yaml > $W/d.log 2>&1 &"
sleep 2
echo "userzfsd runs as: $(ps -o user= -C userzfsd)"
$CLI -s $W/run/u.sock zpool status
$CLI -s $W/run/u.sock iscsi status
$CLI -s $W/run/u.sock nbd status
echo "server address: $(ip -4 -o addr show enp0s1 | awk '{print $4}')"
echo SERVER-READY
