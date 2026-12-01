#!/bin/bash
# make-native-fs.sh — stock OpenZFS makes golden pools with filesystems for
# libuserzfs to read (and write into): every kind of object, xattrs in SA and
# directory form, POSIX ACLs (stored as xattrs), name rules, a snapshot with
# an unlinked-but-open file in its delete queue, legacy ZPL versions 1-4 and
# an upgrade to 5, and an intent log left unreplayed.  Black-box use of the
# stock tools only.  Run as root in the zfs-ref guest.
#
#   make-native-fs.sh OUTDIR
#
# For each pool OUTDIR/<pool>/: vdevs/d0.img.xz, fs.manifest (fs-manifest.py
# of every filesystem and snapshot), zfs-list.tsv, zpool-get.tsv, made-by.txt.
# Then pack-golden.py OUTDIR <userzfs>/testdata/golden/fs-pools turns the
# images into the repository form (binary fixtures live outside src/).
set -euo pipefail
OUT=${1:?usage: make-native-fs.sh OUTDIR}
HERE=$(cd "$(dirname "$0")" && pwd)
mkdir -p "$OUT"
W=$(mktemp -d /var/tmp/nfs.XXXXXX)
ALT=$W/alt
trap 'for p in g-fs g-fsv g-zil; do zpool export -f $p 2>/dev/null || true; done; rm -rf "$W"' EXIT

pyw() { python3 -c "$@"; }

populate() {   # populate MOUNTPOINT RICH(0/1)
    local m=$1 rich=$2
    printf 'hello, stock zfs\n' > "$m/hello.txt"
    : > "$m/empty"
    head -c 1500 /dev/urandom > "$m/odd-1500"
    head -c 300000 /dev/urandom > "$m/prng-300k"
    dd if=/dev/urandom of="$m/sparse" bs=4096 count=1 status=none
    dd if=/dev/urandom of="$m/sparse" bs=65536 count=2 seek=50 conv=notrunc status=none
    mkdir -p "$m/a/b/c/d"
    head -c 12345 /dev/urandom > "$m/a/b/c/d/deep.bin"
    ln -s hello.txt "$m/link-short"
    ln -s "a/$(printf 'L%.0s' $(seq 1 300))" "$m/link-long"
    head -c 3000 /dev/urandom > "$m/hard1"
    ln "$m/hard1" "$m/a/hard2"
    ln "$m/hard1" "$m/a/b/hard3"
    mkfifo "$m/fifo"
    mknod "$m/chardev" c 5 1
    mknod "$m/blockdev" b 7 3
    pyw "import socket,sys; s=socket.socket(socket.AF_UNIX); s.bind(sys.argv[1])" "$m/socket"
    printf 'x' > "$m/mode-0604"; chmod 0604 "$m/mode-0604"
    printf 'x' > "$m/setuid"; chmod 4755 "$m/setuid"
    mkdir "$m/sticky"; chmod 1777 "$m/sticky"
    printf 'x' > "$m/owned"; chown 1000:1000 "$m/owned"
    touch -d '2017-07-14 02:40:00' "$m/hello.txt"
    printf 'xattrs\n' > "$m/xattrs"
    pyw "import os,sys
p=sys.argv[1]
os.setxattr(p,'user.small',b's'*40)
os.setxattr(p,'user.medium',os.urandom(2000))
os.setxattr(p,'user.big',os.urandom(50000))
os.setxattr(p,'user.empty',b'')
os.setxattr(os.path.dirname(p)+'/a','user.on-a-dir',b'dir')" "$m/xattrs"
    if [[ $rich == 1 ]]; then
        mkdir "$m/many"
        for i in $(seq 1 3000); do printf '%d\n' "$i" > "$m/many/entry-with-a-long-name-$i"; done
        printf 'u\n' > "$m/unicode-$(printf '\xc3\xa9t\xc3\xa9')-$(printf '\xe6\x97\xa5')"
        printf 'n\n' > "$m/$(printf 'n%.0s' $(seq 1 255))"
        head -c 1000000 /dev/urandom > "$m/big-1m"
    fi
}

manifest() {   # manifest POOL OUTFILE
    local args=()
    while read -r name mp; do
        [[ "$mp" == /* ]] || continue
        args+=("$name=$mp")
        while read -r s; do [[ -n "$s" ]] && args+=("$s=$mp"); done < <(zfs list -H -o name -t snapshot -d 1 "$name")
    done < <(zfs list -H -o name,mountpoint -t filesystem -r "$1")
    python3 "$HERE/fs-manifest.py" "${args[@]}" > "$2"
}

finish() {   # finish POOL
    local p=$1 d="$OUT/$1"
    mkdir -p "$d/vdevs"
    sync; zpool sync "$p"
    manifest "$p" "$d/fs.manifest"
    zfs list -H -p -t all -o name,type,used,avail,refer,volsize,volblocksize,recordsize,compression,origin -r "$p" > "$d/zfs-list.tsv"
    zpool get -H -p all "$p" > "$d/zpool-get.tsv"
    zfs get -H -p -t all all -r "$p" > "$d/zfs-get.tsv"
    : > "$d/volumes.sha256"
    zpool export "$p"
    { zfs version; uname -srm; date -u +%FT%TZ; } > "$d/made-by.txt"
    xz -T1 -6 -c "$W/$p/d0.img" > "$d/vdevs/d0.img.xz"
    echo "made $p"
}

# 1. g-fs: default features; SA xattrs with large dnodes, dir xattrs, POSIX
#    ACLs, name rules, a snapshot holding a queued (unlinked, open) file.
mkdir -p "$W/g-fs"; truncate -s 512M "$W/g-fs/d0.img"
zpool create -o ashift=12 -O mountpoint=none g-fs "$W/g-fs/d0.img"
zfs create -o mountpoint="$ALT/g-fs/sa" -o xattr=sa -o dnodesize=auto -o acltype=posix g-fs/sa
populate "$ALT/g-fs/sa" 1
# POSIX ACLs (S36 §4.11), written as the kernel's xattr format (no setfacl needed).
python3 - "$ALT/g-fs/sa" <<'EOF2'
import os, struct, sys
m = sys.argv[1]
def acl(entries):
    return struct.pack("<I", 2) + b"".join(struct.pack("<HHI", t, p, i) for t, p, i in entries)
U = 0xFFFFFFFF
os.setxattr(m + "/hello.txt", "system.posix_acl_access", acl([(1, 6, U), (2, 6, 1234), (4, 4, U), (0x10, 6, U), (0x20, 4, U)]))
os.setxattr(m + "/a", "system.posix_acl_default", acl([(1, 7, U), (4, 5, U), (8, 5, 50), (0x10, 5, U), (0x20, 5, U)]))
EOF2
zfs create -o mountpoint="$ALT/g-fs/dirx" -o xattr=dir g-fs/dirx
populate "$ALT/g-fs/dirx" 0
zfs create -o mountpoint="$ALT/g-fs/ci" -o casesensitivity=insensitive g-fs/ci
populate "$ALT/g-fs/ci" 0
printf 'u\n' > "$ALT/g-fs/ci/Caf$(printf '\xc3\xa9').txt"
unicode_names() {   # unicode_names DIR: names needing text preparation (S35 §5.2)
    local d=$1
    for n in "$(printf 'r\xc3\xa9sum\xc3\xa9-nfc')" "$(printf 're\xcc\x81sume\xcc\x81-nfd')" \
             "$(printf '\xc3\x9cBER-gro\xc3\x9f')" "$(printf '\xed\x95\x9c\xea\xb5\xad\xec\x96\xb4')" \
             "$(printf '\xe6\x97\xa5\xe6\x9c\xac\xe8\xaa\x9e')" "$(printf '\xef\xac\x81le-ligature')" \
             "$(printf '\xce\xa3\xce\xbf\xcf\x86\xce\xaf\xce\xb1')" "$(printf 'o\xcc\x88\xcc\xa3-marks')"; do
        printf '%s\n' "$n" > "$d/$n" 2>/dev/null || true
    done
    mkdir -p "$d/$(printf '\xc3\xa9t\xc3\xa9-dir')"
    for i in $(seq 1 60); do printf '%d\n' "$i" > "$d/$(printf '\xc3\xa9t\xc3\xa9-dir')/$(printf 'f\xc3\xbcr')-$i"; done
}
unicode_names "$ALT/g-fs/ci"
zfs create -o mountpoint="$ALT/g-fs/formd" -o normalization=formD g-fs/formd
populate "$ALT/g-fs/formd" 0
printf 'u\n' > "$ALT/g-fs/formd/$(printf '\xc3\xa9')l$(printf '\xc3\xa8')ve"
unicode_names "$ALT/g-fs/formd"
zfs create -o mountpoint="$ALT/g-fs/mixed" -o casesensitivity=mixed g-fs/mixed
printf '1\n' > "$ALT/g-fs/mixed/Makefile"; printf '2\n' > "$ALT/g-fs/mixed/makefile"
unicode_names "$ALT/g-fs/mixed"
zfs create -o mountpoint="$ALT/g-fs/kc" -o normalization=formKC -o casesensitivity=insensitive g-fs/kc
unicode_names "$ALT/g-fs/kc"
# Legacy znodes in a feature-flags pool: a version-4 filesystem, and one
# upgraded from 4 to 5 holding objects of both kinds (S33 §5.3, S34 §5.7).
zfs create -o version=4 -o mountpoint="$ALT/g-fs/v4" g-fs/v4
populate "$ALT/g-fs/v4" 0
zfs create -o version=4 -o mountpoint="$ALT/g-fs/up" g-fs/up
populate "$ALT/g-fs/up" 0
zfs upgrade -V 5 g-fs/up
printf 'written after the upgrade\n' > "$ALT/g-fs/up/after-upgrade.txt"
chmod 0640 "$ALT/g-fs/up/empty"
# Snapshot while a file is unlinked but still open (its object is queued).
python3 - "$ALT/g-fs/sa" <<'EOF'
import os, subprocess, sys
m = sys.argv[1]
f = open(m + "/open-unlinked", "wb"); f.write(os.urandom(70000)); f.flush(); os.fsync(f.fileno())
os.unlink(m + "/open-unlinked")
subprocess.run(["sync"], check=True)
subprocess.run(["zfs", "snapshot", "g-fs/sa@snap1"], check=True)
f.close()
EOF
# A filesystem rolled back, unmounted, to a snapshot holding a queued object:
# its delete queue still holds the object for the next read-write user to
# drain (S33 §5.4; a rollback restores the queue of the snapshot).
zfs create -o mountpoint="$ALT/g-fs/dq" g-fs/dq
printf 'kept\n' > "$ALT/g-fs/dq/kept.txt"
python3 - "$ALT/g-fs/dq" <<'EOF'
import os, subprocess, sys
m = sys.argv[1]
f = open(m + "/queued", "wb"); f.write(os.urandom(90000)); f.flush(); os.fsync(f.fileno())
os.unlink(m + "/queued")
subprocess.run(["sync"], check=True)
subprocess.run(["zfs", "snapshot", "g-fs/dq@q"], check=True)
f.close()
EOF
zfs unmount g-fs/dq
zfs rollback g-fs/dq@q
zfs set mountpoint=none g-fs/dq
printf 'after the snapshot\n' >> "$ALT/g-fs/sa/hello.txt"
rm "$ALT/g-fs/sa/prng-300k"
finish g-fs

# 2. g-fsv: pool version 28 with ZPL versions 1-4 (legacy znodes, V0 and FUID
#    ACLs), and a version-4 filesystem upgraded to 5 with files of both kinds.
mkdir -p "$W/g-fsv"; truncate -s 256M "$W/g-fsv/d0.img"
zpool create -o version=28 -o ashift=9 -O mountpoint=none g-fsv "$W/g-fsv/d0.img"
for v in 1 2 3 4; do
    zfs create -o version=$v -o mountpoint="$ALT/g-fsv/v$v" g-fsv/v$v
    populate "$ALT/g-fsv/v$v" 0
done
zfs create -o version=4 -o mountpoint="$ALT/g-fsv/up" g-fsv/up
populate "$ALT/g-fsv/up" 0
zfs upgrade -V 5 g-fsv/up
printf 'written after the upgrade\n' > "$ALT/g-fsv/up/after-upgrade.txt"
chmod 0640 "$ALT/g-fsv/up/odd-1500"    # an old file's attributes rewritten (S34 §5.7)
finish g-fsv

# 3. g-zil: synchronous writes recorded in the intent log while the pool is
#    frozen, so the exported image keeps a log that was never replayed.
mkdir -p "$W/g-zil"; truncate -s 256M "$W/g-zil/d0.img"
zpool create -o ashift=12 -O mountpoint=none g-zil "$W/g-zil/d0.img"
zfs create -o mountpoint="$ALT/g-zil/fs" g-zil/fs
printf 'committed before the freeze\n' > "$ALT/g-zil/fs/committed.txt"
printf 'to be renamed\n' > "$ALT/g-zil/fs/old-name"
printf 'to be removed\n' > "$ALT/g-zil/fs/doomed"
zfs create -s -V 8M -b 16K g-zil/vol
udevadm settle; for _ in $(seq 1 50); do [ -e /dev/zvol/g-zil/vol ] && break; sleep 0.2; done
dd if=/dev/urandom of=/dev/zvol/g-zil/vol bs=1M count=8 oflag=direct status=none
# A first synchronous write makes each log chain exist (its header committed)
# before the freeze; the records written after it stay in the log.
printf 'warm\n' > "$ALT/g-zil/fs/warmup"; python3 -c "import os,sys; fd=os.open(sys.argv[1], os.O_RDWR); os.fsync(fd)" "$ALT/g-zil/fs/warmup"
dd if=/dev/urandom of=/dev/zvol/g-zil/vol bs=4k count=1 oflag=direct,sync conv=notrunc status=none
sync; zpool sync g-zil; sleep 6; zpool sync g-zil
zpool freeze g-zil
sleep 2
# Records of many kinds: writes (embedded and indirect), create, mkdir,
# symlink, link, rename, remove, setattr, truncate, SA xattrs.
for i in 1 2 3; do dd if=/dev/urandom of="$ALT/g-zil/fs/sync-$i" bs=8k count=4 oflag=sync status=none; done
dd if=/dev/urandom of="$ALT/g-zil/fs/indirect" bs=128k count=3 oflag=sync status=none
mkdir "$ALT/g-zil/fs/newdir"; ln -s committed.txt "$ALT/g-zil/fs/newlink"; ln "$ALT/g-zil/fs/sync-1" "$ALT/g-zil/fs/newdir/hard"
mv "$ALT/g-zil/fs/old-name" "$ALT/g-zil/fs/newdir/new-name"; rm "$ALT/g-zil/fs/doomed"
chmod 0600 "$ALT/g-zil/fs/sync-2"; truncate -s 1000 "$ALT/g-zil/fs/sync-3"
python3 -c "import os,sys; os.setxattr(sys.argv[1], 'user.logged', b'x' * 50)" "$ALT/g-zil/fs/sync-2"
python3 -c "import os,sys; fd=os.open(sys.argv[1], os.O_RDWR); os.fsync(fd)" "$ALT/g-zil/fs/sync-2"
sync -f "$ALT/g-zil/fs/newdir/new-name"
dd if=/dev/urandom of=/dev/zvol/g-zil/vol bs=4k count=3 seek=7 oflag=direct,sync conv=notrunc status=none
dd if=/dev/urandom of=/dev/zvol/g-zil/vol bs=64k count=4 seek=20 oflag=direct,sync conv=notrunc status=none
mkdir -p "$OUT/g-zil/vdevs"
zfs list -H -p -t all -o name,type,used,avail,refer,volsize,volblocksize,recordsize,compression,origin -r g-zil > "$OUT/g-zil/zfs-list.tsv"
: > "$OUT/g-zil/volumes.sha256"
printf 'g-zil/fs:/committed.txt\n' > "$OUT/g-zil/fs.expected"
# The pool cannot sync any more; the image is copied as it is on disk.
cp --sparse=always "$W/g-zil/d0.img" "$W/g-zil/copy.img"
cp --sparse=always "$W/g-zil/d0.img" "$W/g-zil/replay.img"
zpool export -f g-zil || true
# What stock ZFS makes of the log: import (claim), mount (replay), record.
mkdir -p "$W/g-zil-replay"; mv "$W/g-zil/replay.img" "$W/g-zil-replay/d0.img"
zpool import -f -N -d "$W/g-zil-replay" g-zil
zfs set mountpoint="$ALT/g-zil-replay" g-zil/fs
[[ "$(zfs get -H -o value mounted g-zil/fs)" == yes ]] || zfs mount g-zil/fs
python3 "$HERE/fs-manifest.py" g-zil/fs="$ALT/g-zil-replay" > "$OUT/g-zil/fs.replayed.manifest"
udevadm settle; for _ in $(seq 1 50); do [ -e /dev/zvol/g-zil/vol ] && break; sleep 0.2; done
echo "$(sha256sum < /dev/zvol/g-zil/vol | cut -d' ' -f1)  g-zil/vol" > "$OUT/g-zil/volumes.replayed.sha256"
zpool export g-zil
{ zfs version; uname -srm; date -u +%FT%TZ; } > "$OUT/g-zil/made-by.txt"
xz -T1 -6 -c "$W/g-zil/copy.img" > "$OUT/g-zil/vdevs/d0.img.xz"
echo "made g-zil"
