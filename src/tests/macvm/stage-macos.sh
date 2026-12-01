#!/bin/bash
# stage-macos.sh — copies a macOS build and the test data a guest needs into
# STAGE, for macos-run-tests.sh.  Run on the build machine.
#
#   stage-macos.sh BUILD STAGE      (BUILD: the userzfs output folder, e.g. build/userzfs)
set -euo pipefail
BUILD=${1:?usage: stage-macos.sh BUILD STAGE}
STAGE=${2:?usage: stage-macos.sh BUILD STAGE}
SRC=$(cd "$(dirname "$0")/../../.." && pwd)
rm -rf "$STAGE"/bin "$STAGE"/lib "$STAGE"/tests "$STAGE"/src "$STAGE"/UserZFS.app
mkdir -p "$STAGE"/bin "$STAGE"/lib "$STAGE"/tests "$STAGE"/src/src
cp -f "$BUILD"/bin/* "$STAGE/bin/"
cp -f "$BUILD"/lib/*.dylib "$STAGE/lib/"
for t in "$BUILD"/cmake/tests/*; do [[ -f "$t" && -x "$t" ]] && cp -f "$t" "$STAGE/tests/"; done
cp -R "$BUILD/UserZFS.app" "$STAGE/"
cp -R "$SRC/share" "$STAGE/src/"
rsync -a "$SRC/src/tests" "$STAGE/src/src/"
rsync -a "$SRC/testdata" "$STAGE/src/"   # binary test fixtures (golden pools)
/bin/cp -f "$0" "$(dirname "$0")/macos-run-tests.sh" "$(dirname "$0")/macos-raw-server.sh" "$(dirname "$0")/macos-native-import.sh" "$STAGE/"
echo "staged $(du -sh "$STAGE" | cut -f1) in $STAGE"
