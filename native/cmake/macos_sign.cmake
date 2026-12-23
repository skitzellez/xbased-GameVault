# macOS: xbased.app signed ad hoc, the libraries inside it first (the app's
# signature seals them signed); cmake/app_win.cmake runs it after a build
#   cmake -DAPP=<xbased.app> -P macos_sign.cmake
file(GLOB libs "${APP}/Contents/Frameworks/*.dylib" "${APP}/Contents/MacOS/*.dylib")
foreach(l ${libs} "${APP}")
  execute_process(COMMAND codesign --force --sign - --timestamp=none "${l}" RESULT_VARIABLE r)
  if(NOT r EQUAL 0)
    message(FATAL_ERROR "codesign failed (${r}): ${l}")
  endif()
endforeach()
