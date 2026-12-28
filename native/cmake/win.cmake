# xbased native core on Windows x64 and ARM64 (MinGW-w64 clang, MSYS2
# CLANG64 and CLANGARM64; the ARM64 one from an x64 PC too, with
# cmake/aarch64-windows.cmake).
#
# The guest CPU is cpu/cpu_x86.cpp on x64, which translates the title's
# x86-32 code to x86-64 with Zydis (its decoder and encoder), from
# NC_DEPS/zydis; cpu/a64 on ARM64, with Zydis' decoder.
# xxhash comes from NC_DEPS/xxhash. SDL3 is added here, before the APU and
# the front end link it.
set(NC_DEPS "${CMAKE_CURRENT_LIST_DIR}/../../../deps" CACHE PATH "native core third-party sources (tools/fetch_deps.sh)")

set(ZYDIS_BUILD_SHARED_LIB OFF CACHE BOOL "" FORCE)
set(ZYDIS_BUILD_TOOLS OFF CACHE BOOL "" FORCE)
set(ZYDIS_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(ZYDIS_BUILD_DOXYGEN OFF CACHE BOOL "" FORCE)
set(ZYDIS_BUILD_MAN OFF CACHE BOOL "" FORCE)
set(ZYCORE_BUILD_SHARED_LIB OFF CACHE BOOL "" FORCE)
add_subdirectory("${NC_DEPS}/zydis" zydis-build EXCLUDE_FROM_ALL)
add_library(nc_zydis INTERFACE)
target_link_libraries(nc_zydis INTERFACE Zydis)

set(NC_XXHASH_DIR "${NC_DEPS}/xxhash")

# The guest's 4 GiB live at host address 0 (core/vm_win.cpp): the process must
# keep its own allocations above 4 GiB (high-entropy ASLR), and translated
# code adds no base to guest addresses. Pointer arithmetic on that null base
# is the core's everyday business: no optimization may assume otherwise.
add_compile_options(-fno-delete-null-pointer-checks -g1)
if(NC_WIN_A64)
  # (plain char signed, as x86's: the title's bytes and the code around them)
  add_compile_options(-fsigned-char)
else()
  add_compile_options(-msse4.1 -mpopcnt)
endif()
add_compile_definitions(_GNU_SOURCE WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0A00)
add_link_options(-Wl,--high-entropy-va -Wl,--dynamicbase -static)
# POSIX headers the core includes that MinGW doesn't have (compat/win), for
# the core's own targets only (nc_win_compat, at the end of CMakeLists.txt):
# third-party code has its own Windows support.
set(NC_WIN_COMPAT_INC "${CMAKE_CURRENT_LIST_DIR}/../compat/win/include")
function(nc_win_compat)
  foreach(t ${ARGN})
    target_include_directories(${t} BEFORE PRIVATE "${NC_WIN_COMPAT_INC}")
    target_compile_options(${t} PRIVATE "SHELL:-include nc_win_posix.h")
  endforeach()
endfunction()

# The Xbox Series X|S build (Developer Mode: a UWP app, cmake -DXBASED_UWP=ON):
# the same sources in a packaged app's container, SDL3 from the SDL3-uwp
# release (its CoreWindow, controllers and audio), the GPU through Mesa's
# Dozen (Vulkan on Direct3D 12, vulkan_dzn.dll in the package) and the
# container's file and memory functions (compat/uwp). XBASED_UWP_DEPS holds
# them: sdl3uwp/ (the release unpacked), vulkan_dzn.dll and dxil.dll.
option(XBASED_UWP "the Xbox (UWP, Developer Mode) build" OFF)
set(XBASED_UWP_DEPS "${NC_DEPS}/uwp" CACHE PATH "the UWP build's prebuilt parts (SDL3-uwp, Dozen)")
# Dozen's workarounds (hw/xbox/hle: XBASED_DOZEN): the Xbox build's, and a
# desktop build's that runs Dozen to test the console's GPU path here
option(XBASED_DOZEN "Dozen's workarounds in a desktop build (tests of the Xbox's GPU path)" OFF)
if(XBASED_UWP OR XBASED_DOZEN)
  add_compile_definitions(XBASED_DOZEN=1)
endif()
if(XBASED_UWP)
  add_compile_definitions(XBASED_UWP=1)
  # SDL_CreateThread without _beginthreadex: SDL3-uwp refuses it, and its
  # headers take this build (the desktop's API family) for a desktop one
  add_compile_definitions(SDL_BeginThreadFunction=NULL SDL_EndThreadFunction=NULL)
  add_link_options(-Wl,--appcontainer)     # (as MSVC's /APPCONTAINER marks a UWP app)
  add_library(SDL3::SDL3 SHARED IMPORTED GLOBAL)
  set_target_properties(SDL3::SDL3 PROPERTIES
    IMPORTED_LOCATION "${XBASED_UWP_DEPS}/sdl3uwp/x/bin/SDL3.dll"
    IMPORTED_IMPLIB "${XBASED_UWP_DEPS}/sdl3uwp/x/lib/SDL3.lib"
    INTERFACE_INCLUDE_DIRECTORIES "${XBASED_UWP_DEPS}/sdl3uwp/x/include")
  # memcpy and the rest from VCRUNTIME140_APP (compat/uwp/vcruntime140_app.def),
  # linked before the C library
  set(NC_UWP_VCRT_DEF "${CMAKE_CURRENT_SOURCE_DIR}/compat/uwp/vcruntime140_app.def")
  set(NC_UWP_VCRT "${CMAKE_CURRENT_BINARY_DIR}/libvcruntime140_app.a")
  find_program(NC_DLLTOOL NAMES llvm-dlltool dlltool REQUIRED)
  execute_process(COMMAND "${NC_DLLTOOL}" -m i386:x86-64 -d "${NC_UWP_VCRT_DEF}" -l "${NC_UWP_VCRT}"
    RESULT_VARIABLE nc_rc)
  if(NOT nc_rc EQUAL 0)
    message(FATAL_ERROR "the VCRUNTIME140_APP import library wasn't made")
  endif()
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${NC_UWP_VCRT_DEF}")
else()
  set(SDL_SHARED OFF CACHE BOOL "" FORCE)
  set(SDL_STATIC ON CACHE BOOL "" FORCE)
  set(SDL_TEST_LIBRARY OFF CACHE BOOL "" FORCE)
  set(SDL_TESTS OFF CACHE BOOL "" FORCE)
  set(SDL_EXAMPLES OFF CACHE BOOL "" FORCE)
  set(SDL_INSTALL OFF CACHE BOOL "" FORCE)
  add_subdirectory("${NC_DEPS}/SDL3" sdl3 EXCLUDE_FROM_ALL)
endif()
