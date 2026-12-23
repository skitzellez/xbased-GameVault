param(
    [string]$Build = (Join-Path $PSScriptRoot "..\..\..\build\uwp"),
    [string]$Out = (Join-Path $PSScriptRoot "..\..\..\dist"),
    [string]$Deps = $(if ($env:XBASED_UWP_DEPS) { Join-Path $env:XBASED_UWP_DEPS "out" } else { Join-Path $PSScriptRoot "..\..\..\deps\uwp\out" }),
    [string]$Cert = "",
    [string]$Version = "",
    [int]$Revision = 0
)
# xbased's Xbox Series X|S release (Developer Mode): the UWP build (cmake
# -DXBASED_UWP=ON) as dist\xbased-<version>-xbox-x64.appx, installed from a
# PC through the console's Device Portal. Beside xbased.exe: its manifest and
# images (native/app/uwp), SDL3-uwp's DLL, Mesa's Dozen (vulkan_dzn.dll, the
# Vulkan the GPU is reached through) and the DXIL signer (dxil.dll), from
# Deps (their licenses in its licenses folder), and the fonts, mods and cheats
# the Windows release has. No shader presets: no librashader there. Signed
# with Cert (a .pfx whose subject is the manifest's Publisher, CN=xbased).
# Revision: the package's fourth version number, for an appx replaced inside
# a published release (1.3.6.1 installs over 1.3.6.0 and keeps LocalState;
# the same version again would have to be uninstalled first).
$ErrorActionPreference = "Stop"
$repo = Resolve-Path (Join-Path $PSScriptRoot "..\..")
if (-not $Version) {
    $m = Select-String -Path (Join-Path $repo "native\cmake\app_win.cmake") -Pattern 'set\(XBASED_VERSION ([0-9.]+)\)'
    $Version = $m.Matches[0].Groups[1].Value
}
$kit = Get-ChildItem "${env:ProgramFiles(x86)}\Windows Kits\10\bin\10.*\x64\makeappx.exe" -ErrorAction SilentlyContinue |
    Sort-Object FullName | Select-Object -Last 1
if (-not $kit) { throw "no makeappx.exe (the Windows 10/11 SDK)" }
$makeappx = $kit.FullName
$signtool = Join-Path $kit.DirectoryName "signtool.exe"
$manifest = Join-Path $Build "AppxManifest.xml"
if (-not (Test-Path $manifest)) { throw "no AppxManifest.xml in $Build (a build with -DXBASED_UWP=ON)" }
if ((Select-String -Path $manifest -Pattern "Version=`"$([regex]::Escape($Version)).5`"" -Quiet) -ne $true) {
    throw "the build's manifest isn't version $Version (build it again)"
}
foreach ($f in "SDL3.dll", "vulkan_dzn.dll", "dxil.dll") {
    if (-not (Test-Path (Join-Path $Deps $f))) { throw "no $f in $Deps (the Xbox build's prebuilt parts)" }
}

$name = "xbased-$Version-xbox-x64"
$dst = Join-Path $Out $name
if (Test-Path $dst) { Remove-Item -Recurse -Force $dst }
New-Item -ItemType Directory -Force $dst | Out-Null
Copy-Item (Join-Path $Build "xbased.exe") $dst
Copy-Item $manifest $dst
if ($Revision) {
    $man = Join-Path $dst "AppxManifest.xml"
    $t = [IO.File]::ReadAllText($man)
    if (-not $t.Contains("Version=`"$Version.0`"")) { throw "unexpected manifest" }
    [IO.File]::WriteAllText($man, $t.Replace("Version=`"$Version.0`"", "Version=`"$Version.$Revision`""))
}
Copy-Item -Recurse (Join-Path $repo "native\app\uwp\Assets") (Join-Path $dst "Assets")
# without debug sections (the build's own copies keep them, for a crash log's offsets)
$strip = (Get-Command llvm-strip -ErrorAction SilentlyContinue).Source
if (-not $strip) { $strip = "C:\msys64\clang64\bin\llvm-strip.exe" }
& $strip --strip-debug (Join-Path $dst "xbased.exe")
if ($LASTEXITCODE) { throw "llvm-strip failed" }
foreach ($f in "SDL3.dll", "vulkan_dzn.dll", "dxil.dll") { Copy-Item (Join-Path $Deps $f) $dst }
& $strip --strip-debug (Join-Path $dst "vulkan_dzn.dll")    # (Mesa's, built here: SDL3-uwp's and dxil.dll as released)
if ($LASTEXITCODE) { throw "llvm-strip failed" }
# SDL3-uwp sizes its renderer's swapchain (the dashboard's) to the TV's HDMI mode, capped at the console's
# most (a Series S: 1440p), and puts it on the window unscaled (DXGI_SCALING_NONE): on a 720p TV, or a
# Series S at 4K, the dashboard sat small in the screen's top-left corner (#767). Stretched instead, as
# Dozen's swapchain is: in D3D11_CreateSwapChain the setne that picks NONE (xor ecx,ecx; test eax,eax;
# setne cl; mov [rbp+7],ecx: the description's Scaling) becomes a nop, so Scaling stays 0, STRETCH.
$sdl = Join-Path $dst "SDL3.dll"
$b = [IO.File]::ReadAllBytes($sdl)
$hex = [BitConverter]::ToString($b)
$pat = "33-C9-85-C0-0F-95-C1-89-4D-07-49-8B-8D-18-01-00-00"
$i = $hex.IndexOf($pat)
if ($i -lt 0 -or $hex.LastIndexOf($pat) -ne $i) {
    throw "SDL3.dll isn't the SDL3-uwp build whose swapchain scaling this knows (#767)"
}
$at = $i / 3 + 4
$b[$at] = 0x0F; $b[$at + 1] = 0x1F; $b[$at + 2] = 0x00
[IO.File]::WriteAllBytes($sdl, $b)
Copy-Item -Recurse (Join-Path $repo "native\app\ui\fonts") (Join-Path $dst "fonts")
Copy-Item -Recurse (Join-Path $repo "mods") (Join-Path $dst "mods")
Copy-Item -Recurse (Join-Path $repo "cheats") (Join-Path $dst "cheats")
# Game Vault: the free OXOS BIOS (GPL-2.0, kooscode/oxos), for the keys of saves made in Game Vault's xemu with it
Copy-Item -Recurse (Join-Path (Split-Path $Deps) "oxos") (Join-Path $dst "oxos")
Move-Item (Join-Path $dst "mods\README.md") (Join-Path $dst "MODS.md") -Force
Copy-Item (Join-Path $repo "README.md") $dst
Copy-Item (Join-Path $repo "COPYING") $dst
Copy-Item (Join-Path $repo "LICENSE") $dst
Copy-Item -Recurse (Join-Path $repo "licenses") (Join-Path $dst "licenses")
if (Test-Path (Join-Path $Deps "licenses")) {
    Copy-Item (Join-Path $Deps "licenses\*") (Join-Path $dst "licenses")
}

$appx = Join-Path $Out "$name.appx"
if (Test-Path $appx) { Remove-Item -Force $appx }
& $makeappx pack /o /h SHA256 /d $dst /p $appx | Select-String -Pattern "error|succeeded" | ForEach-Object { $_.Line }
if ($LASTEXITCODE) { throw "makeappx failed" }
if ($Cert) {
    & $signtool sign /q /fd SHA256 /a /f $Cert $appx
    if ($LASTEXITCODE) { throw "signtool failed" }
} else {
    Write-Warning "not signed (-Cert <pfx>): the Device Portal installs signed packages only"
}
Get-Item $appx | Select-Object Name, @{n = "MB"; e = { [math]::Round($_.Length / 1MB, 1) } }
