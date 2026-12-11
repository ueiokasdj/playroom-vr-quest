<p align="center"><img src="icons/icon-192.png" width="128" alt="PlayRoom VR for Quest icon"></p>

# PlayRoom VR for Quest

Play **The PlayRoom VR** (PS4 / PlayStation VR) on a **Meta Quest 3 or 3S** on its own, with no PC.
The game runs on the headset through a PS4 emulator. Friends join on a **second screen** (a phone,
tablet, Android TV or any web browser) on the same Wi-Fi, just like the TV players on a PS4.

> **No game files are included.** You need your own copy of The PlayRoom VR (European release
> **CUSA04318**), dumped from your own PlayStation 4. Nothing from Sony is in this repository or in
> its releases, and the app icon is original artwork.

This is a fan project. It is not made, endorsed or supported by Sony Interactive Entertainment or
Meta. "PlayStation", "PlayStation VR" and "The PlayRoom VR" are trademarks of Sony Interactive
Entertainment.

## What works

- The game boots and plays on a Quest 3S (tested with the EU release CUSA04318, version 1.00).
- **Headset player (player 1)**: a DualSense or DualShock 4 paired to the Quest, or the Quest
  Touch controllers. With a gamepad, the controller you see in the game follows your hands
  (hand tracking), even when Touch controllers are switched on for another player.
- **TV players (players 2 to 4)**: on the second screen, with gamepads paired to the phone or TV,
  gamepads paired to the Quest, or the Quest's Touch controllers.
- The TV picture and the game's sound are streamed to the second screen over Wi-Fi.
- A "lighter" detail setting (smaller shadows, simpler far-away models) keeps the game near full
  speed.

It is a work in progress. Expect rough edges and some slowdowns in busy scenes.

## Downloads

Get both APKs from the [Releases](../../releases) page:

| File | Install it on |
| --- | --- |
| `PlayRoomVR-v<version>-code<N>.apk` | the Quest 3 / 3S ("PlayRoom VR Host") |
| `PlayRoomVR-TV-v<version>-code<N>.apk` | an Android phone, tablet or Android TV, optional ("PlayRoom VR TV") |

## Setting up the headset

1. **Turn on developer mode** on the Quest (Meta Horizon app > your headset > Headset settings >
   Developer mode). This is needed to install apps from outside the store.
2. **Install the Quest APK** with [SideQuest](https://sidequestvr.com/) (drag the APK onto it) or
   with adb: `adb install -r PlayRoomVR-v<version>-code<N>.apk`.
3. **Copy your game** to the headset. Connect the Quest to a computer with a USB cable, allow
   file access in the headset, and copy the game's folder (named `CUSA04318`, the one with
   `eboot.bin` and `sce_sys` in it) into a new folder named **`PlayRoomVR`** in the headset's
   storage, so you end up with `PlayRoomVR/CUSA04318/eboot.bin`.
4. **Pair your controller** (optional): put a DualSense or DualShock 4 in pairing mode and pair it in
   the Quest's Settings > Devices > Bluetooth.
5. **Start the app**: Library > Unknown Sources > **PlayRoom VR Host**. The first time, allow
   access to all files (so it can see the `PlayRoomVR` folder) and the microphone (the game
   listens for you blowing at things).

### The start menu

Before the game starts, the headset shows a menu (Up / Down to choose a line, Left / Right to
change it, X / A or the trigger to play):

- **Controller**: *DualSense / gamepad* or *Quest Touch controllers*. This is what player 1 plays
  with, and it stays that way until you restart the app. If you choose the gamepad, the Touch
  controllers are free for a TV player.
- **Detail further away**: *Lighter: faster* (default) or *As on the console*.
- Field of view, foveated rendering, upscaling (FSR 1) and refresh rate.

## Playing on another screen (TV players)

The headset player sees the game in VR. The other players (up to three) look at the "TV" picture,
just like the PS4 sent to the TV. The Quest and the second screen must be on the **same Wi-Fi**
(5 GHz is best). When the game is running, the headset's panel shows the address to use.

### Option A: the PlayRoom VR TV app (Android phones, tablets, Android TV)

1. Install `PlayRoomVR-TV-…apk` on the device (on Android TV, sideload it with a USB stick and a
   file manager, or with `adb install`).
2. Open **PlayRoom VR TV**. It finds the headset by itself. If it does not, type the address the
   headset shows (for example `192.168.1.23`).
3. Pair a gamepad to the phone or TV (a DualShock 4, DualSense, Xbox or similar). It becomes this
   screen's player.

### Option B: any web browser (PC, Mac, iPad, smart TVs)

Open the address the headset shows, for example:

- `http://192.168.1.23:47914/` in most browsers, or
- `https://192.168.1.23:47915/` on browsers that insist on https (Samsung and other smart TVs).
  The headset uses its own certificate, so the browser warns once: choose **Advanced >
  Continue** (or "Proceed").

Click or press a key once to turn the sound on (browsers start muted). Gamepads connected to that
computer work through the browser.

### Choosing who plays with what

Each screen is one player, shown as **"You: Player N"**. Open the **Players** screen (the button on
the page or in the app, SHARE + OPTIONS on a gamepad, or the remote's centre / menu button):

- Your own row has a list of the controllers you may use: the gamepads connected to your screen,
  and any free controller connected to the Quest (a second DualSense, or the **Quest Touch
  controllers** when player 1 uses a gamepad).
- You can only change your own player and only pick free controllers. Player 1 is always the
  headset.
- "Play as P2 / P3 / P4" moves you to another free player.

### If the picture stutters

- Keep the Quest and the router close together and use 5 GHz Wi-Fi.
- The stream lowers its quality by itself when the Wi-Fi is busy and goes back up after a few
  seconds of calm.
- Bluetooth is not used for the picture: it is too slow for video.

## Logs

If something goes wrong, the logs are in the headset's storage at
`Android/data/org.retroden.playroom/files/` (`core.log` and the host log). Please attach them to an
issue.

## Building from source

Everything is built by GitHub Actions (`.github/workflows/build.yml`, Actions > "Build" > Run
workflow, with a version code higher than the last one):

- `build/build-core.sh`: builds FEXCore and the shadPS4 core natively on arm64 Debian trixie
  (the `ubuntu-24.04-arm` runner, about 25 minutes).
- `build/build-apk.sh`: builds the Quest host app and packages it with the core and the Linux
  runtime taken from the Bachata S4 release (pinned in `build/versions.env`).
- `build/build-companion.sh`: builds the TV app (no Gradle).

Clone with submodules: `git clone --recursive https://github.com/ueiokasdj/playroom-vr-quest`.
`docs/patches/` holds the changes made to AstroQuest for this game, as separate patches with notes,
for anyone who wants to follow them or bring them to AstroQuest.

## Credits

- **[AstroQuest](https://github.com/bigmak94/AstroQuest)** by bigmak94: the Quest host app, the
  emulated PlayStation VR (headset, tracking, 3D audio, microphone) and the arm64 emulator setup
  that this project is built on. This port would not exist without it. Please support the
  original project.
- **[shadPS4](https://github.com/shadps4-emu/shadPS4)**, the PS4 emulator, and
  **[zenithblue-oss/shadps4-arm64](https://github.com/zenithblue-oss/shadps4-arm64)**, its ARM64
  build.
- **[FEX-Emu](https://github.com/FEX-Emu/FEX)**, which runs the PS4's x86-64 code on the Quest.
- **[Bachata S4](https://github.com/JICA98/Bachata-S4)**, whose Linux runtime and
  **Mesa Turnip** Vulkan driver the emulator runs on.
- **Khronos OpenXR loader**, and every library listed in
  [THIRD-PARTY-NOTICES.md](THIRD-PARTY-NOTICES.md).
- **Port, TV mode, sound streaming and fixes for The PlayRoom VR**: written by
  **[Claude](https://claude.ai)** (Anthropic's AI model, through Claude Code), working with and
  tested by [@ueiokasdj](https://github.com/ueiokasdj).

What was added for The PlayRoom VR: the game's folder and name, checks for a broken dump, the
SDK 3 VR tracker structures, the game's fixed memory addresses on the Quest, the TV picture
(social screen) and players 2 to 4, the TV server with its web page, HTTPS and sound, the TV app,
the game's frame clock (slow motion fix), lighter shadows and detail, and hand tracking for the
gamepad while Touch controllers are on.

## License

GPL-2.0-or-later, like AstroQuest and shadPS4. See [LICENSE](LICENSE) and
[THIRD-PARTY-NOTICES.md](THIRD-PARTY-NOTICES.md). The original AstroQuest README is kept in
[docs/ASTROQUEST-README.md](docs/ASTROQUEST-README.md).
