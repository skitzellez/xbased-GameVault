# Linux aarch64 cross build with clang and lld from an x86-64 Linux:
#   cmake -S native -B <build> -G Ninja -DCMAKE_BUILD_TYPE=Release \
#     -DCMAKE_TOOLCHAIN_FILE=native/cmake/aarch64-linux.cmake -DCMAKE_SYSROOT=<root> -DNC_DEPS=<deps>
# <root>: an arm64 system's / with the libraries' -dev packages (the release
# uses Ubuntu 22.04's, BUILDING.md); the binary runs under qemu-user
# (binfmt) where it's built. On an arm64 Linux no toolchain file is needed.
set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR aarch64)
if(NOT CMAKE_SYSROOT AND DEFINED ENV{XBASED_SYSROOT})
  set(CMAKE_SYSROOT "$ENV{XBASED_SYSROOT}")
endif()
set(CMAKE_C_COMPILER clang)
set(CMAKE_CXX_COMPILER clang++)
set(CMAKE_C_COMPILER_TARGET aarch64-linux-gnu)
set(CMAKE_CXX_COMPILER_TARGET aarch64-linux-gnu)
set(CMAKE_ASM_COMPILER_TARGET aarch64-linux-gnu)
set(CMAKE_LINKER_TYPE LLD)
set(CMAKE_EXE_LINKER_FLAGS_INIT "-fuse-ld=lld")
set(CMAKE_SHARED_LINKER_FLAGS_INIT "-fuse-ld=lld")
set(CMAKE_MODULE_LINKER_FLAGS_INIT "-fuse-ld=lld")
# the sysroot's libraries and headers, the build machine's programs (wayland-scanner)
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)
if(CMAKE_SYSROOT)
  set(ENV{PKG_CONFIG_SYSROOT_DIR} "${CMAKE_SYSROOT}")
  set(ENV{PKG_CONFIG_LIBDIR} "${CMAKE_SYSROOT}/usr/lib/aarch64-linux-gnu/pkgconfig:${CMAKE_SYSROOT}/usr/share/pkgconfig:${CMAKE_SYSROOT}/usr/lib/pkgconfig")
endif()
# what runs the build's own aarch64 programs (try_run, the tests)
find_program(XBASED_QEMU qemu-aarch64-static qemu-aarch64)
if(XBASED_QEMU AND CMAKE_SYSROOT)
  set(CMAKE_CROSSCOMPILING_EMULATOR "${XBASED_QEMU};-L;${CMAKE_SYSROOT}")
endif()
