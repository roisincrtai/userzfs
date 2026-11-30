#!/bin/bash
# Builds userzfs: libuserzfs, userzfsd, userzfs_cli, the UserZFS app (macOS)
# and the tests.
#
#   scripts/macos/build.sh          release build (RelWithDebInfo)
#   scripts/macos/build.sh debug    debug build
#   scripts/macos/build.sh test     build, then run all test suites
#
# USERZFS_ICON=path/to/icon.svg selects the app icon (share/icon/).
#
# Nothing is built next to the sources. Everything goes into one directory:
#
#   USERZFS_BUILD_DIR, if set;
#   otherwise <superproject>/build/userzfs when this checkout is a git submodule;
#   otherwise ./build/userzfs (ignored by git).
#
#   <out>/bin/          userzfsd, userzfs_cli
#   <out>/lib/          libuserzfs
#   <out>/etc/          userzfs.yaml
#   <out>/UserZFS.app   the UserZFS app (macOS)
#   <out>/cmake/        CMake and SwiftPM intermediates, test binaries
set -euo pipefail
SRC="$(cd "$(dirname "$0")/../.." && pwd)"
if [ -n "${USERZFS_BUILD_DIR:-}" ]; then
    OUT="$USERZFS_BUILD_DIR"
else
    SUPER="$(git -C "$SRC" rev-parse --show-superproject-working-tree 2>/dev/null || true)"
    if [ -n "$SUPER" ]; then OUT="$SUPER/build/userzfs"; else OUT="$SRC/build/userzfs"; fi
fi

MODE="${1:-release}"
case "$MODE" in
    release|test) TYPE=RelWithDebInfo ;;
    debug) TYPE=Debug ;;
    *) echo "usage: $0 [release|debug|test]" >&2; exit 2 ;;
esac

EXTRA=()
if [ "$(uname -s)" = Darwin ]; then
    EXTRA+=("-DUSERZFS_BUILD_UI=${USERZFS_BUILD_UI:-ON}")  # UserZFS.app (needs Swift)
    if [ -n "${USERZFS_ICON:-}" ]; then
        case "$USERZFS_ICON" in /*) icon="$USERZFS_ICON" ;; *) icon="$SRC/$USERZFS_ICON" ;; esac
        EXTRA+=("-DUSERZFS_ICON=$icon")
    fi
fi

mkdir -p "$OUT"
cmake -S "$SRC" -B "$OUT/cmake" -DCMAKE_BUILD_TYPE="$TYPE" -DUSERZFS_OUTPUT_DIR="$OUT" ${EXTRA[@]+"${EXTRA[@]}"}
cmake --build "$OUT/cmake" -j "$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)"

if [ "$MODE" = test ]; then
    ctest --test-dir "$OUT/cmake" --output-on-failure
fi

echo "daemon: $OUT/bin/userzfsd"
echo "cli:    $OUT/bin/userzfs_cli"
[ -d "$OUT/UserZFS.app" ] && echo "app:    $OUT/UserZFS.app"
exit 0
