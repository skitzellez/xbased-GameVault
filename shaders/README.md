# Shader presets

The **CRT filter** and **Video signal** settings run these RetroArch slang
presets through [librashader](https://github.com/SnowflakePowered/librashader)
(MPL-2.0). They come from libretro's
[slang-shaders](https://github.com/libretro/slang-shaders), copied with every
file they read by `tools/release/bundle_shaders.py`, at the same paths. Each
shader keeps its authors' license in its own header.

| Setting | Preset | Authors | License |
| --- | --- | --- | --- |
| CRT Guest Advanced | `crt/crt-guest-advanced.slangp` | guest(r), with Dr. Venom | GPL-2.0-or-later |
| CRT Lottes | `crt/crt-lottes.slangp` | Timothy Lottes | Public domain |
| CRT Geom | `crt/crt-geom.slangp` | cgwg, Themaister and DOLLS | GPL-2.0-or-later |
| CRT beam simulator | `subframe-bfi/crt-beam-simulator.slangp` | Mark Rejhon ([Blur Busters](https://blurbusters.com)) and Timothy Lottes | MIT |
| NTSC composite, NTSC S-Video, RF | `ntsc/.../decoupled-guest-advanced-ntsc *.slangp` | guest(r), Azurfel, on Themaister's NTSC shader | GPL-2.0-or-later (guest's passes) |
| PAL composite | `pal/.../decoupled-guest-advanced-pal 2-Composite.slangp` | guest(r), Azurfel | GPL-2.0-or-later (guest's passes) |

The NTSC and PAL signal passes themselves (`ntsc-pass*.slang`,
`pal-pass*.slang`) carry no license notice of their own.

The CRT beam simulator draws each frame over 2 to 4 refreshes, so it needs a
display at 120, 180 or 240 Hz (100, 150 or 200 Hz for 50 Hz games), or full
screen at a multiple of 60 Hz, with G-Sync and FreeSync off. Elsewhere it
can't be chosen, and it turns itself off if the refresh stops fitting.

## Their options

Press A on the CRT filter or Video signal row to tune the one chosen. Guest's,
Lottes' and the others' options are the ones RetroArch shows, in the same
order and sections, and the built-in filters have scanlines, phosphor mask,
curvature and dark corners. In a game's menu the picture beside them changes
as you go. What you change is kept for every game in
`settings/shaders/<filter>.ini`, one `name=value` line for each option that
differs from the shader's own value.

## Your own presets

Put a `.slangp` at the top of this folder and it shows up at the end of the
CRT filter's choices. Paths inside a preset are relative to it, as in
RetroArch, so one put here can reference these with its own parameters, for
example

```
#reference "crt/crt-guest-advanced.slangp"
shadowMask = "6.000000"
maskstr = "0.500000"
```

The AppImage can't be written to: on Linux put them in
`~/.local/share/xbased/shaders` instead, with the files they read beside them
(a copy of this folder's, for a reference like the one above).
