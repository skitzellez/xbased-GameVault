#!/bin/bash
# The macOS release zip (Apple Silicon): xbased.app from the build, with its
# fonts, mods, cheats and shaders in Contents/Resources, MoltenVK in
# Contents/Frameworks and librashader beside the program, signed ad hoc.
#   tools/release/package_macos.sh [build dir] [out dir] [version]
# Runs on macOS (codesign, ditto).
set -euo pipefail
REPO=$(cd "$(dirname "$0")/../.." && pwd)
BUILD=${1:-$REPO/../build/mac}
OUT=${2:-$REPO/../dist}
VERSION=${3:-$(sed -n 's/^set(XBASED_VERSION \([0-9.]*\))$/\1/p' "$REPO/native/cmake/app_win.cmake")}   # the build's own
APP=$BUILD/xbased.app
[ -x "$APP/Contents/MacOS/xbased" ] || { echo "no $APP: build the xbased target first"; exit 1; }
[ -f "$APP/Contents/Frameworks/libMoltenVK.dylib" ] || { echo "$APP has no MoltenVK (brew install molten-vk, or NC_MOLTENVK)"; exit 1; }
[ -f "$APP/Contents/MacOS/librashader.dylib" ] || { echo "no librashader.dylib in the app (tools/fetch_deps.sh with cargo, then build again)"; exit 1; }
STAGE=$OUT/xbased-$VERSION-macos
mkdir -p "$OUT"
rm -rf "$STAGE"
mkdir -p "$STAGE"

ditto "$APP" "$STAGE/xbased.app"
rm -f "$STAGE/xbased.app/Contents/Resources/mods/README.md"   # (beside the app as MODS.md)
cp "$REPO/mods/README.md" "$STAGE/MODS.md"
strip -S "$STAGE/xbased.app/Contents/MacOS/xbased"
for l in "$STAGE"/xbased.app/Contents/Frameworks/*.dylib "$STAGE"/xbased.app/Contents/MacOS/*.dylib; do
  codesign --force --sign - --timestamp=none "$l"
done
codesign --force --sign - --timestamp=none "$STAGE/xbased.app"
codesign --verify --strict "$STAGE/xbased.app"
cp "$REPO/README.md" "$REPO/COPYING" "$REPO/LICENSE" "$STAGE/"
cp -r "$REPO/licenses" "$STAGE/licenses"
DEPS=${NC_DEPS:-$REPO/../deps}
[ -f "$DEPS/MoltenVK/LICENSE" ] && cp "$DEPS/MoltenVK/LICENSE" "$STAGE/licenses/MoltenVK.license.txt"   # (Apache-2.0)

ZIP=$OUT/xbased-$VERSION-macos-arm64.zip
rm -f "$ZIP"
(cd "$OUT" && ditto -c -k --norsrc --noextattr --keepParent "$(basename "$STAGE")" "$ZIP")
ls -la "$ZIP"
