# The executable (Windows, Linux): the SDL3 front end (app/win_main.c) on
# the core, with the presentation and the frame pacing (app/present.c,
# app/vsync.c), and the dashboard (app/ui/).
set(NC_APP_SOURCES
  "${CMAKE_CURRENT_SOURCE_DIR}/app/win_main.c"
  "${CMAKE_CURRENT_SOURCE_DIR}/app/win_mods.c"
  "${CMAKE_CURRENT_SOURCE_DIR}/app/mod_fit.c"
  "${CMAKE_CURRENT_SOURCE_DIR}/app/mod_jmp.c"
  "${CMAKE_CURRENT_SOURCE_DIR}/app/win_auto.c"
  "${CMAKE_CURRENT_SOURCE_DIR}/app/win_devctl.c"
  "${CMAKE_CURRENT_SOURCE_DIR}/app/win_aslr.c"
  "${CMAKE_CURRENT_SOURCE_DIR}/app/win_frame.c"
  "${CMAKE_CURRENT_SOURCE_DIR}/app/win_session.c"
  "${CMAKE_CURRENT_SOURCE_DIR}/app/present.c"
  "${CMAKE_CURRENT_SOURCE_DIR}/app/osd.c"
  "${CMAKE_CURRENT_SOURCE_DIR}/app/presets.c"
  "${CMAKE_CURRENT_SOURCE_DIR}/app/soundtracks.c"
  "${CMAKE_CURRENT_SOURCE_DIR}/app/vsync.c"
  "${CMAKE_CURRENT_SOURCE_DIR}/app/ui/ui.c"
  "${CMAKE_CURRENT_SOURCE_DIR}/app/ui/i18n.c"
  "${CMAKE_CURRENT_SOURCE_DIR}/app/ui/config.c"
  "${CMAKE_CURRENT_SOURCE_DIR}/app/ui/console_cfg.c"
  "${CMAKE_CURRENT_SOURCE_DIR}/app/ui/xbox_data.c"
  "${CMAKE_CURRENT_SOURCE_DIR}/app/ui/library.c"
  "${CMAKE_CURRENT_SOURCE_DIR}/app/ui/input_map.c"
  "${CMAKE_CURRENT_SOURCE_DIR}/app/ui/sbc.c"
  "${CMAKE_CURRENT_SOURCE_DIR}/app/ui/wheel.c"
  "${CMAKE_CURRENT_SOURCE_DIR}/app/ui/pointer.c"
  "${CMAKE_CURRENT_SOURCE_DIR}/app/ui/sound.c"
  "${CMAKE_CURRENT_SOURCE_DIR}/app/ui/dash.c"
  "${CMAKE_CURRENT_SOURCE_DIR}/app/ui/dash_settings.c"
  "${CMAKE_CURRENT_SOURCE_DIR}/app/ui/dash_pad.c"
  "${CMAKE_CURRENT_SOURCE_DIR}/app/ui/dash_disc.c"
  "${CMAKE_CURRENT_SOURCE_DIR}/app/ui/cheat_text.c"
  "${CMAKE_CURRENT_SOURCE_DIR}/app/ui/dash_memory.c"
  "${CMAKE_CURRENT_SOURCE_DIR}/app/ui/dash_browse.c"
  "${CMAKE_CURRENT_SOURCE_DIR}/app/ui/dash_find.c"
  "${CMAKE_CURRENT_SOURCE_DIR}/app/ui/dash_cover.c"
  "${CMAKE_CURRENT_SOURCE_DIR}/app/ui/dash_calib.c"
  "${CMAKE_CURRENT_SOURCE_DIR}/app/ui/xemu_import.c"
  "${CMAKE_CURRENT_SOURCE_DIR}/app/ui/update.c"
  "${CMAKE_CURRENT_SOURCE_DIR}/app/ui/shortcut.c"
)
if(WIN32)
  enable_language(RC)
  add_executable(xbased WIN32 ${NC_APP_SOURCES} "${CMAKE_CURRENT_SOURCE_DIR}/app/win/xbased.rc"
    "${CMAKE_CURRENT_SOURCE_DIR}/app/wma_win.cpp")
  # the linker's map: the profile's offsets resolved where there is no debug info (XBASED_PROF)
  target_link_options(xbased PRIVATE "-Wl,-Map=$<TARGET_FILE_DIR:xbased>/xbased.map")
  if(XBASED_UWP)
    # the Xbox's: its files and the system's functions an app may import
    # (compat/uwp), objects of the executable's own so they come before the
    # import libraries' (no shortcuts nor network drives there)
    target_sources(xbased PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/compat/uwp/uwp_fs.c"
      "${CMAKE_CURRENT_SOURCE_DIR}/compat/uwp/uwp_sys.c" "${CMAKE_CURRENT_SOURCE_DIR}/compat/uwp/uwp_http.cpp"
      "${CMAKE_CURRENT_SOURCE_DIR}/compat/uwp/uwp_audio.c"
      # Game Vault's remote play: the stream to a linked phone (app/gvrp)
      "${CMAKE_CURRENT_SOURCE_DIR}/app/gvrp/gv_remote.c" "${CMAKE_CURRENT_SOURCE_DIR}/app/gvrp/gvrp_host.cpp")
    # Media Foundation looked up (app/wma_win.cpp); msxml6: the downloads' GUIDs (compat/uwp/uwp_http.cpp);
    # xaudio2_9: the sound out (compat/uwp/uwp_audio.c)
    target_link_libraries(xbased PRIVATE windowsapp uuid mfuuid msxml6 xaudio2_9)
    # remote play (app/gvrp/gvrp_host.cpp): the console's hardware H.264 encoder (Media Foundation) on D3D11
    target_link_libraries(xbased PRIVATE mfplat d3d11 dxgi)
  else()
    target_link_libraries(xbased PRIVATE ole32 uuid shell32 mpr)   # the desktop shortcuts (app/ui/shortcut.c); mpr: a network drive's share (dash_browse.c)
    target_link_libraries(xbased PRIVATE mfuuid)   # the custom soundtracks' songs into WMA (app/wma_win.cpp looks Media Foundation up)
  endif()
else()
  add_executable(xbased ${NC_APP_SOURCES})
endif()
# xbased (.exe), with its icon and version on Windows (app/win/xbased.rc)
set_target_properties(xbased PROPERTIES OUTPUT_NAME xbased)
# xbased's version, set here alone: the app's (xbased_version.h, from
# app/version.h.in) and the executable's version information (xbased.rc)
set(XBASED_VERSION 1.3.7)
string(REPLACE "." "," XBASED_VERSION_RC "${XBASED_VERSION}")
configure_file("${CMAKE_CURRENT_SOURCE_DIR}/app/version.h.in" "${CMAKE_CURRENT_BINARY_DIR}/gen/xbased_version.h" @ONLY)
if(XBASED_UWP)
  # the package's manifest at this version, beside xbased.exe (app/uwp: its
  # images too; tools/release/package_xbox.ps1 puts the package together)
  configure_file("${CMAKE_CURRENT_SOURCE_DIR}/app/uwp/AppxManifest.xml.in" "${CMAKE_CURRENT_BINARY_DIR}/AppxManifest.xml" @ONLY)
endif()
if(WIN32)
  # (the resource compiler leaves no list of its includes: the version's
  # header named, else xbased.rc kept an older version after a bump)
  set_source_files_properties("${CMAKE_CURRENT_SOURCE_DIR}/app/win/xbased.rc" PROPERTIES
    OBJECT_DEPENDS "${CMAKE_CURRENT_BINARY_DIR}/gen/xbased_version.h")
endif()
target_include_directories(xbased PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/gen")
target_link_libraries(xbased PRIVATE xbased_native xbased_hle SDL3::SDL3)
if(XBASED_DEVCTL AND WIN32)
  target_link_libraries(xbased PRIVATE ws2_32)
endif()
# The dev host (dev builds on a PC only, never a release): on a test machine on
# the network it starts the dev build, moves files and carries the dev control
# through (app/win_devhost.c; the dev tools' remote target)
if(XBASED_DEVCTL AND WIN32 AND NOT XBASED_UWP)
  add_executable(xbased-devhost WIN32 "${CMAKE_CURRENT_SOURCE_DIR}/app/win_devhost.c")
  target_include_directories(xbased-devhost PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/gen")
  target_compile_definitions(xbased-devhost PRIVATE UNICODE _UNICODE)
  target_link_options(xbased-devhost PRIVATE -municode)
  target_link_libraries(xbased-devhost PRIVATE ws2_32 bcrypt iphlpapi pdh psapi shell32 gdi32 user32 advapi32)
  target_compile_options(xbased-devhost PRIVATE -Wall -Wno-unused-parameter)
endif()
target_include_directories(xbased PRIVATE "${CMAKE_CURRENT_LIST_DIR}/../third_party/stb")  # public domain, vendored
target_compile_options(xbased PRIVATE -Wall -Wno-unused-parameter -Wno-unused-function)
# the mods and cheats the game folders hold (mods/README.md), and the
# dashboard's fonts, beside the executable
add_custom_command(TARGET xbased POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E copy_directory "${NC_REPO}/shaders" "$<TARGET_FILE_DIR:xbased>/shaders"
  COMMAND ${CMAKE_COMMAND} -E copy_directory "${NC_REPO}/mods" "$<TARGET_FILE_DIR:xbased>/mods"
  COMMAND ${CMAKE_COMMAND} -E copy_directory "${NC_REPO}/cheats" "$<TARGET_FILE_DIR:xbased>/cheats"
  COMMAND ${CMAKE_COMMAND} -E copy_directory "${CMAKE_CURRENT_SOURCE_DIR}/app/ui/fonts" "$<TARGET_FILE_DIR:xbased>/fonts")
# librashader beside it (the shader presets, hw/xbox/hle/vk/slang.c, load it
# at run time), when tools/fetch_deps.sh got it
if(WIN32)
  set(NC_LIBRASHADER "${NC_DEPS}/librashader/librashader.dll")
else()
  set(NC_LIBRASHADER "${NC_DEPS}/librashader/librashader.so")
endif()
if(EXISTS "${NC_LIBRASHADER}")
  add_custom_command(TARGET xbased POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "${NC_LIBRASHADER}" "$<TARGET_FILE_DIR:xbased>/")
endif()
