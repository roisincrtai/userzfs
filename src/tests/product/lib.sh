# lib.sh — helpers for product test cases. Sourced by run.sh for each case.
#
# Each case runs in its own work directory ($WORK) and sees:
#   $DAEMON  path of userzfsd       $CLI  path of userzfs_cli
#   $SRC_DIR project root           $WORK private temporary directory
# A case reports results with ok/bad (or expect/contains) and exits non-zero
# when any check failed. Background processes recorded with track_pid are
# stopped when the case ends.

PASS=0
FAIL=0
TRACKED_PIDS=()

track_pid() { TRACKED_PIDS+=("$1"); }

case_cleanup() {
    for p in "${TRACKED_PIDS[@]}"; do
        if kill -0 "$p" 2>/dev/null; then kill -TERM "$p" 2>/dev/null; wait "$p" 2>/dev/null; fi
    done
    for f in "$WORK"/run/*.pid; do
        [[ -f "$f" ]] && kill -TERM "$(cat "$f")" 2>/dev/null
    done
}

case_finish() {
    echo "# case $(basename "$0" .sh): $PASS passed, $FAIL failed"
    (( FAIL == 0 ))
}

ok()   { PASS=$((PASS + 1)); echo "ok   - $1"; }
bad()  { FAIL=$((FAIL + 1)); echo "FAIL - $1"; [[ $# -gt 1 ]] && echo "       $2"; }

# expect <description> <expected-exit> <command...>; output is in $OUT
expect() {
    local desc=$1 want=$2
    shift 2
    OUT=$("$@" 2>&1)
    local got=$?
    if [[ $got -eq $want ]]; then ok "$desc"; else bad "$desc" "exit $got (want $want): $OUT"; fi
}

contains() {  # contains <description> <needle>   (checks $OUT)
    if [[ "$OUT" == *"$2"* ]]; then ok "$1"; else bad "$1" "missing '$2' in: $OUT"; fi
}

wait_for() {  # wait_for <seconds> <command...>
    local deadline=$((SECONDS + $1))
    shift
    while (( SECONDS < deadline )); do
        "$@" >/dev/null 2>&1 && return 0
        sleep 0.1
    done
    return 1
}

port_open() { (exec 3<>"/dev/tcp/127.0.0.1/$1") 2>/dev/null; }

