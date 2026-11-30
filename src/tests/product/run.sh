#!/usr/bin/env bash
# run.sh — product-level test runner.
#
#   run.sh <userzfsd> <userzfs_cli> [case-name-filter]
#
# matrix.tsv lists every feature of the product (one row per zpool/zfs
# subcommand group, pool feature, property, vdev type, filesystem and SMB
# capability, interop, crash and fault scenario) with the milestone that
# delivers it and the case script that tests it. Every case in cases/ runs in a
# private work directory. A row is reported as:
#   PASS     its case ran and passed
#   FAIL     its case ran and failed
#   PENDING  no case yet (its milestone has not landed)
# The run fails if any case fails or if a case covers an ID missing from the
# matrix. Pending rows do not fail the run; they are the remaining work.

set -u

export DAEMON=${1:?usage: run.sh <userzfsd> <userzfs_cli> [filter]}
export CLI=${2:?usage: run.sh <userzfsd> <userzfs_cli> [filter]}
FILTER=${3:-}
HERE=$(cd "$(dirname "$0")" && pwd)
export SRC_DIR=$(cd "$HERE/../../.." && pwd)
MATRIX="$HERE/matrix.tsv"

RESULTS=$(mktemp "${TMPDIR:-/tmp}/userzfs-results.XXXXXX")
trap 'rm -f "$RESULTS"' EXIT

CASE_FAIL=0
for script in "$HERE"/cases/*.sh; do
    name=$(basename "$script" .sh)
    [[ -n "$FILTER" && "$name" != *"$FILTER"* ]] && continue
    covers=$(sed -n 's/^# covers: //p' "$script" | head -1)
    for id in $covers; do
        if ! cut -f1 "$MATRIX" | grep -qx "$id"; then
            echo "ERROR: case $name covers $id, which is not in matrix.tsv"
            CASE_FAIL=1
        fi
    done
    echo "=== case $name"
    work=$(mktemp -d "${TMPDIR:-/tmp}/userzfs-product.XXXXXX")
    WORK="$work" bash "$script"
    rc=$?
    rm -rf "$work"
    for id in $covers; do
        if [[ $rc -eq 0 ]]; then echo "$id PASS"; else echo "$id FAIL"; fi
    done >> "$RESULTS"
    [[ $rc -ne 0 ]] && CASE_FAIL=1
done

echo
echo "=== feature matrix"
awk -F'\t' -v results="$RESULTS" '
    BEGIN { while ((getline line < results) > 0) { split(line, kv, " "); st[kv[1]] = kv[2] } }
    /^#/ || NF < 4 { next }
    {
        s = ($1 in st) ? st[$1] : "PENDING"
        total[$2]++
        if (s == "PASS") { pass++; ok[$2]++ }
        else if (s == "FAIL") { fail++; printf "FAIL     %-9s %-4s %s\n", $1, $4, $3 }
        else pending++
    }
    END {
        n = 0
        for (ar in total) names[++n] = ar
        for (i = 1; i <= n; i++) for (j = i + 1; j <= n; j++) if (names[j] < names[i]) { t = names[i]; names[i] = names[j]; names[j] = t }
        for (i = 1; i <= n; i++) printf "  %-11s %3d / %3d\n", names[i], ok[names[i]] + 0, total[names[i]]
        printf "# matrix: %d passed, %d failed, %d pending (of %d)\n", pass + 0, fail + 0, pending + 0, pass + fail + pending
    }' "$MATRIX"
exit $CASE_FAIL
