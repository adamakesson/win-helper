# Win-Helper

> [!WARNING]
> **This app was written with AI (Claude) for my own private use.**
>
> It's shared as-is, with no support, no guarantees and no promise of updates. It's
> built for one specific computer setup and may not work, or may behave unexpectedly, on
> yours.
>
> Win-Helper runs with administrator rights and intercepts your keyboard, mouse and
> touchpad input. **Read the code before you run it**, and use it entirely at your own
> risk.

Small Windows background app with a set of tweaks for a Windows computer:

- **Three-finger drag** on Precision Touchpads: put three fingers down and move to drag
  windows or select text, as if holding the left button.
- **Keyboard**: the Windows keys act as Ctrl, Alt+click is a right-click, Mac-style
  keyboard shortcuts, and key remaps of your own (see [Keyboard](#keyboard)).
- **Keyboard backlight off during fullscreen videos and gamepad games** on ASUS laptops
  (see [Keyboard backlight](#keyboard-backlight)).
- **G-Helper**: on ASUS laptops with G-Helper, opening Steam turns the GPU on (on the power
  brick) and games run in turbo (see [G-Helper](#g-helper)).
- **Plex**: Bluetooth audio that stays in sync after pausing, library scans as soon as
  files are added, and a dark title bar and a custom icon for the Plex app (see
  [Plex](#plex)).
- **Sennheiser BTD 700**: the Bluetooth dongle switches to gaming mode during Steam
  games (see [Sennheiser BTD 700](#sennheiser-btd-700)).
- **Nothing/CMF earphones**: battery levels, noise cancellation and low lag mode for Nothing
  and CMF earphones from a tray icon of their own, low lag mode during Steam games, and a
  low battery warning
  (see [Nothing/CMF earphones](#nothingcmf-earphones)).
- **Gamepad**: a tray icon with the battery of a wireless Xbox controller (see
  [Gamepad](#gamepad)).

## Three-finger drag

- The cursor follows **whichever finger moves the most**, like ThreeFingerDragOnWindows.
- **Pointer speed matches Windows exactly.** While you use one finger normally, Win-Helper
  compares your finger's movement with how far Windows moves the cursor and learns
  Windows' speed curve from that. The curve is saved in `%APPDATA%\Win-Helper\speed-curve.txt`
  and relearned automatically if you change the touchpad or mouse pointer settings.
- **Lift and re-place** your fingers within 450 ms to continue a drag. Moving the cursor in
  that time drops immediately, where the drag ended.
- **No jumps**: movement is ignored for a moment while fingers land or lift (many touchpads
  briefly report fingers side by side as one), fingers are paired by position rather than
  by contact ID, and an impossibly sudden jump is held back until it is clear whether it is
  real (some touchpads briefly report several times the real movement when a drag starts
  fast). Only movement no hand could make counts: slowing down or stopping never does. If
  it was an artefact it's dropped; if it persists, the cursor catches up within a tenth of a
  second. None of this limits how fast you can drag.
- Tray icon → **Three-finger drag** → **Enabled** turns it on or off (`threeFingerDrag` in
  [Settings](#settings)). The learned pointer speeds are kept while it's off.

**Credit:** Win-Helper's three-finger drag is inspired by
[ThreeFingerDragOnWindows](https://github.com/ClementGre/ThreeFingerDragOnWindows) by
Clément Grennerat, which I used before writing this. Win-Helper is a separate implementation
and contains none of its code.

## Keyboard

Keyboard has four parts: the Windows keys as Ctrl, Alt+click as right-click, keyboard
shortcuts, and custom key remaps. The first three are switched on and off in the tray menu
(**Keyboard** section); the custom key remaps are a list in a file of their own.

### Windows keys as Ctrl

- **Both Windows keys act as Ctrl** (the left one as left Ctrl, the right one as right
  Ctrl): Win+C copies, Win+W closes a tab, Win+click opens a link in a new tab, and so on.
- **Left Alt+W acts as the Windows key**, held for as long as W is: alone it opens Start,
  and with other keys it makes Windows-key shortcuts (Alt+W+E opens File Explorer,
  Alt+W+Shift+S takes a screenshot). Windows only lets a physical Windows key lock the PC,
  so Alt+W+L doesn't.
- `keyboardWindowsKeysAsCtrl: false` (tray icon → **Windows keys as Ctrl**)
  turns this part off: the Windows keys and Alt+W then work normally.

### Alt+click as right-click

Holding **Alt** while clicking gives apps a plain right-click, and a three-finger drag
started with Alt held is a right-button drag. `keyboardAltClickAsRightClick: false` (tray
icon → **Alt+click as right-click**) turns this part off. (Ctrl+click, and
Win+click, which is Ctrl+click, stay as they are.)

### Keyboard shortcuts

Built-in key combinations that send other keys instead:

| Keys | Result |
|---|---|
| Ctrl+Q | Alt+F4 (close the window) |
| Ctrl+D, Ctrl+Backspace | Delete |
| Ctrl+Shift+3 | Win+PrintScreen (screenshot, saved to Pictures) |
| Ctrl+Shift+4 | Win+Shift+S (snip part of the screen) |

`keyboardShortcuts: false` (tray icon → **Keyboard shortcuts**) turns them off. A custom
key remap for the same keys wins over a shortcut.

"Ctrl" includes the Windows keys (while they act as Ctrl). A remap only fires with exactly
those modifiers held, the way AutoHotkey hotkeys do: Ctrl+D doesn't fire for Ctrl+Shift+D.
Modifiers that aren't part of the keys sent are released for that moment, so Ctrl+D sends
a plain Delete. The same goes for custom key remaps.

### Custom key remaps

Your own key remaps are in a file of their own, `%APPDATA%\Win-Helper\key-remaps.yaml` (tray icon → **Edit key remaps**), one line
each, `keys you press: keys sent instead`. Changes apply as soon as you save:

```yaml
Ctrl+H: Win+M
Ctrl+I: Ctrl+Shift+C  # opens the Inspector in Chrome
```

- Keys are written as modifiers joined with `+`, then one key: `Ctrl+Shift+7`.
- Modifiers: `Ctrl`, `Alt`, `Shift`, `Win`.
- Keys: `A`–`Z`, `0`–`9`, `F1`–`F24`, `Delete`, `Backspace`, `Enter`, `Tab`, `Esc`,
  `Space`, `Left`, `Right`, `Up`, `Down`, `Home`, `End`, `PageUp`, `PageDown`, `Insert`,
  `PrintScreen`, or a character that has its own key on your keyboard layout, like `<`
  or `´` (the `+` key is written `Ctrl++`). Keys containing `#` or `:` need quotes:
  `"Ctrl+#": Delete`.
- In the keys you press, `Win` can't be used, and `Ctrl` also means the Windows keys while
  they act as Ctrl (then `Alt+W` is reserved for the Windows key). `Alt` is the plain Alt key: AltGr always keeps
  typing its characters, even when Alt with the same key is remapped.
- An entry with a mistake is skipped, with a notification saying why; the others still
  work. A new file has none.
- Up to version 1.96 the keyboard shortcuts were lines in this file (and Ctrl+I: Ctrl+Shift+C
  was one of them). A newer version takes those lines out by itself, and keeps Ctrl+I as a
  remap of your own.

## Keyboard backlight

On ASUS laptops (TUF and ROG), the keyboard backlight turns off when you don't need it, and
comes back at the brightness G-Helper has saved for plugged in or battery.

### Fullscreen videos

The backlight is off while a video plays in fullscreen, and comes back when you pause,
leave fullscreen or switch to another window.

- It works in any app that shows up in the Windows media controls (the popup with play and
  pause you get with the volume keys): Plex, YouTube in Chrome or Edge, Firefox, VLC, and
  so on. The fullscreen window and the playing app have to be the same app, so a fullscreen
  game with music playing in the background doesn't count.
- In a browser, Windows only knows that the browser is playing, not which tab: a browser in
  F11 fullscreen with music in another tab counts as a video.
- The backlight is set the way G-Helper does it: through ASUS's system driver on TUF
  models, and through the keyboard's lighting controller on ROG models. Only the
  brightness changes, not colours or effects.
- `keyboardBacklightOffOnFullscreenVideoPlayback: false` turns it off.

### Gamepad games

The backlight is off while a Steam game's window is in front and a gamepad is connected,
and comes back when you switch to another window, the game ends or the gamepad
disconnects (or turns off).

- Any game controller counts: Xbox, PlayStation and other USB or Bluetooth controllers.
  Win-Helper only notices them being connected; it never reads their input.
- A window counts as the game's when its program is in the game's folder in your Steam
  library.
- `keyboardBacklightOffForGamepadGames: false` turns it off.

## G-Helper

On ASUS laptops with [G-Helper](https://github.com/seerge/g-helper) running, Steam changes
G-Helper's modes:

- **GPU:** while the computer runs on its power brick, opening a Steam window (library,
  store, Big Picture) turns the GPU on (G-Helper's Standard mode) if it's in Eco, so it's
  ready before you start a game. Plugging the brick in with Steam open turns it on too.
  When Steam's windows are closed (or closed to the tray), or you unplug or switch to a
  USB-C charger, and no game is running, it goes back to Eco after 5 seconds; during a
  game that waits until the game has ended. On battery or USB-C power (which usually
  can't keep up with the GPU, on ASUS laptops that report the charger type) the GPU stays
  in Eco. A GPU in Optimized or Ultimate mode is left alone, and so is a GPU you switched
  yourself meanwhile. `gHelperEnableGpuWhileSteamOpen: false` turns this off.
- **Performance mode:** a running Steam game gets **turbo**, or its own mode from
  `g-helper-game-modes.yaml` (below). When it ends, the mode you had before comes back.
- **Per-game modes are learned:** switch G-Helper to another mode while a game is running,
  and that mode is remembered for the game (in `g-helper-game-modes.yaml`) and used from then on.
  `gHelperRememberModesForSteamGames: false` (tray: **Remember mode for Steam games**) stops that;
  the modes already in the file are still used.

```yaml
gHelperEnableGpuWhileSteamOpen: true
gHelperChangeModesForSteamGames: true
gHelperRememberModesForSteamGames: true
```

The games' modes are in a file of their own, `%APPDATA%\Win-Helper\g-helper-game-modes.yaml`
(tray icon → **Edit game modes**), one line per game. Changes apply as soon as you save:

```yaml
"Total War: SHOGUN 2": balanced
```

- The file can also be edited by hand: the game's name in Steam (in quotes if it
  contains a `:`) or its Steam app ID, then `silent`, `balanced`, `turbo`, `custom1` or
  `custom2`. Delete a line to make that game use turbo again. [Debug mode](#debug-mode) logs
  each game's name and ID when it starts.
- `gHelperChangeModesForSteamGames: false` turns the performance modes for games off. Without G-Helper running, it
  does nothing. When G-Helper starts (or restarts) while Steam is open or a game is running,
  Win-Helper catches up: GPU on, and the game's mode.
- How it works: Win-Helper presses G-Helper's own hotkeys (Ctrl+Shift+Alt+F14…F20, or
  whatever you've set in G-Helper) and reads the current modes from G-Helper's settings
  file. It sees Steam's windows and the running game (which Steam records in the
  registry) as they change, without polling. It doesn't change anything in Steam.
- If G-Helper's hotkeys are turned off in G-Helper, a notification says so.
- Starting a game without opening Steam's window (from a desktop shortcut, say) still
  switches the performance mode, but can't turn the GPU on in time for that launch.

## Plex

### Bluetooth audio sync

With Bluetooth audio devices, Plex's audio can go out of sync after you pause or skip:
Plex closes the audio stream, and the audio device reconnects with a different delay.
Win-Helper adds `audio-stream-silence=yes` to Plex's player settings
(`%LOCALAPPDATA%\Plex\mpv.conf`, and Plex HTPC's), so Plex plays silence while paused
instead and the delay stays the same (`plexKeepAudioOpenWhilePaused`, on by default).

- Only that line is added, with a comment saying Win-Helper added it; the rest of the
  file stays as it is. If the file already sets `audio-stream-silence`, it's left alone.
- On a new PC, the line is added as soon as Plex creates its folder.
- It applies to all audio devices; on speakers or wired headphones it makes no audible
  difference. Plex reads the file when it starts.
- `plexKeepAudioOpenWhilePaused: false` takes out the line Win-Helper added.

### Library scans

With Plex Media Server on this PC, Win-Helper asks Plex to scan a library folder when
files in it are added, removed or renamed, for when Plex's own automatic scanning doesn't
notice (`plexScanOnFileChanges`, on by default).

- **No half-copied files:** a file that's still being copied or downloaded keeps its
  folder's scan waiting; Win-Helper checks this by trying to open it in a way Windows only
  allows once no program is writing to it. Temporary download names (`.part`,
  `.crdownload`, `.!qB` and so on) are ignored, and the finished file is picked up when it
  gets its real name.
- **One scan for many files:** a folder is scanned a second after its last change, once
  nothing in it is being written, so 50 episodes copied in one go give one scan.
- **Only what changed:** Plex is asked to scan just the folder the files are in (a quick
  partial scan), not the whole library.
- **Nothing to set up:** the library folders come from Plex itself (read at start and
  every hour, so new libraries are picked up), and so does the server's sign-in token,
  from the registry.
- It works for folders on this PC. Changes on a NAS or network share made from another
  computer often aren't reported to Windows at all, so they can't be noticed this way.

### Dark title bar

The Plex app keeps a light title bar even when Windows is in dark mode. Win-Helper gives
its windows a dark gray one (#1C1C1C) with white text and buttons, the way Mica For
Everyone does (`plexDarkBarColor`, on by default; tray icon → **Dark title
bar**). Windows 11 only.

### Custom icon

Win-Helper has a Plex icon built in, which replaces Plex's own icon in the app's
**windows** (title bar, taskbar button, Alt+Tab) and its **shortcuts** (Start menu,
taskbar pins, desktop) (`plexAppIcon`, on by default; tray icon →
**Custom icon**).

<img src="docs/plex-icon.png" width="64" height="64" alt="Win-Helper's Plex icon">

- Turning it off gives Plex its own icon back, in its shortcuts too: Win-Helper remembers
  their original icons (`shortcut-icons.txt`), and puts them back when uninstalled. If the
  original icon file is gone, the shortcut gets the app's own icon.
- When a Plex update puts its original shortcut back, Win-Helper changes it again.
- Windows caches taskbar pin icons, so a pinned app can take a sign-out (or restarting
  Explorer) to show its new icon.

## Sennheiser BTD 700

The [Sennheiser BTD 700](https://www.sennheiser-hearing.com/products/btd-700) Bluetooth
dongle starts in high quality mode whenever it gets power. Win-Helper switches it to
**gaming mode** (low latency) while a Steam game is running, and back to high quality when
the game ends.

```yaml
sennheiserBtd700GamingModeForSteamGames: true
```

- `sennheiserBtd700GamingModeForSteamGames`: `true` for gaming mode while a Steam game runs,
  `false` to leave the mode alone.
- If you change the mode with the dongle's button, Win-Helper leaves it until the next
  game starts or ends. Without the dongle, these settings do nothing.
- Win-Helper talks to the dongle the way Sennheiser's Dongle Control app does. The
  protocol details come from [btd700ctl](https://github.com/sobalap/btd700ctl) by sobalap,
  a Linux driver for the dongle; Win-Helper's code is its own.

## Nothing/CMF earphones

While Nothing or CMF earphones are connected to the computer (CMF Buds, Buds Pro,
Buds 2, Nothing Ear, CMF and Nothing headphones, ...), the audio device icon's
menu (see [Device tray icons](#device-tray-icons)) has the device's
name as its header, then:

- **Battery:** left, right and case for earbuds (L, R, C), with "(charging)" where they charge; one
  level for single-battery earphones. The case only reports its level now and then (while a bud is in
  it, or just after opening it), and is left out while it doesn't. The levels are also in the audio device icon's tooltip.
- **Noise cancellation:** on, or noise control off. (If they're in Transparency mode, it
  shows unchecked, and turning it on switches to noise cancellation.)
- **Low lag mode**, on or off.

In the main tray menu and the settings file:

- **Low lag mode during Steam games** (`nothingEarphonesLowLagForSteamGames`, on by default): low
  lag mode turns on when a Steam game starts and off again when it ends. If you turn it
  off during a game, it stays off until the game ends.
- **Low battery warning** (`nothingEarphonesLowBatteryWarning`, on by default): a
  notification when the earphones' battery (or either earbud's) drops to 10% or below, once until it has
  been charged above that again.

Noise cancellation and low lag mode only show once the device has reported them, so a
model without them doesn't get them. The menu always shows what the device reports,
including changes made on it or in the Nothing X app; the device remembers its own
settings. Win-Helper talks to it over its Bluetooth control channel, the one the Nothing X
app uses. The protocol details come from the open-source projects
[ear-tray](https://github.com/Vadim-Karpenko/ear-tray) and
[cmfpc](https://github.com/jainharshall/cmf); Win-Helper's code is its own. Tested with CMF
Buds 2. Another app that keeps the same channel open (such as Attune) can keep Win-Helper
from connecting.

## Device tray icons

Besides Win-Helper's own icon, two more show in the tray while their devices are there.
Each can be turned off in the tray menu (**Device tray icons** → **Audio device**,
**Gamepad**; `deviceTrayIconsAudioDevice` and `deviceTrayIconsGamepad` in the settings
file). Windows 11 puts a new tray icon in the hidden overflow area (the ^ arrow) at first:
drag it onto the taskbar to keep it visible.

### Audio device

<img src="docs/audio-device-tray-icon.png" width="300" alt="The audio device icon at 100%, 50%, 20% (yellow) and 10% (red) battery">

The **audio device icon** (a pair of headphones) shows while Nothing/CMF earphones are
connected. Its
menu has the device's name, its battery levels, and what you switch on the spot and isn't
stored: noise cancellation and low lag mode (see [Nothing/CMF earphones](#nothingcmf-earphones)).
The icon has 5 battery dots under the headphones for the lower earbud's level (or the
earphones' single level): each dot is 20%, and the last one shows at half strength when it stands for
10% or less. The whole icon turns yellow at 20% or less, red at 10% or less. Its tooltip
shows the device's name and battery levels. With the icon turned off, low lag mode during
Steam games and the low battery warning (from Win-Helper's main icon) still work.

### Gamepad

<img src="docs/gamepad-tray-icon.png" width="300" alt="The gamepad icon at 100%, 50%, 20% (yellow) and 10% (red) battery">

While a wireless Xbox controller is connected (over Bluetooth), a **gamepad icon** shows in
the tray with its battery: 5 dots under the gamepad, like the audio device icon's (each dot 20%,
yellow at 20% or less, red at 10% or less). Its tooltip and menu show the controller's name
and level. The level is the percentage Windows shows in Settings > Bluetooth & devices; if
Windows has none, the controller's own rough level (full, medium, low or empty) is used. It
is checked when devices change and once a minute.

## Setup

1. In **Settings → Bluetooth & devices → Touchpad**, set three-finger swipes and taps to
   **Nothing**, and turn off **Tap twice and drag to multi-select**.
2. Run `win-helper.exe` from wherever you downloaded it and accept the UAC prompt. Win-Helper
   copies itself to `C:\Program Files\Win-Helper` (where only admins can replace it, which
   matters since it can run with admin rights), sets itself up to start at login with admin
   rights (see [Settings](#settings)), adds a **Win-Helper** Start menu shortcut, and starts.
   A notification confirms it's running.

If you decline the UAC prompt, Win-Helper runs from where it is, without admin rights, and
doesn't ask again; tray icon → **Run as administrator** installs it later.

Built for Windows 10/11 with a Precision Touchpad.

## Settings

The settings are in `%APPDATA%\Win-Helper\settings.yaml`. Every one of them is on or off,
and every one can be switched from the tray menu, which changes just that value in the
file. The file can also be edited by hand: changes apply as soon as you save, and a
notification says if something in it is wrong.

The tray menu has a section for every feature, in the same order as the file, always.
Three-finger drag has an **Enabled** item; while it's off, the rest of its section is
hidden. The explanations above the settings in the file are the same
as the menu items' tooltips. Hover over an item for a moment to see what it does, and
**About**, under the app name, opens this page.

```yaml
runAtStartup: true
runAsAdministrator: true
checkForUpdatesOnStart: true
threeFingerDrag: true
keyboardWindowsKeysAsCtrl: true
keyboardAltClickAsRightClick: true
keyboardShortcuts: true
keyboardBacklightOffOnFullscreenVideoPlayback: true
keyboardBacklightOffForGamepadGames: true
gHelperEnableGpuWhileSteamOpen: true
gHelperChangeModesForSteamGames: true
gHelperRememberModesForSteamGames: true
plexKeepAudioOpenWhilePaused: true
plexScanOnFileChanges: true
plexDarkBarColor: true
plexAppIcon: true
sennheiserBtd700GamingModeForSteamGames: true
nothingEarphonesLowLagForSteamGames: true
nothingEarphonesLowBatteryWarning: true
deviceTrayIconsAudioDevice: true
deviceTrayIconsGamepad: true
```

The file is divided into a section per feature, with a comment above every setting
explaining it and its values. When a new
version of Win-Helper changes those explanations, it updates them in your file and keeps
your values (comments you added yourself are replaced too).

The two lists have files of their own next to it: the key remaps in `key-remaps.yaml` (see
[Custom key remaps](#custom-key-remaps)) and the G-Helper modes for Steam games in
`g-helper-game-modes.yaml` (see [G-Helper](#g-helper)). Up to version 1.94 they were in
`settings.yaml`; a newer version moves them over by itself.

Before Win-Helper rewrites the whole file, it saves a copy in
`%APPDATA%\Win-Helper\settings-backups` (the last 10 are kept), so earlier settings can
always be copied back from there.

| Setting | Meaning |
|---|---|
| `runAtStartup` | Start Win-Helper when you log in |
| `runAsAdministrator` | Run with admin rights, so it also works in admin windows. Uses a scheduled task (`Win-Helper`), so there's no prompt at login or when starting it from the Start menu. Turning it on asks for admin rights once |
| `checkForUpdatesOnStart` | Shortly after Win-Helper starts, check here for a newer version. If there is one, it's downloaded in the background and a notification offers it: click it, or choose **Install Win-Helper …** in the tray menu. Silent when there's nothing new |
| `threeFingerDrag` | Three-finger drag on or off. `true` by default |
| `keyboardWindowsKeysAsCtrl` | Both Windows keys act as Ctrl, and left Alt+W as the Windows key, see [Windows keys as Ctrl](#windows-keys-as-ctrl). `true` by default |
| `keyboardAltClickAsRightClick` | Alt+click as a right-click, and a three-finger drag started with Alt as a right-button drag, see [Alt+click as right-click](#altclick-as-right-click). `true` by default |
| `keyboardShortcuts` | The built-in keyboard shortcuts, see [Keyboard shortcuts](#keyboard-shortcuts). `true` by default |
| `keyboardBacklightOffOnFullscreenVideoPlayback` | Keyboard backlight off while a video plays in fullscreen (ASUS laptops), see [Fullscreen videos](#fullscreen-videos). `true` by default |
| `keyboardBacklightOffForGamepadGames` | Keyboard backlight off while a Steam game is in front and a gamepad is connected (ASUS laptops), see [Gamepad games](#gamepad-games). `true` by default |
| `gHelperEnableGpuWhileSteamOpen` | While G-Helper is running, an open Steam window turns the GPU on (on the power brick), see [G-Helper](#g-helper). `true` by default |
| `gHelperChangeModesForSteamGames` | While G-Helper is running, Steam games get turbo (or their mode in `g-helper-game-modes.yaml`), see [G-Helper](#g-helper). `true` by default |
| `gHelperRememberModesForSteamGames` | Remember a mode you switch to during a Steam game, in `g-helper-game-modes.yaml`. `true` by default |
| `plexKeepAudioOpenWhilePaused` | Keep Plex's audio stream open while paused, so Bluetooth audio stays in sync, see [Bluetooth audio sync](#bluetooth-audio-sync). `true` by default |
| `plexScanOnFileChanges` | Scan Plex libraries when files change in their folders, see [Library scans](#library-scans). `true` by default |
| `plexDarkBarColor` | A dark title bar for the Plex app, see [Dark title bar](#dark-title-bar). `true` by default |
| `plexAppIcon` | Win-Helper's Plex icon for the Plex app, see [Custom icon](#custom-icon). `true` by default |
| `sennheiserBtd700GamingModeForSteamGames` | BTD 700 in gaming mode while a Steam game runs. `true` by default |
| `nothingEarphonesLowLagForSteamGames` | Nothing/CMF earphones' low lag mode during Steam games, see [Nothing/CMF earphones](#nothingcmf-earphones). `true` by default |
| `nothingEarphonesLowBatteryWarning` | Notify when the earphones' battery (or either earbud's) drops to 10% or below |
| `deviceTrayIconsAudioDevice` | The audio device icon, see [Device tray icons](#device-tray-icons). `true` by default |
| `deviceTrayIconsGamepad` | The gamepad icon, see [Device tray icons](#device-tray-icons). `true` by default |

## Debug mode

Tray icon → **Start debug mode**, reproduce the problem, then press **Esc** (or choose
**Finish debug mode**): a `Win-Helper debug log <date>.txt` appears on the desktop. While debug
mode is on, Esc only finishes it and isn't passed on to apps. It starts with the app's state
(Windows version, touchpad details, learned speed curve) followed by events: drags,
filtered touchpad artefacts, cursor lag, learning, key remaps and clicks, and
Steam windows, games, gamepads, G-Helper mode switches and the keyboard backlight.
It never records what you type. Logging costs nothing while off.

## Updating

With `checkForUpdatesOnStart` on (the default), Win-Helper looks for updates shortly after it
starts and offers a new version in a notification. Or check yourself any time: tray icon →
**Check for updates**. If a newer release is published here, Win-Helper downloads
it and asks before installing: the update closes the running copy, replaces the one in
Program Files, keeps your settings and learned pointer speed, and starts. (Running a newer
`win-helper.exe` by hand does the same, after a UAC prompt.)

### Publishing a release

Bump the version in [`version.h`](version.h) and push to `main`. A GitHub Actions
workflow ([`release.yml`](.github/workflows/release.yml)) then builds `win-helper.exe` from
the source and publishes it as release `v<version>`, with the commits since the previous
release as release notes. Installed copies pick it up with **Check for updates**.

## Uninstall

**Settings → Apps → Installed apps → Win-Helper → Uninstall**, like any other app. After a
confirmation and a UAC prompt, Win-Helper closes and removes everything it added: the program
in `C:\Program Files\Win-Helper`, the `Win-Helper` scheduled task, the startup entry, the Start
menu shortcut, and everything in `%APPDATA%\Win-Helper` (your settings, the learned pointer
speed and the shortcuts' original icons). Shortcuts whose icons it changed get their original
icons back.

(Running `"C:\Program Files\Win-Helper\win-helper.exe" --uninstall` does the same. Copies
installed before 1.18 show up in Installed apps once they've updated to 1.18.)

## Building

Cross-compiled from Linux with MinGW-w64 (`gcc-mingw-w64-x86-64`):

```sh
sh build.sh
```

This produces `win-helper.exe`.

The icons are generated by `make_icon.py` (needs Pillow); the generated `.ico` files are
committed so building doesn't need Python.

## License

[MIT](LICENSE).
