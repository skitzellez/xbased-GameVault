#!/bin/bash
# The host tests of the PC build, with one command (the MSYS2 CLANG64 shell
# on Windows, or Linux; clang, cmake and ninja as for the build itself):
#
#   tools/native/host-tests.sh [the app's build folder]
#
# - tests/hle: the pure modules of the GPU layer and the core (CMake)
# - tests/native: the kernel's crypto, the upcase table, the GLib subset; and
#   under the address sanitizer the sound's voices, the disc reader's
#   directory walk, the
#   kernel's dispatch of processor exceptions, its files and devices called
#   with no title, and the savestate's cache-drive section read as a file
#   from anywhere
# - cputest: the translator (native/cpu/cpu_x86.cpp) against the host
#   processor itself, from the app's build folder (default ../build/win;
#   Windows only for now); on Windows ARM64 a64diff, ARM's translator
#   against the interpreter
#
# Prints a line per test program and ends with the number that failed.
set -u
REPO=$(cd "$(dirname "$0")/../.." && pwd)
case "$(uname -s)" in
  MINGW*|MSYS*) PLAT=win; EXE=.exe ;;
  *) PLAT=linux; EXE= ;;
esac
# macOS: the Linux tests with the core's sources built as the app builds
# them there (cmake/macos.cmake: Linux's calls through compat/macos, its own
# pieces in macos.c); SDL's static library with the system's frameworks
MACF=()
SDLF=(-lm -ldl -lpthread)
if [ "$(uname -s)" = Darwin ]; then
  MACF=(-D_DARWIN_C_SOURCE -Inative/compat/macos/include -Inative/compat/linux/include
        -include nc_linux_compat.h -include nc_macos.h native/compat/macos/macos.c)
  SDLF=(-lm -lpthread -liconv -lobjc)
  for f in CoreFoundation Foundation AppKit Cocoa IOKit CoreAudio AudioToolbox AVFoundation CoreMedia \
           CoreVideo GameController CoreHaptics Metal QuartzCore Carbon ForceFeedback UniformTypeIdentifiers \
           CoreGraphics CoreServices; do
    SDLF+=(-framework $f)
  done
fi
# (Windows ARM64's toolchain has no address sanitizer, and the translator there
# is ARM's: checked against the interpreter)
ASAN=(-fsanitize=address)
CPUT=cputest
if [ "${MSYSTEM:-}" = CLANGARM64 ]; then
  ASAN=()
  CPUT=a64diff
fi
APP=${1:-$REPO/../build/$PLAT}
OUT=${HOST_TESTS_OUT:-$REPO/../build/tests}
DEPS=${NC_DEPS:-$REPO/../deps}
mkdir -p "$OUT/native" "$OUT/tmp"
if command -v cygpath >/dev/null 2>&1; then
  DEPS=$(cygpath -m "$DEPS")
  # the compiler's temporary files where a Windows program finds them
  TMP=$(cygpath -m "$OUT/tmp")
  export TMP TEMP="$TMP"
else
  export TMP="$OUT/tmp"                 # the tests' own files (a hard disk folder, a state's store)
fi
failed=0
ran=0

check() { # name, command...
  local name=$1
  shift
  ran=$((ran + 1))
  if "$@" >"$OUT/last.log" 2>&1; then
    echo "ok    $name"
    grep -E '^skip' "$OUT/last.log" | sed 's/^/        /'
  else
    echo "FAIL  $name"
    grep -v '^PASS' "$OUT/last.log" | head -20 | sed 's/^/        /'
    failed=$((failed + 1))
  fi
}

# tests/hle
if cmake -S "$REPO/tests/hle" -B "$OUT/hle" -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=clang \
     "-DNC_DEPS=$DEPS" >"$OUT/hle-configure.log" 2>&1 && cmake --build "$OUT/hle" >"$OUT/hle-build.log" 2>&1; then
  for t in "$OUT"/hle/test_*$EXE; do
    check "hle/$(basename "$t" $EXE)" "$t"
  done
else
  echo "FAIL  tests/hle doesn't build ($OUT/hle-build.log)"
  grep -E 'error' "$OUT/hle-build.log" | head -10 | sed 's/^/        /'
  failed=$((failed + 1))
fi

# tests/native, each a program of its own
cd "$REPO" || exit 1
build() { # name, sources and flags...
  local name=$1
  shift
  if clang -O1 "${MACF[@]}" "$@" -o "$OUT/native/$name$EXE" >"$OUT/native/$name.log" 2>&1; then
    check "native/$name" "$OUT/native/$name$EXE"
  else
    echo "FAIL  native/$name doesn't build"
    head -10 "$OUT/native/$name.log" | sed 's/^/        /'
    failed=$((failed + 1))
  fi
}
build xc_test -I. tests/native/xc/xc_test.c native/kernel/xc_crypto.c
build case_test -I. tests/native/rtl/case_test.c
build present_params_test -I. tests/native/kernel/present_params_test.c
build debugopts_test -I. tests/native/core/debugopts_test.c native/core/debugopts.c
build log_test -D_GNU_SOURCE -I. tests/native/core/log_test.c native/core/log.c
build glib_test -Inative/compat/glib tests/native/compat/glib_test.c native/compat/glib/glib.c -lpthread
# the translators' delay loops
build spin_test -g "${ASAN[@]}" -I. -DZYDIS_STATIC_BUILD -DZYCORE_STATIC_BUILD "-I$DEPS/zydis/include" "-I$DEPS/zydis/src" "-I$DEPS/zydis/dependencies/zycore/include" \
  tests/native/cpu/spin_test.c native/cpu/spin.c "$DEPS"/zydis/src/*.c "$DEPS"/zydis/dependencies/zycore/src/*.c
# the disc reader's directory walk on damaged and crafted tables, under the address sanitizer
if [ "$PLAT" = win ]; then
  build xdvdfs_test -g "${ASAN[@]}" -D_GNU_SOURCE -DWIN32_LEAN_AND_MEAN -DNOMINMAX -D_WIN32_WINNT=0x0A00     -I. -Inative/compat/win/include -include nc_win_posix.h tests/native/disc/xdvdfs_test.c tests/native/stubs.c native/core/xdvdfs.c native/core/cci_image.c     native/compat/win/win.c -lws2_32 -liphlpapi -lwinmm -lbcrypt -lsynchronization -lpthread
  # a game folder read as a disc, through the reader
  build fold_test -g "${ASAN[@]}" -D_GNU_SOURCE -DWIN32_LEAN_AND_MEAN -DNOMINMAX -D_WIN32_WINNT=0x0A00     -I. -Inative/compat/win/include -include nc_win_posix.h tests/native/disc/fold_test.c tests/native/stubs.c native/core/fold_image.c     native/core/xdvdfs.c native/core/cci_image.c native/compat/win/win.c -lws2_32 -liphlpapi -lwinmm -lbcrypt -lsynchronization -lpthread
  # CCI images (whole, split, damaged) through the reader
  build cci_test -g "${ASAN[@]}" -D_GNU_SOURCE -DWIN32_LEAN_AND_MEAN -DNOMINMAX -D_WIN32_WINNT=0x0A00     -I. -Inative/compat/win/include -include nc_win_posix.h tests/native/disc/cci_test.c tests/native/stubs.c native/core/cci_image.c native/core/xdvdfs.c     native/compat/win/win.c -lws2_32 -liphlpapi -lwinmm -lbcrypt -lsynchronization -lpthread
else
  build xdvdfs_test -g "${ASAN[@]}" -D_GNU_SOURCE -I. -Inative/compat/linux/include     tests/native/disc/xdvdfs_test.c tests/native/stubs.c native/core/xdvdfs.c native/core/cci_image.c -lpthread
  build fold_test -g "${ASAN[@]}" -D_GNU_SOURCE -I. -Inative/compat/linux/include     tests/native/disc/fold_test.c tests/native/stubs.c native/core/fold_image.c native/core/xdvdfs.c native/core/cci_image.c -lpthread
  build cci_test -g "${ASAN[@]}" -D_GNU_SOURCE -I. -Inative/compat/linux/include     tests/native/disc/cci_test.c tests/native/stubs.c native/core/cci_image.c native/core/xdvdfs.c -lpthread
fi
# the disc's reads kept in memory, by several threads, from a slow disc or a broken one
if [ "$PLAT" = win ]; then
  build disc_cache_test -g "${ASAN[@]}" -D_GNU_SOURCE -DWIN32_LEAN_AND_MEAN -DNOMINMAX -D_WIN32_WINNT=0x0A00 -I. -Inative/compat/win/include -include nc_win_posix.h tests/native/disc/disc_cache_test.c native/core/disc_cache.c native/compat/win/win.c -lws2_32 -liphlpapi -lwinmm -lbcrypt -lsynchronization -lpthread
else
  build disc_cache_test -g "${ASAN[@]}" -D_GNU_SOURCE -I. -Inative/compat/linux/include tests/native/disc/disc_cache_test.c native/core/disc_cache.c -lpthread
fi
# the sound's voices, sample by sample: loops, ends, streams, a start from a position
if [ "$PLAT" = win ]; then
  build vp_test -g "${ASAN[@]}" -D_GNU_SOURCE -DWIN32_LEAN_AND_MEAN -DNOMINMAX -D_WIN32_WINNT=0x0A00     -I. -Inative/compat/win/include -include nc_win_posix.h tests/native/apu/vp_test.c native/dev/apu/vp/resample.c native/compat/win/win.c -lws2_32 -liphlpapi     -lwinmm -lbcrypt -lsynchronization -lpthread
else
  build vp_test -g "${ASAN[@]}" -D_GNU_SOURCE -I. -Inative/compat/linux/include tests/native/apu/vp_test.c native/dev/apu/vp/resample.c -lm -lpthread
fi
# the USB stack: a host driver's enumeration of the hubs and a gamepad, a report and rumble
if [ "$PLAT" = win ]; then
  build usb_test -g "${ASAN[@]}" -D_GNU_SOURCE -DWIN32_LEAN_AND_MEAN -DNOMINMAX -D_WIN32_WINNT=0x0A00     -I. -Inative/compat/win/include -include nc_win_posix.h "-I$DEPS/SDL3/include" tests/native/usb/usb_test.c tests/native/stubs.c tests/native/usb/sdl_stub.c native/dev/usb.c     native/dev/usb_hub.c native/dev/xid.c native/dev/communicator.c native/dev/xmu.c native/state/state.c native/core/props.c native/compat/win/win.c -lz -lws2_32 -liphlpapi     -lwinmm -lbcrypt -lsynchronization -lpthread
else
  build usb_test -g "${ASAN[@]}" -D_GNU_SOURCE -I. -Inative/compat/linux/include "-I$DEPS/SDL3/include" tests/native/usb/usb_test.c tests/native/stubs.c tests/native/usb/sdl_stub.c     native/dev/usb.c native/dev/usb_hub.c native/dev/xid.c native/dev/communicator.c native/dev/xmu.c native/state/state.c native/core/props.c -lz -lpthread
fi
# the kernel's dispatch of processor exceptions to a title's handlers
if [ "$PLAT" = win ]; then
  build seh_test -g "${ASAN[@]}" -D_GNU_SOURCE -DWIN32_LEAN_AND_MEAN -DNOMINMAX -D_WIN32_WINNT=0x0A00 -I. -Inative/compat/win/include -include nc_win_posix.h tests/native/kernel/seh_test.c native/kernel/seh.c -lpthread
else
  build seh_test -g "${ASAN[@]}" -D_GNU_SOURCE -I. -Inative/compat/linux/include tests/native/kernel/seh_test.c native/kernel/seh.c -lpthread
fi
# another console's saves accepted as a game checks them, over a hard disk folder of the test's own
if [ "$PLAT" = win ]; then
  build save_sig_test -g "${ASAN[@]}" -D_GNU_SOURCE -DWIN32_LEAN_AND_MEAN -DNOMINMAX -D_WIN32_WINNT=0x0A00 -I. -Inative/compat/win/include -include nc_win_posix.h tests/native/kernel/save_sig_test.c native/kernel/save_sig.c native/kernel/xc_crypto.c native/compat/win/win.c -lws2_32 -liphlpapi -lwinmm -lbcrypt -lsynchronization -lpthread
else
  build save_sig_test -g "${ASAN[@]}" -D_GNU_SOURCE -I. -Inative/compat/linux/include tests/native/kernel/save_sig_test.c native/kernel/save_sig.c native/kernel/xc_crypto.c
fi
# the files kept in memory (the cache drives'), against plain copies of them
if [ "$PLAT" = win ]; then
  build memfs_test -g "${ASAN[@]}" -D_GNU_SOURCE -DWIN32_LEAN_AND_MEAN -DNOMINMAX -D_WIN32_WINNT=0x0A00 -I. "-I$DEPS/xxhash" -Inative/compat/win/include -include nc_win_posix.h tests/native/core/memfs_test.c native/core/memfs.c native/compat/win/win.c -lws2_32 -liphlpapi -lwinmm -lbcrypt -lsynchronization -lpthread
else
  build memfs_test -g "${ASAN[@]}" -D_GNU_SOURCE -I. "-I$DEPS/xxhash" -Inative/compat/linux/include tests/native/core/memfs_test.c native/core/memfs.c -lpthread
fi
# the kernel's files and devices with no title (paths, partitions, handles, a state's open files; and on a cache drive),
# the savestate's cache-drive section read as a file from anywhere, and the mods' manifest and
# their section of a state over a disc and a memory of the test's own
if [ "$PLAT" = win ]; then
  build io_test -g "${ASAN[@]}" -D_GNU_SOURCE -DWIN32_LEAN_AND_MEAN -DNOMINMAX -D_WIN32_WINNT=0x0A00 -I. "-I$DEPS/xxhash" -Inative/compat/win/include -include nc_win_posix.h tests/native/kernel/io_test.c tests/native/stubs.c native/kernel/io.c native/kernel/ob.c native/kernel/pool.c native/core/xdvdfs.c native/core/cci_image.c native/core/memfs.c native/core/hostmem.c native/state/state.c native/core/props.c native/compat/win/win.c -lz -lws2_32 -liphlpapi -lwinmm -lbcrypt -lsynchronization -lpthread
  build io_cache_test -DCACHE_DRIVE -g "${ASAN[@]}" -D_GNU_SOURCE -DWIN32_LEAN_AND_MEAN -DNOMINMAX -D_WIN32_WINNT=0x0A00 -I. "-I$DEPS/xxhash" -Inative/compat/win/include -include nc_win_posix.h tests/native/kernel/io_test.c tests/native/stubs.c native/kernel/io.c native/kernel/ob.c native/kernel/pool.c native/core/xdvdfs.c native/core/cci_image.c native/core/memfs.c native/core/hostmem.c native/state/state.c native/core/props.c native/compat/win/win.c -lz -lws2_32 -liphlpapi -lwinmm -lbcrypt -lsynchronization -lpthread
  build cache_test -g "${ASAN[@]}" -D_GNU_SOURCE -DWIN32_LEAN_AND_MEAN -DNOMINMAX -D_WIN32_WINNT=0x0A00 -I. "-I$DEPS/xxhash" -Inative/compat/win/include -include nc_win_posix.h tests/native/state/cache_test.c native/state/cache.c native/state/state.c native/core/memfs.c native/core/hostmem.c native/compat/win/win.c -lz -lws2_32 -liphlpapi -lwinmm -lbcrypt -lsynchronization -lpthread
  build mods_test -g "${ASAN[@]}" -D_GNU_SOURCE -DWIN32_LEAN_AND_MEAN -DNOMINMAX -D_WIN32_WINNT=0x0A00 -I. -Inative/compat/glib -Inative/compat/win/include -include nc_win_posix.h tests/native/core/mods_test.c native/core/mods.c native/core/cheats.c hw/xbox/hle/core/xbe.c native/state/state.c native/compat/win/win.c -lz -lws2_32 -liphlpapi -lwinmm -lbcrypt -lsynchronization -lpthread
else
  build io_test -g "${ASAN[@]}" -D_GNU_SOURCE -I. "-I$DEPS/xxhash" -Inative/compat/linux/include tests/native/kernel/io_test.c tests/native/stubs.c native/kernel/io.c native/kernel/ob.c native/kernel/pool.c native/core/xdvdfs.c native/core/cci_image.c native/core/memfs.c native/core/hostmem.c native/state/state.c native/core/props.c native/compat/linux/linux.c -lz -lpthread
  build io_cache_test -DCACHE_DRIVE -g "${ASAN[@]}" -D_GNU_SOURCE -I. "-I$DEPS/xxhash" -Inative/compat/linux/include tests/native/kernel/io_test.c tests/native/stubs.c native/kernel/io.c native/kernel/ob.c native/kernel/pool.c native/core/xdvdfs.c native/core/cci_image.c native/core/memfs.c native/core/hostmem.c native/state/state.c native/core/props.c native/compat/linux/linux.c -lz -lpthread
  build cache_test -g "${ASAN[@]}" -D_GNU_SOURCE -I. "-I$DEPS/xxhash" -Inative/compat/linux/include tests/native/state/cache_test.c native/state/cache.c native/state/state.c native/core/memfs.c native/core/hostmem.c -lz -lpthread
  build mods_test -g "${ASAN[@]}" -D_GNU_SOURCE -I. -Inative/compat/glib -Inative/compat/linux/include tests/native/core/mods_test.c native/core/mods.c native/core/cheats.c hw/xbox/hle/core/xbe.c native/state/state.c native/compat/linux/linux.c -lz -lpthread
fi
# the xemu importer's re-signing of saves laid out as games make them (needs the app's SDL)
if [ -f "$APP/sdl3/libSDL3.a" ]; then
  if [ "$PLAT" = win ]; then
    build xemu_resign_test -g -D_GNU_SOURCE -DWIN32_LEAN_AND_MEAN -DNOMINMAX -D_WIN32_WINNT=0x0A00 -I. -Inative/compat/win/include -include nc_win_posix.h "-I$DEPS/SDL3/include" "-I$APP/sdl3/include-revision" -Inative/third_party/stb tests/native/app/xemu_resign_test.c native/kernel/xc_crypto.c native/kernel/save_mac.c native/compat/win/win.c "-L$APP/sdl3" -lSDL3 -lsetupapi -lwinmm -limm32 -lversion -lole32 -loleaut32 -luuid -lgdi32 -lcfgmgr32 -lws2_32 -liphlpapi -lbcrypt -lsynchronization -lpthread
    build cover_own_test -g -I. "-I$DEPS/SDL3/include" "-I$APP/sdl3/include-revision" -Inative/third_party/stb tests/native/app/cover_own_test.c "-L$APP/sdl3" -lSDL3 -lsetupapi -lwinmm -limm32 -lversion -lole32 -loleaut32 -luuid -lgdi32 -lcfgmgr32
  else
    build xemu_resign_test -g -I. "-I$DEPS/SDL3/include" "-I$APP/sdl3/include-revision" -Inative/third_party/stb tests/native/app/xemu_resign_test.c native/kernel/xc_crypto.c native/kernel/save_mac.c "-L$APP/sdl3" -lSDL3 "${SDLF[@]}"
    build cover_own_test -g -I. "-I$DEPS/SDL3/include" "-I$APP/sdl3/include-revision" -Inative/third_party/stb tests/native/app/cover_own_test.c "-L$APP/sdl3" -lSDL3 "${SDLF[@]}"
  fi
else
  echo "skip  native/xemu_resign_test, native/cover_own_test (no SDL in the app's build folder: $APP)"
fi

# the translator against the processor
if [ "$PLAT" = win ] && [ -f "$APP/build.ninja" ]; then
  if cmake --build "$APP" --target $CPUT >"$OUT/cputest-build.log" 2>&1; then
    check "$CPUT" "$APP/$CPUT$EXE"
    grep -E '^GAP' "$OUT/last.log" | sed 's/^/        /'
    tail -1 "$OUT/last.log" | sed 's/^/        /'
  else
    echo "FAIL  $CPUT doesn't build ($OUT/cputest-build.log)"
    failed=$((failed + 1))
  fi
else
  echo "skip  $CPUT (the app's build folder: $APP)"
fi

echo "$ran test programs run, $failed failed"
exit $failed
