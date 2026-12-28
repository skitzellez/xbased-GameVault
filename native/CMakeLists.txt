# xbased native core (QEMU-free): its own x86 translator + reimplemented Xbox
# kernel, for Windows x64 and ARM64, Linux x86-64 and aarch64, Android and
# macOS on Apple silicon.
#
# xbased_native is the core library, the xbased executable runs it
# (cmake/app_win.cmake).
cmake_minimum_required(VERSION 3.20)
# macOS: the oldest system the app runs on, not the build machine's (other systems ignore it)
set(CMAKE_OSX_DEPLOYMENT_TARGET "13.0" CACHE STRING "the oldest macOS xbased runs on")
project(xbased_native C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# ThinLTO for Release builds: the decoder and the renderer ~2% lighter. The
# cache keeps relinking after a change to the files changed.
option(XBASED_LTO "ThinLTO in Release builds" ON)
# The dev tools' control of a run (app/win_devctl.c, hw/xbox/hle/vk/devcap.h;
# a local tool drives it): off, and never in a release.
option(XBASED_DEVCTL "the dev tools' control of a run (not for releases)" OFF)
if(XBASED_DEVCTL)
  add_compile_definitions(XBASED_DEVCTL=1)
endif()
if(XBASED_LTO AND CMAKE_BUILD_TYPE STREQUAL "Release")
  include(CheckIPOSupported)
  check_ipo_supported(RESULT nc_ipo LANGUAGES C CXX)
  if(nc_ipo)
    set(CMAKE_INTERPROCEDURAL_OPTIMIZATION ON)
    if(APPLE)
      add_link_options("-Wl,-cache_path_lto,${CMAKE_BINARY_DIR}/lto-cache")   # (Apple's ld)
    else()
      add_link_options("-Wl,--thinlto-cache-dir=${CMAKE_BINARY_DIR}/lto-cache")
    endif()
  endif()
endif()

get_filename_component(NC_REPO "${CMAKE_CURRENT_SOURCE_DIR}/.." ABSOLUTE)
# Linux on x86-64 (the same translator as Windows) or aarch64 (cmake/linux.cmake)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64")
  set(NC_LINUX_X64 ON)
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_SYSTEM_PROCESSOR MATCHES "aarch64|arm64")
  set(NC_LINUX_A64 ON)
elseif(ANDROID)
  # Android (bionic, the NDK's toolchain): Linux's code, with __ANDROID__
  # where bionic or the app differ; the app is libmain.so, which SDL's Java
  # activity loads (android/, cmake/app_win.cmake). x86_64 for the emulator.
  set(NC_ANDROID ON)
  if(CMAKE_ANDROID_ARCH_ABI STREQUAL "arm64-v8a")
    set(NC_LINUX_A64 ON)
  elseif(CMAKE_ANDROID_ARCH_ABI STREQUAL "x86_64")
    set(NC_LINUX_X64 ON)
  else()
    message(FATAL_ERROR "xbased on Android: arm64-v8a or x86_64")
  endif()
endif()
if(NC_LINUX_X64 OR NC_LINUX_A64)
  set(NC_LINUX ON)
endif()
if(APPLE)
  # macOS on Apple silicon: aarch64's code as on Linux (the translator,
  # core/fault_a64.c, POSIX), where Darwin differs compat/macos
  # (cmake/macos.cmake); 16 KiB pages (core/vm.c's groups)
  if(NOT CMAKE_SYSTEM_PROCESSOR MATCHES "arm64|aarch64")
    message(FATAL_ERROR "xbased on macOS: Apple silicon (arm64) only")
  endif()
  set(NC_MACOS ON)
endif()
if(WIN32 AND CMAKE_SYSTEM_PROCESSOR MATCHES "ARM64|arm64|aarch64")
  # Windows on ARM: aarch64's code (the translator) on Windows' own
  # (core/vm_win.cpp, core/fault_win.c, compat/win)
  set(NC_WIN_A64 ON)
endif()
# aarch64 hosts (Linux, Android, macOS, Windows)
if(NC_LINUX_A64 OR NC_MACOS OR NC_WIN_A64)
  set(NC_A64 ON)
endif()
# The guest CPU: x86jit, the x86-32 -> x86-64 translator (cpu/cpu_x86.cpp,
# on Zydis), on x86-64 hosts; a64jit, the x86-32 -> AArch64 translator
# (cpu/a64), on aarch64 hosts, with the interpreter for what it doesn't
# translate; interp, the portable interpreter (cpu/interp) alone; stub, none
# (cpu/cpu_stub.c: the dashboard alone).
if(NC_A64)
  set(NC_CPU_BACKEND_DEFAULT a64jit)
else()
  set(NC_CPU_BACKEND_DEFAULT x86jit)
endif()
set(XBASED_CPU_BACKEND "${NC_CPU_BACKEND_DEFAULT}" CACHE STRING "the guest CPU: x86jit (x86-64 hosts), a64jit (aarch64 hosts), interp or stub")
set_property(CACHE XBASED_CPU_BACKEND PROPERTY STRINGS x86jit a64jit interp stub)
if(NC_A64 AND XBASED_CPU_BACKEND STREQUAL "x86jit")
  message(FATAL_ERROR "XBASED_CPU_BACKEND=x86jit needs an x86-64 host")
elseif(NC_WIN_A64 AND NOT XBASED_CPU_BACKEND STREQUAL "a64jit")
  message(FATAL_ERROR "XBASED_CPU_BACKEND on Windows ARM64: a64jit")
elseif(NOT NC_A64 AND (XBASED_CPU_BACKEND STREQUAL "a64jit" OR XBASED_CPU_BACKEND STREQUAL "stub"))
  # (the host side of a fault, core/fault_a64.c, is aarch64's alone)
  message(FATAL_ERROR "XBASED_CPU_BACKEND=${XBASED_CPU_BACKEND} needs an aarch64 host")
endif()
if(NC_LINUX)
  include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/linux.cmake")
elseif(NC_MACOS)
  include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/macos.cmake")
elseif(WIN32)
  # Windows x64 and ARM64; cmake/win.cmake.
  include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/win.cmake")
else()
  message(FATAL_ERROR "xbased builds for Windows x64 or ARM64, Linux x86-64 or aarch64, Android and macOS on Apple silicon")
endif()
# The file names an assert carries, without the folder of the machine it was built on
get_filename_component(nc_deps_abs "${NC_DEPS}" ABSOLUTE)
add_compile_options("-fmacro-prefix-map=${nc_deps_abs}/=" "-fmacro-prefix-map=${NC_REPO}/=")
include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/hle.cmake")

# libslirp (NC_DEPS/libslirp, 4.7.0, unmodified): the NAT backend's TCP/IP
# stack (net/nat.c), on the GLib subset plus net/slirp/glib.h. Its public
# header is copied beside the generated version header, so the core's
# include path gets only those two.
set(NC_SLIRP "${NC_DEPS}/libslirp/src")
set(SLIRP_MAJOR_VERSION 4)
set(SLIRP_MINOR_VERSION 7)
set(SLIRP_MICRO_VERSION 0)
set(SLIRP_VERSION_STRING "\"4.7.0\"")
configure_file("${NC_SLIRP}/libslirp-version.h.in" "${CMAKE_BINARY_DIR}/slirp/libslirp-version.h" @ONLY)
if(WIN32)
  # linked statically: no dllimport/dllexport on its functions
  file(READ "${NC_SLIRP}/libslirp.h" nc_slirp_h)
  string(REPLACE "__declspec(dllexport)" "" nc_slirp_h "${nc_slirp_h}")
  string(REPLACE "__declspec(dllimport)" "" nc_slirp_h "${nc_slirp_h}")
  file(WRITE "${CMAKE_BINARY_DIR}/slirp/libslirp.h" "${nc_slirp_h}")
else()
  configure_file("${NC_SLIRP}/libslirp.h" "${CMAKE_BINARY_DIR}/slirp/libslirp.h" COPYONLY)
endif()
add_library(nc_slirp STATIC
  net/slirp/glib.c
  "${NC_SLIRP}/arp_table.c" "${NC_SLIRP}/bootp.c" "${NC_SLIRP}/cksum.c" "${NC_SLIRP}/dhcpv6.c"
  "${NC_SLIRP}/dnssearch.c" "${NC_SLIRP}/if.c" "${NC_SLIRP}/ip6_icmp.c" "${NC_SLIRP}/ip6_input.c"
  "${NC_SLIRP}/ip6_output.c" "${NC_SLIRP}/ip_icmp.c" "${NC_SLIRP}/ip_input.c" "${NC_SLIRP}/ip_output.c"
  "${NC_SLIRP}/mbuf.c" "${NC_SLIRP}/misc.c" "${NC_SLIRP}/ncsi.c" "${NC_SLIRP}/ndp_table.c"
  "${NC_SLIRP}/sbuf.c" "${NC_SLIRP}/slirp.c" "${NC_SLIRP}/socket.c" "${NC_SLIRP}/state.c"
  "${NC_SLIRP}/stream.c" "${NC_SLIRP}/tcp_input.c" "${NC_SLIRP}/tcp_output.c" "${NC_SLIRP}/tcp_subr.c"
  "${NC_SLIRP}/tcp_timer.c" "${NC_SLIRP}/tftp.c" "${NC_SLIRP}/udp.c" "${NC_SLIRP}/udp6.c"
  "${NC_SLIRP}/util.c" "${NC_SLIRP}/version.c" "${NC_SLIRP}/vmstate.c")
target_include_directories(nc_slirp BEFORE PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/net/slirp" "${NC_REPO}")
target_include_directories(nc_slirp PUBLIC "${CMAKE_BINARY_DIR}/slirp")
target_link_libraries(nc_slirp PRIVATE nc_glib)
target_compile_options(nc_slirp PRIVATE -w)
if(APPLE)
  # macOS gives a ping's answer with its IP header on (ip_icmp.c takes it off
  # with this; libslirp's own build no longer sets it): the console got 20
  # bytes of header before each answer
  target_compile_definitions(nc_slirp PRIVATE CONFIG_BSD)
endif()
if(NC_LINUX OR NC_MACOS)
  target_compile_options(nc_slirp PRIVATE "SHELL:-include signal.h")   # misc.c's
endif()

# NC_INTERP_SOURCES: the interpreter as another back end's fallback (interp.h);
# interp_backend.cpp makes it the CPU itself.
set(NC_INTERP_SOURCES cpu/interp/interp.cpp cpu/interp/interp_int.cpp cpu/interp/interp_x87.cpp
    cpu/interp/interp_simd.cpp cpu/interp/interp_mem.c)
# (they compute in the guest's rounding mode: a compiler that leaves out their
# STDC FENV_ACCESS, as clang before 16 does on ARM64, rounds some results wrong)
set_source_files_properties(cpu/interp/interp_x87.cpp cpu/interp/interp_simd.cpp PROPERTIES
    COMPILE_OPTIONS -Werror=ignored-pragmas)
if(XBASED_CPU_BACKEND STREQUAL "x86jit")
  set(NC_CPU_SOURCES cpu/cpu_x86.cpp cpu/spin.c)
elseif(XBASED_CPU_BACKEND STREQUAL "a64jit")
  set(NC_CPU_SOURCES cpu/cpu_common.c cpu/spin.c ${NC_INTERP_SOURCES} cpu/a64/jit.cpp cpu/a64/translate.cpp
      cpu/a64/translate_fp.cpp)
elseif(XBASED_CPU_BACKEND STREQUAL "interp")
  set(NC_CPU_SOURCES cpu/cpu_common.c ${NC_INTERP_SOURCES} cpu/interp/interp_backend.cpp)
elseif(XBASED_CPU_BACKEND STREQUAL "stub")
  set(NC_CPU_SOURCES cpu/cpu_stub.c)
else()
  message(FATAL_ERROR "unknown XBASED_CPU_BACKEND ${XBASED_CPU_BACKEND}")
endif()

# (core/mmio.c replays a faulting host instruction with cpu/x64emu.cpp on x86-64)
if(NC_LINUX_X64)
  set(NC_PLATFORM_SOURCES core/vm.c core/fault_win.c core/jmp_x64.c cpu/x64emu.cpp compat/linux/seh.c
      core/crash_posix.c compat/linux/linux.c)
  set(NC_SYS_LIBS pthread dl m)
elseif(NC_LINUX_A64)
  set(NC_PLATFORM_SOURCES core/vm.c core/fault_a64.c core/crash_posix.c core/jmp_a64.c compat/linux/linux.c)
  set(NC_SYS_LIBS pthread dl m)
elseif(NC_MACOS)
  set(NC_PLATFORM_SOURCES core/vm.c core/fault_a64.c core/crash_posix.c core/jmp_a64.c compat/linux/linux.c
      compat/macos/macos.c)
  set(NC_SYS_LIBS pthread m resolv)   # (resolv: libslirp's DNS servers, res_ninit)
else()
  set(NC_PLATFORM_SOURCES core/vm.c core/vm_win.cpp core/fault_win.c compat/win/win.c)
  if(NC_WIN_A64)
    list(APPEND NC_PLATFORM_SOURCES core/jmp_a64.c)
  else()
    list(APPEND NC_PLATFORM_SOURCES core/jmp_x64.c cpu/x64emu.cpp)
  endif()
  if(XBASED_UWP)
    # the translated code's pages one view written, one run (core/jit_mem.c)
    list(APPEND NC_PLATFORM_SOURCES core/jit_mem.c)
    # the app container's API sets first (windowsapp: what a UWP app may
    # import, the FromApp file and memory functions among them); no winmm,
    # no DWM on the Xbox (compat/uwp)
    set(NC_SYS_LIBS "${NC_UWP_VCRT}" windowsapp ws2_32 iphlpapi bcrypt synchronization runtimeobject pthread)
  else()
    set(NC_SYS_LIBS ws2_32 iphlpapi winmm bcrypt dwmapi synchronization pthread)
  endif()
endif()
if(NC_ANDROID)
  set(NC_SYS_LIBS dl m log android)   # (threads are bionic's libc)
endif()
list(APPEND NC_PLATFORM_SOURCES ${NC_CPU_SOURCES})

add_library(xbased_native STATIC
  ${NC_PLATFORM_SOURCES}
  core/log.c
  core/xdvdfs.c
  core/xbe_load.c
  core/mods.c
  core/options.c
  core/props.c
  core/debugopts.c
  core/cheats.c
  core/xcheat.c
  core/memscan.c
  core/hostmem.c
  core/memfs.c
  core/core.c
  core/mmio.c
  core/irq.c
  dev/nv2a.c
  dev/ports.c
  dev/usb.c
  dev/usb_hub.c
  dev/xid.c
  dev/communicator.c
  dev/xmu.c
  dev/ohci.c
  dev/aci.c
  dev/nvnet.c
  net/net.c
  net/lan.c
  net/share.c
  net/kai.c
  net/nat.c
  kernel/kernel.c
  kernel/pool.c
  kernel/ob.c
  kernel/ps.c
  kernel/ke.c
  kernel/mm.c
  kernel/paging.c
  kernel/ex.c
  kernel/rtl.c
  kernel/seh.c
  kernel/fixups.c
  kernel/x86mmio.c
  kernel/timer.c
  kernel/intr.c
  kernel/apc.c
  kernel/io.c
  kernel/xc.c
  kernel/xc_crypto.c
  kernel/save_mac.c
  kernel/save_sig.c
  kernel/kstate.c
  state/state.c
  state/vm_state.c
  state/save.c
  state/cache.c
  "${NC_REPO}/hw/xbox/hle/core/xbe.c"
)
target_include_directories(xbased_native PUBLIC "${NC_REPO}")
# xxhash (single header): the savestates' blob store (state/cache.c)
target_include_directories(xbased_native PRIVATE "${NC_XXHASH_DIR}")
# hw/xbox/hle/core/xbe.c here as in the host tests (hle_pure.h: the C library alone)
target_compile_definitions(xbased_native PRIVATE HLE_HOST_TEST)
# Zydis: the translator's, and the guest code the mods fit (app/mod_fit.c) on every host
target_link_libraries(xbased_native PUBLIC nc_zydis xbased_hle xbased_apu nc_slirp ${NC_SYS_LIBS} z)
target_compile_options(xbased_native PRIVATE -Wall -Wno-unused-parameter)
target_sources(xbased_native PRIVATE core/cci_image.c core/chd_image.c core/fold_image.c core/nbd_image.c core/ram_image.c
  core/disc_cache.c)

# libchdr (NC_DEPS/libchdr, BSD-3, unmodified): CHD disc images
# (core/chd_image.c), with its own LZMA, Zstandard and FLAC decoders and the
# system's zlib. Without it, CHD files aren't read.
if(EXISTS "${NC_DEPS}/libchdr/CMakeLists.txt")
  set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
  set(WITH_SYSTEM_ZLIB ON CACHE BOOL "" FORCE)
  set(CHDR_WANT_TESTS OFF CACHE BOOL "" FORCE)
  set(INSTALL_STATIC_LIBS OFF CACHE BOOL "" FORCE)
  add_subdirectory("${NC_DEPS}/libchdr" "${CMAKE_BINARY_DIR}/libchdr" EXCLUDE_FROM_ALL)
  target_compile_options(chdr-static PRIVATE -w)
  target_link_libraries(xbased_native PRIVATE chdr-static)
  target_compile_definitions(xbased_native PRIVATE NC_HAVE_CHD)
endif()

# GDOX (NC_DEPS/gdox, CC0-1.0, unmodified): its optical-drive code alone,
# the Xbox discs of the drives it knows read in place (core/gdox_image.c,
# with core/gdox_hash.c for the digest its drive code asks for). Not on the
# Xbox (the app has no drive); on Linux through libusb (below). Without
# them, no drive is looked for.
set(NC_GDOX "${NC_DEPS}/gdox")
if(EXISTS "${NC_GDOX}/include/gdox/optical.h" AND NOT XBASED_UWP AND NOT NC_ANDROID)
  add_library(nc_gdox STATIC
    core/gdox_hash.c
    "${NC_GDOX}/src/core/error.c" "${NC_GDOX}/src/core/source.c"
    "${NC_GDOX}/src/platform/optical.c" "${NC_GDOX}/src/platform/optical_devices.c"
    "${NC_GDOX}/src/platform/ad7701h_source.c" "${NC_GDOX}/src/platform/asus_nr09_source.c"
    "${NC_GDOX}/src/platform/gp08_source.c" "${NC_GDOX}/src/platform/mmc_commands.c"
    "${NC_GDOX}/src/platform/mt1887_media_profile.c" "${NC_GDOX}/src/platform/mt1887_source.c"
    "${NC_GDOX}/src/platform/mt1887_profile.c" "${NC_GDOX}/src/platform/scsi_transport.c"
    "${NC_GDOX}/src/platform/usb_bot_identity.c")
  if(WIN32)
    target_sources(nc_gdox PRIVATE "${NC_GDOX}/src/platform/usb_bot_windows.c")
    target_link_libraries(nc_gdox PRIVATE cfgmgr32 setupapi)
    target_compile_definitions(nc_gdox PUBLIC GDOX_HAS_LIBUSB=0)
  elseif(NC_MACOS)
    # macOS: no drive read as yet (GDOX's listing of drives is Linux's sysfs)
    target_sources(nc_gdox PRIVATE "${NC_GDOX}/src/platform/usb_bot_stub.c")
    target_compile_definitions(nc_gdox PUBLIC GDOX_HAS_LIBUSB=0)
  elseif(EXISTS "${NC_DEPS}/libusb/libusb/libusb.h")
    # libusb (NC_DEPS/libusb, LGPL-2.1-or-later) built here, static and
    # without udev (third_party/libusb/config.h): no library of the
    # system's needed for it, GDOX's 1.0.27 calls there on any distribution
    set(NC_LIBUSB "${NC_DEPS}/libusb/libusb")
    add_library(nc_libusb STATIC
      "${NC_LIBUSB}/core.c" "${NC_LIBUSB}/descriptor.c" "${NC_LIBUSB}/hotplug.c" "${NC_LIBUSB}/io.c"
      "${NC_LIBUSB}/strerror.c" "${NC_LIBUSB}/sync.c" "${NC_LIBUSB}/os/events_posix.c"
      "${NC_LIBUSB}/os/threads_posix.c" "${NC_LIBUSB}/os/linux_usbfs.c" "${NC_LIBUSB}/os/linux_netlink.c")
    target_include_directories(nc_libusb PUBLIC "${NC_LIBUSB}"
      PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/third_party/libusb" "${NC_LIBUSB}/os")
    target_compile_definitions(nc_libusb PRIVATE HAVE_CONFIG_H)
    target_compile_options(nc_libusb PRIVATE -w -fvisibility=hidden)
    target_link_libraries(nc_libusb PRIVATE pthread)
    target_sources(nc_gdox PRIVATE "${NC_GDOX}/src/platform/usb_bot_libusb.c"
      "${NC_GDOX}/src/platform/usb_bot_libusb_handoff.c" "${NC_GDOX}/src/platform/usb_bot_linux_devices.c")
    target_link_libraries(nc_gdox PRIVATE nc_libusb)
    target_compile_definitions(nc_gdox PUBLIC GDOX_HAS_LIBUSB=1)
  else()
    message(STATUS "no libusb in NC_DEPS (tools/fetch_deps.sh): no optical drive is read")
    target_sources(nc_gdox PRIVATE "${NC_GDOX}/src/platform/usb_bot_stub.c")
    target_compile_definitions(nc_gdox PUBLIC GDOX_HAS_LIBUSB=0)
  endif()
  if(NOT WIN32)
    target_link_libraries(nc_gdox PRIVATE pthread)
  endif()
  target_include_directories(nc_gdox PUBLIC "${NC_GDOX}/include" PRIVATE "${NC_GDOX}/src")
  set_target_properties(nc_gdox PROPERTIES C_STANDARD 17)
  target_compile_options(nc_gdox PRIVATE -w)
  target_link_libraries(xbased_native PRIVATE nc_gdox)
  target_compile_definitions(xbased_native PRIVATE NC_HAVE_GDOX)
endif()
target_sources(xbased_native PRIVATE core/gdox_image.c core/xiso_copy.c)

# Network folders (net/share.c): Windows and the Xbox open them as any path;
# elsewhere through libsmb2 (NC_DEPS/libsmb2, LGPL-2.1-or-later, unmodified),
# built here, static and with its own login alone (third_party/libsmb2).
set(NC_SMB "${NC_DEPS}/libsmb2/lib")
if(NOT WIN32 AND EXISTS "${NC_SMB}/libsmb2.c")
  set(nc_smb_src
    aes aes_apple aes_reference aes128ccm alloc asn1-ber compat errors hmac hmac-md5 init libsmb2 md4c md5 ntlmssp
    pdu quic smbdirect sha1 sha224-256 sha384-512 smb2-cmd-cancel smb2-cmd-close smb2-cmd-create smb2-cmd-echo
    smb2-cmd-error smb2-cmd-flush smb2-cmd-ioctl smb2-cmd-lock smb2-cmd-logoff smb2-cmd-negotiate
    smb2-cmd-notify-change smb2-cmd-oplock-break smb2-cmd-query-directory smb2-cmd-query-info smb2-cmd-read
    smb2-cmd-session-setup smb2-cmd-set-info smb2-cmd-tree-connect smb2-cmd-tree-disconnect smb2-cmd-write
    smb2-data-file-info smb2-data-filesystem-info smb2-data-security-descriptor smb2-data-reparse-point
    smb2-share-enum smb3-seal smb2-signing socket spnego-wrapper sync timestamps unicode usha)
  list(TRANSFORM nc_smb_src PREPEND "${NC_SMB}/")
  list(TRANSFORM nc_smb_src APPEND ".c")
  add_library(nc_smb STATIC ${nc_smb_src})
  target_include_directories(nc_smb PUBLIC "${NC_DEPS}/libsmb2/include"
    PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/third_party/libsmb2" "${NC_DEPS}/libsmb2/include/smb2" "${NC_SMB}")
  target_compile_definitions(nc_smb PRIVATE HAVE_CONFIG_H)
  target_compile_options(nc_smb PRIVATE -w -fvisibility=hidden)
  target_link_libraries(xbased_native PRIVATE nc_smb)
  target_compile_definitions(xbased_native PUBLIC NC_HAVE_SMB)
elseif(NOT WIN32)
  message(STATUS "no libsmb2 in NC_DEPS (tools/fetch_deps.sh): no network folders")
endif()

# Sega Chihiro (native/arcade): its GD-ROMs (Redump's .cue, .gdi, MAME's
# .chd through core/chd_image.c), the key from MAME's dump of the game's
# security chip beside them, the image decrypted as it's read.
target_sources(xbased_native PRIVATE arcade/gdrom.c arcade/des.c arcade/pic.c arcade/dimm.c arcade/fatx.c arcade/profiles.c
                                     arcade/chihiro.c arcade/baseboard.c arcade/card.c arcade/iccard.c arcade/jvs.c
                                     arcade/arcstate.c)

target_link_libraries(xbased_hle PUBLIC xbased_native)
target_link_libraries(nc_slirp PRIVATE xbased_native)   # nc_log

# The xbased executable (native/app/win_main.c, cmake/app_win.cmake).
include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/app_win.cmake")

# Host tests of the PC's own code (not part of the default build):
#   cputest: the translator (cpu/cpu_x86.cpp) against the host processor,
#   32-bit code run in compatibility mode and translated, results compared
#   (tests/native/cpu/cputest.cpp)
if((WIN32 AND NOT NC_WIN_A64) OR NC_LINUX_X64)
  add_executable(cputest EXCLUDE_FROM_ALL "${NC_REPO}/tests/native/cpu/cputest.cpp" cpu/cpu_x86.cpp cpu/spin.c)
  target_include_directories(cputest PRIVATE "${NC_REPO}")
  target_link_libraries(cputest PRIVATE nc_zydis)
  target_compile_options(cputest PRIVATE -Wall -Wno-unused-parameter)
  target_compile_definitions(cputest PRIVATE NC_CPU_DIAG=1)
  if(WIN32)
    nc_win_compat(cputest)
  else()
    target_sources(cputest PRIVATE compat/linux/seh.c)
    nc_linux_compat(cputest)
  endif()
endif()
#   cputest-interp: the same tests against the interpreter (cpu/interp)
if(NC_LINUX_X64)
  add_executable(cputest-interp EXCLUDE_FROM_ALL "${NC_REPO}/tests/native/cpu/cputest.cpp" cpu/cpu_common.c
                 ${NC_INTERP_SOURCES} cpu/interp/interp_backend.cpp compat/linux/seh.c)
  target_include_directories(cputest-interp PRIVATE "${NC_REPO}")
  target_link_libraries(cputest-interp PRIVATE nc_zydis m)
  target_compile_options(cputest-interp PRIVATE -Wall -Wno-unused-parameter)
  target_compile_definitions(cputest-interp PRIVATE NC_CPU_DIAG=1 NC_CPU_INTERP=1)
  nc_linux_compat(cputest-interp)
endif()
#   a64diff: the AArch64 translator (cpu/a64) against the interpreter, on
#   random guest code (tests/native/cpu/a64diff.cpp)
if(NC_A64)
  add_executable(a64diff EXCLUDE_FROM_ALL "${NC_REPO}/tests/native/cpu/a64diff.cpp" cpu/cpu_common.c cpu/spin.c
                 ${NC_INTERP_SOURCES} cpu/a64/jit.cpp cpu/a64/translate.cpp cpu/a64/translate_fp.cpp)
  target_include_directories(a64diff PRIVATE "${NC_REPO}")
  target_link_libraries(a64diff PRIVATE nc_zydis)
  if(WIN32)
    target_sources(a64diff PRIVATE compat/win/win.c)
    target_link_libraries(a64diff PRIVATE ws2_32 iphlpapi winmm bcrypt synchronization)
  else()
    target_link_libraries(a64diff PRIVATE m)
  endif()
  if(NOT NC_ANDROID)
    target_link_libraries(a64diff PRIVATE pthread)   # (bionic's libc has it)
  endif()
  target_compile_definitions(a64diff PRIVATE NC_CPU_DIAG=1)
endif()
#   dsptest: the sound DSP's recompiler against the interpreter
#   (tests/native/dsp/dsp_rec_test.c)
add_executable(dsptest EXCLUDE_FROM_ALL "${NC_REPO}/tests/native/dsp/dsp_rec_test.c")
target_include_directories(dsptest PRIVATE "${NC_REPO}")
target_link_libraries(dsptest PRIVATE xbased_native)

#   nettest: the NAT backend from the console's side (tests/native/net/nettest.c)
add_executable(nettest EXCLUDE_FROM_ALL "${NC_REPO}/tests/native/net/nettest.c")
target_include_directories(nettest PRIVATE "${NC_REPO}")
target_link_libraries(nettest PRIVATE xbased_native)
if(WIN32)
  target_link_libraries(nettest PRIVATE ws2_32)
endif()
# The translator's diagnostics in the app itself (NC_SMC_CHECK): off, and
# never in a release; -DXBASED_CPU_DIAG=ON for a build to investigate a title.
option(XBASED_CPU_DIAG "the translator's diagnostics in the app (not for releases)" OFF)
if(XBASED_CPU_DIAG)
  target_compile_definitions(xbased_native PRIVATE NC_CPU_DIAG=1)
endif()
# The statistics a run keeps and logs as it goes (the kernel's and the
# decoder's counts and their lines every few seconds, the stutter monitor,
# the GPU event trace, the debug properties' polls): off, and never in a
# release; -DXBASED_DIAG=ON for a build to investigate a title. What a
# report needs stays in every build: the log, a fault's last kernel calls
# and threads, the frame rate's line.
option(XBASED_DIAG "the run's statistics and traces (not for releases)" OFF)
if(XBASED_DIAG)
  add_compile_definitions(XBASED_DIAG=1)
else()
  add_compile_definitions(XBASED_DIAG=0)
endif()

if(WIN32)
  nc_win_compat(xbased_native xbased_hle xbased_apu nc_glib nc_slirp nettest dsptest)
  if(TARGET xbased)
    nc_win_compat(xbased)
  endif()
  if(TARGET a64diff)
    nc_win_compat(a64diff)
  endif()
elseif(NC_LINUX)
  nc_linux_compat(xbased_native xbased_hle xbased_apu nc_glib nc_slirp xbased nettest dsptest)
elseif(NC_MACOS)
  nc_macos_compat(xbased_native xbased_hle xbased_apu nc_glib nc_slirp xbased a64diff nettest dsptest)
endif()
