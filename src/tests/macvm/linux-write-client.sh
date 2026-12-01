#!/bin/bash
# M3 client on uzfs-lclient: the stock Linux initiator (open-iscsi) puts an
# ext4 filesystem on the writable LUN wz/ext4, fills it, and checks it after
# a logout and a fresh login; the kernel NBD client writes wz/nbd with direct
# I/O and reads it back after reconnecting.  Records the SHA-256 of both
# volumes in /mnt/macvm/out/wz.sha for the native-ZFS check.
S=${SERVER:-172.16.0.17}
POOL=${POOL:-wz}
IQN=${IQN:-iqn.2026-12.com.cetuslab.userzfs:write}
OUT=${OUT:-/mnt/macvm/out}
pass=0; fail=0
ok()  { pass=$((pass+1)); echo "ok   - $1"; }
bad() { fail=$((fail+1)); echo "FAIL - $1"; }
export DEBIAN_FRONTEND=noninteractive
{ command -v iscsiadm >/dev/null && command -v nbd-client >/dev/null; } || sudo apt-get update -qq >/dev/null 2>&1
command -v iscsiadm >/dev/null || sudo apt-get install -y -qq open-iscsi >/dev/null 2>&1
command -v nbd-client >/dev/null || sudo apt-get install -y -qq nbd-client >/dev/null 2>&1
rm -f $OUT/wz.sha $OUT/client-done.txt
lun_dev() { readlink -f /dev/disk/by-path/*$IQN-lun-0 2>/dev/null | head -1; }

echo "== iSCSI: ext4 on wz/ext4"
sudo systemctl start iscsid
sudo iscsiadm -m discovery -t sendtargets -p $S | grep -q $IQN && ok "discovery finds $IQN" || bad "discovery"
sudo iscsiadm -m node -T $IQN -p $S --login >/dev/null && ok "login" || bad "login"
sleep 3
dev=$(lun_dev)
if [ -b "$dev" ]; then ok "LUN 0 is $dev ($(sudo blockdev --getsize64 $dev) bytes)"; else bad "LUN 0 block device"; fi
[ "$(sudo blockdev --getro $dev)" = 0 ] && ok "LUN 0 is writable" || bad "LUN 0 writable"
sudo mkfs.ext4 -q -F $dev && ok "mkfs.ext4" || bad "mkfs.ext4"
sudo mkdir -p /mnt/wz
sudo mount $dev /mnt/wz && ok "mount" || bad "mount"
# Content: copies of system files plus random files of odd sizes.
sudo cp -a /usr/share/doc /mnt/wz/doc 2>/dev/null
sudo cp -a /usr/lib/python3 /mnt/wz/python3 2>/dev/null; sudo rm -rf /mnt/wz/python3/dist-packages
sudo mkdir -p /mnt/wz/rand
for i in $(seq 1 40); do sudo head -c $((RANDOM * 37 + i)) /dev/urandom | sudo tee /mnt/wz/rand/f$i > /dev/null; done
sudo dd if=/dev/urandom of=/mnt/wz/rand/big bs=1M count=16 status=none
(cd /mnt/wz && sudo find . -type f -print0 | sort -z | sudo xargs -0 sha256sum) > /tmp/wz-manifest
echo "   $(wc -l < /tmp/wz-manifest) files, $(sudo du -sh /mnt/wz | cut -f1)"
sudo umount /mnt/wz && ok "umount (data flushed)" || bad "umount"
sudo iscsiadm -m node -T $IQN -p $S --logout >/dev/null && ok "logout" || bad "logout"
sleep 1
sudo iscsiadm -m node -T $IQN -p $S --login >/dev/null && ok "login again" || bad "login again"
sleep 3
dev=$(lun_dev)
sudo fsck.ext4 -n -f $dev > /tmp/wz-fsck 2>&1 && ok "fsck.ext4 clean" || { bad "fsck.ext4"; tail -5 /tmp/wz-fsck; }
sudo mount -o ro $dev /mnt/wz && ok "mount after re-login" || bad "mount after re-login"
(cd /mnt/wz && sudo sha256sum --quiet -c /tmp/wz-manifest) > /tmp/wz-verify 2>&1 && ok "every file matches after re-login" || { bad "files differ"; head /tmp/wz-verify; }
sudo umount /mnt/wz
echo "$(sudo sha256sum $dev | cut -d' ' -f1)  $POOL/ext4" > /tmp/wz.sha
sudo iscsiadm -m node -T $IQN -p $S --logout >/dev/null

echo "== NBD: wz/nbd"
sudo modprobe nbd
head -c $((64 << 20)) /dev/urandom > /tmp/nbd.src
want=$(sha256sum < /tmp/nbd.src | cut -d' ' -f1)
sudo nbd-client -N nbd $S /dev/nbd0 >/dev/null 2>&1 && ok "nbd-client connects" || bad "nbd-client"
[ "$(sudo blockdev --getro /dev/nbd0)" = 0 ] && ok "NBD export is writable" || bad "NBD writable"
sudo dd if=/tmp/nbd.src of=/dev/nbd0 bs=1M oflag=direct status=none && ok "64 MiB written (direct I/O)" || bad "NBD write"
sudo dd if=/tmp/nbd.src of=/dev/nbd0 bs=4096 count=1000 seek=777 skip=3 oflag=direct conv=notrunc status=none   # unaligned-to-volblock rewrite
cp /tmp/nbd.src /tmp/nbd.exp
dd if=/tmp/nbd.src of=/tmp/nbd.exp bs=4096 count=1000 seek=777 skip=3 conv=notrunc status=none
want=$(sha256sum < /tmp/nbd.exp | cut -d' ' -f1)
sudo blockdev --flushbufs /dev/nbd0
sudo nbd-client -d /dev/nbd0 >/dev/null 2>&1; sleep 1
sudo nbd-client -N nbd $S /dev/nbd0 >/dev/null 2>&1
got=$(sudo dd if=/dev/nbd0 bs=1M iflag=direct status=none | sha256sum | cut -d' ' -f1)
[ "$got" = "$want" ] && ok "NBD contents match after reconnect" || bad "NBD contents $got != $want"
echo "$got  $POOL/nbd" >> /tmp/wz.sha
sudo nbd-client -d /dev/nbd0 >/dev/null 2>&1
cp /tmp/wz.sha $OUT/wz.sha
cp /tmp/wz-manifest $OUT/wz-manifest
echo "# client: $pass passed, $fail failed" | tee $OUT/client-done.txt
