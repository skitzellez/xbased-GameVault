param(
    [string]$Build = (Join-Path $PSScriptRoot "..\..\..\build\win"),
    [string]$Out = (Join-Path $PSScriptRoot "..\..\..\dist"),
    [string]$Version = ""
)
# xbased's Windows release: the executable, its fonts, mods and shader presets, the docs
# and licenses, in dist\xbased-<version>-windows-<x64 or arm64> and its .zip (the
# version: XBASED_VERSION in native/cmake/app_win.cmake unless given; the
# processor: the one the executable is for).
$ErrorActionPreference = "Stop"
$repo = Resolve-Path (Join-Path $PSScriptRoot "..\..")
if (-not $Version) {
    $m = Select-String -Path (Join-Path $repo "native\cmake\app_win.cmake") -Pattern 'set\(XBASED_VERSION ([0-9.]+)\)'
    $Version = $m.Matches[0].Groups[1].Value
}
$pe = [IO.File]::ReadAllBytes((Join-Path (Resolve-Path $Build) "xbased.exe"))
$machine = [BitConverter]::ToUInt16($pe, [BitConverter]::ToInt32($pe, 0x3C) + 4)
$arch = switch ($machine) { 0x8664 { "x64" } 0xAA64 { "arm64" } default { throw "xbased.exe is for no known processor" } }
$name = "xbased-$Version-windows-$arch"
$dst = Join-Path $Out $name
if (Test-Path $dst) { Remove-Item -Recurse -Force $dst }
New-Item -ItemType Directory -Force $dst | Out-Null
Copy-Item (Join-Path $Build "xbased.exe") $dst
# without its debug sections (as the Linux package's strip --strip-debug):
# the build's own copy keeps them, for the offsets a crash log gives
$strip = (Get-Command llvm-strip -ErrorAction SilentlyContinue).Source
if (-not $strip) { $strip = "C:\msys64\clang64\bin\llvm-strip.exe" }
& $strip --strip-debug (Join-Path $dst "xbased.exe")
if ($LASTEXITCODE) { throw "llvm-strip failed" }
Copy-Item -Recurse (Join-Path $repo "native\app\ui\fonts") (Join-Path $dst "fonts")
Copy-Item -Recurse (Join-Path $repo "mods") (Join-Path $dst "mods")
Copy-Item -Recurse (Join-Path $repo "cheats") (Join-Path $dst "cheats")   # the Xbox scene's cheat files, by title ID
# the shader presets (the CRT filter's, the video signal's) and librashader,
# which runs them (the build's copy, from tools/fetch_deps.sh)
Copy-Item -Recurse (Join-Path $repo "shaders") (Join-Path $dst "shaders")
$libra = Join-Path $Build "librashader.dll"
if (-not (Test-Path $libra)) { throw "no librashader.dll in the build (tools/fetch_deps.sh, then build again)" }
Copy-Item $libra $dst
Move-Item (Join-Path $dst "mods\README.md") (Join-Path $dst "MODS.md") -Force   # how to add patches
Copy-Item (Join-Path $repo "README.md") $dst
Copy-Item (Join-Path $repo "COPYING") $dst
Copy-Item (Join-Path $repo "LICENSE") $dst
Copy-Item -Recurse (Join-Path $repo "licenses") (Join-Path $dst "licenses")
# the executable keeps its settings and data beside it
"xbased keeps its settings, saves and states in this folder." | Set-Content -Encoding ascii (Join-Path $dst "portable.txt")
$zip = Join-Path $Out "$name.zip"
if (Test-Path $zip) { Remove-Item -Force $zip }
Compress-Archive -Path (Join-Path $dst "*") -DestinationPath $zip
Get-Item $zip | Select-Object Name, @{n = "MB"; e = { [math]::Round($_.Length / 1MB, 1) } }
