# Lunaria compatibility

[Back to Lunaria](README.md)

Results describe **what was actually observed** on particular builds and machines, not a guarantee. Details and launch notes are in [PROGRESS.md](PROGRESS.md).

## iOS

iOS packages run through a host-side user-space layer: a Mach-O loader, Objective-C/Foundation, UIKit, OpenGL ES 1 and audio. No iOS system image is involved.

| Title | Engine / ABI | Current result |
|---|---|---|
| **Ms. PAC-MAN 4.1.2** | OpenGL ES 1 · ARMv7 IPA | Stage 1 renders and responds to swipes. Eating dots increases the score. [Gameplay screenshot](shots/ms-pac-man-stage-1.png) |

## Android

| Title | Engine / ABI | Current result |
|---|---|---|
| **MapleStory M 2.460.5325** | Unity IL2CPP · AArch64 XAPK | NEXON splash, character-introduction screens and the background data download render from the unmodified XAPK; the 11,179 MB download was still in progress. Gameplay not yet reached. [Screenshots](shots/maple-story-m-sia-download.png) |
| **Blue Archive 1.75** | Unity · AArch64 XAPK | Character-introduction, street and classroom story scenes and Arona dialogue with the game's AUTO / MENU controls render. Gameplay unverified. [Dialogue screenshot](shots/blue-archive-arona-dialogue.png) |
| **Shironeko Project 5.62.0** | Unity 2022.3 IL2CPP · ARM32 XAPK | Title, data download, START, prologue and first 3D stage; taps work. No GMS, so Firebase is unavailable. |
| **TumuTumu 12.11.0** | Cocos2dx + LIAPP v5 · AArch64 XAPK | Packed Application and native libraries start; title, terms WebView and LINE login page render. Idles after the first title tap; not playable. |
| **WhatsApp 2.26.39.74** | Java / dex Android UI · AArch64 XAPK | EULA and phone-number registration (+81 / 日本) render; about 1.4 s startup after indexing the APK once. Account creation untested. |
| **Ni no Kuni: Cross Worlds** | Unreal Engine 4 · AArch64 XAPK | Linux: login, server and character selection, village, dialogue, voiced cutscenes, field gameplay; SharedPreferences persist. |
| **Magia Exedra 3.24.5** | Unity IL2CPP (CRIWARE, SPARKGEAR) · AArch64 | Title, first asset download, opening movie, 3D field and battle scenes render; taps work. Reaches the [post-battle Result screen](shots/madoka-exedra-result.png) with 22 player XP earned. |
| **Where Winds Meet** | NetEase Messiah · AArch64 XAPK | Title with resource download, Japanese news, login choice (NetEase / Google / Guest), consent and guide screens, character creation. Gameplay not yet reached; startup videos need Main/High H.264. |
| **Gakuen Idolmaster 3.5.3** | Unity 6000.0 IL2CPP (Vulkan, CRI) · AArch64 XAPK | Setup and consent screens render; the first asset download from the game CDN starts (~806 MB observed). |
| **Blade & Soul Masia** | Unreal Engine 5 · AArch64 APKS | Opening video completes, title screen appears, accepting the additional-patch prompt starts the download. |
| **Genshin Impact 7.2.0** | Unity IL2CPP · AArch64 XAPK | Open world on Linux (prologue, Mondstadt, gliding). Login, server and audio settings survive restart; keyboard movement works; about 18–22 fps in the field and 30 fps in menus on one test host. Account WebView opens; Play billing unsupported. |
| **Royal Revolt 2** | Android game · ABI not recorded | Storybook intro and the first tutorial stage render, Japanese tutorial text included. |
| **Alchemia Story 1.0.154** | Unity IL2CPP · AArch64 APK | Title, Japanese story scenes (landscape and portrait), character-creation room (2026-10-09). |
| **Kikyu! Aeronaut** | native `armeabi` · ARM32 APK (2013) | Title screen draws and waits for Return. |
| **Layton Brothers: Mystery Room** | Java / dex Android UI (2013) | Title screen and dialogue scenes render through the Android view layer. |
| **Between Two Worlds** | Unity 2023 IL2CPP · ARMv7 / AArch64 | ARMv7: playable, reaches the main story scene. AArch64: main menu, recent checks reach language selection at about 70 fps. |
| **FPSMobile** | Unreal Engine 4 · ARMv7 | FirstPersonExampleMap renders; 16,000+ swaps. |
| **UnitySampleGame** | Unity · ARMv7 | Start opens the 3D gameplay scene. |
| **TIME LOCKER** | Unity · ARMv7 | Reaches the portrait tutorial gameplay scene. |
| **Black Clover: Asta Fight** | Unity IL2CPP · AArch64 XAPK | Base + split load; title, stage selection and gameplay render headlessly. |
| **Blade & Soul Revolution** | Unreal Engine 4 · AArch64 | Boots to the game's own dialog; without a patch-server route it asks to reconnect. |
| **Trickcal Chibi+Go 1.6.1** | Unity 6000.3 IL2CPP · ARMv7 XAPK | Terms Activity and server-configuration loading; gameplay unverified. |
| **Disney Magic Kingdoms 12.1.1c** | Unity · ARMv7 XAPK | Content-verification screen draws; pauses asking its servers for an update. |
| **Kingdoms & Lords** | Gameloft village builder | Island village, resource counters and dialogue render. |
| **TVer 6.40.0 / 7.4.1** | Java / dex Android UI | Welcome, home feed with playing tiles, episode details and main-feature playback. 7.4.1 is the current test build; playback profiling drove Compose Canvas and RenderNode replay fixes. |
| **LINE 15.15.1** | Java / dex Android UI | Welcome, phone-number registration and country selection (CollapsingToolbar + RecyclerView); scroll, Back and edge-swipe work. News feed and official-account messages render. |
| **APKPure 3.20.8002** | Java / dex Android UI | Store, recommendations, details and download manager render; download progress observed, completed install unverified. |
| **Minecraft Bedrock add-on manager** | Flutter (dex + Skia) · ARM32/ARM64 APK | Startup, START, add-on list and detail WebView; Back returns to the list. The detail CDN answers 404, so add-on content does not load. |
| **Another Eden** | Native · ARMv7 XAPK | Existing-account load and in-game dialogue screens render. |
| **Daggerfall Unity** | Unity Mono · ARMv7 | Mono starts; rendering not yet working. |

<details>
<summary><strong>Run the open-source test titles</strong></summary>

**FPSMobile** (Unreal Engine 4) — [Abhishrut/UnrealEngineAndroidSamples](https://github.com/Abhishrut/UnrealEngineAndroidSamples). Put both files in `test/`; a same-directory OBB is found automatically.

```bash
curl -L -o test/FPSMobile-armv7.apk \
  "https://raw.githubusercontent.com/Abhishrut/UnrealEngineAndroidSamples/main/FPSMobile-armv7.apk"
curl -L -o test/main.1.com.YourCompany.FPSMobile.obb \
  "https://raw.githubusercontent.com/Abhishrut/UnrealEngineAndroidSamples/main/main.1.com.YourCompany.FPSMobile.obb"
LUNARIA_ARCH=armeabi-v7a ./lunaria test/FPSMobile-armv7.apk
```

**Between Two Worlds** (Unity 2023 IL2CPP) — [ShutovKS/Between-two-worlds](https://github.com/ShutovKS/Between-two-worlds/releases/tag/1.0.5). The release `.apk` is really an App Bundle; Lunaria reads it directly.

```bash
make fetch-btw
LUNARIA_ARCH=armeabi-v7a ./lunaria test/btw-android.apk
LUNARIA_ARCH=arm64-v8a  ./lunaria test/btw-android.apk
```

**Daggerfall Unity** (Unity Mono) — [Vwing/daggerfall-unity-android](https://github.com/Vwing/daggerfall-unity-android/releases/tag/v1.1.1.8)

```bash
make fetch-libunity
./lunaria test/dfu-mono-32bit.apk
```

</details>
