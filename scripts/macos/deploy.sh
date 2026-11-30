#!/bin/bash
# deploy.sh — packages a build of UserZFS for this or another Mac.
#
#   scripts/macos/deploy.sh [--identity "Developer ID Application: NAME (TEAM)"] [--install]
#   scripts/macos/deploy.sh --identity ... --dmg-only
#
# Takes the products of scripts/macos/build.sh (build/userzfs/) and writes
# build/userzfs/dist/:
#
#   UserZFS.app                     signed copy (ad-hoc unless --identity)
#   UserZFS-<version>.dmg           disk image with the app and an Applications link
#   userzfs-tools-<version>-macos.tar.gz
#                                   bin/userzfsd, bin/userzfs_cli, lib/, include/, etc/
#
# --install copies the signed app to /Applications.
# --dmg-only rebuilds only the disk image around dist/UserZFS.app as it is
# (used by distribute.sh after the app was notarized and stapled).
# With --identity the code is signed for distribution (hardened runtime,
# secure timestamp); scripts/macos/distribute.sh then notarizes it.
set -euo pipefail
SRC="$(cd "$(dirname "$0")/../.." && pwd)"
if [ -n "${USERZFS_BUILD_DIR:-}" ]; then
    OUT="$USERZFS_BUILD_DIR"
else
    SUPER="$(git -C "$SRC" rev-parse --show-superproject-working-tree 2>/dev/null || true)"
    if [ -n "$SUPER" ]; then OUT="$SUPER/build/userzfs"; else OUT="$SRC/build/userzfs"; fi
fi

IDENTITY="-"
INSTALL=0
DMG_ONLY=0
while [ $# -gt 0 ]; do
    case "$1" in
        --identity) IDENTITY="$2"; shift 2 ;;
        --install) INSTALL=1; shift ;;
        --dmg-only) DMG_ONLY=1; shift ;;
        -h|--help) sed -n '2,20p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
        *) echo "deploy.sh: unknown option $1" >&2; exit 2 ;;
    esac
done

APP_SRC="$OUT/UserZFS.app"
[ -d "$APP_SRC" ] || { echo "deploy.sh: $APP_SRC not found; run scripts/macos/build.sh first" >&2; exit 1; }
VERSION="$(/usr/libexec/PlistBuddy -c 'Print :CFBundleShortVersionString' "$APP_SRC/Contents/Info.plist")"
DIST="$OUT/dist"
mkdir -p "$DIST"

SIGN=(/usr/bin/codesign --force --sign "$IDENTITY")
if [ "$IDENTITY" != "-" ]; then SIGN+=(--options runtime --timestamp); fi
sign() { "${SIGN[@]}" "$@" 2> >(grep -v "replacing existing signature" >&2); }

# --- the app -----------------------------------------------------------------
APP="$DIST/UserZFS.app"
if [ "$DMG_ONLY" = 1 ]; then
    [ -d "$APP" ] || { echo "deploy.sh: $APP not found" >&2; exit 1; }
else
/bin/rm -rf "$APP"
/usr/bin/ditto --norsrc --noextattr --noqtn "$APP_SRC" "$APP"
for lib in "$APP"/Contents/Frameworks/*.dylib; do sign "$lib"; done
sign --entitlements "$SRC/src/ui/Resources/UserZFS.entitlements" "$APP"
/usr/bin/codesign --verify --deep --strict "$APP"
echo "app:   $APP (signed: $IDENTITY)"
fi

# --- disk image --------------------------------------------------------------
DMG="$DIST/UserZFS-$VERSION.dmg"
STAGE="$(mktemp -d "${TMPDIR:-/tmp}/userzfs-dmg.XXXXXX")"
trap '/bin/rm -rf "$STAGE"' EXIT
/usr/bin/ditto "$APP" "$STAGE/UserZFS.app"
ln -s /Applications "$STAGE/Applications"
/bin/rm -f "$DMG"
/usr/bin/hdiutil create -quiet -volname "UserZFS $VERSION" -srcfolder "$STAGE" -format UDZO -ov "$DMG"
if [ "$IDENTITY" != "-" ]; then /usr/bin/codesign --force --sign "$IDENTITY" --timestamp "$DMG"; fi
echo "dmg:   $DMG"
[ "$DMG_ONLY" = 1 ] && exit 0

# --- command-line tools --------------------------------------------------------
TOOLS="$STAGE/userzfs-$VERSION"
mkdir -p "$TOOLS/bin" "$TOOLS/lib" "$TOOLS/include" "$TOOLS/etc/userzfs"
cp "$OUT/bin/userzfsd" "$OUT/bin/userzfs_cli" "$TOOLS/bin/"
for lib in libuserzfs libuserzfsd; do
    real="$(cd "$OUT/lib" && /bin/ls $lib.*.*.*.dylib | head -1)"
    cp "$OUT/lib/$real" "$TOOLS/lib/"
    ln -sf "$real" "$TOOLS/lib/$lib.0.dylib"
    ln -sf "$real" "$TOOLS/lib/$lib.dylib"
done
cp "$SRC/src/libuserzfs/include/userzfs.h" "$SRC/src/userzfsd/include/userzfsd.h" "$TOOLS/include/"
cp "$SRC/share/etc/userzfs.yaml" "$TOOLS/etc/userzfs/"
for f in "$TOOLS"/lib/*.*.*.*.dylib "$TOOLS"/bin/*; do sign "$f"; done
TAR="$DIST/userzfs-tools-$VERSION-macos.tar.gz"
/usr/bin/tar -C "$STAGE" -czf "$TAR" "userzfs-$VERSION"
echo "tools: $TAR"

if [ "$INSTALL" = 1 ]; then
    /bin/rm -rf /Applications/UserZFS.app
    /usr/bin/ditto "$APP" /Applications/UserZFS.app
    echo "installed /Applications/UserZFS.app"
fi
