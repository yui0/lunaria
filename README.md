# Lunaria

### iOS/Android apps and games, on your desktop.

No iOS/Android system image required. ARM32 and ARM64, from the original package.

[![License: MPL 2.0](https://img.shields.io/badge/license-MPL--2.0-5b5bd6.svg)](LICENSE)
[![Guests](https://img.shields.io/badge/guest-ARM32%20%7C%20ARM64-20232a.svg)](#how-it-works)
[![Packages](https://img.shields.io/badge/package-APK%20%7C%20IPA-20232a.svg)](#usage)
[![Engines](https://img.shields.io/badge/engines-Unity%20%7C%20Unreal%20%7C%20native-20232a.svg)](COMPATIBILITY.md)
[![Sponsor](https://img.shields.io/badge/sponsor-%E2%99%A5-ea4aaa.svg)](https://github.com/sponsors/yui0)

[Install](#install) · [Usage](#usage) · [Gallery](#gallery) · [Compatibility](COMPATIBILITY.md) · [日本語](README.ja.md)

**Run iOS and Android apps on your desktop, without booting iOS or Android.**
Lunaria loads the original package, runs its ARM32/ARM64 code with
[dynarmic](https://github.com/merryhime/dynarmic), and maps JNI, EGL, OpenGL ES, Vulkan, MediaCodec and other
services to the host. A built-in Dalvik interpreter runs the app's `classes*.dex`; IPAs get a Mach-O loader with
Objective-C/Foundation, UIKit, OpenGL ES 1 and audio.

Open an `.apk`, `.apkm`, `.xapk`, `.apks`, `.aab` or `.ipa` directly. Splits, caching and per-account profiles are handled for you.

<a id="compatibility"></a>

**Reached so far:** Sonic 4 on iOS · Genshin Impact open world · Ni no Kuni: Cross Worlds field play · Magia Exedra battles · Dungeon Slasher combat. Per-title results: [COMPATIBILITY.md](COMPATIBILITY.md).

> [!IMPORTANT]
> **Experimental.** Lunaria is a compatibility layer, not a complete emulator: some titles reach gameplay, others stop at menus. Every screenshot is real Lunaria output.

<p align="center">
  <img src="shots/genshin-mondstadt-night.png" width="100%" alt="Genshin Impact: Lumine gliding through Mondstadt at night, windmills lit below, full touch HUD">
</p>

<p align="center">
  <a href="#ios-ipas"><img src="shots/sonic-4-splash-hill.png" width="23%" alt="Sonic in Splash Hill Zone on iOS"></a>
  &nbsp;
  <img src="shots/cross-worlds-portal.png" width="23%" alt="Ni no Kuni: Cross Worlds, a glowing blue portal in a golden hall with characters and a familiar">
  &nbsp;
  <img src="shots/dungeon-slasher-combat.png" width="23%" alt="Dungeon Slasher: the hero slashes a monster in a brick dungeon, with hearts, coins and touch controls">
  &nbsp;
  <img src="shots/madoka-exedra-battle.png" width="23%" alt="Magia Exedra: Homura holds out her shield in a battle skill cut-in, with the turn order and skill buttons around her">
</p>

<p align="center"><sub>Genshin Impact (above) · Sonic 4 (iOS) · Cross Worlds · Dungeon Slasher · Magia Exedra</sub></p>

## Install

### Prebuilt (recommended)

**Linux / macOS (Apple Silicon)**

```bash
curl -fsSL https://raw.githubusercontent.com/yui0/lunaria/master/install.sh | bash
```

Installs the latest [release](https://github.com/yui0/lunaria/releases) under `~/.local` (or `/usr/local` with `sudo`) and adds a `lunaria` command; on macOS it also places `Lunaria.app` in `~/Applications`.
Add `~/.local/bin` to your `PATH` if needed.

```bash
# Options: pin a release / system-wide / uninstall (keeps lunaria.conf and app data)
curl -fsSL https://raw.githubusercontent.com/yui0/lunaria/master/install.sh | bash -s -- --version 2026.10.15
curl -fsSL https://raw.githubusercontent.com/yui0/lunaria/master/install.sh | sudo bash -s -- --prefix /usr/local
curl -fsSL https://raw.githubusercontent.com/yui0/lunaria/master/install.sh | bash -s -- --uninstall
```

Manual install: unpack `lunaria-*-linux-x86_64.tar.gz` / `…-aarch64.tar.gz` and run `./lunaria`, or unpack `lunaria-*-macos-*.tar.gz` and open `Lunaria.app`.

**Windows (x86_64)**

Download `lunaria-*-windows-x86_64.zip`, unzip, and run `lunaria.exe app.apk` (or drag an APK onto it). No MSYS2 or extra runtime is needed.

### Build from source

**1. Dependencies**

<details open>
<summary>Ubuntu / Debian</summary>

```bash
sudo apt install \
  build-essential cmake pkg-config \
  libboost-dev libbsd-dev libunwind-dev \
  libglfw3-dev libegl1-mesa-dev libgles2-mesa-dev \
  zlib1g-dev \
  libasound2-dev libvulkan-dev
```

`libvulkan-dev` is for the optional Vulkan bridge (on by default when a host Vulkan library exists; `LUNARIA_VULKAN=0` disables it).

</details>

<details>
<summary>macOS (Apple Silicon)</summary>

`make` downloads the pinned ANGLE, MoltenVK and OpenH264 and builds. See [Project status](#project-status) for display limits.

</details>

<details>
<summary>Windows (MSYS2 UCRT64)</summary>

```bash
pacman -S --needed git make zip unzip bzip2 \
  mingw-w64-ucrt-x86_64-{gcc,cmake,ninja,pkgconf,python,boost,glfw,angleproject,zlib,libgnurx,vulkan-headers}
```

Set `ANDROID_HOME` (SDK, including Build Tools' ARM64 RenderScript libraries) and `ANDROID_NDK_HOME`, then:

```bash
make -j4 dist CC=gcc CXX=g++ DYNARMIC_JOBS=4
```

The result is a self-contained `lunaria.exe` ZIP (about 35 MiB) with no MSYS2, Python or ICU needed at runtime.

To cross-build the ZIP from Linux, run `make -j4 dist-cross-win` (needs UCRT `x86_64-w64-mingw32-gcc/g++`, CMake, Ninja, Python 3.11+, curl, zstd-capable tar, zip, Android SDK/NDK). Dependencies are cached in `/tmp/lunaria-windows-deps`; override with `WIN_DEPS`, `WIN_CROSS_PREFIX`, `WIN_ANGLE`, `WIN_GLFW_LIB`, `WIN_BOOST_INCLUDE`, `WIN_BUILD_DIR`, `WIN_DIST_BUILD_DIR`.


</details>

**2. Build**

```bash
make dynarmic-build
make x86_64 -j"$(nproc)"   # x86_64 host; plain `make` builds the 32-bit x86 ABI
make syslib                # optional: AArch64 libm/libc/libz run as guest code in syslib-arm64/
make guestlib              # optional: liblunaria_guest.so (zero-time nanosleep without a host trap)
```

OpenH264 is fetched into `runtime/` automatically (`make fetch-openh264` refreshes it). WebP (`src/thirdparty/cats_webp.h`) and MP3 (`src/thirdparty/cats_mpeg_audio.h`) use the bundled cats-codec headers, and Unicode tables are embedded, so **ICU is not required**.

On Linux, run `make -j4 fetch-video` to build the optional HEVC, H.264, VP9 and MPEG-4 decoder in `runtime/liblunaria_video.so`. This downloads and verifies FFmpeg 8.0.1 and requires curl, sha256sum, tar, xz and, on x86, NASM. Run `make video-decoder-test` to check decoding, timestamps and flushing. Lunaria loads the library at startup without changing the system FFmpeg installation.

**3. Android framework resources**

Themes and resource inheritance use SDK Platform 31 resources:

```bash
curl -fL https://dl.google.com/android/repository/platform-31_r01.zip -o /tmp/platform-31_r01.zip
python3 scripts/install-framework.py /tmp/platform-31_r01.zip
```

The installer verifies Google's SHA-1 and copies the files unchanged into `runtime/framework-res/` (override with `LUNARIA_FRAMEWORK_RES`). App APKs are never modified.

**4. Package a distributable** (optional)

```bash
make dist        # lunaria-<version>-linux-x86_64.tar.gz
make dist-mac    # Lunaria.app + .tar.gz (Darwin only)
```

## Usage

```bash
lunaria                        # graphical launcher (drop a package on the window)
lunaria path/to/app.apk        # or .apkm / .xapk / .apks / .aab / .ipa
lunaria "Sonic The Hedgehog 4 Episode I 1.5.4.ipa"
LUNARIA_ARCH=arm64-v8a lunaria app.apk   # pick an ABI when a package has several
```

From a source build, use `./lunaria` in place of `lunaria`.

- **Host menu:** right-click in a running game for screenshots (also **F12**), paste, Back, audio, keyboard maps, WebView, input recording, profiles, restart, fullscreen, and quit.
- **Display density:** right-click **Display → SCREEN DENSITY (DPI)** to choose a density. It is saved per app and applies after restart; **Automatic** restores the device default.
- **Find apps:** in the launcher, type a name under *Find an app on APKPure*, pick a result (check the package ID), and Lunaria downloads and opens the XAPK. Downloads go to `downloads` under the package cache, else `cache/packages/downloads` in the data folder, else `~/Downloads/Lunaria`.
- **Packages:** splits are layered over the base APK without modifying it; AABs load the base module and asset packs; OBBs are hard-linked or symlinked where possible. Extractions are cached under `cache/packages/` (`LUNARIA_CACHE_DIR` to move, `LUNARIA_NO_CACHE=1` to disable). Legacy encrypted APKMs are decrypted when libsodium is installed; current APKMs are plain ZIPs.
- **Settings:** persistent options live in `lunaria.conf` (see `lunaria.conf.sample`); environment variables override it per run. The file and guest data default to the startup directory.

  ```bash
  ./lunaria --config ./lunaria.conf --data-root "/mnt/games/Lunaria data" game.xapk
  ```

- **Profiles:** accounts share the installed package and external/shared storage (including OBB), but keep internal files, preferences and databases apart. `default` uses `data/<package>/`; others use `profiles/<package>/`.

  ```bash
  ./lunaria --choose-profile game.xapk     # pick at launch (or LUNARIA_PROFILE_PROMPT=1)
  ./lunaria --profile account2 game.xapk
  ./lunaria --list-profiles game.xapk
  ```

- **Google services (optional):** the right-click **Google services** menu installs a local Google Play services, Play Store or Services Framework package and reports each separately. **Sign in to a new environment…** creates a GMS environment (`system/gms/gms-N/`) that other apps can reuse; restart the app afterward. `LUNARIA_GMS_PROFILE=gms-2` selects one directly, independent of `--profile`.

  ```bash
  ./lunaria --google-services --data-root /path/to/data
  ./lunaria --data-root /path/to/data --install-system GooglePlayServices.xapk   # headless install
  ```

<p align="center">
  <img src="shots/launcher.png" width="48%" alt="The Lunaria graphical launcher with an app list and a drop target">
  &nbsp;
  <img src="shots/host-menu.png" width="48%" alt="The in-game host menu opened over Kikyu! Aeronaut: Back, Input, Display, Sound, WebView, Profile, Restart, and a Keyboard Controls submenu listing genshin.conf and crossworlds.conf">
</p>

<p align="center"><sub>The launcher · the in-game host menu is on right-click</sub></p>

## Features

| Feature | What it does |
|---|---|
| **No system image** | Launches Android `.apk`, `.apkm`, `.xapk`, `.apks`, `.aab` and iOS `.ipa` packages without booting a guest OS. |
| **ARM32 + ARM64** | ARMv7 and AArch64 through dynarmic's JIT; optional parallel engines (`LUNARIA_A64_ENGINES`). |
| **Host graphics** | EGL and OpenGL ES 3 on the host GPU; OpenGL ES 1 for iOS titles; Vulkan when the bridge is available. |
| **Android services** | JNI, AssetManager, OBB, pthread, OpenSL ES and compatible Android APIs. |
| **iOS layer** | Mach-O loader with Objective-C/Foundation, UIKit, OpenGL ES 1 and audio for supported IPAs. |
| **Java and UI** | Dalvik interpreter for `classes*.dex`; Android views, text and layouts rendered by the host. |
| **Media and WebView** | H.264 via OpenH264, AAC via libavcodec; WebView through Chrome/Chromium or luna-browser. `ACTION_VIEW https://` intents open a WebView-backed system browser whose `intent:` redirects return to the app. |
| **Input** | Keyboard/mouse mapped to touch, with macros and record/replay. |
| **Profiles and identity** | Per-account data via `--profile`; device profile in `lunaria.conf` (default Pixel 6). |
| **Google services (GMS)** | Optional Google Play services, Play Store and Services Framework run from your own genuine packages; reusable sign-in environments. |
| **Headless and diagnostics** | EGL without X11, frame capture, JIT profiles, SVC traces. |

### Google services (GMS)

Lunaria presents a Pixel-like device to the app, including `com.google.android.gms`, `com.android.vending` and `com.google.android.gsf` in the package ledger. **No Google-signed APK is bundled**: until you provide genuine ones, these packages are empty placeholders, so apps that need real Play services will not get them. Apps that do not require them run without any setup.

- **Install your own:** use the right-click **Google services** menu, or install headless with `--install-system GooglePlayServices.xapk` (Play services, Play Store and Services Framework are installed and reported separately). A genuine APK can also be placed at `<device-root>/product/priv-app/PrebuiltGmsCore/PrebuiltGmsCore.apk`; apps verify its Google signature.
- **Sign-in environments:** **Sign in to a new environment…** creates `system/gms/gms-N/`, which any app can reuse. Select one from the menu or with `LUNARIA_GMS_PROFILE=gms-2`; restart the app afterward. This is independent of `--profile`.
- **Service hosting:** a Service of another installed package is bound in that package's own process (`LUNARIA_SERVICE_HOSTS=com.android.vending,com.google.android.gms`).
- **Without GMS:** drop them from the ledger with `LUNARIA_PACKAGES=default;-com.google.android.gms;-com.google.android.gsf` for a device that has none.
- **Limits:** Google Play billing is not supported (Genshin Impact, for example). Results depend on the title; see [Compatibility](COMPATIBILITY.md).

See `lunaria.conf.sample` for the full set of package and service-host options.

## Gallery

### iOS IPAs

**Sonic the Hedgehog 4: Episode I (1.5.4)** runs from the original IPA on Linux. Tap the title, choose **New Game**, and play **Splash Hill Zone, Act 1**.

<p align="center">
  <a href="shots/sonic-4-title.png"><img src="shots/sonic-4-title.png" width="31%" alt="Sonic gives a thumbs-up above the Episode I logo on the title screen"></a>
  <a href="shots/sonic-4-act-1.png"><img src="shots/sonic-4-act-1.png" width="31%" alt="The Splash Hill Zone Act 1 stage card"></a>
  <a href="shots/sonic-4-splash-hill.png"><img src="shots/sonic-4-splash-hill.png" width="31%" alt="Sonic in Splash Hill Zone with the timer, ring counter and touch controls visible"></a>
</p>

<p align="center">
  <img src="shots/sonic-4-input-sequence.jpg" width="70%" alt="Six consecutive frames of Sonic 4: the Splash Hill Zone title card, then Sonic running, jumping and spinning as the timer advances">
</p>

<p align="center"><sub>Six frames from one run: the timer advances, Sonic runs and spin-jumps</sub></p>

**Temple Run 2** (ARM64 IPA): from the idol's Play button to a bridge above the clouds.

<p align="center">
  <img src="shots/temple-run-2-menu.png" width="31%" alt="Temple Run 2 title screen with the golden idol and blue Play button">
  &nbsp;
  <img src="shots/temple-run-2-run.png" width="31%" alt="The runner approaches a stone bridge above the clouds, with the pause button in the lower right">
</p>

[Temple Run 2 verification notes](docs/temple-run-2.md)

<p align="center">
  <img src="shots/ms-pac-man-title.png" width="46%" alt="Ms. PAC-MAN title screen with the yellow arcade logo on a blue starburst">
  &nbsp;
  <img src="shots/ms-pac-man-stage-1.png" width="46%" alt="Ms. PAC-MAN crossing the orange maze in stage 1, with ghosts in pursuit and a score of 190">
</p>

<p align="center"><sub>Ms. PAC-MAN 4.1.2 · title and stage 1</sub></p>

**Ms. PAC-MAN 4.1.2** (ARMv7 IPA, UIKit, OpenGL ES 1): swipe to steer and eat dots.

### Dungeon Slasher: Action RPG 0.779.1

Pixel-art action RPG from an unmodified XAPK: title, winter-event lobby with Japanese UI, and live combat with the touch HUD (move stick, dash, jump, skill, attack).

<p align="center">
  <img src="shots/dungeon-slasher-heroine.png" width="48%" alt="Dungeon Slasher title art: a white-haired swordswoman in front of a misty gothic skyline, with falling snow">
  &nbsp;
  <img src="shots/dungeon-slasher-intro.png" width="48%" alt="Dungeon Slasher opening scene: a small white-haired girl beneath a giant thorn-wrapped tree root in a dark brick hall">
</p>

<p align="center">
  <img src="shots/dungeon-slasher-winter-lobby.png" width="48%" alt="Dungeon Slasher winter lobby: a Christmas-decorated statue and tree, with the Japanese menu bar and Dungeon Entry prompt">
  &nbsp;
  <img src="shots/dungeon-slasher-combat.png" width="48%" alt="Dungeon Slasher combat: the hero slashes a toothy monster in a brick dungeon, hearts and coins at top left">
</p>

<p align="center"><sub>Title art · opening · winter lobby · combat</sub></p>

### MapleStory M 2.460.5325 (メイプルストーリーM)

Reaches the NEXON splash, character introductions and the 11,179 MB data download from the unmodified XAPK. Gameplay is not reached yet.

<p align="center">
  <img src="shots/maple-story-m-sia-download.png" width="48%" alt="MapleStory M: Sia, guardian of the stars, while new data downloads at 29 MB of 11,179 MB">
  &nbsp;
  <img src="shots/maple-story-m-lynn-download.png" width="48%" alt="MapleStory M: Lynn, a forest child with her guardian, while new data downloads at 269 MB of 11,179 MB">
</p>

<p align="center"><sub>Sia · Lynn · background download in progress</sub></p>

### Java apps: TVer plays video

Dex bytecode runs on the built-in interpreter, with Android views, layouts and lifecycle on the host. **TVer** goes from welcome screen to home feed, episode details, ad break and full-episode playback (screenshots: 6.40.0; current test build: 7.4.1).

<p align="center">
  <img src="shots/tver-playback.png" width="22%" alt="TVer playing an episode of The Apothecary Diaries: the video frame above the episode title, broadcast dates, and Watch Later / Favorite buttons in Japanese">
  &nbsp;
  <img src="shots/tver-episode-portrait.png" width="22%" alt="TVer episode details in portrait: a pink-haired heroine in the video frame above episode 5, broadcast dates, and a favorite button">
  &nbsp;
  <img src="shots/tver-playback-portrait.png" width="22%" alt="TVer playing episode 54 of The Apothecary Diaries in portrait: Maomao peeking through a sliding door in the video frame above the episode details">
  &nbsp;
  <img src="shots/tver-series-portrait-playing-ep1.png" width="22%" alt="TVer portrait series page with episode 1 playing: the video above the series card and episode list">
  &nbsp;
  <img src="shots/tver-welcome.png" width="10%" alt="TVer portrait welcome screen with program artwork and the consent button">
</p>

<p align="center"><sub>TVer · landscape playback · episode details · portrait playback · series page playing episode 1 · welcome screen</sub></p>

APKPure renders its store, app details and download manager (download progress observed; completed install not yet verified).

### Social apps: WhatsApp, LINE and TumuTumu

- **LINE 15.15.1:** registration, country list, news feed and official-account messages; scrolling, Back and edge-swipe work.
- **WhatsApp 2.26.39.74:** EULA and phone-number registration; startup 70 s → 1.4 s once the APK is indexed.
- **TumuTumu 12.11.0** (Cocos2dx + LIAPP v5): title, terms WebView and LINE login page. Not playable yet.

No number or SMS was submitted in any of them.

<p align="center">
  <img src="shots/tumutumu-title.png" width="30%" alt="TumuTumu title screen, TAP TO START over Disney artwork">
  &nbsp;
  <img src="shots/line-news-feed.png" width="30%" alt="LINE news feed with a Sony Xperia advertisement">
  &nbsp;
  <img src="shots/line-auto-reply.png" width="30%" alt="LINEMO official-account automatic-reply message in LINE">
</p>

<p align="center"><sub>TumuTumu title · LINE news feed · LINEMO official-account auto-reply</sub></p>

### Blue Archive (ブルーアーカイブ)

Story scenes, character introductions and dialogue with AUTO / MENU render from the unmodified XAPK. Gameplay unverified.

<p align="center">
  <img src="shots/blue-archive-character-intro.png" width="32%" alt="Blue Archive character introduction: a blue-haired girl in a white dress and black gloves before a blue background with mathematical symbols">
  &nbsp;
  <img src="shots/blue-archive-street-scene.png" width="32%" alt="Blue Archive story scene: two students talking in a street">
  &nbsp;
  <img src="shots/blue-archive-classroom-scene.png" width="32%" alt="Blue Archive classroom scene: a student at a desk by the window">
</p>

<p align="center">
  <img src="shots/blue-archive-classroom-blue-hair.png" width="48%" alt="Blue Archive classroom scene with a blue-haired student">
  &nbsp;
  <img src="shots/blue-archive-arona-dialogue.png" width="48%" alt="Blue Archive dialogue with Arona, the AUTO and MENU controls visible, Japanese text reading くすん">
</p>

<p align="center"><sub>Character introduction · street · classroom · dialogue (Arona)</sub></p>

### Genshin Impact 7.2.0

Unity IL2CPP, `arm64-v8a`, **1024 × 576**. Google Play billing is not supported.

<p align="center">
  <img src="shots/genshin-wings.png" width="48%" alt="Genshin Impact: Lumine with glider wings open against a blue sky">
  &nbsp;
  <img src="shots/genshin-lisa-obtained.png" width="48%" alt="Genshin Impact: new character screen for Lisa, four stars, Japanese copy">
</p>

<p align="center">
  <img src="shots/genshin-prologue.png" width="48%" alt="Genshin Impact prologue: Lumine, Paimon, and a floating companion around a glowing red stone">
  &nbsp;
  <img src="shots/genshin-knights.png" width="48%" alt="Genshin Impact: the Traveler at the Knights of Favonius gate, Kaeya and Amber nearby">
</p>

<p align="center">
  <img src="shots/genshin-lakeshore.png" width="48%" alt="Genshin Impact open world: the Traveler at a lakeshore, autumn trees, full HUD">
  &nbsp;
  <img src="shots/genshin-swim.png" width="48%" alt="Genshin Impact: swimming at sunset outside Mondstadt, the quest marker still pointing toward the city">
</p>

<p align="center">
  <img src="shots/genshin-mondstadt.png" width="48%" alt="Genshin Impact: gliding high above Mondstadt, the whole city and the storm around the cathedral below">
  &nbsp;
  <img src="shots/genshin-paimon.png" width="48%" alt="Genshin Impact: Paimon pointing something out to Lumine, Japanese subtitle">
</p>

<p align="center"><sub>Wings · Lisa joins · prologue · the Knights · lakeshore · swimming at dusk · gliding above Mondstadt · Paimon points the way</sub></p>

<details>
<summary>Login, download, and settings</summary>

<p align="center">
  <img src="shots/genshin-shaders.png" width="48%" alt="Genshin Impact shader-compile cinematic, a colonnade under a blue sky">
  &nbsp;
  <img src="shots/genshin-tap.png" width="48%" alt="Genshin Impact title gate at sunset, TAP TO BEGIN">
</p>

<p align="center">
  <img src="shots/genshin-download.png" width="48%" alt="Genshin Impact downloading an update over the night colonnade">
  &nbsp;
  <img src="shots/genshin-login.png" width="48%" alt="Genshin Impact login scene, night sky over the cloud bridge">
</p>

<p align="center">
  <img src="shots/genshin-jean.png" width="48%" alt="Genshin Impact: Jean and Lisa in the Knights' library">
  &nbsp;
  <img src="shots/genshin-language.png" width="48%" alt="Genshin Impact language settings in Japanese">
</p>

</details>

### Ni no Kuni: Cross Worlds

Unreal Engine 4, `arm64-v8a`, **1024 × 576**: login, character creation, starting village, voiced cutscenes and field play.

<p align="center">
  <img src="shots/cross-worlds-peek.png" width="32%" alt="Cross Worlds: orange-haired girl and familiar peeking from behind a bush at night">
  &nbsp;
  <img src="shots/cross-worlds-village.png" width="32%" alt="Cross Worlds starting village, a teal-roofed house under a broad tree">
  &nbsp;
  <img src="shots/cross-worlds-play.png" width="32%" alt="Cross Worlds in the field, quests and the touch HUD up">
</p>

<p align="center">
  <img src="shots/cross-worlds-chloe.png" width="32%" alt="Cross Worlds story dialogue with Chloe, autumn trees behind her">
  &nbsp;
  <img src="shots/cross-worlds-gatling.png" width="32%" alt="Cross Worlds: a red-haired heroine levels a huge gatling gun against swirling orange flames">
  &nbsp;
  <img src="shots/cross-worlds-lighthouse.png" width="32%" alt="Cross Worlds field play at sunset with the HUD, quest list, and skill ring">
</p>

<details>
<summary>More: title, servers, characters, intro</summary>

<p align="center">
  <img src="shots/cross-worlds-title.png" width="32%" alt="Cross Worlds title, Luxelion selected, snowy peaks behind the logo">
  &nbsp;
  <img src="shots/cross-worlds-servers.png" width="32%" alt="Cross Worlds server select, Luxelion">
  &nbsp;
  <img src="shots/cross-worlds-characters.png" width="32%" alt="Cross Worlds character select">
</p>

<p align="center">
  <img src="shots/cross-worlds-intro.png" width="32%" alt="Cross Worlds 3D intro">
  &nbsp;
  <img src="shots/cross-worlds-evermore.png" width="32%" alt="Cross Worlds, arrival at Evermore">
  &nbsp;
  <img src="shots/cross-worlds-cutscene.png" width="32%" alt="Cross Worlds, a voiced cutscene against a bright sky">
</p>

</details>

### Magia Exedra (まどか☆マギカ Magia Exedra)

Unity IL2CPP (CRIWARE, SPARKGEAR), `arm64-v8a`, **3.24.5**, **1024 × 576**: title, asset download, opening movie, 3D field and battles with the touch HUD.

<p align="center">
  <img src="shots/madoka-exedra-title.png" width="48%" alt="Magia Exedra title screen, the pink Madoka Magica logo above TAP TO START, version 3.24.5">
  &nbsp;
  <img src="shots/madoka-exedra-intro.png" width="48%" alt="Magia Exedra opening movie: Madoka and Homura holding hands, a red ribbon between them, golden sky and petals, with an asset download bar at 170 of 2225 MB">
</p>

<p align="center">
  <img src="shots/madoka-exedra-battle.png" width="48%" alt="Magia Exedra battle: Homura extends her shield for the grenade-throw skill, with the turn order, party portrait and skill buttons">
  &nbsp;
  <img src="shots/madoka-exedra-field.png" width="48%" alt="Magia Exedra: Madoka seen from behind on a black-and-white checkered floor, long shadows across the tiles">
</p>

<p align="center"><sub>Title · opening movie while assets download · battle skill cut-in · 3D field</sub></p>

Battles end on the Result screen (player level 2, 22 XP).

<p align="center">
  <img src="shots/madoka-exedra-bow.png" width="48%" alt="Madoka draws her glowing pink bow in battle, with party portraits and skill controls visible">
  &nbsp;
  <img src="shots/madoka-exedra-rooftop.png" width="48%" alt="Homura crouches on a ledge above a street filled with purple mist">
</p>

<p align="center">
  <img src="shots/madoka-exedra-homura.png" width="48%" alt="Close-up of Homura in violet light">
  &nbsp;
  <img src="shots/madoka-exedra-result.png" width="48%" alt="Madoka on the Result screen beside player level 2 and 22 experience points earned">
</p>

### Where Winds Meet (燕雲十六声)

NetEase's Messiah engine (`arm64-v8a`): protected DEX loading, resource check, news, login choice, consent and character creation render. Gameplay not reached yet.

<p align="center">
  <img src="shots/where-winds-meet.png" width="48%" alt="Where Winds Meet character creation: a young heroine in white-and-indigo hanfu, gender selector and 次へ button">
</p>

<p align="center"><sub>Character creation · the engine's own renderer draws on the host GPU</sub></p>

### Shironeko Project

白猫プロジェクト 5.62.0, Unity 2022.3 IL2CPP, `armeabi-v7a`, portrait `576 × 1024`: title, download, prologue and first 3D stage.

<p align="center">
  <img src="shots/shironeko-prologue.png" width="26%" alt="Shironeko Project prologue cutscene, with a SKIP button and speech bubbles">
  &nbsp;
  <img src="shots/shironeko-first-stage.png" width="26%" alt="Shironeko Project first stage, the portrait 3D scene with its in-game HUD">
</p>

<p align="center"><sub>Prologue cutscene · first stage and tutorial dialog</sub></p>

### More titles

<p align="center">
  <img src="shots/black-clover-gameplay.png" width="48%" alt="Black Clover: Asta Fight gameplay, Asta fighting a monster with the full touch HUD">
  &nbsp;
  <img src="shots/alchemia-story-title.png" width="48%" alt="Alchemia Story title screen, the cast gathered around the logo">
</p>

<p align="center">
  <img src="shots/alchemia-story-cave.png" width="48%" alt="Alchemia Story: a black-haired heroine covers her mouth in surprise inside a cave, Japanese dialogue box below">
  &nbsp;
  <img src="shots/alchemia-story-neko.png" width="26%" alt="Alchemia Story portrait scene: a white-haired cat-eared girl cheers the player up, Skip and Auto buttons on the right">
</p>

<p align="center"><sub>Black Clover: Asta Fight · Alchemia Story (Unity IL2CPP; landscape 1024×576 and portrait 576×1024)</sub></p>

<p align="center">
  <img src="shots/kikyu-title.png" width="48%" alt="Kikyu! Aeronaut title screen: a crescent moon over a city skyline, the pixel-art heroine on a pile of rubble, Press Return to Embark">
  &nbsp;
  <img src="shots/kingdoms-lords-village.png" width="48%" alt="Kingdoms & Lords: a green island village with huts and fences under construction, the quest arrow pointing to a lamp post, and a speech bubble where Lisa introduces herself as the player's lady-at-arms">
</p>

<p align="center"><sub><a href="https://github.com/yui0/Kikyu">Kikyu! Aeronaut</a>: a 2013 <code>armeabi</code> APK, unmodified · Kingdoms &amp; Lords: village scene drawn through the Android view layer</sub></p>

<p align="center">
  <img src="shots/disney-magic-kingdoms-loading.png" width="48%" alt="Disney Magic Kingdoms: Minnie and Mickey on an ice stage in a Disney On Ice event, the Japanese content-verify message with a green progress bar below">
  &nbsp;
  <img src="shots/trickcal-server-loading.jpg" width="48%" alt="Trickcal Chibi+Go 1.6.1 displaying its illustrated town and server configuration loading progress">
</p>

<p align="center"><sub>Disney Magic Kingdoms: content check, waiting on its servers · Trickcal Chibi+Go: server configuration loading (gameplay not yet reached)</sub></p>

<p align="center">
  <img src="shots/layton-brothers-title.png" width="48%" alt="Layton Brothers: Mystery Room title screen, the LEVEL-5 logo on a film strip with scenes from the game">
  &nbsp;
  <img src="shots/layton-brothers-dialogue.png" width="48%" alt="Layton Brothers: Mystery Room dialogue scene, two detectives talking in a station hallway, Japanese speech bubble">
</p>

<p align="center"><sub><a href="https://www.level5.co.jp/">Layton Brothers: Mystery Room</a>: a 2013 LEVEL-5 title whose Java UI is drawn entirely through the Android view layer</sub></p>

<p align="center">
  <img src="shots/royal-revolt-2-intro.png" width="48%" alt="Royal Revolt 2 storybook intro: an open book reading 'Once upon a time (in fact, a year ago)' beside a portrait of a young prince with a teddy bear">
  &nbsp;
  <img src="shots/royal-revolt-2-tutorial.png" width="48%" alt="Royal Revolt 2 first stage: the crowned hero with a sword in a forest clearing, a Japanese tutorial bubble pointing at the sword button, pause shield at top right">
</p>

<p align="center"><sub>Royal Revolt 2: storybook intro and the first tutorial stage, with Japanese UI text</sub></p>

<p align="center">
  <img src="shots/another-eden-dialogue.png" width="48%" alt="Another Eden Japanese dialogue scene, with AUTO and a download indicator">
</p>

<p align="center"><sub>Another Eden: in-game dialogue renders</sub></p>

<p align="center">
  <img src="shots/bedrock-addons.png" width="30%" alt="A Flutter-based Minecraft Bedrock add-on manager showing Villager Soldier, Dragon Bedrock, Zombie Bedrock and Simple Magnets Bedrock add-ons">
  &nbsp;
  <img src="shots/gakumas-setup.png" width="34%" alt="Gakuen Idolmaster title screen during first setup, downloading resources at 26.61 percent">
  &nbsp;
  <img src="shots/gakumas-loading.png" width="26%" alt="Gakuen Idolmaster NOW LOADING screen with a chibi idol">
</p>

<p align="center"><sub>A Flutter-based Minecraft Bedrock add-on manager (startup, list and detail WebView) ·
Gakuen Idolmaster 3.5.3: setup and consent screens, first asset download from the game CDN (Unity 6000.0 IL2CPP, Vulkan, CRI)</sub></p>

<details>
<summary>Open-source and sample titles</summary>

<p align="center">
  <img src="shots/between-two-worlds.png" width="48%" alt="Between Two Worlds main menu, Continue, New Game, Load, Exit">
  &nbsp;
  <img src="shots/fpsmobile.png" width="48%" alt="FPSMobile Unreal first-person template, rifle aimed at a white cube, virtual sticks">
</p>

<p align="center">
  <img src="shots/unity-sample.png" width="48%" alt="Unity sample game, 3D gameplay">
  &nbsp;
  <img src="shots/black-clover-village.png" width="48%" alt="Black Clover: Asta Fight village stage, Asta holding an oversized sword over glowing peach pickups, full touch HUD">
</p>

<p align="center">
  <img src="shots/demo-project-light.png" width="48%" alt="Demo Project Light title, TAP THE SCREEN over a wizard study">
  &nbsp;
  <img src="shots/unreal-first-person.png" width="48%" alt="Unreal Engine 4 First Person map, a pistol and grey blocks">
</p>

<p align="center">
  <img src="shots/time-locker.png" width="28%" alt="TIME LOCKER portrait tutorial">
</p>

<p align="center"><sub>Between Two Worlds · FPSMobile · UnitySampleGame · Black Clover village stage · Demo Project Light · Unreal first-person sample · TIME LOCKER</sub></p>

</details>

Programmatic taps use `LUNARIA_TOUCH_TEST`: a bare `x,y` is a percentage of the framebuffer (`50,84` = `50%,84%`), `640px,606px` is a guest pixel. GLFW ignores `xdotool` synthetic clicks.

## Keyboard controls

Keyboard and mouse input become touch gestures. Open **Keyboard Controls** in the right-click menu to switch layouts live, choose **Off**, or **Reload Current File** (a failed load keeps the current mapping).

```sh
LUNARIA_KEYMAP=genshin ./lunaria /path/to/Genshin.xapk
LUNARIA_KEYMAP=crossworlds ./lunaria /path/to/CrossWorlds.apks
```

The bundled Genshin and Cross Worlds layouts use **WASD** to move, **F** to attack, **E/Q/1/2/3** for abilities or characters, **Space**/**Shift** to jump, dash or dodge, and left-drag for the camera. **Ctrl + scroll** pinches (scroll up spreads, down closes; the cursor is the center). Text fields take priority, and held keys are released when the window loses focus.

**Custom layouts:** copy a file from `keymaps/*.conf`, edit it, and set `LUNARIA_KEYMAP=/path/to/my.conf` (or save it in `lunaria.conf`).

```text
stick 0.15625 0.764 0.18        # joystick center (x y) and radius, driven by WASD
walk CTRL 0.04                  # smaller radius while the key is held
button SPACE 0.922 0.665        # key -> touch position
button F 0.10 0.20 0.30 0.40    # one key, several simultaneous contacts (up to 4)
button G 0.70 0.70 repeat=100 hold=20   # tap every 100 ms while held, 20 ms each
macro Z 0.5,0.5|0.6,0.6/40 @100 0.9,0.9 # taps, |simultaneous, /hold ms, @wait ms
macro X 0.1,0.1 loop            # repeat while held
```

Coordinates are 0–1 of screen width/height (radius against the shorter side). Up to eight buttons and eight macros; keys are `A–Z`, `0–9`, `SPACE`, `SHIFT`, `CTRL`. `repeat` is 10–60,000 ms. Timing follows the frame clock (about 16 ms at 60 fps). The bundled maps assume a landscape HUD.

**Record and replay:** **F9** (Record Input) saves touch input to `~/Documents/Lunaria <date>.rec`; **F10** (Play Recording) replays the latest, or set `LUNARIA_PLAY` (and `LUNARIA_PLAY_LOOP=1`). Positions are relative, so recordings work at any window size.

## Capture frames

Right-click **Pause** / **Resume** freezes the guest while keeping the host menu. **F12** or **Take Screenshot** saves `~/Pictures/Lunaria YYYY-MM-DD HH.MM.SS.png`. For scripted capture:

```bash
LUNARIA_DUMP_DIR=/tmp/lunaria-shots LUNARIA_DUMP_FRAME=0,60,120 ./lunaria game.apk   # chosen swaps
LUNARIA_DUMP_DIR=/tmp/lunaria-shots LUNARIA_SCREENSHOT_EVERY=60 ./lunaria game.xapk  # every N swaps
```

Frames are saved as `lunaria_0000.png`. Creating `/tmp/lunaria-shot.<pid>` (that instance only), or `$LUNARIA_SHOT_TRIGGER` (default `/tmp/lunaria-shot`, taken by whichever instance sees it first), requests one more capture.

## How it works

```text
 APK / APKM / XAPK / APKS / AAB
     │  extract base modules, splits, native libraries, assets and OBB
     ▼
 Android ELF loader ─── relocations and dependency resolution
     │
     ▼
 dynarmic JIT ───────── ARMv7 or AArch64 guest instructions
     │
     ├── SVC bridge ─── libc · pthread · filesystem · Android APIs · sockets
     ├── JNI / DVM ─── classes · methods · AssetManager · MediaCodec · dex
     ├── WebView ────── Chrome DevTools pipe · Chrome/Chromium or luna-browser
     └── graphics ───── EGL · OpenGL ES 3 · optional Vulkan · host GPU
```

- **Memory:** ARM32 uses a flat 4 GiB fastmem window. ARM64 maps guest addresses directly to host addresses, with ELF images, trampolines, JNI tables and stacks in a high region.
- **Threads:** guest pthreads are scheduled cooperatively, each with its own JIT context. `LUNARIA_A64_ENGINES` (1–8, auto by core count) runs several AArch64 engines on host threads; the launcher sets `LUNARIA_A64_SELF_SCHED=1` so engines pick up runnable guests independently (`0` synchronizes per frame; a Cross Worlds security module has aborted after about 25 s with self-scheduling on).
- **Native calls:** guest libc, EGL, GLES and JNI calls cross generated `SVC #n` trampolines into host code. `make syslib` / `make guestlib` move hot routines (`pow`, `sincosf`, memory ops, zero-time `nanosleep`) into guest code; zlib stays on the host, which measured faster.
- **Java:** when a JNI call has no host stub, `src/dvm/` runs the method from the APK's `classes*.dex`.
- **Lifecycle:** the manifest `Application` and content providers start before the launcher `Activity`'s `onCreate`/`onStart`/`onResume`. Native-activity engines enter through `ANativeActivity_onCreate` with `APP_CMD_*` events. A `System.loadLibrary` root heads the lookup scope of its dependencies, as Android's linker does.
- **Assets and media:** `AssetManager` reads DEFLATE/STORE entries from APKs and OBBs. `MediaCodec` decodes H.264 with openh264 and AAC with libavcodec (`LUNARIA_OPENH264` / `LUNARIA_LIBAVCODEC` set paths).
- **Audio:** OpenSL ES, AAudio and `AudioTrack` share one mixer that outputs through ALSA; blocking writes do not stall the frame pump.
- **WebView:** talks to a host browser over the DevTools pipe and shows the page as an image in the view. `LUNARIA_WEB_ENGINE` is `auto` (Chrome/Chromium, else luna-browser), `chrome`, `luna` or `off`; `LUNARIA_WEB_BROWSER` names a binary. Build the fallback with `make luna-browser`. An app's `ACTION_VIEW https://` intent opens a WebView-backed system browser, whose `intent:` navigations come back as app intents.
- **Vulkan:** guest `vk*` calls reach the host loader, with Android surfaces and swapchains emulated. Games that don't use Vulkan keep using GLES, the path behind the demos above.
- **iOS:** an IPA takes a parallel path. A Mach-O loader maps the app's ARMv7 or ARM64 executable, then a host-side user-space layer provides Objective-C/Foundation, UIKit, OpenGL ES 1 and audio. iOS packages do not use the Android service bridge.

## Runtime controls

Everyday and diagnostic options; development-only switches are in the source and `PROGRESS.md`. Tick values accept `K`, `M`, `G` suffixes.

| Variable | Default | Purpose |
|---|---:|---|
| `LUNARIA_ARCH` | auto | `armeabi-v7a` or `arm64-v8a` |
| `LUNARIA_WIDTH` / `LUNARIA_HEIGHT` | `1024` / `768` (swapped for landscape apps) | Window / EGL surface size; see `LUNARIA_SCALE` |
| `LUNARIA_SCALE` | off | Scale the device's own panel (`0.5` is half) |
| `LUNARIA_PBUFFER` | auto | `1` forces headless EGL |
| `LUNARIA_MAX_FRAMES` | unlimited | Stop after *N* frames |
| `LUNARIA_MEM_TOTAL_MB` | `6144` | RAM reported to the guest |
| `LUNARIA_HEAP_MB` | A32 `256` / A64 full window (~`2560`) | Guest malloc arena |
| `LUNARIA_THREAD_TICKS` / `LUNARIA_A64_THREAD_TICKS` | `200M` / `20K` | ARM32 / AArch64 worker scheduling slice |
| `LUNARIA_A64_ENGINES` | auto | AArch64 JIT host threads (1–8) |
| `LUNARIA_A64_SELF_SCHED` | `1` (launcher) | `0` for barrier-pooled passes; the bare binary stays off until set |
| `LUNARIA_A64_FASTMEM` | `1` | `0` routes memory through callbacks |
| `LUNARIA_A64_CODE_CACHE_MB` | `128` | Per-JIT code cache |
| `LUNARIA_FD_PARK` | on / off | Park blocking reads |
| `LUNARIA_SYSLIB_DIR` | `syslib-arm64/` if present | AArch64 platform libraries run as guest code |
| `LUNARIA_VULKAN` | on when available | `0` disables the Vulkan bridge |
| `LUNARIA_DEVICE` | `desktop` (Pixel 6) | `pixel6`, `pixel6pro`, `pixel7`, `galaxys21`, `lunaria` (prefer `lunaria.conf`) |
| `LUNARIA_DATA_ROOT` | startup directory | Guest `/data` and `/storage` (`--data-root DIR`) |
| `LUNARIA_CONF` | `lunaria.conf` in startup directory | Settings file (`--config FILE`); no fallback search |
| `LUNARIA_CACHE_DIR` / `LUNARIA_NO_CACHE` | `cache/packages/` / off | Package cache location / force fresh unpack |
| `LUNARIA_WEB_ENGINE` | `auto` | `auto`, `chrome`, `luna`, `off` (host menu overrides per session) |
| `LUNARIA_KEYMAP` | off | `genshin`, `crossworlds`, `off`, or a keymap path |
| `LUNARIA_NET` | on | `0` denies all guest sockets |
| `LUNARIA_JIT_UI` | `1` | Boot card; `0` stays blank until the guest draws |
| `LUNARIA_DVM` | `1` | Dalvik emulator: `0` off, `1` only where no host stub exists, `2` prefer dex over stubs |
| `LUNARIA_DEX_START` | on | Start the Activity lifecycle from dex; `0` only to compare the legacy launch |
| `LUNARIA_TOUCH_TEST` | off | Inject taps `x,y[;x,y…]` (max 8); `_FRAME` / `_HOLD` / `_GAP` default `60` / `10` / `60` |
| `LUNARIA_TOUCH_FIFO` | off | Taps `x,y[,hold]`, `key N` (4 = Back), `shot [-ui] [path]` (screenshot; `-ui` takes the one in the component process that has its own window, such as the Google sign-in screen), `text <chars>` / `enter` (the on-screen field's keyboard), drags `down`/`move`/`up x,y`; Windows: `\\.\pipe\lunaria-touch` |
| `LUNARIA_DUMP_FRAME` / `_SCREENSHOT_EVERY` / `_DUMP_DIR` | off / off / `/tmp` | Frame capture |
| `LUNARIA_TRACE_SVC` / `_TRACE_MEDIA` / `_TRACE_HEAP` | off | Trace SVC calls / MediaCodec states / corrupt free-list entries |
| `LUNARIA_DVM_TRACE` | off | Log methods the Dalvik emulator declined |
| `LUNARIA_HEAP_POISON` / `_HEAP_SELFTEST` | off | Fill bump allocations with `0xFF` / self-test the allocator at startup |
| `LUNARIA_A64_PCPROF` (`_EVERY` `20000`) | off | Sample hot guest PCs per thread |
| `LUNARIA_SCHED_DUMP` (`_STACK`) | off | Dump guest thread state every *N* scheduler passes (with stack scan) |
| `LUNARIA_DUMP_LAST_SVC` | off | Print the recent SVC ring at shutdown |

The launcher activity and application class are passed as `ANDROID_LAUNCH_ACTIVITY` and `ANDROID_APPLICATION_CLASS`; native engines load through the app's own `System.loadLibrary`.

## Repository map

| Path | Role |
|---|---|
| `src/arm_exec.cpp`, `src/arm.c` / `.h` | dynarmic engines, SVC dispatch, JNI, EGL/GLES, threading, shared ARM lock |
| `src/ios_macho.c` | Mach-O loader and iOS user-space bridge (Objective-C/Foundation, UIKit, GLES1, audio) |
| `src/dvm/` | Dalvik interpreter for the APK's `classes*.dex` (media queues in `dvm_media.c`, signing blocks in `apk_signers.c`) |
| `src/loader.c` | Application, providers, launcher Activity and the frame pump |
| `src/apk.c` | Package extraction, manifest parsing, caching and launch |
| `src/linker/`, `src/jvm/`, `src/lib/` | Android ELF linker · JVM/JNI object model · host implementations (`guest.c` is the in-guest libc) |
| `src/luna_vulkan.c` | Vulkan bridge |
| `src/luna_overlay.c`, `src/luna_boot.c`, `src/luna_ime.c` | Host menu and compositing · boot card · IME bridge |
| `src/webview_cdp.c`, `luna-browser/` | DevTools client · built-in WebView engine (luna-ui + QuickJS) |
| `src/luna_unicode.c` | Unicode classification, normalization, IDNA2003 |
| `keymaps/`, `lunaria.conf.sample`, `runtime/` | Touch maps · settings sample · generated host shared libraries |
| `PROGRESS.md` | Compatibility notes and current work |

## Troubleshooting

<details>
<summary><strong>The startup movie does not play</strong></summary>

OpenH264 supports Constrained Baseline only; many startup movies (for example Blade & Soul Revolution) use Main/High features such as CABAC and B-frames. After 16 access units without a frame, Lunaria reports `MEDIA_ERROR_UNSUPPORTED` so a compatible engine can skip the video. Supported streams, such as Blade & Soul Masia's opening, reach end-of-stream with OpenH264 installed (`make fetch-openh264`). Use `LUNARIA_TRACE_MEDIA=1` to inspect.

</details>

<details>
<summary><strong>"project file not found"</strong></summary>

The app needs an OBB. Place it beside the APK under its original name.

</details>

<details>
<summary><strong>A runtime stub library is missing</strong></summary>

```bash
make runtime/libmediandk.so runtime/libGLESv3.so
```

</details>

<details>
<summary><strong>Black screen or stalled startup</strong></summary>

Check that all split APKs and OBBs are present, then capture a trace:

```bash
LUNARIA_TRACE_EXC=1 LUNARIA_DUMP_LAST_SVC=1 ./lunaria game.apk 2>&1 | tee lunaria.log
```

For Unreal Engine 5, prefer hardware OpenGL: `LIBGL_ALWAYS_SOFTWARE=1` (llvmpipe) can make startup look like a hang.

</details>

<details>
<summary><strong>Rendering is slow</strong></summary>

llvmpipe is for headless tests, not performance. Enable hardware EGL/OpenGL; on AArch64 try `LUNARIA_A64_ENGINES=4` once a single engine is stable. Leave `LUNARIA_SLICE_DETAIL` and `LUNARIA_SVC_HISTO` off when benchmarking.

</details>

<details>
<summary><strong>Clicks do nothing</strong></summary>

GLFW ignores synthetic clicks from `xdotool` and `XSendEvent`. Click the real window, or inject taps with `LUNARIA_TOUCH_TEST` / `LUNARIA_TOUCH_FIFO`. Right-click is reserved for the host menu.

</details>

## Project status

Lunaria is **research software under active development**, with known API gaps, title-specific failures and breaking changes. Results are snapshots, not guarantees.

- **Linux:** captured guest frames match the GLFW window in the tested setup.
- **Apple Silicon macOS:** `make dist-mac` builds a package, but the window may stay black even while frames render. Cross Worlds 5.04.12 reached the opening movie, 3D intro and terms dialog.
- **Windows:** `make dist` and `make dist-cross-win` (rebuilt 2026-11-09) produce the ZIP. Extracted builds pass ARM32/ARM64 ABI and EGL/GLES initialization under Wine; display and audio on native Windows are unverified.

On Windows, Android apps that use `VpnService` can create a host tunnel. Place the
official x86-64 Wintun library at `runtime/wintun.dll` beside the extracted
executable's other runtime files. In an elevated PowerShell session, set
`$env:LUNARIA_HOST_VPN = '1'` before launching Lunaria with the APK. Android
supplies the addresses, MTU, routes and DNS servers. A default IPv4 route is
installed as two /1 routes so that protected sockets can still use the original
interface. Closing the last tunnel descriptor releases the adapter and removes its
routes. Windows host routing supports one active Lunaria tunnel and does not
support Android per-application inclusion or exclusion lists. The host tunnel is
disabled unless explicitly enabled for the launch.

Release builds use `-O3`, `-DNDEBUG` and LTO; dynarmic is built separately in Release with IPO and without `-march=native`.

**Contributions and reproducible reports are welcome.** Please include the title, engine version, guest ABI, last working screen, logs and, if possible, a captured frame.

Licensed under the [Mozilla Public License 2.0](LICENSE). Project Lunaria © 2026 Yuichiro Nakada.

### Third-party code

TLS and X.509 are provided by [Mbed TLS](src/thirdparty/mbedtls) 3.6 (Apache-2.0, `src/thirdparty/mbedtls/LICENSE`) behind `src/thirdparty/luna_ossl`, a thin OpenSSL-shaped layer; OpenSSL is not used, built or shipped.
