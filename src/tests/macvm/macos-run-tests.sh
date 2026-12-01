#!/bin/bash
# macos-run-tests.sh — runs the unit and product suites from a staged build
# on a macOS guest without developer tools, as an ordinary user.
#
#   macos-run-tests.sh STAGE OUT
#
# STAGE (made by stage-macos.sh on the build machine) holds bin/, lib/,
# tests/ and src/ (share/, testdata/ and src/tests/ of the project).  Results go to
# OUT/unit.txt and OUT/product.txt; the last line printed is the summary.
set -uo pipefail
STAGE=${1:?usage: macos-run-tests.sh STAGE OUT}
OUT=${2:?usage: macos-run-tests.sh STAGE OUT}
[[ $(id -u) -ne 0 ]] || { echo "run as an ordinary user, not root"; exit 2; }
W=$(mktemp -d /tmp/uzstage.XXXXXX)
trap 'rm -rf "$W"' EXIT
cp -R "$STAGE/bin" "$STAGE/lib" "$STAGE/tests" "$STAGE/UserZFS.app" "$W/"
cp -R "$STAGE/src" "$W/src"            # project root: share/, testdata/, src/tests/
export DYLD_LIBRARY_PATH="$W/lib"
export USERZFS_SOURCE_DIR="$W/src"
export NBD_PROBE="$W/tests/nbd_probe" UI_PROBE="$W/tests/userzfs-ui-probe"
export GOLDEN_UNPACK="$W/tests/golden_unpack" GOLDEN_POOLS="$W/src/testdata/golden/pools"
mkdir -p "$OUT"
{ sw_vers; uname -m; id -un; } > "$OUT/system.txt"
(cd "$W" && "$W/tests/userzfs_unit_tests" > "$OUT/unit.txt" 2>&1); u=$?
bash "$W/src/src/tests/product/run.sh" "$W/bin/userzfsd" "$W/bin/userzfs_cli" > "$OUT/product.txt" 2>&1; p=$?
echo "unit: $(tail -1 "$OUT/unit.txt")"
grep -E "^# matrix" "$OUT/product.txt"
echo "macos-run-tests done (unit $u, product $p)"
