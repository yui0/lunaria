# Lunaria

### AndroidとiOSのゲームを、いつものPCで。

[![License: MPL 2.0](https://img.shields.io/badge/license-MPL--2.0-5b5bd6.svg)](LICENSE)
[![Release](https://img.shields.io/github/v/release/yui0/lunaria?color=20232a)](https://github.com/yui0/lunaria/releases)
[![Hosts](https://img.shields.io/badge/host-Linux%20%7C%20macOS%20%7C%20Windows-20232a.svg)](#開発状況)
[![Guests](https://img.shields.io/badge/guest-ARM32%20%7C%20ARM64-20232a.svg)](#仕組み)
[![Sponsor](https://img.shields.io/badge/sponsor-%E2%99%A5-ea4aaa.svg)](https://github.com/sponsors/yui0)

[ギャラリー](#ギャラリー) · [インストール](#インストール) · [使い方](#使い方) · [互換性](COMPATIBILITY.md) · [English](README.md)

<p align="center">
  <img src="shots/cross-worlds-lighthouse.png" width="100%" alt="二ノ国：Cross Worlds：夕暮れの灯台のそばを走る主人公とHUD">
</p>

<p align="center">
  <img src="shots/madoka-exedra-bow.png" width="49%" alt="まどか☆マギカ Magia Exedra：光る弓を引くまどか">
  <img src="shots/genshin-glide-coast.png" width="49%" alt="原神：緑の海岸へ滑空する蛍">
</p>

<p align="center"><sub>二ノ国：Cross Worlds · まどか☆マギカ Magia Exedra · 原神（Linuxで実行）</sub></p>

Lunariaは、AndroidとiOSのパッケージをPCのウィンドウで動かします。OSイメージも実機も、アプリの改変もいりません。

- **元のファイルをそのまま開く：** `.apk`、`.apkm`、`.xapk`、`.apks`、`.aab`、`.ipa`
- **一度入れればすぐ起動：** ランチャーやデスクトップのショートカットから
- **キーボードとマウス：** キー配置、マクロ、操作の記録と再生
- **複数アカウント：** プロファイルごとにデータを分離
- **右クリックで調整：** 解像度、音声、グラフィックスAPI、性能HUD

> [!IMPORTANT]
> **実験的なソフトウェアです。** 遊べるゲームもあれば、メニューやダウンロードで止まるものもあります。詳しくは[互換性一覧](COMPATIBILITY.md)（英語）へ。

## ギャラリー

すべてLunariaの実際の画面です。ゲーム名の下は、確認できた到達点です。

### 二ノ国：Cross Worlds

ログイン、ボイス付きムービー、フィールドのプレイ。

<p align="center">
  <img src="shots/cross-worlds-heroes.png" width="49%" alt="青空の下に集まった5人の主人公">
  <img src="shots/cross-worlds-battlefield.png" width="49%" alt="水晶の床に立つレベル32の主人公とHUD">
</p>

<p align="center">
  <img src="shots/cross-worlds-gatling.png" width="49%" alt="炎の中で巨大なガトリングを構える赤髪のヒロイン">
  <img src="shots/cross-worlds-portal.png" width="49%" alt="黄金の広間に開く青いポータル">
</p>

<p align="center">
  <img src="shots/cross-worlds-evermore.png" width="49%" alt="クロエとエスタバニアに到着した場面">
  <img src="shots/cross-worlds-chloe.png" width="49%" alt="紅葉の中で話すクロエ">
</p>

### まどか☆マギカ Magia Exedra

オープニング、3Dフィールド、リザルト画面までのバトル。

<p align="center">
  <img src="shots/madoka-exedra-opening.png" width="49%" alt="黄金の空の下で手を取り合うまどかとほむら">
  <img src="shots/madoka-exedra-homura-shield.png" width="49%" alt="盾を構えるほむらのスキルカットイン">
</p>

<p align="center">
  <img src="shots/madoka-exedra-homura.png" width="49%" alt="紫の光に照らされたほむら">
  <img src="shots/madoka-exedra-result.png" width="49%" alt="リザルト画面のまどか">
</p>

### 原神

モンドを探索。滑空、水泳、ストーリーも動きます。フィールドは検証用PCで約18〜22 fps。

<p align="center">
  <img src="shots/genshin-mondstadt-night.png" width="49%" alt="夜のモンド城の風車のそばを滑空する蛍">
  <img src="shots/genshin-wings.png" width="49%" alt="青空に風の翼を広げた蛍">
</p>

<p align="center">
  <img src="shots/genshin-prologue.png" width="49%" alt="赤く光る結晶のそばの蛍とパイモン">
  <img src="shots/genshin-lisa-obtained.png" width="49%" alt="新キャラクター獲得画面のリサ">
</p>

<p align="center">
  <img src="shots/genshin-lakeshore.png" width="49%" alt="秋の木々に囲まれた湖畔に立つ蛍">
  <img src="shots/genshin-jean.png" width="49%" alt="図書館のジンとリサ">
</p>

### そのほかのゲーム

<table>
  <tr>
    <td align="center" width="33%"><img src="shots/no-mans-sky-mining-beam.png" alt="赤い宇宙服の探検家が異星の平原で採掘ビームを撃つ"><br><sub><b>No Man's Sky</b><br>プレイ可能（非公式移植版）</sub></td>
    <td align="center" width="33%"><img src="shots/blue-archive-battle-complete.png" alt="Battle Complete画面に並ぶ3人の生徒"><br><sub><b>ブルーアーカイブ</b><br>ストーリー、バトル1回クリア</sub></td>
    <td align="center" width="33%"><img src="shots/dungeon-slasher-combat.png" alt="レンガの地下で敵を斬る主人公"><br><sub><b>Dungeon Slasher</b><br>ロビー、戦闘</sub></td>
  </tr>
  <tr>
    <td align="center" width="33%"><img src="shots/ender-lilies-awakening.png" alt="石の祭壇で光に包まれて目覚めるリリィ"><br><sub><b>エンダーリリーズ</b><br>冒頭のエリア</sub></td>
    <td align="center" width="33%"><img src="shots/scourgebringer-gate.png" alt="遺跡の部屋にそびえる青い結晶"><br><sub><b>スカージブリンガー</b><br>プロローグ、最初の部屋</sub></td>
    <td align="center" width="33%"><img src="shots/vohenn-moonlit-voyage.png" alt="月夜の船に立つ白髪の主人公のドット絵"><br><sub><b>Vohenn</b><br>イントロ、チュートリアル</sub></td>
  </tr>
  <tr>
    <td align="center" width="33%"><img src="shots/where-winds-meet-character-creation.png" alt="三日月を背にした黒と赤と金の衣装のヒロイン"><br><sub><b>燕雲十六声</b><br>キャラクター作成</sub></td>
    <td align="center" width="33%"><img src="shots/alchemia-story-title.png" alt="キャラクターが勢ぞろいしたタイトル画面"><br><sub><b>アルケミアストーリー</b><br>ストーリー、キャラクター作成</sub></td>
    <td align="center" width="33%"><img src="shots/another-eden-dialogue.png" alt="部屋で話すアルド"><br><sub><b>アナザーエデン</b><br>ストーリー</sub></td>
  </tr>
  <tr>
    <td align="center" width="33%"><img src="shots/royal-revolt-2-tutorial.png" alt="最初のステージに立つ王冠の主人公"><br><sub><b>Royal Revolt 2</b><br>チュートリアル</sub></td>
    <td align="center" width="33%"><img src="shots/layton-brothers-dialogue.png" alt="廊下で話す2人の刑事"><br><sub><b>レイトン ブラザーズ</b><br>ストーリー</sub></td>
    <td align="center" width="33%"><img src="shots/black-clover-gameplay.png" alt="赤い森で敵と戦うアスタ"><br><sub><b>Black Clover: Asta Fight</b><br>ゲームプレイ</sub></td>
  </tr>
</table>

<details>
<summary>もっと見る</summary>

<table>
  <tr>
    <td align="center" width="25%"><img src="shots/dokkan-battle-title.png" alt="ドラゴンボールZ ドッカンバトルのタイトル画面"><br><sub><b>ドッカンバトル</b><br>タイトル</sub></td>
    <td align="center" width="25%"><img src="shots/shironeko-life-or-love.png" alt="イベント「Life or Love」のイラスト"><br><sub><b>白猫プロジェクト</b><br>最初のステージ</sub></td>
    <td align="center" width="25%"><img src="shots/gakumas-setup.png" alt="初回セットアップ中のタイトル画面"><br><sub><b>学園アイドルマスター</b><br>初回ダウンロード</sub></td>
    <td align="center" width="25%"><img src="shots/tsum-tsum-title.png" alt="タイトル画面"><br><sub><b>ツムツム</b><br>タイトル</sub></td>
  </tr>
</table>

<table>
  <tr>
    <td align="center" width="33%"><img src="shots/maple-story-m-sia-download.png" alt="ダウンロード中に表示されるシア"><br><sub><b>メイプルストーリーM</b><br>ダウンロード中</sub></td>
    <td align="center" width="33%"><img src="shots/disney-magic-kingdoms-loading.png" alt="読み込み画面のミニーとミッキー"><br><sub><b>ディズニー マジックキングダムズ</b><br>読み込み</sub></td>
    <td align="center" width="33%"><img src="shots/kingdoms-lords-village.png" alt="主人公を迎えるリサ"><br><sub><b>Kingdoms &amp; Lords</b><br>村</sub></td>
  </tr>
  <tr>
    <td align="center" width="33%"><img src="shots/kikyu-title.png" alt="三日月の下のドット絵のヒロイン"><br><sub><b><a href="https://github.com/yui0/Kikyu">気球！エアロノート</a></b><br>タイトル</sub></td>
    <td align="center" width="33%"><img src="shots/between-two-worlds.png" alt="メインメニュー"><br><sub><b>Between Two Worlds</b><br>ARMv7版はプレイ可能</sub></td>
    <td align="center" width="33%"><img src="shots/trickcal-server-loading.jpg" alt="サーバー構成の読み込み画面"><br><sub><b>Trickcal Chibi+Go</b><br>読み込み</sub></td>
  </tr>
</table>

</details>

### iOS

**ソニック4 エピソードI**、**Ms. PAC-MAN**、**Temple Run 2**をIPAから起動。Linux版のみ対応。

<p align="center">
  <img src="shots/sonic-4-splash-hill.png" width="58%" alt="スプラッシュヒルを進むソニック">
  <img src="shots/ms-pac-man-stage-1.png" width="18%" alt="Ms. PAC-MANのステージ1">
  <img src="shots/temple-run-2-run.png" width="18%" alt="Temple Run 2：雲の上の石橋へ走る主人公">
</p>

### アプリ

**TVer**は番組本編を、**LINE**はニュースや公式アカウントのメッセージを表示できます。

<p align="center">
  <img src="shots/tver-episode-54-doorway.png" width="23%" alt="TVer：薬屋のひとりごと第54話を再生中">
  <img src="shots/tver-series-episode-1.png" width="23%" alt="TVer：第1話を再生中のシリーズページ">
  <img src="shots/line-news-feed.png" width="23%" alt="LINEのレシピ記事一覧">
</p>

## インストール

**Linux・macOS**

```bash
curl -fsSL https://raw.githubusercontent.com/yui0/lunaria/master/install.sh | bash
```

`~/.local/bin`に`lunaria`コマンドが入ります。macOSでは`~/Applications`に`Lunaria.app`も入ります。

**Windows（x86_64）**

[Releases](https://github.com/yui0/lunaria/releases)からZIPをダウンロードして展開し、パッケージを`lunaria.exe`にドラッグします。

<details>
<summary>バージョン指定、システム全体への導入、アンインストール</summary>

```bash
URL=https://raw.githubusercontent.com/yui0/lunaria/master/install.sh
curl -fsSL $URL | bash -s -- --version 2026.12.12
curl -fsSL $URL | sudo bash -s -- --prefix /usr/local
curl -fsSL $URL | bash -s -- --uninstall      # lunaria.confとアプリデータは残ります
```

</details>

自分でビルドする場合は[ソースからビルド](#ソースからビルド)へ。

## 使い方

```bash
lunaria                 # ランチャーを開き、パッケージをドロップ
lunaria game.xapk       # パッケージを直接起動
lunaria --install game.xapk   # インストール。以後このファイルは不要
lunaria com.example.game      # インストール済みアプリをパッケージ名で起動
```

<p align="center">
  <img src="shots/launcher.png" width="48%" alt="Lunariaのランチャー。インストール済みゲームのアイコン、ドロップ先、APKPure検索">
  <img src="shots/host-menu.png" width="48%" alt="ゲーム中の右クリックメニュー。キーボード操作のサブメニューを表示">
</p>

<p align="center"><sub>ランチャー · 右クリックメニュー</sub></p>

| やりたいこと | 方法 |
|---|---|
| 解像度、DPI、音声、言語、RAM、グラフィックスAPIを変える | ゲーム画面を右クリック。設定はアプリごとに保存され、一部は再起動後に反映されます。 |
| 枠なしの全画面にする | **F11**または**Alt+Enter**、右クリック →**Display → Enter Full Screen**、または`lunaria --fullscreen game.xapk` |
| スクリーンショットを撮る | **F12**。`~/Pictures`に保存されます |
| FPS、CPU、GPU、メモリを表示する | 右クリック → **Display → Performance HUD** |
| アプリを探してダウンロードする | ランチャーの*Find an app on APKPure*に名前を入力。開く前にパッケージIDを確認してください。 |
| ファイルなしでアプリを起動する | `--install`、ランチャー（ファイルを選んで**Install**）、Google Playのどれかでインストール。ランチャーにアイコンが出ます。 |
| 前に使ったファイルを開く | ランチャーの*Recent files*でクリック。前回のプロファイルで起動します。 |
| 別のアカウントを使う | `lunaria --profile account2 game.xapk`。起動時に選ぶなら`--choose-profile` |

<details>
<summary>そのほかの操作</summary>

| やりたいこと | 方法 |
|---|---|
| アンインストール、プロファイル選択、ショートカット作成 | ランチャーのアイコンを右クリックするか**⋯**を押す。ショートカットの作成先は、Linuxではアプリケーションメニュー、Windowsではデスクトップとスタートメニュー、macOSでは`~/Applications/Lunaria Apps`です。 |
| ターミナルからアプリを管理する | `lunaria --list-installed`、`--create-shortcut PACKAGE`、`--uninstall PACKAGE`（データは残ります。消すには`--delete-data`を追加） |
| 別の端末として動かす | `lunaria --device pixel7 game.xapk`。一覧は`--list-devices` |
| アプリデータの保存先を変える | `lunaria --data-root /mnt/games game.xapk` |
| ABIを選ぶ | `LUNARIA_ARCH=arm64-v8a lunaria game.apk` |

</details>

アプリデータと`lunaria.conf`は、Lunariaを起動したディレクトリに置かれます。設定を固定するには、[`lunaria.conf.sample`](lunaria.conf.sample)を`lunaria.conf`にコピーして編集します。優先順位は、コマンドラインオプション、環境変数、設定ファイルの順です。

### キーボードとマウス

右クリック → **Input → Keyboard Controls**で配置を選びます。起動時にも指定できます。

```bash
LUNARIA_KEYMAP=genshin lunaria genshin.xapk        # crossworldsも選べます
```

| キー | 操作 |
|---|---|
| **WASD** | 移動 |
| **F** | 攻撃 |
| **E Q 1 2 3** | スキル、キャラクター切り替え |
| **Space / Shift** | ジャンプ、ダッシュ、回避 |
| **左ドラッグ** | カメラ |
| **Ctrl + スクロール** | ピンチ |
| **F9 / F10** | 操作を記録／最新の記録を再生 |

<details>
<summary>キー配置を自作する</summary>

`keymaps/`のファイルをコピーして編集し、`LUNARIA_KEYMAP=/path/to/my.conf`を指定します。

```text
stick 0.15625 0.764 0.18        # スティックの中心（x y）と半径。WASDで操作
walk CTRL 0.04                  # 押している間だけ半径を小さくする
button SPACE 0.922 0.665        # キー → タッチ位置
button F 0.10 0.20 0.30 0.40    # 1キーで同時タッチ（最大4点）
button G 0.70 0.70 repeat=100 hold=20   # 押している間、100 msごとに20 msタップ
macro Z 0.5,0.5|0.6,0.6/40 @100 0.9,0.9 # タップ、|同時、/押す時間ms、@待ち時間ms
macro X 0.1,0.1 loop            # 押している間くり返す
```

座標は画面全体を0〜1で表し、半径は短辺が基準です。ボタンとマクロは各8個まで、キーは`A–Z`、`0–9`、`SPACE`、`SHIFT`、`CTRL`を使えます。

</details>

### Googleサービス

ほとんどのアプリは設定不要です。Google Playサービスが必要なアプリでは、右クリック → **Google services**から自分で用意した正規パッケージを入れてログインし、アプリを再起動します。ログイン環境はほかのアプリでも使えます。

LunariaにGoogleのソフトウェアは含まれません。Google Playの課金は使えません。

## 開発状況

Lunariaは研究段階のソフトウェアです。未対応のAPI、タイトル固有の不具合、互換性のない変更があります。

| ホスト | 動かせるもの |
|---|---|
| **Linux** x86_64 / aarch64 | Android・iOSのパッケージ |
| **macOS** Apple Silicon / Intel | Androidのパッケージ |
| **Windows** x86_64 | Androidのパッケージ |

## 仕組み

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

- **CPU：** [dynarmic](https://github.com/merryhime/dynarmic)がARMコードを変換します。ARM64のスレッドは標準で2つのホストスレッド上で動き（`LUNARIA_A64_ENGINES`）、Linuxと同様の公平な方式で切り替わります。
- **グラフィックス：** OpenGL ESとVulkanの呼び出しをホストのドライバーへ渡します。iOSのOpenGL ES 1とMetalは、ホストのOpenGL ESに変換します。
- **Java：** `classes*.dex`を`src/dvm/`のインタプリタで実行します。Androidの画面部品と文字はホスト側で描画します。
- **動画：** Linuxでは、FFmpegでHEVCを再生できない場合に、同梱のcats-codecを自動で使います。H.264にはOpenH264を利用できます。FFmpegベースのデコーダーを追加すると、VP9、MPEG-4とH.264の全プロファイルにも対応します。
- **WebView：** インストール済みのChrome／Chromium、または同梱の[luna-browser](luna-browser/)で表示します。

## ソースからビルド

<details>
<summary><strong>Linux</strong>（Ubuntu／Debian）</summary>

```bash
sudo apt install build-essential nasm cmake clang lld pkg-config \
  libboost-dev libglfw3-dev libwayland-dev libegl1-mesa-dev libgles2-mesa-dev libvulkan-dev \
  libasound2-dev libbsd-dev libunwind-dev zlib1g-dev libplist-dev libglib2.0-dev \
  curl zip unzip bzip2 xz-utils

make x86_64 -j"$(nproc)"      # ARM64ホストでは make arm64-v8a
./lunaria game.apk
```

OpenH264とAndroidフレームワークのリソースは自動でダウンロードされます。Android NDKが見つからなければ、必要な部分も取得します。

必要に応じて：

```bash
make fetch-video              # HEVC、VP9、MPEG-4、H.264全プロファイルのデコーダー
make cats-decoder             # FFmpeg不要のデコーダー（LUNARIA_MEDIA_DECODER=cats で使用）
make luna-browser             # ChromeなしでWebViewを使う
make dist                     # .tar.gzを作成
```

</details>

<details>
<summary><strong>macOS</strong></summary>

```bash
make                          # ANGLE、MoltenVK、OpenH264も取得
make dist-mac                 # Lunaria.appと.tar.gzを作成
```

</details>

<details>
<summary><strong>Windows</strong>（MSYS2 UCRT64、またはLinuxからクロスビルド）</summary>

`ANDROID_HOME`と`ANDROID_NDK_HOME`にAndroid SDKとNDKの場所を設定してから：

```bash
pacman -S --needed git make zip unzip bzip2 \
  mingw-w64-ucrt-x86_64-{gcc,cmake,ninja,pkgconf,boost,glfw,angleproject,zlib,libgnurx,vulkan-headers}
make -j4 dist CC=gcc CXX=g++ DYNARMIC_JOBS=4
```

Linuxからは`make -j4 dist-cross-win`を実行します。UCRT版MinGWまたはllvm-mingw、CMake、Ninja、curl、zip、bzip2、zstd対応のtarが必要です。

</details>

## トラブルシューティング

| 症状 | 対処 |
|---|---|
| 黒い画面、起動が止まる | split APKとOBBがそろっているか確認し、下のコマンドでログを取ります。 |
| 「project file not found」 | ゲームのOBBを、元の名前のままAPKと同じ場所に置きます。 |
| 描画が遅い | llvmpipeではなくGPUのドライバーが使われているか確認します。ARM64のゲームでは`LUNARIA_A64_ENGINES=4`も試せます。1つ増やすごとにRAMを約0.45 GB使います。 |
| 起動ムービーが再生されない | OpenH264が対応するのはH.264 Baselineのみです。Linuxでソースからビルドした場合は`make fetch-video`を実行します。 |
| 自動クリックが効かない | `xdotool`のクリックは使えません。`LUNARIA_TOUCH_TEST`か`LUNARIA_TOUCH_FIFO`を使います。 |

```bash
LUNARIA_TRACE_EXC=1 LUNARIA_DUMP_LAST_SVC=1 lunaria game.apk 2>&1 | tee lunaria.log
```

<details>
<summary><strong>環境変数</strong></summary>

端末、画面、パッケージ、WebViewの詳しい設定は[`lunaria.conf.sample`](lunaria.conf.sample)にあります。

| 変数 | 既定値 | 用途 |
|---|---|---|
| `LUNARIA_ARCH` | 自動 | `armeabi-v7a`または`arm64-v8a` |
| `LUNARIA_WIDTH` / `LUNARIA_HEIGHT` | 端末プロファイルによる | ウィンドウの大きさ（ピクセル） |
| `LUNARIA_SCALE` | オフ | 端末本来の画面サイズに対する倍率（`0.5`で半分） |
| `LUNARIA_REFRESH_HZ` | `60` | アプリに伝える画面の更新頻度（30〜240） |
| `LUNARIA_DEVICE` | `desktop`（Pixel 6） | 端末プロファイル |
| `LUNARIA_DATA_ROOT` | 起動ディレクトリ | アプリデータの保存先 |
| `LUNARIA_CACHE_DIR` | `cache/packages/` | 展開したパッケージのキャッシュ |
| `LUNARIA_KEYMAP` | オフ | `genshin`、`crossworlds`、またはファイルのパス |
| `LUNARIA_VULKAN` | 使用可能ならオン | `0`でOpenGL ESのみ |
| `LUNARIA_WEB_ENGINE` | `auto` | `chrome`、`luna`、`off` |
| `LUNARIA_NET` | オン | `0`で通信をすべて遮断 |
| `LUNARIA_HUD` | オフ | `1`で性能HUDを表示 |
| `LUNARIA_MEM_TOTAL_MB` | `6144` | アプリに伝えるRAM容量 |
| `LUNARIA_A64_ENGINES` | `2` | ARM64コードを動かすホストスレッド数（1〜8） |
| `LUNARIA_A64_CODE_CACHE_MB` | `128` | エンジンごとの変換済みコードのキャッシュ |
| `LUNARIA_THP` | `0` | Linux：`1`でTransparent Huge Pagesを許可（RAM使用量が増えます） |
| `LUNARIA_PBUFFER` | 自動 | `1`でウィンドウなしで実行 |
| `LUNARIA_MAX_FRAMES` | 無制限 | *N*フレームで終了 |
| `LUNARIA_TOUCH_TEST` | オフ | タップを入力：`x,y[;x,y…]`（％）または`640px,606px` |
| `LUNARIA_TOUCH_FIFO` | オフ | タップ、ドラッグ、キー、文字、`shot`を受け付けるパイプ |
| `LUNARIA_SCREENSHOT_EVERY` | オフ | *N*フレームごとに`LUNARIA_DUMP_DIR`（`/tmp`）へ保存 |
| `LUNARIA_DUMP_FRAME` | オフ | `0,60,120`のように指定したフレームを保存 |
| `LUNARIA_TRACE_SVC` / `LUNARIA_TRACE_MEDIA` | オフ | システムコール／メディア再生のログ |

</details>

<details>
<summary><strong>WindowsでVPNアプリを使う</strong></summary>

Androidの`VpnService`を使うアプリは、Windowsに実際のトンネルを作れます。公式のx86-64版`wintun.dll`を`runtime/`に置き、管理者権限のPowerShellから起動します。

```powershell
$env:LUNARIA_HOST_VPN = '1'
.\lunaria.exe app.apk
```

経路はアプリが決めるため、トンネルを閉じるまでPC全体の通信が切り替わることがあります。同時に使えるトンネルは1つで、アプリごとの振り分けには対応しません。

</details>

## 不具合報告

不具合の報告を歓迎します。タイトルとバージョン、ABI、最後に動いた画面、`lunaria.log`、あればスクリーンショットを添えてください。

## ライセンス

[Mozilla Public License 2.0](LICENSE)。Project Lunaria © 2026 Yuichiro Nakada.

TLSには[Mbed TLS](src/thirdparty/mbedtls) 3.6（Apache-2.0）を使用しています。掲載したゲームやアプリの権利は各権利者に帰属し、Lunariaには含まれません。
