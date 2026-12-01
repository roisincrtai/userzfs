#!/bin/bash
# M3 server on uzfs-linux: userzfsd (unprivileged, group disk) creates a
# raidz1 pool on four blank raw block devices, makes two volumes, then
# serves them writable: wz/ext4 as an iSCSI LUN (port 3260) and wz/nbd over
# NBD (port 10809).  Devices: DEVS="/dev/vdf /dev/vdg /dev/vdh /dev/vdi".
#   linux-write-server.sh          create and serve
#   linux-write-server.sh stop     shut down (exports the pool)
B=~/uz-build
W=/tmp/uzw
OUT=/mnt/macvm/out
DEVS=${DEVS:-/dev/vdf /dev/vdg /dev/vdh /dev/vdi}
CLI=$(find $B -maxdepth 4 -type f -name userzfs_cli -perm -u+x | head -1)
if [ "$1" = stop ]; then
  $CLI -s $W/run/u.sock daemon shutdown
  sleep 3
  pgrep -u "$USER" userzfsd >/dev/null && echo "userzfsd still running" || echo "SERVER-STOPPED"
  exit 0
fi
cmake --build $B -j4 2>&1 | grep -E "error|Built target userzfsd$"
D=$(find $B -maxdepth 4 -type f -name userzfsd -perm -u+x | head -1)
pkill -u "$USER" userzfsd; sleep 1
rm -rf $W; mkdir -p $W/run $W/state
c() { $CLI -s $W/run/u.sock "$@"; }
echo "== devices"
for d in $DEVS; do echo "$d $(lsblk -dn -o SIZE $d) $(ls -l $d | awk '{print $1, $3, $4}')"; done

# Phase 1: create the pool and the volumes (no services yet).
echo "daemon: {control_socket: $W/run/u.sock, pid_file: $W/run/u.pid, state_dir: $W/state}" > $W/create.yaml
sg disk -c "$D -c $W/create.yaml > $W/create.log 2>&1 &"
sleep 2
echo "userzfsd runs as: $(ps -o user= -C userzfsd)"
c zpool create wz raidz1 $DEVS && echo "zpool create: ok"
c zfs create -V 128M wz/ext4 && echo "zfs create wz/ext4: ok"
c zfs create -V 64M -b 4K wz/nbd && echo "zfs create wz/nbd: ok"
c zpool status wz
c zfs list -r wz
c zpool export wz && echo "zpool export: ok"
c daemon shutdown; sleep 2

# Phase 2: import read-write from the configuration and serve.
cat > $W/u.yaml <<YAML
daemon: {control_socket: $W/run/u.sock, pid_file: $W/run/u.pid, state_dir: $W/state}
pools:
  - {name: wz, devices: [$(echo $DEVS | sed 's/ /, /g')]}
iscsi:
  enabled: true
  portal: {address: 0.0.0.0, port: 3260}
  targets:
    - iqn: iqn.2026-12.com.cetuslab.userzfs:write
      luns:
        - {lun: 0, backend: volume, volume: wz/ext4}
nbd:
  enabled: true
  listen: {address: 0.0.0.0, port: 10809}
  exports:
    - {name: nbd, backend: volume, volume: wz/nbd}
YAML
sg disk -c "$D -c $W/u.yaml > $W/d.log 2>&1 &"
sleep 2
c zpool list
c iscsi status
c nbd status
echo "server address: $(ip -4 -o addr show enp0s1 | awk '{print $4}')"
echo SERVER-READY | tee $OUT/server-ready.txt
