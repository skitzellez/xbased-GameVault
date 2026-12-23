#!/bin/bash
# xbased's Android release: libmain.so for arm64-v8a built with the NDK, then the APK
# (android/, Gradle) signed with the release key, in dist/xbased-<version>-android-arm64.apk.
#   tools/release/package_android.sh [out dir] [version]
# Needs: ANDROID_HOME (the SDK, with the NDK below and build-tools 36.1.0), JAVA_HOME
# (17 or newer), GRADLE (its gradle program), the deps from tools/fetch_deps.sh
# (NC_DEPS, default ../deps, with librashader-android/librashader.so for the shader
# presets), and XBASED_SIGNING: a properties file outside the repository with
# storeFile, storePassword, keyAlias, keyPassword (none: the debug key, for tests only). Only arm64 ships: the x86-64 translator needs guest base 0,
# which Android doesn't give.
set -euo pipefail
REPO=$(cd "$(dirname "$0")/../.." && pwd)
OUT=${1:-$REPO/../dist}
VERSION=${2:-$(sed -n 's/^set(XBASED_VERSION \([0-9.]*\))$/\1/p' "$REPO/native/cmake/app_win.cmake")}
DEPS=${NC_DEPS:-$REPO/../deps}
NDK_VERSION=29.0.14206865
: "${ANDROID_HOME:?the Android SDK}" "${JAVA_HOME:?a JDK 17 or newer}" "${GRADLE:?the gradle program}"
NDK="$ANDROID_HOME/ndk/$NDK_VERSION"
[ -f "$NDK/build/cmake/android.toolchain.cmake" ] || { echo "no NDK $NDK_VERSION in $ANDROID_HOME/ndk"; exit 1; }
[ -n "${XBASED_SIGNING:-}" ] || echo "XBASED_SIGNING not set: the APK gets the debug key (not for a release)"

mkdir -p "$OUT"
OUT=$(cd "$OUT" && pwd)     # (the script changes into android/ further on)
BUILD="$OUT/android-build"
LIBS="$OUT/android-libs"
HOOKS="$OUT/android-gpuhooks"
rm -rf "$BUILD" "$LIBS" "$HOOKS"
cmake -S "$REPO/native" -B "$BUILD" -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_TOOLCHAIN_FILE="$NDK/build/cmake/android.toolchain.cmake" -DANDROID_ABI=arm64-v8a \
  -DANDROID_PLATFORM=android-29 -DANDROID_STL=c++_static "-DNC_DEPS=$DEPS"
cmake --build "$BUILD" --target xbased
mkdir -p "$LIBS/arm64-v8a"
cp "$BUILD/libmain.so" "$LIBS/arm64-v8a/"
# the GPU drivers' hooks (native/third_party/adrenotools), into the APK's assets
mkdir -p "$HOOKS"
cp "$BUILD/libhook_impl.so" "$BUILD/libmain_hook.so" "$HOOKS/"
# librashader for the shader presets, built for Android (BUILDING.md); the app finds
# it in the APK's own library folder
if [ -f "$DEPS/librashader-android/librashader.so" ]; then
  cp "$DEPS/librashader-android/librashader.so" "$LIBS/arm64-v8a/"
else
  echo "no $DEPS/librashader-android/librashader.so: the APK has no shader presets"
fi

# (Gradle on Windows takes Windows paths)
winpath() { if command -v cygpath > /dev/null; then cygpath -w "$1"; else echo "$1"; fi; }
cd "$REPO/android"
args=("-Pxbased.version=$VERSION" "-Pxbased.libs=$(winpath "$LIBS")" "-Pxbased.gpuhooks=$(winpath "$HOOKS")")
[ -n "${XBASED_SIGNING:-}" ] && args+=("-Pxbased.signing=$(winpath "$XBASED_SIGNING")")
"$GRADLE" --no-daemon -q clean assembleRelease "${args[@]}"
APK="$OUT/xbased-$VERSION-android-arm64.apk"
cp app/build/outputs/apk/release/app-release.apk "$APK"

# its libraries 16 KB aligned (phones with 16 KB pages), its signature
BT="$ANDROID_HOME/build-tools/36.1.0"
"$BT/zipalign" -c -P 16 4 "$APK"
# (the jar itself: Windows' apksigner.bat can't take a path with spaces)
"$JAVA_HOME/bin/java" -jar "$BT/lib/apksigner.jar" verify --print-certs "$APK" > "$OUT/apksigner.txt"
grep -E "Signer #1 certificate (DN|SHA-256)" "$OUT/apksigner.txt"
rm -f "$OUT/apksigner.txt"
ls -la "$APK"
