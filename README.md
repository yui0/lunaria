# Lunaria

### Android and iOS games, on your desktop.

[![License: MPL 2.0](https://img.shields.io/badge/license-MPL--2.0-5b5bd6.svg)](LICENSE)
[![Release](https://img.shields.io/github/v/release/yui0/lunaria?color=20232a)](https://github.com/yui0/lunaria/releases)
[![Hosts](https://img.shields.io/badge/host-Linux%20%7C%20macOS%20%7C%20Windows-20232a.svg)](#project-status)
[![Guests](https://img.shields.io/badge/guest-ARM32%20%7C%20ARM64-20232a.svg)](#how-it-works)
[![Sponsor](https://img.shields.io/badge/sponsor-%E2%99%A5-ea4aaa.svg)](https://github.com/sponsors/yui0)

[Install](#install) · [Usage](#usage) · [Gallery](#gallery) · [Compatibility](COMPATIBILITY.md) · [日本語](README.ja.md)

<p align="center">
  <img src="shots/genshin-mondstadt-night.png" width="100%" alt="Genshin Impact: Lumine glides past the windmills of Mondstadt at night, with the full touch HUD">
</p>

<p align="center">
  <img src="shots/sonic-4-splash-hill.png" width="24%" alt="Sonic 4 on iOS: Sonic spin-jumps through Splash Hill Zone">
  <img src="shots/cross-worlds-lighthouse.png" width="24%" alt="Ni no Kuni: Cross Worlds: running past a lighthouse at sunset, with the quest list and skill ring">
  <img src="shots/madoka-exedra-bow.png" width="24%" alt="Magia Exedra: Madoka draws her glowing pink bow in battle">
  <img src="shots/blue-archive-battle-complete.png" width="24%" alt="Blue Archive: Yuuka and two teammates on the Battle Complete screen">
</p>

<p align="center"><sub>Genshin Impact (top) · Sonic 4 (iOS) · Ni no Kuni: Cross Worlds · Magia Exedra · Blue Archive</sub></p>

Lunaria opens an app package and runs it in a window, without booting Android or iOS. ARM code runs through a JIT, graphics go to your GPU, and the app's Java code runs in a built-in Dalvik interpreter.

- **Open the original file:** `.apk`, `.apkm`, `.xapk`, `.apks`, `.aab` or `.ipa`
- **Play with a keyboard and mouse:** live-switchable key maps, macros, record and replay
- **Keep accounts apart:** one install, separate data per profile
- **Tune while you play:** right-click for resolution, sound, graphics API and a performance HUD

> [!IMPORTANT]
> **Experimental.** Some titles are playable; others stop at a menu or a download. See [what works](COMPATIBILITY.md). Every screenshot here is real Lunaria output.

## Install

**Linux and macOS**

```bash
curl -fsSL https://raw.githubusercontent.com/yui0/lunaria/master/install.sh | bash
```

This installs the `lunaria` command in `~/.local/bin`, plus `Lunaria.app` in `~/Applications` on macOS.

**Windows (x86_64)**

Download the ZIP from [Releases](https://github.com/yui0/lunaria/releases), unzip it, and drag a package onto `lunaria.exe`.

<details>
<summary>Pin a version, install system-wide, or uninstall</summary>

```bash
URL=https://raw.githubusercontent.com/yui0/lunaria/master/install.sh
curl -fsSL $URL | bash -s -- --version 2026.12.12
curl -fsSL $URL | sudo bash -s -- --prefix /usr/local
curl -fsSL $URL | bash -s -- --uninstall      # keeps lunaria.conf and app data
```

</details>

To compile it yourself, see [Build from source](#build-from-source).

## Usage

```bash
lunaria                 # open the launcher, then drop in a package
lunaria game.xapk       # or run a package directly
lunaria --install game.xapk   # install it; the file is no longer needed
lunaria com.example.game      # start an installed app by its package name
```

<p align="center">
  <img src="shots/launcher.png" width="48%" alt="The Lunaria launcher: a drop target for packages, with data folder, cache and device settings">
  <img src="shots/host-menu.png" width="48%" alt="The right-click menu over a running game, with the keyboard controls submenu open">
</p>

<p align="center"><sub>The launcher · the right-click menu</sub></p>

| To do this | Do this |
|---|---|
| Change resolution, DPI, sound, language, RAM or graphics API | Right-click in the game. Settings are saved per app; some apply after a restart. |
| Fill the screen, without a window frame | **F11** or **Alt+Enter**, right-click → **Display → Enter Full Screen**, or `lunaria --fullscreen game.xapk` |
| Take a screenshot | **F12**, saved in `~/Pictures` |
| Show FPS, CPU, GPU and memory | Right-click → **Display → Performance HUD** |
| Find and download an app | Type its name under *Find an app on APKPure* in the launcher. Check the package ID before opening it. |
| Start an app without its file | Install it with `--install`, in the launcher (choose a file → **Install**) or from Google Play. Its icon then appears in the launcher. |
| Open a file you used before | Click it under *Recent files* in the launcher. It starts with the profile you last used. |
| Uninstall, switch profile or make a shortcut | Right-click the icon in the launcher, or press **⋯**. Shortcuts go to the application menu (Linux), the desktop and Start menu (Windows) or `~/Applications/Lunaria Apps` (macOS). |
| Manage apps from a terminal | `lunaria --list-installed`, `--create-shortcut PACKAGE`, `--uninstall PACKAGE` (keeps the app's data; add `--delete-data` to remove it) |
| Use a second account | `lunaria --profile account2 game.xapk`, or `--choose-profile` to pick at launch |
| Present a different device | `lunaria --device pixel7 game.xapk`; `--list-devices` shows them all |
| Choose where app data is stored | `lunaria --data-root /mnt/games game.xapk` |
| Choose an ABI | `LUNARIA_ARCH=arm64-v8a lunaria game.apk` |

App data and `lunaria.conf` live in the directory you start Lunaria from. Copy [`lunaria.conf.sample`](lunaria.conf.sample) to `lunaria.conf` to set permanent options. Environment variables override the file, and command-line options override both.

### Keyboard and mouse

Choose a layout under right-click → **Input → Keyboard Controls**, or at launch:

```bash
LUNARIA_KEYMAP=genshin lunaria genshin.xapk        # also: crossworlds
```

| Key | Action |
|---|---|
| **WASD** | Move |
| **F** | Attack |
| **E Q 1 2 3** | Skills or characters |
| **Space / Shift** | Jump, dash or dodge |
| **Left-drag** | Camera |
| **Ctrl + scroll** | Pinch |
| **F9 / F10** | Record input / replay the latest recording |

<details>
<summary>Write your own layout</summary>

Copy a file from `keymaps/`, edit it, and set `LUNARIA_KEYMAP=/path/to/my.conf`.

```text
stick 0.15625 0.764 0.18        # joystick center (x y) and radius, driven by WASD
walk CTRL 0.04                  # smaller radius while the key is held
button SPACE 0.922 0.665        # key -> touch position
button F 0.10 0.20 0.30 0.40    # one key, several simultaneous touches (up to 4)
button G 0.70 0.70 repeat=100 hold=20   # tap every 100 ms while held, 20 ms each
macro Z 0.5,0.5|0.6,0.6/40 @100 0.9,0.9 # taps, |simultaneous, /hold ms, @wait ms
macro X 0.1,0.1 loop            # repeat while held
```

Coordinates run from 0 to 1 across the screen; the radius is relative to the shorter side. A layout holds up to eight buttons and eight macros, using `A–Z`, `0–9`, `SPACE`, `SHIFT` and `CTRL`.

</details>

### Google services

Most apps need no setup. For those that need Google Play services, install your own genuine packages from right-click → **Google services**, sign in there, and restart the app. The sign-in can be reused by other apps.

Lunaria ships no Google software, and Google Play billing does not work.

## Gallery

### Genshin Impact

Open-world play in Mondstadt: exploring, gliding, swimming and story scenes.

<p align="center">
  <img src="shots/genshin-wings.png" width="48%" alt="Lumine with her glider wings open against a blue sky">
  <img src="shots/genshin-glide-coast.png" width="48%" alt="Gliding toward a green coastline, with the party list and touch HUD">
</p>

<p align="center">
  <img src="shots/genshin-prologue.png" width="48%" alt="Lumine and Paimon beside a glowing red crystal">
  <img src="shots/genshin-lisa-obtained.png" width="48%" alt="Lisa joins the party on the new character screen">
</p>

<p align="center">
  <img src="shots/genshin-lakeshore.png" width="48%" alt="The Traveler on a lakeshore among autumn trees">
  <img src="shots/genshin-swim.png" width="48%" alt="Swimming at sunset outside Mondstadt">
</p>

### Ni no Kuni: Cross Worlds

From character creation to voiced cutscenes and field play.

<p align="center">
  <img src="shots/cross-worlds-portal.png" width="48%" alt="A blue portal opens in a golden hall">
  <img src="shots/cross-worlds-gatling.png" width="48%" alt="A red-haired heroine levels a huge gatling gun amid flames">
</p>

<p align="center">
  <img src="shots/cross-worlds-battlefield.png" width="48%" alt="A level 32 character among monsters on a crystal floor, with the full HUD">
  <img src="shots/cross-worlds-characters.png" width="48%" alt="Character selection: five heroes around a picnic table">
</p>

### Magia Exedra

Opening movie, 3D field, and battles through to the Result screen.

<p align="center">
  <img src="shots/madoka-exedra-intro.png" width="48%" alt="Madoka and Homura hold hands under a golden sky in the opening movie">
  <img src="shots/madoka-exedra-battle.png" width="48%" alt="Homura holds out her shield in a battle skill cut-in">
</p>

<p align="center">
  <img src="shots/madoka-exedra-field.png" width="48%" alt="Madoka on a checkered floor crossed by long shadows">
  <img src="shots/madoka-exedra-result.png" width="48%" alt="Madoka on the Result screen, player level 2">
</p>

### Blue Archive

Story scenes and a completed battle.

<p align="center">
  <img src="shots/blue-archive-yuuka.png" width="48%" alt="Yuuka in front of a blue wall of equations">
  <img src="shots/blue-archive-arona-dialogue.png" width="48%" alt="Arona sniffles in a flooded classroom, with AUTO and MENU buttons above the dialogue">
</p>

### Dungeon Slasher

Lobby, story and live combat.

<p align="center">
  <img src="shots/dungeon-slasher-heroine.png" width="48%" alt="Title art: a white-haired swordswoman before a gothic skyline">
  <img src="shots/dungeon-slasher-combat.png" width="48%" alt="The hero slashes through monsters in a brick dungeon">
</p>

### iOS

**Sonic 4: Episode I**, **Ms. PAC-MAN** and **Temple Run 2**, from their IPAs. iOS support runs on Linux only.

<p align="center">
  <img src="shots/sonic-4-title.png" width="48%" alt="Sonic 4: Episode I title screen">
  <img src="shots/sonic-4-act-1.png" width="48%" alt="Splash Hill Zone Act 1 stage card">
</p>

<p align="center">
  <img src="shots/ms-pac-man-title.png" width="23%" alt="Ms. PAC-MAN title screen">
  <img src="shots/ms-pac-man-stage-1.png" width="23%" alt="Ms. PAC-MAN stage 1, chased by ghosts">
  <img src="shots/temple-run-2-menu.png" width="23%" alt="Temple Run 2 title screen with the golden idol">
  <img src="shots/temple-run-2-run.png" width="23%" alt="Temple Run 2: running toward a stone bridge above the clouds">
</p>

### Apps

**TVer** streams full episodes. **LINE** shows its news feed and official-account messages.

<p align="center">
  <img src="shots/tver-welcome.png" width="23%" alt="TVer welcome screen">
  <img src="shots/tver-episode-54-doorway.png" width="23%" alt="TVer playing episode 54 of The Apothecary Diaries">
  <img src="shots/tver-series-portrait-playing-ep1.png" width="23%" alt="TVer series page with episode 1 playing above the episode list">
  <img src="shots/line-news-feed.png" width="23%" alt="LINE recipe news feed">
</p>

### More titles

<p align="center">
  <img src="shots/where-winds-meet-character-creation.png" width="48%" alt="Where Winds Meet character creation: a heroine in black, red and gold before a crescent moon">
  <img src="shots/alchemia-story-title.png" width="48%" alt="Alchemia Story title screen with the full cast">
</p>

<p align="center">
  <img src="shots/royal-revolt-2-tutorial.png" width="48%" alt="Royal Revolt 2: the crowned hero in the first tutorial stage">
  <img src="shots/layton-brothers-dialogue.png" width="48%" alt="Layton Brothers: two detectives talking in a hallway">
</p>

<p align="center">
  <img src="shots/another-eden-dialogue.png" width="48%" alt="Another Eden: Aldo speaks in his bedroom">
  <img src="shots/black-clover-gameplay.png" width="48%" alt="Black Clover: Asta fights an enemy in a red forest">
</p>

<p align="center"><sub>Where Winds Meet · Alchemia Story · Royal Revolt 2 · Layton Brothers: Mystery Room · Another Eden · Black Clover: Asta Fight</sub></p>

<p align="center">
  <img src="shots/dokkan-battle-title.png" width="23%" alt="Dragon Ball Z Dokkan Battle title screen, TAP TO START over Goku and friends">
  <img src="shots/shironeko-life-or-love.png" width="23%" alt="Shironeko Project: Life or Love event art">
  <img src="shots/gakumas-setup.png" width="23%" alt="Gakuen Idolmaster title screen during first setup">
  <img src="shots/tsum-tsum-title.png" width="23%" alt="Disney Tsum Tsum title screen">
</p>

<p align="center"><sub>Dragon Ball Z Dokkan Battle · Shironeko Project · Gakuen Idolmaster · Disney Tsum Tsum</sub></p>

<details>
<summary>Even more</summary>

<p align="center">
  <img src="shots/maple-story-m-sia-download.png" width="48%" alt="MapleStory M: Sia, shown while game data downloads">
  <img src="shots/disney-magic-kingdoms-loading.png" width="48%" alt="Disney Magic Kingdoms: Minnie and Mickey on the loading screen">
</p>

<p align="center">
  <img src="shots/kingdoms-lords-village.png" width="48%" alt="Kingdoms &amp; Lords: Lisa welcomes the player to a village">
  <img src="shots/trickcal-server-loading.jpg" width="48%" alt="Trickcal Chibi+Go loading its server configuration">
</p>

<p align="center">
  <img src="shots/kikyu-title.png" width="48%" alt="Kikyu! Aeronaut title screen: a pixel-art heroine under a crescent moon">
  <img src="shots/between-two-worlds.png" width="48%" alt="Between Two Worlds main menu">
</p>

<p align="center"><sub>MapleStory M · Disney Magic Kingdoms · Kingdoms &amp; Lords · Trickcal Chibi+Go · <a href="https://github.com/yui0/Kikyu">Kikyu! Aeronaut</a> · Between Two Worlds</sub></p>

</details>

A title screen here does not mean the game is playable. [COMPATIBILITY.md](COMPATIBILITY.md) lists how far each one gets.

## Project status

Lunaria is research software. Expect missing APIs, title-specific failures and breaking changes.

| Host | Runs |
|---|---|
| **Linux** x86_64 / aarch64 | Android and iOS packages |
| **macOS** Apple Silicon / Intel | Android packages |
| **Windows** x86_64 | Android packages |

## How it works

```text
 APK / XAPK / APKS / AAB                      IPA (Linux)
          │                                       │
   Android ELF loader                       Mach-O loader
          └───────────────────┬───────────────────┘
                              ▼
              dynarmic JIT: ARM32 / ARM64 code
                              │
      ┌───────────────┬───────┴───────┬────────────────┐
      ▼               ▼               ▼                ▼
  system calls    Java / dex       graphics      media, WebView
  libc, threads,  Dalvik inter-    OpenGL ES,    H.264, AAC, audio,
  files, sockets  preter, views    Vulkan        Chrome or luna-browser
```

- **CPU:** [dynarmic](https://github.com/merryhime/dynarmic) translates ARM code. ARM64 threads run on two host threads by default (`LUNARIA_A64_ENGINES`), with Linux-style fair scheduling.
- **Graphics:** OpenGL ES and Vulkan calls go to the host driver. On iOS, OpenGL ES 1 and Metal are translated to the host's OpenGL ES.
- **Java:** `classes*.dex` runs in the interpreter in `src/dvm/`; Android views and text are drawn by the host.
- **Video:** Linux builds include cats-codec for HEVC when FFmpeg is unavailable. H.264 uses OpenH264. An optional FFmpeg-based decoder adds VP9, MPEG-4 and full H.264 support.
- **WebView:** pages render in an installed Chrome or Chromium, or in the bundled [luna-browser](luna-browser/).

## Build from source

<details>
<summary><strong>Linux</strong> (Ubuntu / Debian)</summary>

```bash
sudo apt install build-essential nasm cmake clang lld pkg-config \
  libboost-dev libglfw3-dev libwayland-dev libegl1-mesa-dev libgles2-mesa-dev libvulkan-dev \
  libasound2-dev libbsd-dev libunwind-dev zlib1g-dev libplist-dev libglib2.0-dev \
  curl zip unzip bzip2 xz-utils

make x86_64 -j"$(nproc)"      # on an ARM64 host: make arm64-v8a
./lunaria game.apk
```

The build also downloads OpenH264, the Android framework resources and, if none is found, parts of the Android NDK.

Optional extras:

```bash
make fetch-video              # HEVC, VP9, MPEG-4 and full H.264 decoder
make cats-decoder             # FFmpeg-free decoders: AAC when nothing else decodes it, all with LUNARIA_MEDIA_DECODER=cats
make luna-browser             # WebView without Chrome
make dist                     # package as .tar.gz
```

</details>

<details>
<summary><strong>macOS</strong></summary>

```bash
make                          # downloads ANGLE, MoltenVK and OpenH264
make dist-mac                 # Lunaria.app and .tar.gz
```

</details>

<details>
<summary><strong>Windows</strong> (MSYS2 UCRT64, or cross-build from Linux)</summary>

Set `ANDROID_HOME` and `ANDROID_NDK_HOME` to your Android SDK and NDK, then:

```bash
pacman -S --needed git make zip unzip bzip2 \
  mingw-w64-ucrt-x86_64-{gcc,cmake,ninja,pkgconf,boost,glfw,angleproject,zlib,libgnurx,vulkan-headers}
make -j4 dist CC=gcc CXX=g++ DYNARMIC_JOBS=4
```

From Linux, run `make -j4 dist-cross-win`. It needs a UCRT MinGW or llvm-mingw toolchain, CMake, Ninja, curl, zip, bzip2 and tar with zstd support.

</details>

## Troubleshooting

| Problem | Try this |
|---|---|
| Black screen or stalled startup | Check that all split APKs and OBB files are present, then capture a log (below). |
| "project file not found" | Put the game's OBB beside the APK, under its original name. |
| Slow rendering | Make sure your GPU driver is in use, not llvmpipe. For ARM64 games, try `LUNARIA_A64_ENGINES=4`; each extra engine uses about 0.45 GB of RAM. |
| Startup movie does not play | OpenH264 decodes Baseline H.264 only. On a Linux source build, run `make fetch-video`. |
| Automated clicks are ignored | `xdotool` clicks do not work. Use `LUNARIA_TOUCH_TEST` or `LUNARIA_TOUCH_FIFO`. |

```bash
LUNARIA_TRACE_EXC=1 LUNARIA_DUMP_LAST_SVC=1 lunaria game.apk 2>&1 | tee lunaria.log
```

<details>
<summary><strong>Environment variables</strong></summary>

[`lunaria.conf.sample`](lunaria.conf.sample) covers device, display, package and WebView settings in detail.

| Variable | Default | Purpose |
|---|---|---|
| `LUNARIA_ARCH` | auto | `armeabi-v7a` or `arm64-v8a` |
| `LUNARIA_WIDTH` / `LUNARIA_HEIGHT` | per device profile | Window size in pixels |
| `LUNARIA_SCALE` | off | Scale the device's own screen size (`0.5` is half) |
| `LUNARIA_REFRESH_HZ` | `60` | Display refresh rate the app is told (30 to 240) |
| `LUNARIA_DEVICE` | `desktop` (Pixel 6) | Device profile |
| `LUNARIA_DATA_ROOT` | startup directory | App data location |
| `LUNARIA_CACHE_DIR` | `cache/packages/` | Unpacked package cache |
| `LUNARIA_KEYMAP` | off | `genshin`, `crossworlds` or a file path |
| `LUNARIA_VULKAN` | on if available | `0` exposes OpenGL ES only |
| `LUNARIA_WEB_ENGINE` | `auto` | `chrome`, `luna` or `off` |
| `LUNARIA_NET` | on | `0` blocks all network access |
| `LUNARIA_HUD` | off | `1` shows the performance HUD |
| `LUNARIA_MEM_TOTAL_MB` | `6144` | RAM reported to the app |
| `LUNARIA_A64_ENGINES` | `2` | Host threads running ARM64 code (1–8) |
| `LUNARIA_A64_CODE_CACHE_MB` | `128` | Translated-code cache per engine |
| `LUNARIA_THP` | `0` | Linux: `1` allows transparent huge pages (uses more RAM) |
| `LUNARIA_PBUFFER` | auto | `1` runs without a window |
| `LUNARIA_MAX_FRAMES` | unlimited | Stop after *N* frames |
| `LUNARIA_TOUCH_TEST` | off | Inject taps: `x,y[;x,y…]` in percent, or `640px,606px` |
| `LUNARIA_TOUCH_FIFO` | off | Pipe that accepts taps, drags, keys, text and `shot` |
| `LUNARIA_SCREENSHOT_EVERY` | off | Save every *N*th frame to `LUNARIA_DUMP_DIR` (`/tmp`) |
| `LUNARIA_DUMP_FRAME` | off | Save chosen frames, such as `0,60,120` |
| `LUNARIA_TRACE_SVC` / `LUNARIA_TRACE_MEDIA` | off | Log system calls / media decoding |

</details>

<details>
<summary><strong>VPN apps on Windows</strong></summary>

Android `VpnService` apps can create a real tunnel on Windows. Put the official x86-64 `wintun.dll` in `runtime/`, then start Lunaria from an elevated PowerShell:

```powershell
$env:LUNARIA_HOST_VPN = '1'
.\lunaria.exe app.apk
```

The app chooses the routes, so this can redirect all of the PC's traffic until it closes the tunnel. One tunnel can be active at a time; per-app rules are not supported.

</details>

## Contributing

Bug reports are welcome. Include the title and version, ABI, last working screen, `lunaria.log` and a screenshot if you have one.

## License

[Mozilla Public License 2.0](LICENSE). Project Lunaria © 2026 Yuichiro Nakada.

TLS uses [Mbed TLS](src/thirdparty/mbedtls) 3.6 (Apache-2.0). Games and apps shown belong to their respective owners and are not included.
