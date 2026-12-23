# xbased's core on macOS (Apple silicon, clang): aarch64's code as on Linux
# (cpu/a64, core/fault_a64.c, compat/linux/linux.c), Darwin's differences in
# compat/macos (nc_macos.h, included by every core source: Linux's calls
# Darwin lacks, on its own). The guest's 4 GiB go where the system has room
# (macOS keeps the low 4 GiB for its zero page); its 16 KiB pages group the
# guest's (core/vm.c). Vulkan is MoltenVK's, inside the app (Frameworks).
set(NC_DEPS "${CMAKE_CURRENT_LIST_DIR}/../../../deps" CACHE PATH "native core third-party sources")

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

# pointer arithmetic on the guest's base is everyday business; char signed as on x86
add_compile_options(-fno-delete-null-pointer-checks -g1 -fsigned-char)
add_compile_definitions(_DARWIN_C_SOURCE)
set(NC_MACOS_COMPAT_INC "${CMAKE_CURRENT_LIST_DIR}/../compat/macos/include")
set(NC_LINUX_COMPAT_INC "${CMAKE_CURRENT_LIST_DIR}/../compat/linux/include")
function(nc_macos_compat)
  foreach(t ${ARGN})
    if(NOT TARGET ${t})
      continue()
    endif()
    target_include_directories(${t} BEFORE PRIVATE "${NC_MACOS_COMPAT_INC}" "${NC_LINUX_COMPAT_INC}")
    target_compile_options(${t} PRIVATE "SHELL:-include nc_linux_compat.h" "SHELL:-include nc_macos.h")
  endforeach()
endfunction()

set(SDL_SHARED OFF CACHE BOOL "" FORCE)
set(SDL_STATIC ON CACHE BOOL "" FORCE)
set(SDL_TEST_LIBRARY OFF CACHE BOOL "" FORCE)
set(SDL_TESTS OFF CACHE BOOL "" FORCE)
set(SDL_EXAMPLES OFF CACHE BOOL "" FORCE)
set(SDL_INSTALL OFF CACHE BOOL "" FORCE)
add_subdirectory("${NC_DEPS}/SDL3" sdl3 EXCLUDE_FROM_ALL)

# MoltenVK (libMoltenVK.dylib): copied into the app's Frameworks
# (cmake/app_win.cmake); -DNC_MOLTENVK=<path>, else Homebrew's
set(NC_MOLTENVK "" CACHE FILEPATH "libMoltenVK.dylib (arm64)")
if(NOT NC_MOLTENVK)
  foreach(c "${NC_DEPS}/MoltenVK/libMoltenVK.dylib" "/opt/homebrew/lib/libMoltenVK.dylib"
            "/opt/homebrew/opt/molten-vk/lib/libMoltenVK.dylib" "/usr/local/lib/libMoltenVK.dylib")
    if(EXISTS "${c}")
      get_filename_component(c "${c}" REALPATH)
      set(NC_MOLTENVK "${c}" CACHE FILEPATH "libMoltenVK.dylib (arm64)" FORCE)
      break()
    endif()
  endforeach()
endif()
if(NC_MOLTENVK)
  message(STATUS "MoltenVK: ${NC_MOLTENVK}")
else()
  message(WARNING "No libMoltenVK.dylib found (brew install molten-vk, or -DNC_MOLTENVK=<path>): "
                  "the app will look for a Vulkan loader on the system")
endif()
