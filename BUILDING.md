# Building xbased

xbased builds with clang (16 or newer for ARM64) and CMake on Windows (MSYS2),
Linux and macOS, and for Android with the NDK. The third-party
sources are fetched at pinned versions by `tools/fetch_deps.sh` into a `deps`
folder beside the repository:

```
<work>/
  xbased/      this repository
  deps/        third-party sources (tools/fetch_deps.sh)
  build/       build trees
```

The shader presets (the CRT filter's and the video signal's, `shaders/`) run
through librashader, a library loaded at run time from beside the executable;
the build copies it there from `deps/librashader`. `tools/fetch_deps.sh` builds
it from source when Rust's `cargo` is installed (https://rustup.rs; on Windows
its MSVC toolchain, with Visual Studio's build tools). Without it, Windows x64
gets the DLL of librashader's own release, which needs the DirectX 9 and Visual
C++ runtimes on the PC, and the other systems' builds simply have no presets.
Android's is built separately (see Android below).

The executable is built from the `xbased` target and named `xbased`.

## Windows (x64 and ARM64)

1. Install [MSYS2](https://www.msys2.org/) and open the **MSYS2 CLANG64** shell,
   or the **MSYS2 CLANGARM64** one on a PC with an ARM64 processor.
2. Install the toolchain:

   ```bash
   pacman -S --needed git unzip $MINGW_PACKAGE_PREFIX-{clang,lld,cmake,ninja,python,zlib}
   ```

3. Get the source, fetch the dependencies and build:

   ```bash
   git clone https://github.com/crazyriddler/xbased
   cd xbased
   tools/fetch_deps.sh
   cmake -S native -B ../build/win -G Ninja -DCMAKE_BUILD_TYPE=Release \
     -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++
   cmake --build ../build/win --target xbased
   ```

`../build/win/xbased.exe` runs from the build folder (its fonts and mods are copied
beside it). It imports only system DLLs, so it runs on any Windows 10/11 for its
processor with a Vulkan 1.1 driver. On ARM64 the Xbox's code runs through the ARM
translator (`native/cpu/a64`), as on Linux ARM64.

To make the release folder and zip in `../dist` (PowerShell):

```powershell
tools\release\package_windows.ps1
```

An x64 PC can build the ARM64 version too, from the CLANG64 shell. It needs a
folder with two things: `root/`, where MSYS2's packages `headers`, `crt`,
`winpthreads`, `libwinpthread`, `libc++`, `libunwind`, `zlib` and
`windows-default-manifest` of `mingw-w64-clang-aarch64` are unpacked, and `res/`,
the `lib/clang/<version>` folder of clang with the libraries of the package
`compiler-rt` for ARM64 in it.

```bash
cmake -S native -B ../build/win-arm64 -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_TOOLCHAIN_FILE=native/cmake/aarch64-windows.cmake -DXBASED_WIN_A64=/path/to/folder
cmake --build ../build/win-arm64 --target xbased
```

## Linux (x86-64)

Ubuntu/Debian packages (other distributions: the same libraries' development packages):

```bash
sudo apt install git clang lld cmake ninja-build pkg-config python3 zlib1g-dev \
  libx11-dev libxext-dev libxrandr-dev libxcursor-dev libxi-dev libxss-dev libxtst-dev libxfixes-dev \
  libxkbcommon-dev libwayland-dev wayland-protocols libegl-dev libgl-dev libdecor-0-dev \
  libdrm-dev libgbm-dev libasound2-dev libpulse-dev libpipewire-0.3-dev libudev-dev \
  libdbus-1-dev libibus-1.0-dev
```

Then:

```bash
git clone https://github.com/crazyriddler/xbased
cd xbased
tools/fetch_deps.sh
cmake -S native -B ../build/linux -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++
cmake --build ../build/linux --target xbased
```

`../build/linux/xbased` runs from the build folder. Settings, saves and states go to
`~/.local/share/xbased` (or beside the executable when a `portable.txt` is there).
SDL3 is linked statically; at run time the system needs glibc 2.35 or newer and a
Vulkan driver (Mesa or the GPU vendor's).

To make the AppImage in `../dist`:

```bash
tools/release/package_linux.sh ../build/linux
```

The release AppImage is built on Ubuntu 22.04, so it runs on that and newer
distributions.

## Linux (ARM64)

On a 64-bit ARM Linux system the packages and commands are the same as for
x86-64 above. The Xbox's code runs through the ARM translator
(`native/cpu/a64`) there, and `cargo` builds librashader for it the same way.

The release is cross-compiled from an x86-64 Linux with clang and lld, against
an arm64 system's root that has the development packages above (the release
uses Ubuntu 22.04's, made with `debootstrap --arch=arm64` and
`qemu-user-static`):

```bash
cmake -S native -B ../build/linux-arm64 -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_TOOLCHAIN_FILE=native/cmake/aarch64-linux.cmake -DCMAKE_SYSROOT=/path/to/arm64-root
cmake --build ../build/linux-arm64 --target xbased
```

librashader for it, in the source `tools/fetch_deps.sh` fetches into
`deps/librashader-src`, with Rust's `aarch64-unknown-linux-gnu` target added
(`rustup target add`):

```bash
export CARGO_TARGET_AARCH64_UNKNOWN_LINUX_GNU_LINKER=clang
export CARGO_TARGET_AARCH64_UNKNOWN_LINUX_GNU_RUSTFLAGS="-C link-arg=--target=aarch64-linux-gnu \
  -C link-arg=--sysroot=/path/to/arm64-root -C link-arg=-fuse-ld=lld"
cargo run -p librashader-build-script -- --profile optimized --target aarch64-unknown-linux-gnu
```

The `librashader.so` it makes goes in `deps/librashader` before the build. With
qemu-user and binfmt the arm64 programs run on the x86-64 machine too, slowly:
`a64diff` (a target of its own) compares the translator with the interpreter
on random code. The AppImage:

```bash
STRIP=llvm-strip tools/release/package_linux.sh ../build/linux-arm64 ../dist "" aarch64
```

## Mac (Apple Silicon)

The Xcode command line tools (`xcode-select --install`), and CMake and Ninja
(`brew install cmake ninja` with Homebrew). On macOS `tools/fetch_deps.sh` also
fetches MoltenVK's release (Vulkan over Metal), checked against its SHA-256, and
builds librashader when `cargo` is installed.

```bash
git clone https://github.com/crazyriddler/xbased
cd xbased
tools/fetch_deps.sh
cmake -S native -B ../build/mac -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build ../build/mac --target xbased
```

The build is `../build/mac/xbased.app`, with MoltenVK in its Frameworks, signed ad
hoc. It runs on macOS 13 or newer (`CMAKE_OSX_DEPLOYMENT_TARGET`). Settings, saves
and states go to `~/Library/Application Support/xbased`. The Xbox's code runs
through the ARM translator, as on Linux ARM64. To make the zip in `../dist`:

```bash
tools/release/package_macos.sh ../build/mac
```

## Android

The app is the Gradle project in `android/`: a small Java activity over SDL3's,
around `libmain.so`, which is the same program built with the NDK. It needs a JDK 17
or newer, Gradle 8.14, and the Android SDK with platform `android-36`, build-tools
36.1.0 and NDK 29.0.14206865. `tools/fetch_deps.sh` gives SDL3, whose Java side
the app uses. Only arm64 is built: the x86-64 translator needs the guest's memory
at address 0, which Android doesn't give an app.

```bash
ANDROID_HOME=/path/to/sdk JAVA_HOME=/path/to/jdk GRADLE=/path/to/gradle \
  tools/release/package_android.sh
```

It builds `libmain.so` for arm64-v8a, then `../dist/xbased-<version>-android-arm64.apk`,
and checks that its libraries are aligned for phones with 16 KB pages. The APK is
signed with the key in `XBASED_SIGNING`, a properties file kept outside the
repository with `storeFile`, `storePassword`, `keyAlias` and `keyPassword`.
Without it the APK gets the debug key, which is only for tests.

To keep the password out of any file, build with the debug key and sign the APK
afterwards with apksigner, which asks for the password and replaces the debug
signature. The libraries keep their 16 KB alignment, and `zipalign -c -P 16 4`
confirms it.

```bash
java -jar $ANDROID_HOME/build-tools/36.1.0/lib/apksigner.jar sign --ks release.p12 \
  --ks-key-alias xbased --v1-signing-enabled false ../dist/xbased-<version>-android-arm64.apk
```

librashader goes in the APK when `deps/librashader-android/librashader.so` is
there. It's built from the source in `deps/librashader-src` with Rust's
`aarch64-linux-android` target added, the NDK's clang and libc++ linked in:

```bash
TC=$ANDROID_HOME/ndk/29.0.14206865/toolchains/llvm/prebuilt/linux-x86_64/bin
export CC_aarch64_linux_android=$TC/aarch64-linux-android29-clang
export CXX_aarch64_linux_android=$TC/aarch64-linux-android29-clang++
export AR_aarch64_linux_android=$TC/llvm-ar CXXSTDLIB_aarch64_linux_android=c++_static
export CARGO_TARGET_AARCH64_LINUX_ANDROID_LINKER=$TC/aarch64-linux-android29-clang
export CARGO_TARGET_AARCH64_LINUX_ANDROID_RUSTFLAGS="-C link-arg=-lc++abi \
  -C link-arg=-Wl,-z,max-page-size=16384 -C link-arg=-Wl,-soname,librashader.so"
cargo run -p librashader-build-script -- --profile optimized --target aarch64-linux-android
```

The `librashader.so` it makes, stripped, goes in `deps/librashader-android`.

## Xbox Series X|S (Developer Mode)

The Xbox build is the Windows one built as a UWP app (`-DXBASED_UWP=ON`), from the
same sources: the settings that make no sense on the console are left out at
compile time (`XBASED_UWP`), and `native/compat/uwp` holds what the app container
needs (its files through the FromApp functions, the runs as app restarts, the
downloads through the system's HTTP). It links against prebuilt parts in
`XBASED_UWP_DEPS` (`../deps/uwp` by default):

```
deps/uwp/
  sdl3uwp/x/   the SDL3-uwp release (https://github.com/XboxEmulationHub/SDL3-uwp), unpacked
  out/         SDL3.dll, vulkan_dzn.dll, dxil.dll and their licenses, for the package
```

`vulkan_dzn.dll` is Mesa's Dozen (Vulkan over Direct3D 12) built with clang for an
app container: it imports only the system's API sets, VCRUNTIME140_APP and
`d3d12`/`dxgi` at run time. `dxil.dll` is DirectXShaderCompiler's DXIL signer.

```bash
cmake -S native -B ../build/uwp -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ -DXBASED_UWP=ON
cmake --build ../build/uwp --target xbased
```

To make the package in `../dist` (PowerShell, the Windows SDK's makeappx and
signtool), signed with a certificate whose subject is `CN=xbased`:

```powershell
tools\release\package_xbox.ps1 -Cert <your .pfx>
```

`docs/XBOX.md` explains how to install it on the console.

## The release packages

`.github/workflows/packages.yml` builds every package but the Xbox's on GitHub's
own machines, each on its system, with the commands above: by pushing a branch
named `release-<version>`, or by hand from the Actions tab once it's in the
default branch. The packages end up in the run's artifacts. The APK gets the release's key in
a job of its own, which only runs in this repository's `release-*` branches. Anywhere else it
stays with the debug key (see Android above).

## Options

| CMake option | Default | Meaning |
| --- | --- | --- |
| `NC_DEPS` | `../deps` | where the third-party sources are |
| `XBASED_LTO` | `ON` | ThinLTO in Release builds |
| `XBASED_UWP` | `OFF` | the Xbox Series X\|S build (a UWP app, Developer Mode) |
| `XBASED_UWP_DEPS` | `../deps/uwp` | the Xbox build's prebuilt parts |
| `XBASED_DEVCTL` | `OFF` | Windows: the development tools' control of a run (never in a release) |
| `XBASED_DIAG` | `OFF` | the run's statistics and traces, for investigating a game (never in a release) |
| `XBASED_CPU_DIAG` | `OFF` | the translator's diagnostics (never in a release) |
