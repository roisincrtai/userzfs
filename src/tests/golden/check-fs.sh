#!/bin/bash
# check-fs.sh — stock OpenZFS checks filesystems that libuserzfs wrote
# (milestone M7 interop).  Runs as root in a Linux guest with stock ZFS.
#
#   check-fs.sh verify DIR POOL
#     DIR/POOL/d0.img and DIR/POOL.uzfs.manifest come from `mkpool --fs`
#     (or --fs-reopen).  On a scratch copy: zdb -bcc (checksums, leak check),
#     import with an altroot (mounting every filesystem), the manifest of
#     the mounted tree compared with userzfs's, scrub, then native writes in
#     every filesystem (files, a hard link, xattrs, a directory, renames and
#     deletes of userzfs-made files, chmod), the new manifest written to
#     DIR/POOL.native.manifest, export, zdb -bcc again, and the image copied
#     back to DIR/POOL/d0.img for userzfs to read.
#   check-fs.sh final DIR POOL
#     the same checks without native writes; the image is not copied back.
#
# Writes DIR/POOL.MODE.log; prints PASS or FAIL with the reasons.
set -uo pipefail
MODE=${1:?usage: check-fs.sh verify|final DIR POOL}
DIR=${2:?}
P=${3:?}
HERE=$(cd "$(dirname "$0")" && pwd)
W=$(mktemp -d /var/tmp/uzfs-fs.XXXXXX)
MNT=/var/tmp/uzfs-mnt-$P
log="$DIR/$P.$MODE.log"
fail=()
cleanup() {
    zpool list "$P" > /dev/null 2>&1 && zpool export -f "$P" 2>/dev/null
    rm -rf "$W"
}
trap cleanup EXIT
if zpool list "$P" > /dev/null 2>&1; then echo "FAIL $P: a pool of that name is imported"; exit 1; fi
cp --sparse=always "$DIR/$P/d0.img" "$W/"

zdbcheck() {   # zdbcheck LABEL
    echo "== zdb -bcc ($1)" >> "$log"
    zdb -e -p "$W" -bcc "$P" >> "$log" 2>&1
    local rc=$?
    [[ $rc -eq 0 ]] || fail+=("zdb ($1) exit $rc")
    tail -40 "$log" | grep -q "No leaks (block sum matches space maps exactly)" || fail+=("zdb ($1) leak check")
}

manifest() {   # manifest OUT
    local args=()
    while read -r name mp; do
        [[ "$mp" == /* ]] && args+=("$name=$mp")
        while read -r s; do
            [[ -n "$s" ]] && args+=("$s=$mp")
        done < <(zfs list -H -o name -t snapshot -d 1 "$name" 2>/dev/null)
    done < <(zfs list -H -o name,mountpoint -t filesystem -r "$P")
    python3 "$HERE/fs-manifest.py" "${args[@]}" > "$1"
}

: > "$log"
zdbcheck "written by userzfs"
echo "== import" >> "$log"
mkdir -p "$MNT"
# Imported without mounting; every filesystem then gets a mountpoint of its
# own outside the pool, so that no mountpoint directory is created inside a
# parent filesystem and no walk crosses into a child.
if ! zpool import -N -d "$W" "$P" >> "$log" 2>&1; then
    fail+=("import")
else
    while read -r name; do
        zfs set mountpoint="$MNT/${name//\//_}" "$name" >> "$log" 2>&1
        [[ "$(zfs get -H -o value mounted "$name")" == yes ]] || zfs mount "$name" >> "$log" 2>&1 || fail+=("mount $name")
    done < <(zfs list -H -o name -t filesystem -r "$P")
    manifest "$DIR/$P.$MODE.seen.manifest"
    if ! diff -u "$DIR/$P.uzfs.manifest" "$DIR/$P.$MODE.seen.manifest" > "$DIR/$P.$MODE.diff"; then
        fail+=("manifest differs ($(grep -c '^[-+][^-+]' "$DIR/$P.$MODE.diff") lines, see $P.$MODE.diff)")
    fi
    echo "== scrub" >> "$log"
    zpool scrub -w "$P" >> "$log" 2>&1
    zpool status -v "$P" >> "$log" 2>&1
    zpool status -v "$P" | grep -q "errors: No known data errors" || fail+=("scrub errors")
    zpool status "$P" | grep -E "scan:.*repaired 0B.* 0 errors" > /dev/null || fail+=("scrub repaired or found errors")
    if [[ "$MODE" == verify ]]; then
        echo "== native writes" >> "$log"
        i=0
        while read -r name mp; do
            [[ "$mp" == /* ]] || continue
            i=$((i + 1))
            echo "native file $i" > "$mp/native-$i"
            head -c $((300000 + i)) /dev/urandom > "$mp/native-big-$i"
            echo "to be deleted by userzfs" > "$mp/native-del-$i"
            python3 -c "import os,sys; os.setxattr(sys.argv[1], 'user.native', b'v' * 300); os.setxattr(sys.argv[1], 'user.nbig', os.urandom(40000))" "$mp/native-big-$i" >> "$log" 2>&1
            mkdir -p "$mp/native-dir-$i/sub"
            echo inside > "$mp/native-dir-$i/sub/f"
            [[ -f "$mp/hard1" ]] && ln "$mp/hard1" "$mp/native-hardlink-$i"
            [[ -f "$mp/hello.txt" ]] && mv "$mp/hello.txt" "$mp/hello-renamed-natively.txt"
            [[ -f "$mp/many/entry-number-20" ]] && rm "$mp/many/entry-number-20"
            [[ -f "$mp/odd-1500" ]] && chmod 0700 "$mp/odd-1500"
            [[ -f "$mp/xattrs" ]] && python3 -c "import os,sys; os.removexattr(sys.argv[1], 'user.small')" "$mp/xattrs" >> "$log" 2>&1
            [[ -f "$mp/prng-200k" ]] && dd if=/dev/urandom of="$mp/prng-200k" bs=4096 seek=10 count=3 conv=notrunc status=none
        done < <(zfs list -H -o name,mountpoint -t filesystem -r "$P")
        sync
        zpool sync "$P"
        manifest "$DIR/$P.native.manifest"
    fi
    echo "== export" >> "$log"
    zpool export "$P" >> "$log" 2>&1 || fail+=("export")
    zdbcheck "after native mount$([[ $MODE == verify ]] && echo ' and writes')"
    if [[ "$MODE" == verify && ${#fail[@]} -eq 0 ]]; then
        cp --sparse=always "$W/d0.img" "$DIR/$P/d0.img"
    fi
fi
if [[ ${#fail[@]} -eq 0 ]]; then
    echo "PASS $P ($MODE)"
else
    echo "FAIL $P ($MODE): ${fail[*]}"
    exit 1
fi
