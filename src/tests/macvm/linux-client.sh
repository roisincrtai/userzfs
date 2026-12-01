#!/bin/bash
# M2 client on uzfs-lclient: the stock Linux initiator (open-iscsi) and the
# kernel NBD client read the volumes userzfsd serves from uzfs-linux, and
# compare them with the SHA-256 native ZFS recorded.
S=${SERVER:-172.16.0.17}   # the server guest's address
IQN=iqn.2026-12.com.cetuslab.userzfs:raidz1
WANT_VOL=bd9d13fbbde779ee7c88d43371d98e141e8dd1c296f79f640c01c6c39fbc39f3
WANT_LBA=b6d6d391d8b9fd030aeefe562d6a9d5cb658ef0a4f36293b7dc227527251d3f6
pass=0; fail=0
ok()  { pass=$((pass+1)); echo "ok   - $1"; }
bad() { fail=$((fail+1)); echo "FAIL - $1"; }
export DEBIAN_FRONTEND=noninteractive
{ command -v iscsiadm >/dev/null && command -v nbd-client >/dev/null; } || sudo apt-get update -qq >/dev/null 2>&1
command -v iscsiadm >/dev/null || sudo apt-get install -y -qq open-iscsi >/dev/null 2>&1
command -v nbd-client >/dev/null || sudo apt-get install -y -qq nbd-client >/dev/null 2>&1
echo "== iSCSI (open-iscsi $(iscsiadm --version | awk '{print $3}'))"
sudo systemctl start iscsid
sudo iscsiadm -m discovery -t sendtargets -p $S | grep -q $IQN && ok "discovery finds $IQN" || bad "discovery"
sudo iscsiadm -m node -T $IQN -p $S --login >/dev/null && ok "login" || bad "login"
sleep 3
for lun in 0 1; do
  dev=$(readlink -f /dev/disk/by-path/*$IQN-lun-$lun 2>/dev/null | head -1)
  want=$([ $lun = 0 ] && echo $WANT_VOL || echo $WANT_LBA)
  if [ -b "$dev" ]; then ok "LUN $lun is $dev ($(sudo blockdev --getsize64 $dev) bytes)"; else bad "LUN $lun block device"; continue; fi
  got=$(sudo sha256sum $dev | cut -d' ' -f1)
  [ "$got" = "$want" ] && ok "LUN $lun SHA-256 matches native ZFS" || bad "LUN $lun SHA-256 $got != $want"
  [ "$(sudo blockdev --getro $dev)" = 1 ] && ok "LUN $lun is read-only" || bad "LUN $lun read-only"
  sudo dd if=/dev/zero of=$dev bs=512 count=1 oflag=direct 2>/dev/null && bad "LUN $lun write refused" || ok "LUN $lun write refused"
done
sudo iscsiadm -m node -T $IQN -p $S --logout >/dev/null && ok "logout" || bad "logout"
echo "== NBD (kernel client)"
sudo modprobe nbd
for e in vol vol-lba; do
  want=$([ $e = vol ] && echo $WANT_VOL || echo $WANT_LBA)
  sudo nbd-client -N $e $S /dev/nbd0 >/dev/null 2>&1 && ok "nbd-client connects to $e" || { bad "nbd-client $e"; continue; }
  got=$(sudo sha256sum /dev/nbd0 | cut -d' ' -f1)
  [ "$got" = "$want" ] && ok "NBD $e SHA-256 matches native ZFS" || bad "NBD $e SHA-256 $got != $want"
  [ "$(sudo blockdev --getro /dev/nbd0)" = 1 ] && ok "NBD $e is read-only" || bad "NBD $e read-only"
  sudo nbd-client -d /dev/nbd0 >/dev/null 2>&1
  sleep 1
done
echo "RESULT: $pass passed, $fail failed"
echo CLIENT-DONE
