# libadrenotools (part of it)

Loads a Vulkan driver of the user's own (Turnip, or another Adreno driver
package) in place of the phone's, without root: Android only, arm64, Adreno
GPUs. xbased uses it when a game's GPU driver is set to an installed one
(`gpu.driver=`, native/app/gpu_driver.c, native/hle/host_native.c).

Upstream: https://github.com/bylaws/libadrenotools, with its submodule
https://github.com/bylaws/liblinkernsbypass. BSD 2-Clause, Billy Laws
(LICENSE, linkernsbypass/LICENSE). This copy comes from the one in
https://github.com/JICA98/winlator-app at 72ec347c9ced676e206fbc3762b9d567852cb3e3
(app/src/main/cpp/libadrenotools).

Kept: the driver loader (src/driver.cpp, include/adrenotools), the hooks
loaded into the driver's namespace (src/hook: hook_impl, main_hook) and
linkernsbypass. Left out: the BCn patcher, the file redirection and GPU
memory import hooks, the tools.

Changed here:

- linkernsbypass finds the linker's private symbols the first time it's used
  (pthread_once), not in a constructor as the library loads: an app that never
  loads a driver of its own never touches the linker's pages.
- It makes dlopen's page readable and executable only (upstream asked for
  write as well, which newer Android versions refuse), checks in
  /proc/self/maps that the page can be read before reading it, and looks for
  the branch to the linker's dlopen within 64 instructions of dlopen's start.
- The BTI mprotect is on the linker's function, where upstream had it on the
  variable holding its address (a page of the stack).
- elf_soname_patch checks mmap against MAP_FAILED and open against -1 (it
  compared with nullptr and false), reads the file whole, checks the section
  headers are inside it, and unmaps it and closes the descriptor on every way
  out.
- The library's unique soname gets its three digits (the buffer had room
  for two).
- hook_android_load_sphal_library makes sure the linker's symbols are found
  before it uses one.
