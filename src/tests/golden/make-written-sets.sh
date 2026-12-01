#!/bin/bash
# make-written-sets.sh — every pool set libuserzfs writes for the native
# check (check-written.sh in the zfs-ref guest), in one go.  Run on the host.
#
#   make-written-sets.sh WORK MKPOOL DAEMON CLI [round2]
#
# WORK holds nfeat/ and nsnap/ (made by make-native-features.sh and
# make-native-snap.sh in the guest).  Without "round2" it writes:
#   WORK/full-a   mkpool pools (stripe, mirror, raidz1-3), mkpool --snap and
#                 --promote pools,
#                 the native default-feature and native-snapshot pools
#                 re-written (--reopen), and the write.sh daemon pools;
#   WORK/full-fs  the default-feature pools with snapshots taken, written
#                 and destroyed by libuserzfs (--reopen-snap).
# With "round2" it re-writes every pool of WORK/full-a/native (what native
# ZFS left after its own writes and destroys) into WORK/full-r2.
set -euo pipefail
W=${1:?usage: make-written-sets.sh WORK MKPOOL DAEMON CLI [round2]}
M=${2:?mkpool}; D=${3:?userzfsd}; C=${4:?userzfs_cli}
HERE=$(cd "$(dirname "$0")" && pwd)

if [[ "${5:-}" == round2 ]]; then
    B="$W/full-r2"; rm -rf "$B"; mkdir -p "$B"
    for src in "$W"/full-a/native/*/; do
        p=$(basename "$src")
        cp -Rf "$src" "$B/$p"
        "$M" --reopen "$p" "$B/$p" > "$B/$p.sha"
    done
    exit 0
fi

A="$W/full-a"; rm -rf "$A"; mkdir -p "$A"; cd "$A"
"$M" w-stripe stripe w-stripe 2 256M vol:32M:16K vol8k:16M:8K > w-stripe.sha
"$M" w-mirror mirror w-mirror 2 256M vol:32M:16K > w-mirror.sha
"$M" w-raidz1 raidz1 w-raidz1 3 256M vol:32M:16K vol4k:8M:4K > w-raidz1.sha
"$M" w-raidz2 raidz2 w-raidz2 4 256M vol:32M:128K > w-raidz2.sha
"$M" w-raidz3 raidz3 w-raidz3 5 256M vol:24M:16K > w-raidz3.sha
for l in stripe:2 mirror:2 raidz1:3; do
    "$M" --snap "s-${l%:*}" "${l%:*}" "s-${l%:*}" "${l#*:}" 256M > "s-${l%:*}.sha"
done
for l in stripe:2 raidz1:3; do
    "$M" --promote "p-${l%:*}" "${l%:*}" "p-${l%:*}" "${l#*:}" 256M > "p-${l%:*}.sha"
done
for p in f-default f-raidz; do cp -Rf "$W/nfeat/$p" "$A/"; "$M" --reopen "$p" "$A/$p" > "$p.sha"; done
for p in n-snap n-snapm; do cp -Rf "$W/nsnap/$p" "$A/"; "$M" --reopen "$p" "$A/$p" > "$p.sha"; done
WRITTEN_OUT="$A" bash "$HERE/../product/run.sh" "$D" "$C" write | tail -1

F="$W/full-fs"; rm -rf "$F"; mkdir -p "$F"
for p in f-default f-raidz; do cp -Rf "$W/nfeat/$p" "$F/"; "$M" --reopen-snap "$p" "$F/$p" > "$F/$p.sha"; done
