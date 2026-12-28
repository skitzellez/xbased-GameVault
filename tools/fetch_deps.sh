#!/bin/bash
# The third-party sources xbased builds with, at the versions it's tested
# with, cloned into ../deps beside the repository (or the folder given).
#   tools/fetch_deps.sh [deps dir]
# Runs on Linux and in MSYS2 on Windows; needs git.
set -euo pipefail
REPO=$(cd "$(dirname "$0")/.." && pwd)
DEPS=${1:-$REPO/../deps}
mkdir -p "$DEPS"

# name  url  commit  (subdirectory)
fetch() {
  local dir="$DEPS/$1" url=$2 rev=$3
  if [ -d "$dir/.git" ] && [ "$(git -C "$dir" rev-parse HEAD)" = "$rev" ]; then
    echo "$1: up to date"
    return
  fi
  echo "$1: $url @ ${rev:0:12}"
  rm -rf "$dir"
  mkdir -p "$dir"
  git -C "$dir" init -q
  git -C "$dir" remote add origin "$url"
  git -C "$dir" fetch -q --depth 1 origin "$rev"
  git -C "$dir" checkout -q FETCH_HEAD
}

fetch SDL3          https://github.com/libsdl-org/SDL.git                                    4efb4a0d95e8187a77f2574d197e6843e483c5bf
fetch zydis         https://github.com/zyantific/zydis.git                                   a2278f1d254e492f6a6b39f6cb5d1f5d515659dc
fetch libslirp      https://gitlab.freedesktop.org/slirp/libslirp.git                        26be815b86e8d49add8c9a8b320239b9594ff03d
fetch xxhash        https://github.com/Cyan4973/xxHash.git                                   e626a72bc2321cd320e953a0ccf1584cad60f363
fetch volk          https://github.com/zeux/volk.git                                         0b17a763ba5643e32da1b2152f8140461b3b7345
fetch glslang       https://github.com/KhronosGroup/glslang.git                              b5782e52ee2f7b3e40bb9c80d15b47016e008bc9
fetch spirv_reflect https://github.com/KhronosGroup/SPIRV-Reflect.git                        ef913b3ab3da1becca3cf46b15a10667c67bebe5
fetch Vulkan-Headers https://github.com/KhronosGroup/Vulkan-Headers.git                       9a0f3099c8a9607a7c0f3127d8abfdc19a93e8c5
fetch root/subprojects/nv2a_vsh_cpu https://github.com/xemu-project/nv2a_vsh_cpu.git         1115255708c10c4841b65dcd2223262e7a316598
fetch libchdr       https://github.com/rtissera/libchdr.git                                  47d794151b2b64f6aba60304e6480f4f5a2bc24b
fetch gdox          https://github.com/korzewarrior/gdox.git                                 dc70577b05a9424587c1cbb06a96cbdd6e260a79
fetch libusb        https://github.com/libusb/libusb.git                                     15a7ebb4d426c5ce196684347d2b7cafad862626
fetch libsmb2       https://github.com/sahlberg/libsmb2.git                                  62a861a043fadb69ee375464efb17e94099f8f76

# Zydis' own dependency
if [ ! -f "$DEPS/zydis/dependencies/zycore/CMakeLists.txt" ]; then
  rm -rf "$DEPS/zydis/dependencies/zycore"
  mkdir -p "$DEPS/zydis/dependencies/zycore"
  git -C "$DEPS/zydis/dependencies/zycore" init -q
  git -C "$DEPS/zydis/dependencies/zycore" remote add origin https://github.com/zyantific/zycore-c.git
  git -C "$DEPS/zydis/dependencies/zycore" fetch -q --depth 1 origin 0b2432ced0884fd152b471d97ecf0258ff4d859f
  git -C "$DEPS/zydis/dependencies/zycore" checkout -q FETCH_HEAD
fi
# librashader (RetroArch's slang shader presets, hw/xbox/hle/vk/slang.c): a
# library loaded at run time from beside the program, a build without it
# only lacks the presets. It's built from its source with Rust's cargo; on
# Windows with its Vulkan runtime alone and the C runtime inside, so that the
# DLL asks the PC for nothing. Without cargo Windows x64 gets its release's
# DLL (checked against its SHA-256), which needs DirectX 9's D3DX and the
# Visual C++ runtime installed; ARM64's can't load, there's no such D3DX.
LIBRA_TAG=librashader-v0.12.0
LIBRA_REV=87e8a97b50516d997defeaa168173dcd185d4022
LIBRA_ZIP_SHA=521fe0f364bfa705883f9e99fb1733a3a24f0f403bcc5591b6b78f6cff289183
LIBRA="$DEPS/librashader"
LIB=librashader.so
WIN_ARCH=
case "$(uname -s)" in
Darwin) LIB=librashader.dylib ;;
MINGW*|MSYS*|CYGWIN*)
  LIB=librashader.dll
  WIN_ARCH=x64
  if [ "${MSYSTEM:-}" = CLANGARM64 ]; then
    WIN_ARCH=arm64
    LIBRA="$DEPS/librashader-arm64"   # (a PC that builds both keeps the two)
  fi
  ;;
esac
if [ -f "$LIBRA/$LIB" ] && [ -f "$LIBRA/.$LIBRA_TAG" ]; then
  echo "librashader: up to date"
elif command -v cargo >/dev/null; then
  fetch librashader-src https://github.com/SnowflakePowered/librashader.git "$LIBRA_REV"
  if [ -n "$WIN_ARCH" ]; then
    (cd "$DEPS/librashader-src" && RUSTFLAGS="-C target-feature=+crt-static" \
      cargo run -q -p librashader-build-script -- --profile optimized -- --no-default-features --features runtime-vulkan)
  else
    (cd "$DEPS/librashader-src" && cargo run -q -p librashader-build-script -- --profile optimized)
  fi
  mkdir -p "$LIBRA"
  cp "$DEPS/librashader-src/target/optimized/$LIB" "$LIBRA/"
  case "$LIB" in
  *.dylib)
    strip -x "$LIBRA/$LIB" 2>/dev/null || true
    codesign --force --sign - "$LIBRA/$LIB"   # (arm64 code runs signed alone: strip took the linker's)
    ;;
  *.so) strip --strip-unneeded "$LIBRA/$LIB" 2>/dev/null || true ;;
  esac
  touch "$LIBRA/.$LIBRA_TAG"
elif [ "$WIN_ARCH" = x64 ]; then
  echo "librashader: $LIBRA_TAG (its release's, no cargo here)"
  rm -rf "$LIBRA" && mkdir -p "$LIBRA"
  curl -fsSL -o "$LIBRA/l.zip" \
    "https://github.com/SnowflakePowered/librashader/releases/download/$LIBRA_TAG/librashader-x86_64-windows-v0.12.0-optimized.zip"
  echo "$LIBRA_ZIP_SHA  $LIBRA/l.zip" | sha256sum -c --quiet -
  unzip -q -j -o "$LIBRA/l.zip" librashader.dll -d "$LIBRA"
  rm -f "$LIBRA/l.zip"
  touch "$LIBRA/.$LIBRA_TAG"
else
  echo "librashader: no cargo (Rust), the shader presets left out of this build"
fi
# MoltenVK (macOS): Khronos's release build of the Vulkan driver over Metal,
# the one the app carries in its Frameworks (cmake/macos.cmake), checked
# against its SHA-256 (the same as PR #277's macOS port)
if [ "$(uname -s)" = Darwin ]; then
  MVK_TAG=v1.4.2
  MVK_SHA=f95765a6229cb7b915990a2890ce12ebe36a730b021545d3d52ae69ce4c4024e
  MVK="$DEPS/MoltenVK"
  if [ -f "$MVK/libMoltenVK.dylib" ] && [ -f "$MVK/.$MVK_TAG" ]; then
    echo "MoltenVK: up to date"
  else
    echo "MoltenVK: release $MVK_TAG"
    tmp=$(mktemp -d)
    curl -fsSL -o "$tmp/m.tar" "https://github.com/KhronosGroup/MoltenVK/releases/download/$MVK_TAG/MoltenVK-macos.tar"
    if ! echo "$MVK_SHA  $tmp/m.tar" | shasum -a 256 -c - >/dev/null; then
      echo "MoltenVK: the download's SHA-256 isn't the expected one"; shasum -a 256 "$tmp/m.tar"; exit 1
    fi
    tar -xf "$tmp/m.tar" -C "$tmp" MoltenVK/LICENSE MoltenVK/MoltenVK/dynamic/dylib/macOS
    rm -rf "$MVK"; mkdir -p "$MVK"
    cp "$tmp/MoltenVK/MoltenVK/dynamic/dylib/macOS/libMoltenVK.dylib" "$tmp/MoltenVK/LICENSE" "$MVK/"
    touch "$MVK/.$MVK_TAG"
    rm -rf "$tmp"
  fi
fi
echo "deps ready in $DEPS"
