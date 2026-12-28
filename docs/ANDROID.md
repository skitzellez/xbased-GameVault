# xbased on Android

xbased runs on Android phones and tablets as an app you install from its APK.
It is the same emulator as on Windows and Linux, with the same dashboard and
settings, and it adds touch controls on the screen. The Android version is
new and still experimental, so how well a game runs depends a lot on the
phone.

## What you need

- A phone or tablet with a 64-bit ARM processor and Android 10 or newer.
- A graphics chip with Vulkan 1.1 or newer. Most phones from 2019 on have it.
- Your own game images (ISO or XISO) dumped from discs you own, copied to the
  phone's storage or to an SD card.

**On a Snapdragon phone, use Turnip.** Phones with an Adreno GPU come with
Qualcomm's own Vulkan driver, and with it many games draw wrong, as they do in
other emulators. Turnip, an open driver for Adreno, draws them right, so it's
highly recommended. Installing it takes a minute and the steps are in
[Your own GPU driver](#your-own-gpu-driver).

## Installing

1. Download the `.apk` from
   [Releases](https://github.com/crazyriddler/xbased/releases/latest) on the
   phone.
2. Open it. Android asks whether the app you downloaded it with may install
   apps. Allow it once and go back to finish the install.
3. Open xbased. The first time it asks for access to all files, so it can read
   your games where they are. Turn it on and go back.

xbased keeps its settings, saves and states in the `xbased` folder of the
phone's storage, where you can copy them to and from a PC.

## Adding games

In **Games**, choose **Add games** and go to the folder with your images.
Tap one to add it, or add the whole folder. Phone storage and every SD card
are listed under Places.

Games can also load from a folder shared on a PC of your home network. In
Places choose **Network folder** and type its address, `smb://PC/folder`, with
the PC's name or its IP address. If the PC asks for a user and a password,
xbased asks you for them once.

## Touch controls

An Xbox controller shows on the screen while a game runs, with every button
of the real one. To move the buttons, open the in-game menu and choose
**Edit touch controls**. Drag a button where you want it, tap one to size it
alone, and use Smaller, Bigger, Fainter or Stronger. Reset puts them all back.

In **Settings > Controls**, **Touch controller** says where it shows. In
**Games and menus** (the default) you also get it in the dashboard while no
controller is connected. **Games only**, **Menus only** and Off are the
others. The same tab has its opacity, and **Vibrate the phone** for the
game's rumble while you play by touch.

L3 and R3 have buttons of their own, which you move like the rest. If you'd
rather press the sticks, set **Stick clicks (L3 and R3)** to **Tap the stick
twice**, and hold it the second time for as long as you want it pressed.

Touch is a controller like the others. With players set to automatic, a
controller you connect takes player 1 and the touch controller goes away.
To play by touch next to a friend with a controller, set player 1 to **Touch
screen** and player 2 to the controller.

A tap just beside a button does nothing, so a near miss doesn't reach the menu
behind it.

In the dashboard you tap to choose, drag to scroll, and the back gesture works
as B. Text fields open the phone's keyboard.

## Starting games from a front end

A front end, or any other app, can start a game directly. Point it at the
package `com.crazyriddler.xbased` and its activity
`com.crazyriddler.xbased.XbasedSetup`, and give it the game in one of these
two ways.

- As the data of the intent, with the action `android.intent.action.VIEW`.
  Both `content://` and `file://` work.
- As a text extra with the full path of the game's file. The extra can have
  any name.

Open xbased on its own once before that and give it the access to all files,
since it opens the game by its path. With another game still open, the new
one takes its place, so save first.

Quitting a game takes you to the dashboard. To go back to the front end
instead, set **Quit from a game** to Close xbased in **Settings > Interface**.

File managers also offer xbased for ISO, XISO, CCI and CHD files.

## Settings only on Android

These are in **Settings > Display**. The last two work from the next start.

- **Screen orientation** is automatic by default, and turns with the phone
  while its auto-rotate is on. Landscape and Landscape, reversed keep it
  always that way up.
- **Screen refresh rate** puts the screen at the fastest rate that's a
  multiple of 60 Hz, so every frame stays on screen for the same time. As the
  phone sets it leaves it alone.
- **Steady performance** asks the phone for a speed it can hold for a long
  time, instead of starting fast and slowing down as it heats up. Only some
  phones offer it.

## Your own GPU driver

On a phone with an Adreno or a Mali GPU, xbased can use a Vulkan driver other
than the phone's. On Adreno (Snapdragon) use Turnip, since with Qualcomm's own
driver many games draw wrong. On Mali there are packages with newer drivers
from Arm, worth a try if a game draws wrong or runs slow with yours. They have
to be made for your GPU. Drivers come as a .zip with a `meta.json` inside, the
same packages other emulators use.

1. Copy the driver's .zip to the phone.
2. In **Settings > Graphics**, choose **Install a GPU driver** and pick the
   .zip.
3. Choose it in **GPU driver**.

It's used from the next time you open xbased, for every game. If a driver
can't start on your phone, xbased runs on the phone's own and the log says
why. To remove one, select it in **GPU driver** and press X.

## Updates

xbased checks for new versions like on the PC. When you accept one, it
downloads the new APK and Android asks you to install it over the old one.
Your games, settings and saves stay.

## If something goes wrong

In **Settings > System**, **Share the log** sends xbased's log to any app on
the phone, so you can attach it to an issue on GitHub.
