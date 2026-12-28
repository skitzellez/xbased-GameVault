# xbased native core: the HLE GPU layer (hw/xbox/hle) on its host interface
# (hw/xbox/hle/host.h, native/hle) and the GLib subset (native/compat/glib);
# the MCPX APU (native/dev/apu).
#
# Vulkan dependencies come from NC_DEPS (tools/fetch_deps.sh): volk,
# glslang, spirv_reflect, Vulkan-Headers, root/subprojects/nv2a_vsh_cpu.

add_library(nc_volk STATIC "${NC_DEPS}/volk/volk.c")
target_include_directories(nc_volk PUBLIC "${NC_DEPS}/volk")
# Khronos' headers (tools/fetch_deps.sh) when there, else the system's
if(EXISTS "${NC_DEPS}/Vulkan-Headers/include/vulkan/vulkan.h")
  target_include_directories(nc_volk BEFORE PUBLIC "${NC_DEPS}/Vulkan-Headers/include")
endif()
if(WIN32)
  target_compile_definitions(nc_volk PUBLIC VK_NO_PROTOTYPES VK_USE_PLATFORM_WIN32_KHR)
elseif(NC_MACOS)
  # MoltenVK: the window's surface from SDL too, VK_KHR_portability_subset
  # (a beta extension's header)
  target_compile_definitions(nc_volk PUBLIC VK_NO_PROTOTYPES VK_ENABLE_BETA_EXTENSIONS)
elseif(ANDROID)
  # Android: the window's surface made through volk (vk/swapchain.c), so a GPU
  # driver of the user's own, with a loader of its own, can take it
  target_compile_definitions(nc_volk PUBLIC VK_NO_PROTOTYPES VK_USE_PLATFORM_ANDROID_KHR)
else()
  # Linux: the window's surface comes from SDL (SDL_Vulkan_CreateSurface)
  target_compile_definitions(nc_volk PUBLIC VK_NO_PROTOTYPES)
endif()

add_library(nc_spirv_reflect STATIC "${NC_DEPS}/spirv_reflect/spirv_reflect.c")
target_include_directories(nc_spirv_reflect PUBLIC "${NC_DEPS}/spirv_reflect")

set(ENABLE_OPT OFF CACHE BOOL "" FORCE)
set(ENABLE_HLSL OFF CACHE BOOL "" FORCE)
set(ENABLE_GLSLANG_BINARIES OFF CACHE BOOL "" FORCE)
set(ENABLE_SPVREMAPPER OFF CACHE BOOL "" FORCE)
set(ENABLE_CTEST OFF CACHE BOOL "" FORCE)
set(GLSLANG_TESTS OFF CACHE BOOL "" FORCE)
set(GLSLANG_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
add_subdirectory("${NC_DEPS}/glslang" glslang-build EXCLUDE_FROM_ALL)

set(NC_HLE "${NC_REPO}/hw/xbox/hle")

# The GLib subset the HLE and the APU use.
add_library(nc_glib STATIC "${CMAKE_CURRENT_SOURCE_DIR}/compat/glib/glib.c")
target_include_directories(nc_glib PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/compat/glib")
set(NC_VSH "${NC_DEPS}/root/subprojects/nv2a_vsh_cpu/src")

# Every HLE GPU source.
add_library(xbased_hle STATIC
  ${NC_HLE}/hle.c
  ${NC_HLE}/hitch.c
  ${NC_HLE}/core/title.c
  ${NC_HLE}/core/probe.c
  ${NC_HLE}/core/xbe_guest.c
  ${NC_HLE}/front/arena.c
  ${NC_HLE}/front/fe.c
  ${NC_HLE}/front/ring.c
  ${NC_HLE}/mem/barrier.c
  ${NC_HLE}/mem/guestmem.c
  ${NC_HLE}/mem/pageuse.c
  ${NC_HLE}/pb/kelvin.c
  ${NC_HLE}/pb/pbdraw.c
  ${NC_HLE}/pb/pbmode.c
  ${NC_HLE}/pb/pbres.c
  ${NC_HLE}/pb/pbstate.c
  ${NC_HLE}/pb/pusher.c
  ${NC_HLE}/pb/vimm.c
  ${NC_HLE}/pb/kvfmt.c
  ${NC_HLE}/shader/ff_gen.c
  ${NC_HLE}/shader/ffhw.c
  ${NC_HLE}/shader/glsl_compile.c
  ${NC_HLE}/shader/psh.c
  ${NC_HLE}/shader/uber.c
  ${NC_HLE}/shader/vsh.c
  ${NC_HLE}/tex/xdk_res.c
  ${NC_HLE}/tex/xg_swizzle.c
  ${NC_HLE}/util/thread.c
  ${NC_HLE}/vk/back.c
  ${NC_HLE}/vk/display.c
  ${NC_HLE}/vk/swapchain.c
  ${NC_HLE}/vk/slang.c
  ${NC_HLE}/vk/batch.c
  ${NC_HLE}/vk/compat.c
  ${NC_HLE}/vk/draw.c
  ${NC_HLE}/vk/fit.c
  ${NC_HLE}/vk/drvcrash.c
  ${NC_HLE}/vk/gpl.c
  ${NC_HLE}/vk/quirks.c
  ${NC_HLE}/vk/retire.c
  ${NC_HLE}/vk/gamma.c
  ${NC_HLE}/vk/guest_ram.c
  ${NC_HLE}/vk/pcache.c
  ${NC_HLE}/vk/pipeasync.c
  ${NC_HLE}/vk/surf.c
  ${NC_HLE}/vk/timeline.c
  ${NC_HLE}/vk/vkdev.c
  ${NC_HLE}/vk/zcheck.c
  ${NC_HLE}/vk/zread.c
  ${NC_VSH}/nv2a_vsh_disassembler.c
  ${NC_VSH}/nv2a_vsh_cpu.c
  ${NC_VSH}/nv2a_vsh_emulator.c
  ${NC_VSH}/nv2a_vsh_emulator_execution_state.c
  ${CMAKE_CURRENT_SOURCE_DIR}/hle/glue.c
  ${CMAKE_CURRENT_SOURCE_DIR}/hle/host_native.c
  ${CMAKE_CURRENT_SOURCE_DIR}/hle/dirty.c
)
target_include_directories(xbased_hle PUBLIC "${NC_REPO}" "${NC_DEPS}/root" "${NC_DEPS}/glslang")
# xxhash (single header): pb/pbdraw.c's span hashes
target_include_directories(xbased_hle PRIVATE "${NC_XXHASH_DIR}")
target_compile_options(xbased_hle PRIVATE -Wno-unused-parameter -Wno-sign-compare)
target_link_libraries(xbased_hle PUBLIC nc_glib nc_volk nc_spirv_reflect glslang SPIRV
                      glslang-default-resource-limits)

# The MCPX APU: xemu's device (hw/xbox/mcpx/apu) ported onto the core's own
# services (native/dev/apu/apu_base.h).
set(NC_APU "${CMAKE_CURRENT_SOURCE_DIR}/dev/apu")
add_library(xbased_apu STATIC
  ${NC_APU}/apu.c
  ${NC_APU}/out.c
  ${NC_APU}/state.c
  ${NC_APU}/dsp/dsp.c
  ${NC_APU}/dsp/dsp_cpu.c
  ${NC_APU}/dsp/dsp_dma.c
  ${NC_APU}/dsp/gp_ep.c
  ${NC_APU}/vp/resample.c
  ${NC_APU}/vp/vp.c
)
target_include_directories(xbased_apu PRIVATE "${NC_REPO}")
target_compile_options(xbased_apu PRIVATE -Wno-unused-parameter -Wno-unused-function -Wno-sign-compare
                       -Wno-unused-variable)
if(NC_A64)
  # the GP's program compiled to AArch64
  target_sources(xbased_apu PRIVATE ${NC_APU}/dsp/dsp_rec_a64.cpp)
else()
  # the GP's program compiled to x86-64 (dsp/dsp_rec.cpp) with Zydis's encoder
  target_sources(xbased_apu PRIVATE ${NC_APU}/dsp/dsp_rec.cpp)
  target_link_libraries(xbased_apu PRIVATE nc_zydis)
endif()
# the audio output on SDL3's audio streams (dev/apu/out.c)
target_link_libraries(xbased_apu PUBLIC xbased_hle SDL3::SDL3)

if(NC_LINUX OR NC_MACOS)
  # the window's Vulkan surface from SDL (vk/swapchain.c)
  target_link_libraries(xbased_hle PUBLIC SDL3::SDL3)
endif()
