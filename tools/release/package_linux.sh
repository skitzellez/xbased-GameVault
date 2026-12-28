#!/bin/bash
# xbased's Linux release: an AppImage of the executable, its fonts, mods and shader presets,
# the docs and licenses, in dist/xbased-<version>-<arch>.AppImage.
#   tools/release/package_linux.sh [build dir] [out dir] [version] [arch: x86_64 (default) or aarch64]
# appimagetool is fetched once into the out dir (or taken from $APPIMAGETOOL), the
# runtime for the arch, which goes in the image, likewise ($APPIMAGE_RUNTIME): the
# versions tried, checked against their SHA-256. $STRIP strips another arch's build.
set -euo pipefail
REPO=$(cd "$(dirname "$0")/../.." && pwd)
BUILD=${1:-$REPO/../build/linux}
OUT=${2:-$REPO/../dist}
VERSION=${3:-$(sed -n 's/^set(XBASED_VERSION \([0-9.]*\))$/\1/p' "$REPO/native/cmake/app_win.cmake")}   # the build's own
ARCH=${4:-x86_64}
case "$ARCH" in x86_64|aarch64) ;; *) echo "arch: x86_64 or aarch64"; exit 1 ;; esac
APPDIR=$OUT/xbased.AppDir
mkdir -p "$OUT"
rm -rf "$APPDIR"
mkdir -p "$APPDIR/usr/bin" "$APPDIR/usr/share/applications" "$APPDIR/usr/share/icons/hicolor/256x256/apps" \
         "$APPDIR/usr/share/doc/xbased"

# the program finds its fonts and mods beside itself
install -m 755 "$BUILD/xbased" "$APPDIR/usr/bin/xbased"
${STRIP:-strip} --strip-debug "$APPDIR/usr/bin/xbased" 2>/dev/null || true
cp -r "$REPO/native/app/ui/fonts" "$APPDIR/usr/bin/fonts"
cp -r "$REPO/mods" "$APPDIR/usr/bin/mods"
cp -r "$REPO/cheats" "$APPDIR/usr/bin/cheats"
# the shader presets and librashader, which runs them (the build's copy, from
# tools/fetch_deps.sh: hw/xbox/hle/vk/slang.c loads it from beside the program)
cp -r "$REPO/shaders" "$APPDIR/usr/bin/shaders"
[ -f "$BUILD/librashader.so" ] || { echo "no librashader.so in the build (tools/fetch_deps.sh, then build again)"; exit 1; }
install -m 755 "$BUILD/librashader.so" "$APPDIR/usr/bin/librashader.so"
mv "$APPDIR/usr/bin/mods/README.md" "$APPDIR/usr/share/doc/xbased/MODS.md"   # how to add patches
cp "$REPO/README.md" "$REPO/COPYING" "$REPO/LICENSE" "$APPDIR/usr/share/doc/xbased/"
cp -r "$REPO/licenses" "$APPDIR/usr/share/doc/xbased/licenses"

cat > "$APPDIR/usr/share/applications/xbased.desktop" <<EOF
[Desktop Entry]
Type=Application
Name=xbased
GenericName=Xbox Emulator
Comment=Original Xbox emulator for Windows and Linux, developed by crazyriddler
Exec=xbased %f
Icon=xbased
Terminal=false
Categories=Game;Emulator;
Keywords=xbox;emulator;
X-AppImage-Version=$VERSION
EOF
cp "$REPO/native/app/win/icon256.png" "$APPDIR/usr/share/icons/hicolor/256x256/apps/xbased.png"
ln -s usr/share/applications/xbased.desktop "$APPDIR/xbased.desktop"
ln -s usr/share/icons/hicolor/256x256/apps/xbased.png "$APPDIR/xbased.png"
ln -s xbased.png "$APPDIR/.DirIcon"

cat > "$APPDIR/AppRun" <<'EOF'
#!/bin/sh
# settings, saves and states live in ~/.local/share/xbased (the image is read-only)
HERE=$(dirname "$(readlink -f "$0")")
exec "$HERE/usr/bin/xbased" "$@"
EOF
chmod 755 "$APPDIR/AppRun"

fetch() { # file, url, SHA-256
  curl -fsSL -o "$1.part" "$2"
  if ! echo "$3  $1.part" | sha256sum -c --quiet -; then
    echo "$2 isn't the file expected: try the new one, then change its SHA-256 here"
    exit 1
  fi
  mv "$1.part" "$1"
}
HOST=$(uname -m)
TOOL=${APPIMAGETOOL:-$OUT/appimagetool-$HOST.AppImage}
if [ ! -x "$TOOL" ]; then
  case "$HOST" in
    x86_64) SHA=ed4ce84f0d9caff66f50bcca6ff6f35aae54ce8135408b3fa33abfc3cb384eb0 ;;
    aarch64) SHA=f0837e7448a0c1e4e650a93bb3e85802546e60654ef287576f46c71c126a9158 ;;
    *) echo "no appimagetool for $HOST"; exit 1 ;;
  esac
  fetch "$TOOL" "https://github.com/AppImage/appimagetool/releases/download/1.9.1/appimagetool-$HOST.AppImage" $SHA
  chmod 755 "$TOOL"
fi
RUNTIME=${APPIMAGE_RUNTIME:-$OUT/runtime-$ARCH}
if [ ! -s "$RUNTIME" ]; then
  case "$ARCH" in
    x86_64) SHA=617aa77314d57c8b8e4fae9c3f0b35af7b30d5529cb69e98f64f92510ed98a46 ;;
    aarch64) SHA=9a72a744d221576c9347ec074243acc5c3c7568896b12714e0e82e9f0bf47900 ;;
  esac
  fetch "$RUNTIME" "https://github.com/AppImage/type2-runtime/releases/download/continuous/runtime-$ARCH" $SHA
fi
IMG=$OUT/xbased-$VERSION-$ARCH.AppImage
rm -f "$IMG"
# extract-and-run: no FUSE needed where it's built (the tool is the build host's, the runtime the arch's)
ARCH=$ARCH "$TOOL" --appimage-extract-and-run --no-appstream --runtime-file "$RUNTIME" "$APPDIR" "$IMG"
ls -la "$IMG"
