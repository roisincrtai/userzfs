#!/bin/bash
# check-written.sh — stock OpenZFS checks pools that libuserzfs wrote.
#
#   check-written.sh DIR
#
# DIR holds one folder per pool, named after the pool (made by the mkpool
# tool or the write.sh product case): <pool>/*.img and <pool>.sha (SHA-256 of
# each volume as userzfs wrote it).  For each pool, on
# a scratch copy of the images: zdb block traversal with checksum
# verification and leak check, import (no mounts), scrub, volume SHA-256,
# export, and a second zdb pass after native ZFS wrote to the pool.
# Writes DIR/<pool>.log and prints one PASS/FAIL line per pool.  Run as root.
set -uo pipefail
DIR=${1:?usage: check-written.sh DIR}
SCRATCH=$(mktemp -d /var/tmp/uzw.XXXXXX)
CHECKED=()
LOOPS=()
cleanup() {
    for p in "${CHECKED[@]}"; do zpool list "$p" > /dev/null 2>&1 && zpool export -f "$p" 2>/dev/null; done
    for l in "${LOOPS[@]}"; do losetup -d "$l" 2>/dev/null; done
    rm -rf "$SCRATCH"
}
# Pools made on block devices have "disk" leaves, which ZFS on Linux opens
# only as block devices: such images are attached as loop devices and the
# import looks in a folder of links to them.
loop_dir() {   # loop_dir <image folder> -> prints the folder of links
    local dir="$1.loops"
    mkdir -p "$dir"
    for f in "$1"/*.img; do
        local l
        l=$(losetup -f --show "$f") || return 1
        LOOPS+=("$l")
        ln -sf "$l" "$dir/$(basename "$f" .img)"
    done
    echo "$dir"
}
# Exports may meet a zvol device that udev still holds: retry.
export_pool() {
    udevadm settle 2>/dev/null
    for _ in 1 2 3 4 5 6 7 8 9 10; do zpool export "$1" 2>/dev/null && return 0; sleep 1; done
    zpool export "$1"
}
# Destroys may meet a zvol device of the dataset (or a snapshot's, with
# snapdev=visible) that udev still holds: retry while "busy".
destroy_retry() {
    local out
    for _ in 1 2 3 4 5 6 7 8 9 10; do
        udevadm settle 2>/dev/null
        out=$(zfs destroy "$@" 2>&1) && return 0
        echo "$out"
        grep -q "is busy" <<< "$out" || return 1
        sleep 1
    done
    return 1
}
drop_loops() {
    for l in "${LOOPS[@]}"; do losetup -d "$l" 2>/dev/null; done
    LOOPS=()
}
trap cleanup EXIT

overall=0
for d in "$DIR"/*/; do
    p=$(basename "$d")
    [[ "$p" == native ]] && continue
    if zpool list "$p" > /dev/null 2>&1; then echo "SKIP $p: a pool of that name is imported"; continue; fi
    CHECKED+=("$p")
    log="$DIR/$p.log"
    img="$SCRATCH/$p"
    mkdir -p "$img"
    cp --sparse=always "$d"*.img "$img/"
    fail=()
    {
        echo "== zdb -bcc (written by userzfs)"
        zdb -e -p "$img" -bcc "$p" 2>&1
    } > "$log" 2>&1
    rc=$?
    [[ $rc -eq 0 ]] || fail+=("zdb exit $rc")
    grep -q "No leaks (block sum matches space maps exactly)" "$log" || fail+=("zdb leak check")

    src="$img"
    if grep -q "type: 'disk'" <(zdb -e -p "$img" -C "$p" 2>/dev/null); then
        src=$(loop_dir "$img") || fail+=("loop devices")
        echo "== disk leaves: importing from loop devices" >> "$log"
    fi
    if zpool import -N -d "$src" "$p" >> "$log" 2>&1; then
        {
            echo "== zpool status"; zpool status -v "$p"
            echo "== zpool scrub"; zpool scrub -w "$p"; zpool status -v "$p"
            echo "== zfs list"; zfs list -H -p -t all -o name,type,used,refer,volsize,volblocksize -r "$p"
        } >> "$log" 2>&1
        zpool status -x "$p" | grep -q "is healthy" || fail+=("pool not healthy after scrub")
        grep -q "scrub repaired 0B" "$log" || fail+=("scrub repaired data")
        if [[ -f "$DIR/$p.sha" ]]; then
            udevadm settle 2>/dev/null
            while read -r sum vol; do
                [[ -n "$vol" ]] || continue
                if [[ "$vol" == *@* ]]; then   # snapshot devices appear with snapdev=visible
                    zfs set snapdev=visible "${vol%@*}" 2>> "$log"; udevadm settle 2>/dev/null
                fi
                for _ in $(seq 1 50); do [[ -e /dev/zvol/$vol ]] && break; sleep 0.2; done
                got=$(sha256sum < "/dev/zvol/$vol" | cut -d' ' -f1)
                echo "== sha256 $vol $got (userzfs: $sum)" >> "$log"
                [[ "$got" == "$sum" ]] || fail+=("volume $vol differs")
            done < "$DIR/$p.sha"
            # Native ZFS writes into the first volume, so the next userzfs
            # import sees a pool written by both.
            first=$(awk '$2 !~ /@/ {print $2; exit}' "$DIR/$p.sha")
            if [[ -n "$first" && -e /dev/zvol/$first ]]; then
                # No intent log: a written dataset that is destroyed later
                # leaves a 4 KiB zdb "leak" even in pools made by stock ZFS alone.
                zfs set sync=disabled "$first" >> "$log" 2>&1
                dd if=/dev/urandom of="/dev/zvol/$first" bs=64k count=16 seek=3 conv=notrunc status=none
                sync
            fi
        fi
        export_pool "$p" >> "$log" 2>&1 || fail+=("export failed")
        {
            echo "== zdb -bcc (after native writes)"
            zdb -e -p "$img" -bcc "$p" 2>&1
        } >> "$log" 2>&1 || fail+=("zdb after native writes")
        [[ $(grep -c "No leaks (block sum matches space maps exactly)" "$log") -eq 2 ]] || fail+=("zdb leak check after native writes")
        # Native ZFS destroys every snapshot (and so every clone first): its
        # destroys walk the deadlists libuserzfs wrote.
        if zpool import -N -d "$src" "$p" >> "$log" 2>&1; then
            for c in $(zfs list -H -o name,origin -t volume,filesystem -r "$p" | awk '$2 != "-" {print $1}'); do
                destroy_retry -r "$c" >> "$log" 2>&1 || fail+=("native destroy of clone $c")
            done
            for s in $(zfs list -H -o name -t snapshot -r "$p"); do
                destroy_retry "$s" >> "$log" 2>&1 || fail+=("native destroy of $s")
            done
            zpool sync "$p"; sleep 1; zpool sync "$p"
            export_pool "$p" >> "$log" 2>&1 || fail+=("export after native destroys")
            {
                echo "== zdb -bcc (after native snapshot destroys)"
                zdb -e -p "$img" -bcc "$p" 2>&1
            } >> "$log" 2>&1 || fail+=("zdb after native destroys")
            [[ $(grep -c "No leaks (block sum matches space maps exactly)" "$log") -eq 3 ]] || fail+=("zdb leak check after native destroys")
        else
            fail+=("re-import for native destroys")
        fi
        drop_loops
        # Keep the natively written images for the reverse check.
        mkdir -p "$DIR/native/$p"
        cp --sparse=always "$img"/*.img "$DIR/native/$p/"
    else
        fail+=("import failed")
    fi
    if [[ ${#fail[@]} -eq 0 ]]; then
        echo "PASS $p"
    else
        overall=1
        echo "FAIL $p: ${fail[*]}"
    fi
    rm -rf "$img"
done
echo "check-written done ($overall)"
exit $overall
