#!/bin/bash
# make-golden.sh — creates the golden reference pools with stock ZFS.
#
# Runs as root inside a Linux guest with stock OpenZFS (macvm: a linked clone
# of linux-base with zfsutils-linux installed). It only runs the stock tools
# and records what they print: the pools are black-box observations, used to
# check that userzfs reads foreign pools exactly.
#
#   make-golden.sh OUTDIR
#
# Then record-golden.sh OUTDIR records what stock ZFS reports, from the
# exported images imported read-only (so the record matches the bytes).
# For each pool OUTDIR/<pool>/ gets:
#   vdevs/*.img.xz      the exported pool's file vdevs, compressed
#   zdb-config.txt      zdb -C -e (the label/MOS configuration)
#   zpool-get.tsv       zpool get -H -p all
#   zfs-list.tsv        zfs list -H -p -t all -o name,type,used,avail,refer,volsize,volblocksize,recordsize,compression,origin
#   zfs-get.tsv         zfs get -H -p -t all all
#   volumes.sha256      SHA-256 of the full content of every volume
#   files.sha256        SHA-256 of every regular file in every filesystem
#   made-by.txt         ZFS version, kernel, date
#
# Volume content is reproducible without the pool:
#   lba    sector i (512 bytes) = the 8-byte little-endian value
#          (0x4C42410000000000 | i) repeated 64 times     (compressible)
#   prng   xorshift64* stream with seed 0x9E3779B97F4A7C15, 8 bytes per step,
#          little-endian                                   (incompressible)
#   zero   all zero (holes)
set -euo pipefail
OUT=${1:?usage: make-golden.sh OUTDIR}
WORK=$(mktemp -d /var/tmp/golden.XXXXXX)
mkdir -p "$OUT"
trap 'zpool list -H -o name 2>/dev/null | grep "^g-" | xargs -r -n1 zpool destroy -f; rm -rf "$WORK"' EXIT

pattern() {  # pattern KIND BYTES  -> stdout
    python3 - "$1" "$2" <<'EOF'
import struct, sys
kind, n = sys.argv[1], int(sys.argv[2])
out = sys.stdout.buffer
if kind == "lba":
    for i in range(n // 512):
        out.write(struct.pack("<Q", 0x4C42410000000000 | i) * 64)
elif kind == "prng":
    x = 0x9E3779B97F4A7C15
    M = (1 << 64) - 1
    buf = bytearray()
    for _ in range(n // 8):
        x ^= x >> 12; x ^= (x << 25) & M; x ^= x >> 27
        buf += struct.pack("<Q", (x * 0x2545F4914F6CDD1D) & M)
        if len(buf) >= 1 << 20:
            out.write(buf); buf = bytearray()
    out.write(buf)
else:
    out.write(b"\0" * n)
EOF
}

mkvdevs() {  # mkvdevs POOL COUNT SIZE -> paths
    local d="$WORK/$1"; mkdir -p "$d"
    for i in $(seq 0 $(($2 - 1))); do truncate -s "$3" "$d/d$i.img"; echo "$d/d$i.img"; done
}

volume() {  # volume DATASET SIZE VOLBLOCKSIZE KIND [zfs create options...]
    local ds=$1 size=$2 vbs=$3 kind=$4; shift 4
    zfs create -s -V "$size" -b "$vbs" "$@" "$ds"     # sparse: small pools have little room
    udevadm settle
    local dev="/dev/zvol/$ds"
    for _ in $(seq 1 50); do [ -e "$dev" ] && break; sleep 0.2; done
    local bytes; bytes=$(numfmt --from=iec "$size")
    if [ "$kind" != zero ]; then pattern "$kind" "$bytes" | dd of="$dev" bs=1M iflag=fullblock oflag=direct status=none; fi
    sync
}

files() {  # files MOUNTPOINT   (small files: embedded blocks; a large one; a directory tree)
    local m=$1
    mkdir -p "$m/dir/sub"
    printf 'hello, userzfs\n' > "$m/hello.txt"
    pattern lba 4096 > "$m/dir/lba-4k.bin"
    pattern prng 262144 > "$m/dir/prng-256k.bin"
    pattern lba 3145728 > "$m/dir/sub/lba-3m.bin"
    ln -s hello.txt "$m/link"
    for i in $(seq 1 40); do printf 'file %d\n' "$i" > "$m/dir/sub/f$i"; done
}

record() {  # record POOL  (pool imported) -> metadata, then export and compress the vdevs
    local p=$1 dir="$OUT/$1"
    mkdir -p "$dir/vdevs"
    sync; zpool sync "$p"
    zpool get -H -p all "$p" > "$dir/zpool-get.tsv"
    zfs list -H -p -t all -o name,type,used,avail,refer,volsize,volblocksize,recordsize,compression,origin -r "$p" > "$dir/zfs-list.tsv"
    zfs get -H -p -t all all -r "$p" > "$dir/zfs-get.tsv"
    : > "$dir/volumes.sha256"
    for v in $(zfs list -H -o name -t volume -r "$p"); do
        echo "$(sha256sum < "/dev/zvol/$v" | cut -d' ' -f1)  $v" >> "$dir/volumes.sha256"
    done
    : > "$dir/files.sha256"
    for fs in $(zfs list -H -o name -t filesystem -r "$p"); do
        local mp; mp=$(zfs get -H -o value mountpoint "$fs")
        [ -d "$mp" ] || continue
        (cd "$mp" && find . -xdev -type f -print0 | sort -z | xargs -0 -r sha256sum | sed "s#  \./#  $fs:/#") >> "$dir/files.sha256"
    done
    zpool export "$p"
    zdb -C -e -p "$WORK/$p" "$p" > "$dir/zdb-config.txt" 2>&1 || true
    { zfs version; uname -srm; date -u +%FT%TZ; } > "$dir/made-by.txt"
    for f in "$WORK/$p"/*.img; do xz -T1 -6 -c "$f" > "$dir/vdevs/$(basename "$f").xz"; done
    rm -rf "${WORK:?}/$p"
    echo "golden: $p"
}

# 1. Single file vdev, all default features, a volume of each pattern and
#    compression, a filesystem with files, snapshots and a clone.
zpool create -o ashift=12 -O mountpoint=/g-single g-single $(mkvdevs g-single 1 1G)
volume g-single/vol-lba 8M 16K lba
volume g-single/vol-prng 4M 16K prng -o compression=off
volume g-single/vol-zero 8M 16K zero
volume g-single/vol-gzip 4M 8K lba -o compression=gzip
volume g-single/vol-zstd 2M 64K prng -o compression=zstd
volume g-single/vol-zle 4M 4K lba -o compression=zle
zfs create g-single/fs
files /g-single/fs
zfs snapshot g-single/fs@one
printf 'changed\n' > /g-single/fs/hello.txt
zfs snapshot -r g-single@two
zfs clone g-single/fs@one g-single/fs-clone
zfs create -o recordsize=1M g-single/big
pattern prng 2097152 > /g-single/big/prng-2m.bin
record g-single

# 2. Two-way mirror, ashift 9.
zpool create -o ashift=9 -O mountpoint=none g-mirror mirror $(mkvdevs g-mirror 2 512M)
volume g-mirror/vol 2M 16K prng
volume g-mirror/vol-lba 8M 8K lba
record g-mirror

# 3–5. raidz1/2/3 (read layouts for M1).
zpool create -o ashift=12 -O mountpoint=none g-raidz1 raidz1 $(mkvdevs g-raidz1 3 512M)
volume g-raidz1/vol 2M 16K prng
volume g-raidz1/vol-lba 8M 128K lba
record g-raidz1
zpool create -o ashift=12 -O mountpoint=none g-raidz2 raidz2 $(mkvdevs g-raidz2 5 512M)
volume g-raidz2/vol 2M 16K prng
record g-raidz2
zpool create -o ashift=9 -O mountpoint=none g-raidz3 raidz3 $(mkvdevs g-raidz3 6 512M)
volume g-raidz3/vol 2M 32K prng
record g-raidz3

# 6. Two top-level vdevs (striped), for DVA vdev numbers > 0.
zpool create -o ashift=12 -O mountpoint=none g-stripe $(mkvdevs g-stripe 2 512M)
volume g-stripe/vol 4M 16K prng
record g-stripe

# 7. Legacy: pool version 28, no feature flags.
zpool create -o version=28 -o ashift=9 -O mountpoint=none g-v28 $(mkvdevs g-v28 1 512M)
volume g-v28/vol 16M 8K lba -o compression=lzjb
record g-v28

# 8. Large dnodes and many small files (fat ZAP directories, dnode slots).
zpool create -o ashift=12 -O mountpoint=/g-dnode -O dnodesize=auto -O xattr=sa g-dnode $(mkvdevs g-dnode 1 512M)
mkdir /g-dnode/many
for i in $(seq 1 3000); do printf '%d\n' "$i" > "/g-dnode/many/name-with-some-length-$i"; done
record g-dnode

ls -la "$OUT"
