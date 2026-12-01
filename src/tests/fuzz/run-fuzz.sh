#!/usr/bin/env bash
# run-fuzz.sh — seeds the corpora from the golden pools and runs every
# libFuzzer target for a while (doc/testing.md "Fuzzing").
#
#   run-fuzz.sh BUILD_DIR [SECONDS_PER_TARGET] [TARGET...]
#
# BUILD_DIR is a build configured with -DUSERZFS_FUZZ=ON (clang), usually
# with -DUSERZFS_SANITIZE=address,undefined.  Work files go to
# BUILD_DIR/fuzz-work (corpora are kept between runs; crashes land in
# fuzz-work/artifacts/<target>/).  Exit status 1 if any target found a crash,
# a hang or a leak.
set -u
BUILD=${1:?usage: run-fuzz.sh BUILD_DIR [SECONDS] [TARGET...]}
SECS=${2:-60}
shift 2 2>/dev/null || shift $#
TARGETS=("$@")
[[ ${#TARGETS[@]} -eq 0 ]] && TARGETS=(nvlist label uberblock blkptr zap spacemap decompress dnode)
HERE=$(cd "$(dirname "$0")" && pwd)
SRC=$(cd "$HERE/../../.." && pwd)
FUZZ=$BUILD/fuzz
WORK=$BUILD/fuzz-work
mkdir -p "$WORK/images" "$WORK/corpus" "$WORK/artifacts"

UNPACK=$BUILD/tests/golden_unpack
if [[ ! -d "$WORK/corpus/nvlist" && -x "$UNPACK" ]]; then
    for pool in "$SRC"/testdata/golden/pools/*/; do
        name=$(basename "$pool")
        "$UNPACK" "$pool" "$WORK/images/$name" > /dev/null || continue
        "$FUZZ/fuzz_corpus" "$WORK/corpus" "$WORK/images/$name"/*.img > /dev/null || echo "corpus: $name skipped"
        rm -rf "$WORK/images/$name"
    done
fi

export ASAN_OPTIONS=${ASAN_OPTIONS:-detect_leaks=1:abort_on_error=1}
export UBSAN_OPTIONS=${UBSAN_OPTIONS:-print_stacktrace=1:halt_on_error=1}
export LSAN_OPTIONS=${LSAN_OPTIONS:-suppressions=$HERE/lsan.supp}
status=0
printf '%-11s %12s %8s %s\n' target execs corpus result
for t in "${TARGETS[@]}"; do
    mkdir -p "$WORK/corpus/$t" "$WORK/artifacts/$t"
    log=$WORK/$t.log
    "$FUZZ/fuzz_$t" -max_total_time="$SECS" -timeout=10 -rss_limit_mb=2560 -max_len=262144 \
        -artifact_prefix="$WORK/artifacts/$t/" -print_final_stats=1 "$WORK/corpus/$t" > "$log" 2>&1
    rc=$?
    execs=$(grep -E '^stat::number_of_executed_units' "$log" | awk '{print $2}')
    files=$(ls "$WORK/corpus/$t" | wc -l | tr -d ' ')
    if [[ $rc -eq 0 ]]; then res=ok; else res="FAILED (exit $rc, see $log)"; status=1; fi
    printf '%-11s %12s %8s %s\n' "$t" "${execs:-?}" "$files" "$res"
done
exit $status
