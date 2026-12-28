# Windows ARM64 cross build from MSYS2's CLANG64 shell on an x64 PC:
#   cmake -S native -B <build> -G Ninja -DCMAKE_BUILD_TYPE=Release \
#     -DCMAKE_TOOLCHAIN_FILE=native/cmake/aarch64-windows.cmake -DXBASED_WIN_A64=<dir>
# <dir>: root/, MSYS2's clangarm64 packages unpacked (headers, crt,
# winpthreads, libwinpthread, libc++, libunwind, zlib: its clangarm64 folder
# inside), and res/, clang's resource folder with compiler-rt's for ARM64
# (BUILDING.md). On an ARM64 PC, MSYS2's CLANGARM64 shell needs none of this.
set(CMAKE_SYSTEM_NAME Windows)
set(CMAKE_SYSTEM_PROCESSOR aarch64)
if(NOT XBASED_WIN_A64 AND DEFINED ENV{XBASED_WIN_A64})
  set(XBASED_WIN_A64 "$ENV{XBASED_WIN_A64}")
endif()
set(XBASED_WIN_A64 "${XBASED_WIN_A64}" CACHE PATH "the Windows ARM64 cross build's runtime (root/, res/)")
list(APPEND CMAKE_TRY_COMPILE_PLATFORM_VARIABLES XBASED_WIN_A64)
set(CMAKE_SYSROOT "${XBASED_WIN_A64}/root/clangarm64")
set(CMAKE_C_COMPILER clang)
set(CMAKE_CXX_COMPILER clang++)
set(CMAKE_C_COMPILER_TARGET aarch64-w64-windows-gnu)
set(CMAKE_CXX_COMPILER_TARGET aarch64-w64-windows-gnu)
set(CMAKE_RC_COMPILER llvm-windres)
set(CMAKE_RC_FLAGS_INIT "--target=aarch64-w64-mingw32 \"-I${XBASED_WIN_A64}/root/clangarm64/include\"")
set(CMAKE_C_FLAGS_INIT "-resource-dir \"${XBASED_WIN_A64}/res\"")
set(CMAKE_CXX_FLAGS_INIT "-resource-dir \"${XBASED_WIN_A64}/res\"")
set(CMAKE_EXE_LINKER_FLAGS_INIT "-fuse-ld=lld")
set(CMAKE_SHARED_LINKER_FLAGS_INIT "-fuse-ld=lld")
set(CMAKE_FIND_ROOT_PATH "${XBASED_WIN_A64}/root/clangarm64")
set(CMAKE_PREFIX_PATH "${XBASED_WIN_A64}/root/clangarm64")
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)
