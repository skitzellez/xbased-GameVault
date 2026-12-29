<p align="center">
  <img src="https://raw.githubusercontent.com/skitzellez/xbox-game-vault/main/GameVault/art/logo-banner.png" alt="Game Vault" width="720">
</p>

<h3 align="center">Game Vault · Xbox (xbased)</h3>

<p align="center">
  <b>The emulator Game Vault plays original Xbox games in.</b><br>
  <a href="https://github.com/crazyriddler/xbased">xbased</a> by crazyriddler, built for <a href="https://github.com/skitzellez/xbox-game-vault">Game Vault</a> on <b>Xbox Series X|S</b> in Dev Mode.
</p>

<!-- gv-buttons:start -->
<p align="center">
  <a href="https://github.com/skitzellez/xbased-GameVault/releases/latest"><img alt="DOWNLOAD xbased" src="https://img.shields.io/badge/DOWNLOAD-xbased-107C10?style=for-the-badge&logo=xbox&logoColor=white"></a>
  &nbsp;
  <a href="https://github.com/skitzellez/xbox-game-vault"><img alt="Get Game Vault" src="https://img.shields.io/badge/GET-Game%20Vault-107C10?style=for-the-badge&logo=xbox&logoColor=white"></a>
  &nbsp;
  <a href="https://discord.gg/RmhhWgguvw"><img alt="Join the Game Vault Discord" src="https://img.shields.io/badge/JOIN-Discord-5865F2?style=for-the-badge&logo=discord&logoColor=white"></a>
  &nbsp;
  <a href="https://www.patreon.com/Skitzelles"><img alt="Support on Patreon" src="https://img.shields.io/badge/SUPPORT-Patreon-F96854?style=for-the-badge&logo=patreon&logoColor=white"></a>
</p>
<!-- gv-buttons:end -->

<p align="center">
  <img src="xbox/art/options.png" alt="Options, Systems, Xbox Emulator in Game Vault" width="720">
</p>

## 🎮 What it is

[xbased](https://github.com/crazyriddler/xbased) by crazyriddler plays original Xbox games. This is our build of it for Game Vault, and Game Vault
starts your Xbox games in it by itself. Our [xemu](https://github.com/skitzellez/xemu-uwp) stays installed as the backup for games that need it.

**No games or Xbox system files are included.** Only play games you own. A free BIOS is built in, so games start without files of your own.

## 1️⃣ 2️⃣ 3️⃣ How to play

| | |
|---|---|
| **1** | Install [Game Vault](https://github.com/skitzellez/xbox-game-vault). Its setup adds this app, or press **RT** in Game Vault to add it with your phone. |
| **2** | Put your Xbox games on a USB drive: `.iso`, `.xiso`, a folder with `default.xbe` in it, or a `.7z` or `.rar`. |
| **3** | Open the **XBOX** tab in Game Vault and press **A**. When the game ends you are back in Game Vault. |

- Hold **Menu + LB + RB** for 2 seconds to go back to Game Vault from a game.
- Games on a network share are copied to the console first.
- Low on console space? In xbased, open **Settings > System > Saves and game cache** and pick a folder on your USB drive. A USB hard drive or SSD works best. Keep it plugged in to play.
- One game runs better in xemu? On the game's page, open **Game Settings > Emulator**. To change it for every Xbox game, use **Options > Systems > Xbox Emulator**.

## 🕹️ Sega Chihiro arcade games

xbased plays the Chihiro games crazyriddler added in xbased 1.3.0: Ghost Squad, The House of the Dead III, Virtua Cop 3, OutRun 2, OutRun 2 Special Tours, Crazy Taxi High Roller, Ollie King and Wangan Midnight Maximum Tune 1 and 2. Game Vault starts them in xbased whichever Xbox emulator you picked.

| | |
|---|---|
| **1** | Put the game's MAME zip on your USB drive, for example `ghostsqu.zip`. It holds the game's key. |
| **2** | Next to it, make a folder with the same name (`ghostsqu`) and put the disc image in it (`.chd`, `.gdi` or `.cue`). Unzip it first if it came zipped. |
| **3** | Start it from the ARCADE tab. Back puts in a coin, the right stick aims and RT fires. |

<!-- gv-family:start -->
## 🎮 The Game Vault family

Game Vault is one launcher plus emulators built to work with it. **Install [Game Vault](https://github.com/skitzellez/xbox-game-vault) and its setup adds the emulators for you**; for anything it leaves out, press **RT** in Game Vault.

**Apps**

| Project | What it is | Runs on |
|---|---|---|
| [Game Vault](https://github.com/skitzellez/xbox-game-vault) | The launcher: plug in a USB drive, pick a game, play. | Xbox Series X&#124;S |
| [Game Vault for Android](https://github.com/skitzellez/game-vault-android) | The same game library for phones, tablets and Android TV (beta). | Android |
| Game Vault for iPhone | The Game Vault look on iPhone (early test, not out yet). | iPhone |

**Emulators built for Game Vault**

| Project | What it is | Runs on |
|---|---|---|
| [**Game Vault · Xbox (xbased)**](https://github.com/skitzellez/xbased-GameVault) 📍 *you are here* | Original Xbox and Sega Chihiro arcade | Xbox Series X&#124;S |
| [xemu for Xbox Dev Mode](https://github.com/skitzellez/xemu-uwp) | Original Xbox (the backup for games that need it) | Xbox Series X&#124;S |
| [Xenia for Game Vault](https://github.com/skitzellez/Xenia-GameVault) | Xbox 360 | Xbox Series X&#124;S |
| [DuckStation for Game Vault](https://github.com/skitzellez/PS1-GameVault) | PlayStation | Xbox Series X&#124;S |
| [XBSX2 for Game Vault](https://github.com/skitzellez/XBSX2-GameVault) | PlayStation 2 | Xbox Series X&#124;S |
| [RPCS3 for Game Vault](https://github.com/skitzellez/RPCS3-GameVault) | PlayStation 3 (early) | Xbox Series X&#124;S |
| [PPSSPP for Game Vault](https://github.com/skitzellez/PPSSPP-GameVault) | PSP | Xbox Series X&#124;S |
| [Game Vault · PS Vita](https://github.com/skitzellez/Vita-GameVault) | PlayStation Vita (early) | Xbox Series X&#124;S |
| [Dolphin for Game Vault](https://github.com/skitzellez/Dolphin-GameVault) | GameCube, Wii and Triforce arcade | Xbox Series X&#124;S |
| [Game Vault · Wii U (Cemu)](https://github.com/skitzellez/Cemu-GameVault) | Wii U | Xbox Series X&#124;S |
| [Game Vault · Azahar](https://github.com/skitzellez/Azahar-GameVault) | Nintendo 3DS | Xbox Series X&#124;S |
| [Game Vault · Ymir](https://github.com/skitzellez/Ymir-GameVault) | Sega Saturn | Xbox Series X&#124;S |
| [Flycast for Game Vault](https://github.com/skitzellez/Flycast-GameVault) | Dreamcast, and NAOMI, NAOMI 2 and Atomiswave arcade | Xbox Series X&#124;S |
| [RetroArch for Game Vault](https://github.com/skitzellez/RetroArch-GameVault) | Classic consoles, handhelds, computers and arcade (180+ systems) | Xbox Series X&#124;S, Android |
| [Supermodel for Game Vault](https://github.com/skitzellez/Supermodel-GameVault) | Sega Model 3 arcade (inside RetroArch) | Xbox Series X&#124;S |
| [Gambatte for Game Vault](https://github.com/skitzellez/Gambatte-GameVault) | Game Boy link cable in online rooms (inside RetroArch) | Xbox Series X&#124;S, Android |
| [Game Vault · Ikemen GO](https://github.com/skitzellez/IkemenGO-GameVault) | MUGEN fighting games | Xbox Series X&#124;S |
| [Game Vault · OpenBOR](https://github.com/skitzellez/OpenBOR-GameVault) | OpenBOR beat 'em up games | Xbox Series X&#124;S |
| [Game Vault · Visual Pinball](https://github.com/skitzellez/VPinball-GameVault) | Pinball tables | Xbox Series X&#124;S |
| [Game Vault · Flash](https://github.com/skitzellez/Flash-GameVault) | Flash games | Xbox Series X&#124;S |
| [Game Vault · Arcade](https://github.com/skitzellez/Arcade-GameVault) | Windows arcade games (early) | Xbox Series X&#124;S |
| [X1 BOX for Game Vault](https://github.com/skitzellez/x1box-gamevault) | Original Xbox | Android |

**Extras**

| Project | What it is | Runs on |
|---|---|---|
| [gamevault.fyi](https://gamevault.fyi) | The Game Vault website, with a page for every system | Any browser |
| [Install guide](https://gamevault.fyi/guide/) | From a new Xbox to your first game, step by step | Any browser |
| [Compatibility list](https://skitzellez.github.io/game-vault-compatibility/) | How games run, from real player reports | Any browser |
| [Free games](https://github.com/skitzellez/game-vault-free-games) | Freeware and shareware for the FREE GAMES tab | Game Vault |
| [Game Vault · Web](https://github.com/skitzellez/Web-GameVault) | Websites from the WEB menu, with the controller | Xbox Series X&#124;S |
| [Game Vault · Java](https://github.com/skitzellez/Java-GameVault) | Java phone games, and Old School RuneScape through RuneLite (beta) | Xbox Series X&#124;S |
| [Visual Pinball for Xbox](https://github.com/skitzellez/VisualPinball-Xbox) | Visual Pinball X as its own app, without Game Vault | Xbox Series X&#124;S |
| [Fallout 1in2 for Xbox](https://github.com/skitzellez/Fallout1in2-Xbox) | The original Fallout, made for the controller | Xbox Series X&#124;S |
| [Game Vault updates](https://github.com/skitzellez/game-vault-updates) | Data Game Vault reads when it starts | Game Vault |

**💬 Help, news and bug reports:** [gamevault.fyi](https://gamevault.fyi), the [Game Vault Discord](https://discord.gg/RmhhWgguvw) (or this repo's Issues).
Please don't take problems with these builds to the original emulator teams: they don't make or support them.
<!-- gv-family:end -->

## 🙏 Credits

- **xbased** by [crazyriddler](https://github.com/crazyriddler/xbased) and its contributors (GPL-3.0). This repository is a fork with the changes Game Vault needs: start from Game Vault's link, return to it, read its games folder, bring xemu saves along.
- **OXOS** free Xbox BIOS by [kooscode](https://github.com/kooscode/oxos) and the OXOS team (GPL-2.0), shipped unchanged in `oxos/` with its licences.
- **SDL3** (zlib), **Mesa Dozen** (MIT) and the other libraries listed in xbased's own notes below.

## 📜 Licence

GPL-3.0, the same as xbased (see `COPYING` and `LICENSE`). The full source of every release is in this repository.

<details>
<summary><b>xbased's own README</b></summary>

<p align="center">
  <img src="docs/media/banner.jpg" alt="xbased" width="820">
</p>

<p align="center">
  <b>The original Xbox, on your device.</b><br>
  xbased is an original Xbox emulator for Windows, Linux and Xbox Series X|S,<br>
  with new experimental versions for Mac and Android.<br>
  It's free and open source, and it comes with a dashboard that looks like a console.
</p>

<p align="center">
  The official website, <a href="https://xbased-emu.com"><b>xbased-emu.com</b></a>, has the downloads, the
  compatibility list and your own game reports (<a href="https://github.com/crazyriddler/xbased/issues/369">announcement</a>).
</p>

<p align="center">
  <b>New in 1.4.0</b> · xbased runs on ARM64 too, with experimental versions for Linux on ARM64,
  Mac with Apple Silicon and Android phones and tablets
  (<a href="docs/MAC.md">Mac guide</a>, <a href="docs/ANDROID.md">Android guide</a>).
</p>

<p align="center">
  xbased also runs on the Xbox Series X and Series S in Developer Mode
  (<a href="https://github.com/crazyriddler/xbased/issues/570">announcement</a>, <a href="docs/XBOX.md">install guide</a>).
</p>

<p align="center">
  <a href="https://xbased-emu.com"><img src="https://img.shields.io/badge/website-xbased--emu.com-6fd12a?style=for-the-badge&labelColor=0b1a06" alt="Website"></a>
  <a href="https://github.com/crazyriddler/xbased/releases/latest"><img src="https://img.shields.io/github/v/release/crazyriddler/xbased?style=for-the-badge&color=6fd12a&labelColor=0b1a06&label=download" alt="Download"></a>
  <img src="https://img.shields.io/badge/Windows-x64_%7C_ARM64-6fd12a?style=for-the-badge&labelColor=0b1a06&logo=windows&logoColor=white" alt="Windows, x64 and ARM64">
  <img src="https://img.shields.io/badge/Linux-x64_%7C_ARM64-6fd12a?style=for-the-badge&labelColor=0b1a06&logo=linux&logoColor=white" alt="Linux AppImage, x64 and ARM64">
  <a href="docs/MAC.md"><img src="https://img.shields.io/badge/macOS-Apple_Silicon-6fd12a?style=for-the-badge&labelColor=0b1a06&logo=apple&logoColor=white" alt="macOS on Apple Silicon"></a>
  <a href="docs/ANDROID.md"><img src="https://img.shields.io/badge/Android-APK-6fd12a?style=for-the-badge&labelColor=0b1a06&logo=android&logoColor=white" alt="Android APK"></a>
  <a href="docs/XBOX.md"><img src="https://img.shields.io/badge/Xbox_Series_X%7CS-Developer_Mode-6fd12a?style=for-the-badge&labelColor=0b1a06" alt="Xbox Series X|S in Developer Mode"></a>
  <img src="https://img.shields.io/badge/Vulkan-renderer-6fd12a?style=for-the-badge&labelColor=0b1a06&logo=vulkan&logoColor=white" alt="Vulkan">
  <a href="COPYING"><img src="https://img.shields.io/badge/license-GPL--3.0-6fd12a?style=for-the-badge&labelColor=0b1a06" alt="GPL-3.0"></a>
</p>

<p align="center">
  <a href="#download">Download</a> ·
  <a href="#features">Features</a> ·
  <a href="#screenshots">Screenshots</a> ·
  <a href="#getting-started">Getting started</a> ·
  <a href="#building-from-source">Building</a> ·
  <a href="#credits">Credits</a>
</p>

<table align="center">
<tr>
<td align="center">
<b>Support xbased</b><br>
<sub>xbased is free and always will be. It takes many hours every week. If you enjoy it and want to help, you can leave a small tip on Ko-fi. It's completely optional and doesn't unlock anything. Every version is the same for everyone.</sub><br><br>
<a href="https://ko-fi.com/crazyriddler"><img src="https://img.shields.io/badge/Ko--fi-support_xbased-6fd12a?style=for-the-badge&labelColor=0b1a06&logo=kofi&logoColor=white" alt="Support xbased on Ko-fi"></a>
</td>
</tr>
</table>

<!-- trailer -->
https://github.com/user-attachments/assets/f0299286-8b55-41b2-979c-55adafe948a0

<p align="center"><sub><a href="https://youtu.be/xuML950aKMM">Watch on YouTube</a> · <a href="https://github.com/crazyriddler/xbased/releases/download/v1.0/xbased-trailer-1080p60.mp4">Download in 1080p60</a></sub></p>
<!-- /trailer -->

---

**xbased** plays original Xbox games on a PC, on an Xbox Series X|S in
Developer Mode, and now on a Mac or an Android phone. It also plays Sega Chihiro arcade games, from the arcade
board Sega built on the Xbox. It reimplements the Xbox kernel
and renders the NV2A graphics at a high level on Vulkan, the MCPX audio is
emulated accurately, and everything runs from a dashboard of its own made to
feel like a console. You don't need a BIOS, an MCPX ROM or a hard disk image.

## Download

| Platform | File | |
|---|---|---|
| **Windows** 10/11 (x64) | `xbased-1.4.10-windows-x64.zip` | Unzip it into any folder and run `xbased.exe`. There's nothing to install, and everything stays in that folder. |
| **Windows** 11 (ARM64), experimental | `xbased-1.4.10-windows-arm64.zip` | The same as on x64, for computers with an ARM processor. |
| **Linux** (x86-64) | `xbased-1.4.10-x86_64.AppImage` | Make it executable with `chmod +x` and run it. It needs Ubuntu 22.04 or newer, or any distribution of the same age. |
| **Linux** (ARM64), experimental | `xbased-1.4.10-aarch64.AppImage` | The same as on x86-64, for ARM computers. |
| **Mac** (Apple Silicon), experimental | `xbased-1.4.10-macos-arm64.zip` | Unzip it and move `xbased.app` to Applications. It needs macOS 13 or newer, and the [Mac guide](docs/MAC.md) shows how to open it the first time. |
| **Android** (ARM64), experimental | `xbased-1.4.10-android-arm64.apk` | Open it on the phone or tablet to install it. It needs Android 10 or newer, and the [Android guide](docs/ANDROID.md) has the steps. On Snapdragon phones the Turnip driver is highly recommended, since with Qualcomm's own many games draw wrong. |
| **Xbox** Series X\|S (Developer Mode) | `xbased-1.4.10-xbox-x64.appx` | Install it from your PC through the console's Device Portal. The [Xbox guide](docs/XBOX.md) has the steps. |

You can get them all from **[Releases](https://github.com/crazyriddler/xbased/releases/latest)**.

You'll need a graphics card with Vulkan 1.1 or newer (1.3 works best), a CPU
with SSE4.1 and POPCNT (an Intel Core i, an AMD FX or newer) or any 64-bit ARM
processor, and your own game images (ISO or XISO) dumped from discs you own.
A Chihiro game needs its GD-ROM dump (cue, gdi or CHD) with the game's MAME
zip beside it, or the game's extracted folder.
xbased doesn't include any copyrighted Xbox or Sega software. On the Xbox you need the
console in Developer Mode and a USB drive for your games.

## Features

<table>
<tr>
<td width="50%" valign="top">

### Like a console
- The dashboard is made to feel like a console, with 3D transitions and
  navigation sounds between its screens.
- Everything works with a gamepad, the keyboard or the mouse, and the button
  prompts change to match the one you're using.
- It runs in borderless full screen by default, at any resolution and DPI,
  on ultrawide and portrait screens too. On a 144 or 165 Hz monitor without
  G-Sync or FreeSync, full screen can switch to the monitor's highest mode
  that's a multiple of 60 Hz (Settings › Video › Full screen refresh), so
  every frame stays on screen for the same time.
- Overscan and crop hide a game's borders all round, or each edge on its
  own, for all games or for one, and the rest of the picture grows to fill
  the screen in the shape you chose.
- You can quit from the gamepad, and it asks you to confirm first.
- When a new release comes out, xbased offers it as it starts and installs it
  by itself. You can turn the check off in Settings › Interface.

</td>
<td width="50%" valign="top">

### Your library
- Box art downloads by itself, and the discs' own title icons show up too.
- Games show their full names, even when the disc holds only a short one.
- Big libraries with hundreds of games across many folders and drives load in
  the background. A counter shows how many have come in, you can play them
  as they appear, and the next time the list is back at once.
- You can search and filter by name, publisher, year and region, typing on the
  keyboard or on an on-screen keyboard with the gamepad. The list can be
  sorted by name (numbers first, then A to Z), publisher or year, and the
  triggers jump between letters (Z and C on the keyboard).
- There are three views, with large covers, small covers or icons with names.
  The View button or V switches between them.
- Favorites and the games you played last come first, and you can turn off
  either one.
- Time played and last played show on each game. They're kept with your
  favorites, hidden games and names in `playtime.txt`, next to `xbased.ini`,
  so a copy of that file backs them up.
- Each game has its own page where you can play, load a state, change its
  settings, patches and controls, rename it, pick your own cover, hide it or
  make a **desktop shortcut** that starts it straight away. That's handy for
  Steam and other front ends, and there are
  [pictures for your Steam library](docs/media/steam) too.
- It plays ISO, XISO, **CHD** images (made with `chdman createdvd` or
  `createcd`) and **CCI** images, the compressed ones Cerbios plays, split
  ones (`.1.cci`, `.2.cci`...) too.
- A folder with a game's `default.xbe` and its files plays like the disc and
  shows up in the library like an image.
- Games can load from a folder shared by another computer on your network. In
  Add games choose Network folder and type its address, `\\PC\folder` on
  Windows and the Xbox and `smb://PC/folder` on Linux, Mac and Android.
- With a PC drive that can read Xbox discs (the ones [GDOX](https://signalspike.games/tools/gdox/)
  supports) your original disc shows up first in Games. You can play it from
  the drive or copy it to your games folder as an XISO, checked once it's
  written. It's experimental and it isn't in the Xbox version.
- The memory manager shows your games' saves with their icons, and lets you
  export, import and delete them.
- It can bring in your saves from xemu or from an Xbox so that the games
  accept them (Memory, Y).
- Many games play from start to finish, and the compatibility list on the
  website shows how each one runs.

</td>
</tr>
<tr>
<td valign="top">

### Picture
- The internal resolution goes up to 8x. You can also set the aspect ratio,
  where Auto follows the game's own widescreen choice, and the widescreen and
  video modes.
- Hybrid shaders draw a new shader right away while its exact version builds in
  the background, so games don't stutter while shaders compile.
- The interface can stay in 4:3, for bezels and frame shaders around a 4:3
  picture.
- There's FXAA and anisotropic filtering up to 16x.
- Upscaling can be bilinear or AMD FSR 1.
- Downsampling averages the high-resolution picture back down to the console's
  own resolution (or 2x or 4x), which smooths the edges and keeps the
  original look.
- The CRT filters include soft scanlines, a classic TV, an arcade monitor and
  RetroArch's CRT Guest Advanced, Lottes and Geom shaders. There's also
  Blur Busters' CRT beam simulator for 120 to 480 Hz displays, and your
  own `.slangp` presets work too ([shaders/README.md](shaders/README.md)).
- The video signal can look like NTSC composite, S-Video, PAL composite or RF,
  on its own or under any CRT filter.
- Every setting can apply to all games or to one.

</td>
<td valign="top">

### Patches & mods
- Each game can have its own patches for 60 or 120 fps, widescreen, fixes and
  cheats, and you turn each one on or off. More than 160 widescreen, 60 fps
  and 480p patches come built in, along with a widescreen database for 90
  games that finds its patterns in your disc's executable. A game's videos keep
  their own shape while a widescreen patch is on.
- The Xbox scene's cheat files (.etm and .xbtf) for 500 games come with
  xbased, and their options show up in each game's Mods & patches. You can
  add your own to `cheats/<TITLE ID>/`.
- The frame rate can be set per game to Original, up to 30, up to 60, up to
  120 or unlocked, where the game allows it. Anything other than Original can
  break a game. Games that don't limit their own frame rate (they swap
  without waiting for the screen) keep the console's 60 at Original. An
  unlocked game is held to your monitor's refresh rate by default, and never
  under 60 (Settings › Video › Uncapped games' limit).
- Downloaded content and title updates you copy into
  `hdd/Partition1/TDATA/<title id>/` are signed for xbased when the game
  starts.
- IPS patches shared online go in `mods/<TITLE ID>/`, and they show up in
  the game's menu ([MODS.md](mods/README.md)).

</td>
</tr>
<tr>
<td valign="top">

### Save states & in-game menu
- Every game gets **10 save state slots**, each with a picture of where you
  saved.
- The in-game menu opens with F1, or with **Back + Start** or the **Guide**
  button on a gamepad. From there you can use states, change the game's own
  settings and controls, restart the game or go back to the dashboard.
  A game started from a shortcut or a front end goes back to the dashboard
  as well.
- F5 saves a quick state and F8 loads it. Tab is fast forward (four times the
  speed, or from 2x to 10x if you change it in Settings › Shortcuts, in videos
  and loading screens too), F2 pauses, F12 takes a screenshot and F11 switches
  full screen. You can change all of them, with Ctrl, Alt or Shift too, and
  set them on the controller as Guide or Back plus a button, the touchpad or
  Share.

</td>
<td valign="top">

### Controls, online, languages
- There are **4 controller ports**, each set to Automatic, any gamepad, a
  steering wheel or the keyboard. You can remap every button, for each game too, and set the dead
  zone and vibration. A Nintendo layout swaps A with B and X with Y
  everywhere, for controllers that have A on the right.
- Player 1's mouse can move the left or right stick. You click the game to
  hold it and Esc lets it go. It has its own sensitivity, per game too, and
  its buttons can be assigned like keys.
- The Xbox Communicator puts a voice headset in player 1's controller, using
  your PC's microphone and speakers, for games with voice chat or voice
  commands.
- The sticks keep their round range with a 5% dead zone, and either one can
  be made square. A screen shows both sticks live, the full range and the
  range yours reaches. Each stick gets its own range, shape and dead zones
  there, so slowing the aim on the right stick leaves the left one as it
  was. The triggers have their own calibration screen for the dead zone and
  the full press.
- PAL games run at 60 Hz, like a console with its PAL-60 setting on. You can
  pick 50 Hz instead, for all games or for one.
- Sound can be stereo or 5.1 surround. In 5.1 you get the games' Dolby
  Digital mix on six channels (Settings › Audio, stereo by default).
- You can play online through Insignia, the community's Xbox Live
  replacement, or XLink Kai, and over System Link on your network.
- The interface comes in 11 languages and starts in your system's. Games
  start in your language too, or in English when the disc doesn't have it.

</td>
</tr>
<tr>
<td valign="top">

### Sega Chihiro arcade
- Sega's Chihiro arcade board is built on the Xbox, and xbased plays its
  games. The House of the Dead III, Crazy Taxi High Roller, Virtua Cop 3,
  OutRun 2, OutRun 2 Special Tours, Ollie King, Wangan Midnight Maximum
  Tune, Maximum Tune 2, Ghost Squad and Gundam Battle Operating Simulator
  all play.
- A GD-ROM dump (cue, gdi or CHD) plays with the game's MAME zip beside
  it, and an extracted game folder plays as it is.
- They run on free play and Back puts in a coin. Test and Service are in
  the game menu.
- The cards of Maximum Tune and Gundam are saved as files, and savestates
  work too. The card goes in and out from the game menu.

</td>
<td valign="top">

### Wheels, light guns and more
- **Steering wheels.** Any wheel your PC sees works, with its own page
  for the buttons, the pedals and how far it turns. Pedals on a cable of
  their own can go on it too. The Chihiro racers
  drive a force feedback wheel.
- **Light guns.** They work with the mouse or with a controller. The
  House of the Dead III and the Chihiro gun games pick the light gun on
  their own.
- **Steel Battalion's controller.** Its big panel shows up on screen with
  Back, and the keyboard and the controller do the rest.
- Console sees, in Controls, plugs a controller, a wheel, a light gun or
  a Steel Battalion controller into any port, for all games or for one.

</td>
</tr>
</table>

## Screenshots

<table>
<tr>
<td width="50%"><img src="docs/media/dashboard.jpg" alt="Dashboard"><p align="center"><sub>The dashboard</sub></p></td>
<td width="50%"><img src="docs/media/library.jpg" alt="Library"><p align="center"><sub>Your library with box art</sub></p></td>
</tr>
<tr>
<td><img src="docs/media/game.jpg" alt="Game page"><p align="center"><sub>A game's page</sub></p></td>
<td><img src="docs/media/game-settings.jpg" alt="Per-game settings"><p align="center"><sub>Settings for one game</sub></p></td>
</tr>
<tr>
<td><img src="docs/media/patches.jpg" alt="Patches and mods"><p align="center"><sub>Patches and mods</sub></p></td>
<td><img src="docs/media/states.jpg" alt="Save states"><p align="center"><sub>Save states with pictures</sub></p></td>
</tr>
<tr>
<td><img src="docs/media/ingame-menu.jpg" alt="In-game menu"><p align="center"><sub>The in-game menu</sub></p></td>
<td><img src="docs/media/crt.jpg" alt="CRT filter"><p align="center"><sub>A CRT filter</sub></p></td>
</tr>
<tr>
<td><img src="docs/media/controls.jpg" alt="Controller ports"><p align="center"><sub>The 4 controller ports</sub></p></td>
<td><img src="docs/media/shortcuts.jpg" alt="Shortcuts"><p align="center"><sub>Keyboard shortcuts</sub></p></td>
</tr>
<tr>
<td><img src="docs/media/memory.jpg" alt="Memory manager"><p align="center"><sub>The memory manager</sub></p></td>
<td><img src="docs/media/online.jpg" alt="Online"><p align="center"><sub>Insignia, XLink Kai and System Link</sub></p></td>
</tr>
</table>

<p align="center"><img src="docs/media/chihiro.jpg" alt="Sega Chihiro games" width="100%"><br><sub>Sega Chihiro arcade games</sub></p>

<p align="center"><img src="docs/media/accessories.jpg" alt="Wheels, light guns and Steel Battalion" width="100%"><br><sub>Steering wheels, light guns and the Steel Battalion controller</sub></p>

<p align="center"><img src="docs/media/ultrawide.jpg" alt="Ultrawide" width="100%"><br><sub>The dashboard on a 21:9 screen</sub></p>

## Getting started

1. Download xbased from [Releases](https://github.com/crazyriddler/xbased/releases/latest).
   On Windows you unzip it anywhere, on Linux you run the AppImage, on a Mac
   you open the app and on Android you install the APK.
2. Start it and the dashboard opens. In **Games**, choose **Add games** (the
   last card, or A on an empty library) to open the file browser. Go to the
   folder with your disc images and press X to add all of it, or press A on
   one image to add just that one. The browser works with a gamepad, the
   keyboard or the mouse, and it lists every drive and mounted disk with its
   free space.
3. Choose a game in **Games**. Its box art downloads by itself, and you can
   turn that off.

You can also start a game from the command line with
`xbased <image.iso, .chd, .cci or a game's folder> [options]`. The options are the
same lines the settings files use (`scale=2`, `uncap`, `crt=2`,
`fullscreen=0`, `mod=<patch>`...). On Windows the settings are kept beside the
executable, in `xbased.ini` for all games and `settings/<TITLE ID>.<version>.ini`
for each one. On Linux they're in `~/.local/share/xbased/`, on a Mac in
`~/Library/Application Support/xbased/`, on Android in the `xbased` folder of
the phone's storage, and on the Xbox in the app's own storage on the console.

### On Xbox Series X|S

The Xbox version is the same emulator with the same dashboard, built for the
console. Put the console in Developer Mode, install the `.appx` from your PC
through the Device Portal, set it to run as a game, and add your games from a
USB drive. The [Xbox guide](docs/XBOX.md) walks you through each step.

### On Mac and Android

Both are new in 1.4.0 and still experimental. They're the same emulator with
the same dashboard, and the Xbox's code goes through a translator to ARM. On a
Mac the first start needs one extra step in Privacy & Security, which the
[Mac guide](docs/MAC.md) shows. On Android the controller is drawn on the
screen when no real one is connected, and the [Android guide](docs/ANDROID.md)
covers installing it, the touch controls and its own settings.

### Default keyboard controls

| Xbox | Key | Xbox | Key |
|---|---|---|---|
| A / B / X / Y | K / L / J / I | Left stick | W A S D |
| Black / White | E / Q | Right stick | T F G H |
| Left / right trigger | U / O | D-pad | Arrow keys |
| Start / Back | Enter / Backspace | Stick clicks | Left Shift / Space |

F1 opens the menu, F5 saves a quick state and F8 loads it (Shift for slot 2).
Holding Tab fast forwards, F2 pauses, F12 takes a screenshot and F11 switches
full screen. On a gamepad, Back + Start or a tap of the Guide button opens the
menu, and Share takes a screenshot.

In Settings › Shortcuts you can set any of them to a key with Ctrl, Alt or
Shift, or on the controller to Guide plus a button, the touchpad or Share.
While you hold Guide, the game doesn't see the other button. The Xbox
controller doesn't have those buttons, so no game uses them. Controllers
without a Guide button can use Back plus a button instead. The game sees Back
pressed, but not the button that goes with it.

### Playing on Insignia

[Insignia](https://insignia.live) is the community's free replacement for Xbox
Live. Here's how to play on it.

1. In **Online**, set **Network** to **Insignia**, and its DNS is filled in
   for you.
2. Get Insignia's Setup Assistant disc image from
   [insignia.live](https://insignia.live/guide/connect), add it to your games
   like any other image and start it. It registers this console. Follow its
   steps and enter the code it shows on the website.
3. To create or recover your Xbox Live account you need the Xbox dashboard
   (version 5960). Put its files (`xboxdash.xbe` and its folders) in
   `hdd/Partition2` beside the executable, which is the hard disk's C: drive.
   Then open it from **Online** with **Xbox dashboard**, and in Xbox Live
   create a new account or recover the one you have.
4. Start a game that supports Xbox Live and sign in from its own Xbox Live
   menu.

The Insignia disc image doesn't go in `hdd/Partition2`, because you start it
as a game. Only the Xbox dashboard's files go there.

## Building from source

xbased builds with clang and CMake on Windows (MSYS2, x64 and ARM64), on Linux
(x86-64 and ARM64) and on macOS, and for Android with the NDK.
`tools/fetch_deps.sh` fetches its third-party sources at pinned versions.
[BUILDING.md](BUILDING.md) has the steps, the packages and the options.

## Credits

- **xbased** is made by **[crazyriddler](https://github.com/crazyriddler)**,
  who created it and maintains it.
- **[hakuX](https://github.com/rfandango/hakuX)** and **[xemu](https://xemu.app)**,
  for serving as its base and reference.
- Box art comes from the [libretro-thumbnails](https://github.com/libretro-thumbnails)
  project. The interface font is Play (SIL Open Font License).
- The games' full names come from
  [MobCat's list of title IDs](https://github.com/MobCat/MobCats-original-xbox-game-list).
- [librashader](https://github.com/SnowflakePowered/librashader) (MPL-2.0)
  runs the shader presets, which come from libretro's
  [slang-shaders](https://github.com/libretro/slang-shaders). CRT Guest
  Advanced and its NTSC and PAL signal passes are by guest(r), with Dr. Venom
  and Azurfel. CRT Lottes is by Timothy Lottes, CRT Geom by cgwg, Themaister
  and DOLLS, and the CRT beam simulator by Mark Rejhon of
  [Blur Busters](https://blurbusters.com) and Timothy Lottes (MIT). Each one's
  terms are in [shaders/README.md](shaders/README.md).
- Discs in a PC drive are read with [GDOX](https://signalspike.games/tools/gdox/)'s drive
  code (CC0).
- SDL3, Zydis, libslirp, libchdr, xxHash, volk, Vulkan Memory Allocator, glslang,
  SPIRV-Reflect and the other components are listed in [LICENSE](LICENSE).
- On Android, [libadrenotools](https://github.com/bylaws/libadrenotools) by
  Billy Laws (BSD 2-Clause) loads the GPU drivers you install.
- On the Xbox, [SDL3-uwp](https://github.com/XboxEmulationHub/SDL3-uwp) by SternXD (XboxEmulationHub) runs
  SDL3 as a console app, and [Mesa](https://mesa3d.org)'s Dozen
  runs the Vulkan renderer over Direct3D 12.

## Thanks

xbased's cheat and patch database is the work of the Xbox community, and it's
here thanks to them.

- **The cheat makers of the Xbox scene**, xboxtrainers.net, Team Evox-T, Team
  Xored, Angelfly, k_away, Hitman, RoBoZeO, Falcon3, Thatguy, Xor and everyone
  else who made the .etm and .xbtf cheat files (known there as trainers) that
  EvolutionX, Avalaunch and XBMC4Xbox ran. The files come from the
  [Xbox Original ETM Trainers](https://archive.org/details/ETMTrainers)
  collection on the Internet Archive.
- **[XBMC4Xbox](https://github.com/Rocky5/XBMC4Xbox)** and Team Xored, whose
  trainer loader showed how those files run. xbased loads the same helper
  routines for .xbtf files.
- **[icup321](https://github.com/icup321/XboxGraphicalPatches)** and
  **[Slippy2k](https://github.com/Slippy2k/XboxGraphicalPatches)** for their
  widescreen, 60 fps and 480p patches, and the **OgXHD** widescreen
  database that comes with them.
- **[xemu](https://xemu.app)** and its [xdb](https://github.com/xemu-project/xdb)
  title database, which matched every patch to its game.
- **[raddad772](https://github.com/raddad772)**, who measured the audio chip on
  a retail console (xemu pull request
  [#3105](https://github.com/xemu-project/xemu/pull/3105)). The sound
  emulation follows those measurements for the HRTF taps and routing, the
  filters, the resampler, the volume curve, envelopes, LFOs and ramps.
- **[dmanlfc](https://github.com/dmanlfc)**, who wrote the translator from the
  Xbox's x86 code to ARM64 and the portable interpreter that the Linux ARM64,
  Mac and Android versions run on (pull request
  [#735](https://github.com/crazyriddler/xbased/pull/735)), along with the
  Pentium III reciprocal tables that the PC versions use too.
- **[sharkusk](https://github.com/sharkusk)** (Marcus Kellerman), who wrote the
  recompiler for ARM64 that runs the audio chip's DSP programs on the Android,
  Mac and Linux ARM64 versions.
- **[donwayo](https://github.com/donwayo)**, who made the original Xbox's
  controllers work on the Mac and found what slowed some games to a crawl there
  (pull requests [#909](https://github.com/crazyriddler/xbased/pull/909) and
  [#914](https://github.com/crazyriddler/xbased/pull/914)).
- **[P1Login](https://github.com/P1Login)**, for testing on AMD hardware, for
  the logs and workarounds shared with other users, and for the help across
  many issues.
- **[linkmendez](https://github.com/linkmendez)**,
  **[RetroGamingX](https://github.com/RetroGamingX)**,
  **[JasonFyre2k](https://github.com/JasonFyre2k)**,
  **[osricen](https://github.com/osricen)**,
  **[GoodWall533](https://github.com/GoodWall533)**,
  **[Adad-G](https://github.com/Adad-G)**,
  **[ehw](https://github.com/ehw)**,
  **[Jakster-1](https://github.com/Jakster-1)** and
  **[rizaumami](https://github.com/rizaumami)**, for reporting issues week
  after week with their logs and pictures, trying the fixes and helping other
  users in their threads.
- Everyone who reports issues, tests games and shares saves and logs. That's
  how the games on the list got fixed.

## Code signing policy

The Windows versions up to 1.4.10 aren't signed. I've applied to get the next
ones signed. Free code signing provided by [SignPath.io](https://about.signpath.io),
certificate by [SignPath Foundation](https://signpath.org).

I'm the only maintainer ([crazyriddler](https://github.com/crazyriddler)), so
I'm the committer, the reviewer and the approver of every release. The Windows
files are built from this repository by
[GitHub Actions](.github/workflows/packages.yml).

The [privacy policy](https://xbased-emu.com/privacy#xbased) says when xbased
goes online.

## License

xbased is free software under the GNU General Public License, version 3 or
later ([COPYING](COPYING)). The third-party components keep their own
licenses ([LICENSE](LICENSE), [licenses/](licenses/)).

<sub>xbased is not affiliated with or endorsed by Microsoft. Xbox is a trademark
of Microsoft Corporation. Game names and box art shown here belong to their owners.</sub>

</details>
