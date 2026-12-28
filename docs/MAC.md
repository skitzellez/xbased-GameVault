# xbased on Mac

xbased runs on Macs with Apple Silicon (M1 or newer) and macOS 13 Ventura or
newer. It's the same emulator as on Windows and Linux, with the same dashboard
and settings. Its Vulkan comes from MoltenVK, which is inside the app. The Mac
version is new and still experimental.

## Installing

1. Download the Mac's `.zip`, the one with `macos-arm64` in its name, from
   [Releases](https://github.com/crazyriddler/xbased/releases/latest) and open
   it. You get `xbased.app`.
2. Move `xbased.app` to Applications, or to any folder you like.
3. Open it. The first time, macOS says it can't check the app for malicious
   software, because xbased isn't signed with a paid Apple developer account.
   Close that message.
4. Open **System Settings**, go to **Privacy & Security** and scroll down to
   the note about xbased. Click **Open Anyway** and confirm with your password
   or Touch ID.

You only do this once. After that xbased opens like any other app. When
there's a new version, the dashboard tells you and opens its download page.

## Your files

xbased keeps its settings, saves, states and log in
`~/Library/Application Support/xbased`. To open that folder in Finder, choose
**Go > Go to Folder** and paste the path.

## Original Xbox controllers

The Duke and the Controller S work with an adapter from their plug to USB, with
rumble and with the pressure of their buttons. macOS has no driver for them, so
xbased reads them itself. Plug yours in and it's in the settings' Controls page
like any other. Black and White are the right and left shoulder buttons there,
and if an old stick drifts you can give it a larger dead zone.

## Games on your network

To play the games in a folder shared by another computer, choose **Network
folder** in Add games and type its address, `smb://PC/folder`. The first time
macOS may ask whether xbased can find devices on your local network. Allow it,
or the folder won't open.

## If something goes wrong

Open an [issue](https://github.com/crazyriddler/xbased/issues) with the game's
name and the `xbased.log` from that folder. The Mac version is experimental, so
every report helps.
