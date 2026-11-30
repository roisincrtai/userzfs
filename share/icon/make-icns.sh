#!/bin/bash
# Renders an icon SVG into a macOS .icns with built-in tools only
# (sips rasterises SVG, iconutil packs the iconset).
#   share/icon/make-icns.sh ICON.svg OUT.icns
set -euo pipefail
SVG="$1"
OUT="$2"
WORK="$(mktemp -d "${TMPDIR:-/tmp}/userzfs-icon.XXXXXX")"
trap '/bin/rm -rf "$WORK"' EXIT
SET="$WORK/AppIcon.iconset"
mkdir -p "$SET"
for size in 16 32 128 256 512; do
    sips -z "$size" "$size" -s format png "$SVG" --out "$SET/icon_${size}x${size}.png" >/dev/null
    double=$((size * 2))
    sips -z "$double" "$double" -s format png "$SVG" --out "$SET/icon_${size}x${size}@2x.png" >/dev/null
done
iconutil -c icns -o "$OUT" "$SET"
