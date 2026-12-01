#!/usr/bin/env bash
# covers: ZPOO-007 ZPOO-019 ZPOO-022 ZPOO-029 ZPOO-030 ZPOO-032
#
# scrub.sh — scrub, trim, clear, wait, history and events through userzfsd
# (milestone M9): a mirror of two files has one side damaged; zpool scrub
# repairs it, zpool status reports the repair and the CKSUM counts, zpool
# clear resets them, a second scrub finds nothing; pause and cancel; trim
# reports completion; the history keeps command and internal records; the
# scan record survives export and import.

source "$(dirname "$0")/../lib.sh"
trap case_cleanup EXIT

DEV="$WORK/dev"
mkdir -p "$DEV" "$WORK/run" "$WORK/state"
SOCK="$WORK/run/u.sock"
c() { "$CLI" -s "$SOCK" "$@"; }

echo "daemon: {control_socket: $SOCK, pid_file: $WORK/run/u.pid, state_dir: $WORK/state}" > "$WORK/u.yaml"
"$DAEMON" -c "$WORK/u.yaml" > "$WORK/daemon.log" 2>&1 &
DAEMON_PID=$!
track_pid "$DAEMON_PID"
wait_for 15 "$CLI" -s "$SOCK" daemon ping || bad "daemon started" "$(tail -20 "$WORK/daemon.log")"

c mkfile 128M "$DEV/d0.img" > /dev/null
c mkfile 128M "$DEV/d1.img" > /dev/null
expect "zpool create mirror" 0 c zpool create sm mirror "$DEV/d0.img" "$DEV/d1.img"
expect "zfs create -V" 0 c zfs create -V 16M sm/vol
expect "zfs snapshot" 0 c zfs snapshot sm/vol@s1
expect "zpool sync" 0 c zpool sync sm

# --- nothing to stop or pause yet ---------------------------------------------
expect "zpool scrub -s without a scrub fails" 1 c zpool scrub -s sm
expect "zpool scrub -p without a scrub fails" 1 c zpool scrub -p sm
expect "zpool scrub -e is refused" 1 c zpool scrub -e sm
expect "zpool status before any scrub" 0 c zpool status sm
if [[ "$OUT" != *"scan:"* ]]; then ok "no scan line before the first scrub"; else bad "no scan line" "$OUT"; fi

# --- clean scrub --------------------------------------------------------------
expect "zpool scrub -w (clean)" 0 c zpool scrub -w sm
expect "zpool status after a clean scrub" 0 c zpool status sm
contains "scan line: repaired 0B" "scan: scrub repaired 0B in "
contains "scan line: 0 errors" "with 0 errors on"
contains "no known data errors" "errors: No known data errors"

# --- damage one side of the mirror, scrub repairs it ---------------------------
dd if=/dev/urandom of="$DEV/d1.img" bs=1048576 seek=4 count=8 conv=notrunc 2>/dev/null
expect "zpool scrub -w (damaged child)" 0 c zpool scrub -w sm
expect "zpool status after the repair" 0 c zpool status sm
contains "repair reported" "scan: scrub repaired "
if [[ "$OUT" != *"scrub repaired 0B"* ]]; then ok "repaired more than 0B"; else bad "repaired more than 0B" "$OUT"; fi
contains "still no data errors" "errors: No known data errors"
line=$(echo "$OUT" | grep "d1.img")
cksum=$(echo "$line" | awk '{print $5}')
if [[ -n "$cksum" && "$cksum" != "0" ]]; then ok "CKSUM counted on the damaged child ($cksum)"; else bad "CKSUM on d1" "$OUT"; fi
expect "zpool status -v" 0 c zpool status -v sm

expect "zpool clear" 0 c zpool clear sm
expect "zpool status after clear" 0 c zpool status sm
line=$(echo "$OUT" | grep "d1.img")
if [[ "$(echo "$line" | awk '{print $3 $4 $5}')" == "000" ]]; then ok "counters cleared"; else bad "counters cleared" "$line"; fi
expect "zpool clear of one device" 0 c zpool clear sm "$DEV/d1.img"
expect "zpool clear of an unknown device fails" 1 c zpool clear sm nosuchdisk

expect "second scrub" 0 c zpool scrub -w sm
expect "zpool status after the second scrub" 0 c zpool status sm
contains "second scrub repaired nothing" "scan: scrub repaired 0B in "
line=$(echo "$OUT" | grep "d1.img")
if [[ "$(echo "$line" | awk '{print $5}')" == "0" ]]; then ok "no checksum errors in the second scrub"; else bad "clean second scrub" "$line"; fi

# --- wait, pause, cancel ------------------------------------------------------
expect "zpool wait -t scrub (idle)" 0 c zpool wait -t scrub sm
expect "zpool wait -t bogus fails" 1 c zpool wait -t bogus sm
expect "zpool wait (all activities)" 0 c zpool wait sm
c zpool scrub sm > /dev/null 2>&1
c zpool scrub -p sm > /dev/null 2>&1
c zpool status sm > "$WORK/st.txt" 2>&1
if grep -q "scrub paused since" "$WORK/st.txt" || grep -q "scan: scrub repaired" "$WORK/st.txt"; then
    ok "pause right after start (paused, or already done)"
else
    bad "pause right after start" "$(cat "$WORK/st.txt")"
fi
c zpool scrub -s sm > /dev/null 2>&1
expect "zpool scrub after cancel" 0 c zpool scrub -w sm
expect "zpool list shows the scan" 0 c zpool list sm

# --- trim ---------------------------------------------------------------------
expect "zpool trim -w" 0 c zpool trim -w sm
expect "zpool status -t" 0 c zpool status -t sm
contains "trim completed" "(100% trimmed, completed at"
expect "zpool trim of an unknown device fails" 1 c zpool trim sm nosuchdisk
expect "zpool trim -s without an active trim fails" 1 c zpool trim -s sm
expect "zpool trim -r 64M -w of one device" 0 c zpool trim -w -r 64M sm "$DEV/d0.img"
expect "zpool trim -c without an active trim fails" 1 c zpool trim -c sm
expect "zpool wait -t trim" 0 c zpool wait -t trim sm

# --- history and events -------------------------------------------------------
expect "zpool history" 0 c zpool history sm
contains "history header" "History for 'sm':"
contains "create command recorded" "zpool create sm mirror"
contains "zfs create recorded" "zfs create -V 16M sm/vol"
contains "scrub command recorded" "zpool scrub -w sm"
contains "trim command recorded" "zpool trim -w sm"
if [[ "$OUT" != *"[txg:"* ]]; then ok "no internal records without -i"; else bad "no internal records without -i" "$OUT"; fi
expect "zpool history -il" 0 c zpool history -il sm
contains "internal create record" "] create pool version 5000"
contains "internal scan setup record" "scan setup func=1 mintxg=0 maxtxg="
contains "internal scan done record" "scan done errors=0"
contains "internal trim record" "trim vdev=$DEV/d0.img complete"
contains "long format" "[user "
expect "zpool events" 0 c zpool events
contains "events header" "CLASS"
contains "scrub finish event" "sysevent.fs.zfs.scrub_finish"
contains "checksum ereport" "ereport.fs.zfs.checksum"
contains "trim finish event" "sysevent.fs.zfs.trim_finish"
expect "zpool events -v" 0 c zpool events -v sm
contains "verbose events" "vdev_path"
expect "zpool events -c" 0 c zpool events -c
contains "events cleared" "cleared"

# --- the scan and trim records survive export and import ------------------------
expect "zpool export" 0 c zpool export sm
expect "zpool import" 0 c zpool import -d "$DEV" sm
expect "zpool status after import" 0 c zpool status -t sm
contains "scan record kept" "scan: scrub repaired 0B in "
contains "trim record kept" "(100% trimmed, completed at"
expect "zpool history after import" 0 c zpool history sm
contains "import recorded" "zpool import -d $DEV sm"
expect "zpool export again" 0 c zpool export sm
expect "zpool import -o readonly=on" 0 c zpool import -d "$DEV" -o readonly=on sm
expect "zpool history of a read-only pool" 0 c zpool history sm
contains "read-only history" "zpool create sm mirror"
expect "zpool status of a read-only pool" 0 c zpool status sm
contains "read-only scan line" "scan: scrub repaired"
expect "zpool scrub of a read-only pool fails" 1 c zpool scrub sm
expect "zpool export (read-only)" 0 c zpool export sm

expect "daemon shutdown" 0 c daemon shutdown
wait_for 15 bash -c "! kill -0 $DAEMON_PID 2>/dev/null" && ok "daemon stopped" || bad "daemon stopped"
case_finish
