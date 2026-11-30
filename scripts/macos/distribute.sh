#!/bin/bash
# distribute.sh — Developer ID release of UserZFS: sign, notarize, staple.
#
#   scripts/macos/distribute.sh [NOTARY-PROFILE]
#   scripts/macos/distribute.sh --check
#
# Builds (unless USERZFS_SKIP_BUILD=1), signs the app, the disk image and the
# command-line tools with the Developer ID Application certificate (hardened
# runtime, secure timestamp; the app with its sandbox entitlements), submits
# them to Apple's notary service, staples the tickets, checks them with
# Gatekeeper, and writes build/userzfs/dist/direct/:
#
#   UserZFS-<version>.dmg                   notarized and stapled
#   UserZFS-<version>.zip                   the notarized app
#   userzfs-tools-<version>-macos.tar.gz    signed and notarized tools
#
# NOTARY-PROFILE is a notarytool Keychain profile created once with
#   xcrun notarytool store-credentials userzfs-notary ...
# (default: userzfs-notary).
#
# Environment:
#   USERZFS_SIGN_IDENTITY  signing identity (default: the first "Developer ID
#                          Application" identity in the keychain, or the one of
#                          CETUS_STORE_TEAM_ID when set)
#   CETUS_STORE_TEAM_ID    Apple Developer team to pick the identity from
#   USERZFS_SKIP_BUILD     set to 1 to package the existing build
#
# --check verifies the prerequisites (identity, notary profile, tools) and exits.
set -euo pipefail
umask 077
SRC="$(cd "$(dirname "$0")/../.." && pwd)"
if [ -n "${USERZFS_BUILD_DIR:-}" ]; then
    OUT="$USERZFS_BUILD_DIR"
else
    SUPER="$(git -C "$SRC" rev-parse --show-superproject-working-tree 2>/dev/null || true)"
    if [ -n "$SUPER" ]; then OUT="$SUPER/build/userzfs"; else OUT="$SRC/build/userzfs"; fi
fi

CHECK=0
PROFILE="userzfs-notary"
case "${1:-}" in
    --check) CHECK=1 ;;
    -h|--help) sed -n '2,30p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
    "") ;;
    *) PROFILE="$1" ;;
esac

fail() { echo "distribute.sh: $*" >&2; exit 1; }

find_identity() {
    if [ -n "${USERZFS_SIGN_IDENTITY:-}" ]; then echo "$USERZFS_SIGN_IDENTITY"; return; fi
    /usr/bin/security find-identity -v -p codesigning 2>/dev/null |
        sed -n 's/.*"\(Developer ID Application: .*\)"/\1/p' |
        { if [ -n "${CETUS_STORE_TEAM_ID:-}" ]; then grep "($CETUS_STORE_TEAM_ID)"; else cat; fi; } | head -1
}

IDENTITY="$(find_identity)"
problems=0
command -v xcrun >/dev/null || { echo "missing: xcrun (Xcode command-line tools)"; problems=1; }
if [ -z "$IDENTITY" ]; then echo "missing: a 'Developer ID Application' signing identity"; problems=1; else echo "identity: $IDENTITY"; fi
if xcrun notarytool history --keychain-profile "$PROFILE" >/dev/null 2>&1; then
    echo "notary profile: $PROFILE"
else
    echo "missing: notarytool Keychain profile '$PROFILE' (xcrun notarytool store-credentials $PROFILE)"
    problems=1
fi
if [ "$CHECK" = 1 ]; then exit $problems; fi
[ "$problems" = 0 ] || fail "prerequisites missing (see above)"

if [ "${USERZFS_SKIP_BUILD:-0}" != 1 ]; then "$SRC/scripts/macos/build.sh"; fi
"$SRC/scripts/macos/deploy.sh" --identity "$IDENTITY"

DIST="$OUT/dist"
DIRECT="$DIST/direct"
mkdir -p "$DIRECT"
VERSION="$(/usr/libexec/PlistBuddy -c 'Print :CFBundleShortVersionString' "$DIST/UserZFS.app/Contents/Info.plist")"

notarize() {  # notarize LABEL FILE
    echo "notarizing $1 ..."
    xcrun notarytool submit "$2" --keychain-profile "$PROFILE" --wait --timeout 1h ||
        fail "notarization of $1 failed (xcrun notarytool log <id> --keychain-profile $PROFILE)"
}

# The app (submitted as a zip), then stapled.
ZIP="$DIRECT/UserZFS-$VERSION.zip"
/usr/bin/ditto -c -k --keepParent "$DIST/UserZFS.app" "$ZIP"
notarize app "$ZIP"
xcrun stapler staple "$DIST/UserZFS.app"
xcrun stapler validate "$DIST/UserZFS.app"
/usr/sbin/spctl --assess --type execute --verbose=2 "$DIST/UserZFS.app"
/bin/rm -f "$ZIP"
/usr/bin/ditto -c -k --keepParent "$DIST/UserZFS.app" "$ZIP"

# The disk image, rebuilt around the stapled app (not re-signed), then
# notarized and stapled.
"$SRC/scripts/macos/deploy.sh" --identity "$IDENTITY" --dmg-only >/dev/null
DMG="$DIST/UserZFS-$VERSION.dmg"
notarize dmg "$DMG"
xcrun stapler staple "$DMG"
xcrun stapler validate "$DMG"
/usr/sbin/spctl --assess --type open --context context:primary-signature --verbose=2 "$DMG"
cp "$DMG" "$DIRECT/"

# Command-line tools: notarized as a zip (stapling does not apply to bare binaries).
TAR="$DIST/userzfs-tools-$VERSION-macos.tar.gz"
TZIP="$DIST/userzfs-tools-$VERSION-macos.zip"
WORK="$(mktemp -d "${TMPDIR:-/tmp}/userzfs-tools.XXXXXX")"
trap '/bin/rm -rf "$WORK"' EXIT
/usr/bin/tar -C "$WORK" -xzf "$TAR"
/usr/bin/ditto -c -k --keepParent "$WORK/userzfs-$VERSION" "$TZIP"
notarize tools "$TZIP"
cp "$TAR" "$DIRECT/"
/bin/rm -f "$TZIP"

echo "release files in $DIRECT:"
ls -1 "$DIRECT"
