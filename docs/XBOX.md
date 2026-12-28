# xbased on Xbox Series X|S

xbased runs on an Xbox Series X or Series S in Developer Mode, as an app you
install from a PC. It is the same emulator as on Windows and Linux, with the
same dashboard and settings. Games load from a USB drive or from a shared
folder on your PC.

## What you need

- An Xbox Series X or Series S in Developer Mode. Microsoft's guide explains
  how to turn it on: https://learn.microsoft.com/windows/uwp/xbox-apps/devkit-activation
- A PC on the same network as the console.
- A USB drive formatted as NTFS or exFAT.
- The release's `xbased-<version>-xbox-x64.appx`.

## Install

1. On the console, open Dev Home and turn on Remote Access. Pick a user name
   and a password for it. Dev Home shows the console's address, for example
   `https://192.168.1.20:11443`.
2. Open that address in a browser on the PC and sign in. The browser warns
   about the console's certificate. That is expected for a console in
   Developer Mode, so continue to the page.
3. In the Device Portal's Home page, under My games & apps, press Add, pick
   the `.appx` file and press Start. If the portal asks for a dependency
   named Microsoft.VCLibs.140.00, add `Microsoft.VCLibs.x64.14.00.appx` on
   the dependency page and start again.
4. Back on the console, in Dev Home, highlight xbased, press the Menu button,
   choose View details and check that App type is Game. If it says App,
   change it to Game. An App only gets 1 GB of memory and a share of the
   GPU, which isn't enough for games.

## Your games and data

The USB drive is only for your games. Put them anywhere on it, as disc
images (`.iso`, `.xiso`, `.chd`, `.cci`) or extracted folders. In xbased,
open Settings, then Interface, then Add games, and choose the drive and the
folder.

Games can also load from a folder shared on a PC of your home network. In Add
games choose Network folder and type its address, `\\PC\folder`, with the PC's
name or its IP address. Share the folder in Windows with read permission for
Everyone and for the Guest account. If yours needs a user and a password, give
them to the console in the Device Portal, under Manage network credentials.

xbased keeps its settings, saves, savestates and the console's hard disk in
its own storage on the console, which is much faster than a USB drive. They
stay when you install a new version over the old one. Uninstalling xbased
deletes them.

To copy a file from there to the PC, like a save you exported in Memory (it
goes in the `exports` folder), open the Device Portal on the PC and go to
File explorer, then LocalAppData, xbased's folder and LocalState.

## Playing

- View and Menu together open the game's menu.
- To quit, use the game's menu, or press the Xbox button and close the app.

## Problems

If a game misbehaves, the log of the last run is `xbased.log`, in that same
LocalState folder. Download it from the Device Portal's File explorer, open
an issue on GitHub with that log and say that it happened on the Xbox
version.

## Updates

Install the new release's `.appx` over the old one the same way, through the
Device Portal. Don't uninstall the old one first, since that deletes your
settings and saves. Your games stay on the drive either way. When a new
version comes out with an Xbox package, xbased shows it on the dashboard and
can open the release's page.

## What is different from the PC version

- The shader presets (the CRT filters and video signals made with
  librashader) aren't there. The built-in CRT filters are.
- There is no full screen setting, no desktop shortcut and no system file
  picker. The app always fills the screen and its own browser lists the
  drives.
- Text fields, like an address in Online or a game's name, are typed with
  an on-screen keyboard and the controller.
- XLink Kai's engine doesn't run on the console. Run it on a PC on your
  network and put that PC's address in Online.
