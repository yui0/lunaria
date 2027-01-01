#!/usr/bin/env bash
# _make-release.sh — GitHub Actions の代替ローカルリリーススクリプト (lunaria 用)
# 使い方:
#   ./_make-release.sh [OPTIONS] [TAG]     # TAGを指定 (省略時は YYYY.M.D)
#   ./_make-release.sh                     # Linux ネイティブ + Linux 対向アーキ (aarch64 ⇄ x86_64) クロス
#   ./_make-release.sh --native-only       # Linux ネイティブのみ (対向アーキのクロスをしない)
#   JOBS=1 ./_make-release.sh --native-only --no-upload  # 直列でビルドしてエラーを確認
#   bash _make-release.sh                  # clone 直後で Permission denied のとき (chmod +x でも可)
#   ※ Orange Pi 等で panfork Mesa があると amd64 の libegl が multiarch 同居できない。
#     その場合は .deb を .cross-sysroot-amd64/ に展開してクロスリンクする。
#   ./_make-release.sh --windows           # + Windows (mingw クロス, .zip)
#   ./_make-release.sh --macos             # Linux + macOS (.tar.gz; Linux では クロスコンパイルで arm64 をビルド)
#   ./_make-release.sh --macos-intel       # + macOS Intel (x86_64) も作る (--macos と併用可。単独指定でも Intel のみ追加)
#   ./_make-release.sh --all-targets       # Linux + Windows + macOS (arm64 + Intel) すべて
#   ./_make-release.sh --push              # タグを自動的にリモートへプッシュ (確認省略)
#   ./_make-release.sh --no-upload         # ビルドのみ (GitHub Release を作らない)
#   ./_make-release.sh --no-framework      # runtime/framework-res (Android SDK Platform 31 のリソース) を導入しない
#                                          # 既定では scripts/install-framework.sh で導入し、成果物に同梱する
#   ./_make-release.sh --fresh             # 前回の続きを使わず、すべて最初からビルドする
#                                          # (既定では、ソースが同じ完成済みの成果物は再利用する)
#   ./_make-release.sh --sync-os           # リリース後に yui0/qBerryOS へアセットを同期
#
# ビルド成果物 (Makefile の `make dist` が作る。名前は lunaria-YYYY-MM-DD-<os>-<arch>.*):
#   lunaria-*-linux-aarch64.tar.gz / lunaria-*-linux-x86_64.tar.gz
#                            : Linux (同梱 lib/runtime/fonts 付き)。ホストが aarch64 なら
#                              x86_64 を gcc クロス (crossbuild-essential-amd64) で作る
#   lunaria-*-windows-x86_64.zip : Windows x86_64 UCRT (Linux から `make dist-cross-win`)
#   lunaria-*-macos-arm64.tar.gz : macOS Apple Silicon (.app バンドル同梱; Linux クロスは rcodesign で署名)
#   lunaria-*-macos-x86_64.tar.gz: macOS Intel (--macos-intel。Linux クロス専用)
#
# 注意: ツリー直下の lunaria / runtime/ / libdl.so / libpthread.so はビルドのたびに
#       消して作り直す (アーキ違いのビルド成果物が混ざらないようにするため)。
#       syslib-arm64/ は ARM64 ゲスト用でアーキ非依存のため両方で共用する。
#
# macOS について:
#   Linux は SDK・署名ツールを自動取得する。既存環境を使う場合の指定例。
#   SDKROOT=/path/to/MacOSX.sdk (macOS 13 以降)
#   MAC_DEPS=/path/to/.deps (任意。省略時は各アーキ用の依存をクロスビルド)
#   (Intel 用は MAC_DEPS_X64 / ANGLE_LIB_DIR_X64)
#   Intel (x86_64) の ANGLE は Electron 35 (darwin-x64) から自動取得する。差し替える場合は
#   ANGLE_LIB_DIR=/path/to/x64/angle (x86_64 版 libEGL.dylib / libGLESv2.dylib のあるディレクトリ)。
#   MAC_DEPS / SDKROOT を指定する場合、Intel 用は arm64 と別の依存を用意すること
#   (MAC_DEPS は Intel 時 .deps-cross-macos-x86_64 が既定)。SDK は共用できる。
#   MACOS_PKG=/path/to/archive を指定すると、作成済みの配布物を使う。
#
# 環境変数:
#   GITHUB_TOKEN        — Release 作成用 (未設定時は ~/.config/gh/hosts.yml から取得)
#   QBERRYOS_TOKEN      — --sync-os 用 (未設定時は GITHUB_TOKEN)
#   SYNC_REPO           — --sync-os の同期先 (default: yui0/qBerryOS)
#   SYNC_TAG_PREFIX     — 同期先でのタグ接頭辞 (default: lunaria-)  例: lunaria-2026.10.9
#   OPENH264_SO         — ネイティブのみのビルドで、runtime/ 外に置いた取得済みデコーダの絶対パス
#                         Linux は libopenh264.so、macOS は libopenh264.dylib
#   OPENH264_CACHE_DIR  — Linux 用 OpenH264 の保存先 (既定: ${XDG_CACHE_HOME:-$HOME/.cache}/lunaria/openh264)
#   WIN_DEPS 他         — scripts/dist-cross-win.sh が参照する変数をそのまま引き継ぐ
#
# `sh _make-release.sh` (dash 等) でも動くよう、bash でなければ付け替える。
# この分岐だけ POSIX にする（pipefail / [[ は bash 専用）。
if [ -z "${BASH_VERSION:-}" ]; then
  exec bash "$0" "$@"
fi
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
cd "$SCRIPT_DIR"

# ── 引数パース ─────────────────────────────────────────
BUILD_WINDOWS=false
BUILD_MACOS=false
BUILD_MACOS_INTEL=false
AUTO_PUSH=false
SYNC_OS=false
UPLOAD=true
LINUX_CROSS=true
INSTALL_FRAMEWORK=true
FRESH=false
while [[ $# -gt 0 ]]; do
  case "${1:-}" in
    --windows)       BUILD_WINDOWS=true ;;
    --macos)         BUILD_MACOS=true ;;
    --macos-intel)   BUILD_MACOS_INTEL=true ;;
    --all-targets)   BUILD_WINDOWS=true; BUILD_MACOS=true; BUILD_MACOS_INTEL=true ;;
    --push)          AUTO_PUSH=true ;;
    --sync-os)       SYNC_OS=true ;;
    --no-upload)     UPLOAD=false ;;
    --native-only)   LINUX_CROSS=false ;;
    --no-framework)  INSTALL_FRAMEWORK=false ;;
    --fresh)         FRESH=true ;;
    -h|--help)       sed -n '2,34p' "$0"; exit 0 ;;
    -*)              echo "不明なオプション: $1" >&2; exit 1 ;;
    *)               break ;;
  esac
  shift
done
TAG="${1:-}"   # 省略時は、再開するビルドのタグか今日の日付 (後段の「再開」で決める)
HOST_OS="$(uname -s)"
JOBS="${JOBS:-$(nproc 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 4)}"
export DYNARMIC_JOBS="${DYNARMIC_JOBS:-$JOBS}"

# ── カラー出力 ─────────────────────────────────────────
RED='\033[0;31m'; GREEN='\033[0;32m'; YELLOW='\033[1;33m'; CYAN='\033[0;36m'; NC='\033[0m'
info()    { echo -e "${CYAN}[INFO]${NC} $*"; }
success() { echo -e "${GREEN}[OK]${NC} $*"; }
warn()    { echo -e "${YELLOW}[WARN]${NC} $*"; }
die()     { echo -e "${RED}[ERROR]${NC} $*" >&2; exit 1; }

info "ホスト: $HOST_OS / $(uname -m)"
info "Windows ビルド: $BUILD_WINDOWS"
info "macOS ビルド:   $BUILD_MACOS"
info "自動プッシュ:   $AUTO_PUSH"
info "アップロード:   $UPLOAD"
info "qBerryOS 同期:  $SYNC_OS"

# ── ホスト / クロスのアーキ判定 ────────────────────────
HOST_ARCH="$(uname -m)"
CROSS_ARCH="" CROSS_TRIPLE="" APT_CROSS_ARCH=""
if [[ "$HOST_OS" == "Linux" ]]; then
  case "$HOST_ARCH" in
    x86_64)
      NATIVE_OPENH264=linux64
      CROSS_ARCH=aarch64; CROSS_TRIPLE=aarch64-linux-gnu; APT_CROSS_ARCH=arm64; CROSS_OPENH264=linux-arm64 ;;
    aarch64)
      NATIVE_OPENH264=linux-arm64
      CROSS_ARCH=x86_64;  CROSS_TRIPLE=x86_64-linux-gnu;  APT_CROSS_ARCH=amd64; CROSS_OPENH264=linux64 ;;
    *) die "未対応の Linux ホストアーキ: $HOST_ARCH (x86_64 / aarch64 のみ)" ;;
  esac
  [[ "$LINUX_CROSS" == "true" ]] && info "Linux クロス: $HOST_ARCH → $CROSS_ARCH ($CROSS_TRIPLE)"
fi

PKG=""
if [[ "$HOST_OS" == Linux && ( "$BUILD_MACOS" == true || "$BUILD_MACOS_INTEL" == true ) ]]; then
  if [[ "$BUILD_MACOS" == true ]]; then
    PKG="${MACOS_PKG:-${MACOS_DMG:-}}"
  fi
  if [[ -n "$PKG" ]]; then
    [[ -f "$PKG" ]] || die "macOS パッケージが見つかりません: $PKG"
    # dist-clean removes old archives in the source directory.
    saved_pkg=$(mktemp -d)
    trap 'rm -rf "$saved_pkg"' EXIT
    cp "$PKG" "$saved_pkg/"
    PKG="$saved_pkg/$(basename "$PKG")"
  else
    for path in scripts/dist-cross-macos.sh scripts/osxcross.cmake; do
      [[ -s "$SCRIPT_DIR/$path" ]] \
        || die "macOS クロスビルドに必要なファイルがありません: $SCRIPT_DIR/$path。公開用リポジトリにファイルを含め、ビルド先のチェックアウトを更新してください。"
    done
  fi
fi

# クロスアーキ用の -dev パッケージ (Makefile が -lglfw -lEGL -lGLESv2 -lasound -lbsd -lunwind -lssl -lz を使う)
CROSS_DEV_PKGS=(libglfw3-dev libegl-dev libgles-dev libasound2-dev libbsd-dev
                libunwind-dev zlib1g-dev libplist-dev libglib2.0-dev)
# libEGL/libGLESv2 の DT_NEEDED。-dev 依存の再帰取得が欠けることがあるので明示する。
CROSS_RUNTIME_PKGS=(libglvnd0 libegl1 libgles2)
# panfork 等のカスタム Mesa がある board では Multi-Arch:same の Mesa が
# 対向アーキと同居できない。その場合 deb を展開した sysroot でリンクする。
CROSS_SYSROOT=""
CROSS_LIB_FLAGS=""

# 対向アーキの .so をシステム multiarch か sysroot から探す
# name は "EGL" / "GLdispatch" など。versioned soname (libGLdispatch.so.0) も探す。
cross_lib_path() {
  local name="$1" p dir
  local dirs=("/usr/lib/$CROSS_TRIPLE" "/lib/$CROSS_TRIPLE")
  if [[ -n "${CROSS_SYSROOT:-}" ]]; then
    dirs+=("$CROSS_SYSROOT/usr/lib/$CROSS_TRIPLE" "$CROSS_SYSROOT/lib/$CROSS_TRIPLE")
  fi
  for dir in "${dirs[@]}"; do
    [[ -d "$dir" ]] || continue
    for p in "$dir/lib${name}.so" "$dir/lib${name}.so."*; do
      [[ -e "$p" ]] && { echo "$p"; return 0; }
    done
  done
  return 1
}

# iOS ホストコードのリンクとコンパイルには対向アーキの開発ファイルが必要。
cross_ios_deps_ready() {
  local root="${1:-}" libdir="${1:-}/usr/lib/$CROSS_TRIPLE"
  [[ -e "$libdir/libplist-2.0.so" && -e "$libdir/libglib-2.0.so" \
     && -f "$libdir/glib-2.0/include/glibconfig.h" \
     && -f "$root/usr/include/plist/plist.h" && -f "$root/usr/include/glib-2.0/glib.h" ]]
}

# クロスリンク時、共有ライブラリの DT_NEEDED (libGLdispatch 等) を解決する -L / -rpath-link
cross_link_flags() {
  local dirs=() d flags="" rpath_link=""
  if [[ -n "$CROSS_SYSROOT" ]]; then
    dirs+=(
      "$CROSS_SYSROOT/usr/lib/$CROSS_TRIPLE"
      "$CROSS_SYSROOT/lib/$CROSS_TRIPLE"
      "$CROSS_SYSROOT/usr/lib"
      "$CROSS_SYSROOT/lib"
    )
  fi
  dirs+=("/usr/lib/$CROSS_TRIPLE" "/lib/$CROSS_TRIPLE" "/usr/$CROSS_TRIPLE/lib")
  for d in "${dirs[@]}"; do
    [[ -d "$d" ]] || continue
    flags+=" -L$d"
    rpath_link+="${rpath_link:+:}$d"
  done
  [[ -n "$rpath_link" ]] && flags+=" -Wl,-rpath-link,$rpath_link"
  # trim leading space
  echo "${flags# }"
}

# apt で入れられない対向アーキ -dev を、deb 展開 sysroot で賄う
# (Orange Pi + panfork Mesa など: arm64 カスタム Mesa と amd64 標準 Mesa が同居不可)
setup_cross_sysroot() {
  local arch="$1"
  local sysroot="$SCRIPT_DIR/.cross-sysroot-$arch"
  local tmpdir pkgs pkg
  info "対向アーキ ($arch) を sysroot に展開します (multiarch 同居不可時のフォールバック)..."
  tmpdir="$(mktemp -d "${TMPDIR:-/tmp}/lunaria-cross-debs.XXXXXX")"
  # shellcheck disable=SC2064
  trap "rm -rf '$tmpdir'" RETURN
  rm -rf "$sysroot"
  mkdir -p "$sysroot"
  # 依存を再帰解決して download (インストールはしない → Mesa 衝突を回避)
  mapfile -t pkgs < <(
    apt-cache depends --recurse --no-recommends --no-suggests \
      --no-conflicts --no-breaks --no-replaces --no-enhances \
      "${CROSS_DEV_PKGS[@]/%/:$arch}" "${CROSS_RUNTIME_PKGS[@]/%/:$arch}" 2>/dev/null \
      | awk '/^[^[:space:]]/ { sub(/:.*$/, ""); print }' \
      | sed "s/\$/:$arch/" \
      | sort -u
  )
  # apt-cache が空振りしたときは最低限のパッケージ名だけ落とす
  if [[ ${#pkgs[@]} -eq 0 ]]; then
    pkgs=("${CROSS_DEV_PKGS[@]/%/:$arch}" "${CROSS_RUNTIME_PKGS[@]/%/:$arch}")
  fi
  (
    cd "$tmpdir"
    # 仮想パッケージ等で落ちる依存は飛ばす (リンクに不要なことが多い)
    for pkg in "${pkgs[@]}" "${CROSS_DEV_PKGS[@]/%/:$arch}" "${CROSS_RUNTIME_PKGS[@]/%/:$arch}"; do
      apt-get download "$pkg" 2>/dev/null || true
    done
    shopt -s nullglob
    set -- ./*.deb
    [[ -e "$1" ]] || die "対向アーキの .deb を download できませんでした"
    for deb in "$@"; do
      dpkg-deb -x "$deb" "$sysroot"
    done
  )
  # リンク用 .so の有無を確認 (glfw / EGL / GLESv2 は Mesa 衝突で欠ける典型。
  # GLdispatch は libEGL の DT_NEEDED — 欠けると undefined reference to __glDispatch*)
  CROSS_SYSROOT="$sysroot"
  for name in glfw EGL GLESv2 GLdispatch; do
    cross_lib_path "$name" >/dev/null \
      || die "sysroot に lib${name}.so がありません ($sysroot)。--native-only でクロスを省略できます"
  done
  cross_ios_deps_ready "$sysroot" \
    || die "sysroot に libplist-dev または libglib2.0-dev の対向アーキ用ファイルがありません ($sysroot)"
  CROSS_LIB_FLAGS="$(cross_link_flags)"
  success "クロス用 sysroot: $sysroot"
}

# 既存 sysroot に libglvnd (GLdispatch) だけ欠けている場合、その deb だけ足す
ensure_sysroot_glvnd() {
  local arch="$1" sysroot="$2" tmpdir pkg
  CROSS_SYSROOT="$sysroot"
  cross_lib_path GLdispatch >/dev/null && return 0
  info "sysroot に libGLdispatch が無いため libglvnd0:$arch を追加します..."
  tmpdir="$(mktemp -d "${TMPDIR:-/tmp}/lunaria-glvnd.XXXXXX")"
  # shellcheck disable=SC2064
  trap "rm -rf '$tmpdir'" RETURN
  (
    cd "$tmpdir"
    for pkg in "${CROSS_RUNTIME_PKGS[@]/%/:$arch}"; do
      apt-get download "$pkg" 2>/dev/null || true
    done
    shopt -s nullglob
    for deb in ./*.deb; do
      dpkg-deb -x "$deb" "$sysroot"
    done
  )
  cross_lib_path GLdispatch >/dev/null \
    || die "sysroot に libGLdispatch を追加できませんでした ($sysroot)。apt で libglvnd0:$arch が取れるか確認するか、--native-only でクロスを省略できます"
}

# ── ビルド依存パッケージ (Linux ホスト / apt) ─────────
# qfkey 版と同様、無ければ自動インストールする (Rust は不要)。
# Windows クロスには UCRT 対応 MinGW + ninja + zip、tar の zstd 展開 (依存取得用) が要る。
# Ubuntu apt の mingw-w64 (GCC 13) は -mcrtdll=ucrt 非対応なので使わず、後段で llvm-mingw を入れる。

# 依存関係が壊れた apt (python3 だけ消えた等) では、以後の apt-get install がすべて失敗する。
# 既存パッケージの削除を伴わない場合だけ自動修復し、伴う場合は手動に任せる。
repair_apt() {
  local sim
  sudo apt-get check &>/dev/null && return 0
  warn "apt の依存関係が壊れています。修復を試みます..."
  sudo apt-get update -qq || true
  if sim="$(LC_ALL=C sudo apt-get -s --fix-broken install 2>&1)" && ! grep -q '^Remv' <<<"$sim"; then
    sudo apt-get --fix-broken install -y && return 0
  else
    grep -E '^(Remv|E:)' <<<"$sim" >&2 || true
  fi
  warn "apt を自動修復できません。'sudo apt --fix-broken install' の内容 (特に削除対象) を確認して手動で修復してください。"
}

if [[ "$HOST_OS" == "Linux" ]] && command -v apt-get &>/dev/null; then
  repair_apt
  APT_PKGS=(
    build-essential nasm cmake ninja-build clang lld libclang-dev pkg-config
    libboost-dev libglfw3-dev libgles2-mesa-dev libegl1-mesa-dev
    libasound2-dev libbsd-dev libunwind-dev zlib1g-dev libvulkan-dev libplist-dev libglib2.0-dev
    libxcb1-dev libxcb-shm0-dev libxcb-randr0-dev
    curl jq zip unzip bzip2 xz-utils zstd git
  )
  # SPIRV-Tools の生成済みテーブルを同梱するため、Python 3 は不要。
  [[ "$LINUX_CROSS" == "true" ]] && APT_PKGS+=("crossbuild-essential-$APT_CROSS_ARCH")
  # macOS クロス用 (setup-macos-cross.sh が使う)。長いビルドの後で失敗しないよう先に揃える。
  if [[ ( "$BUILD_MACOS" == true || "$BUILD_MACOS_INTEL" == true ) && -z "$PKG" ]]; then
    command -v flex &>/dev/null  || APT_PKGS+=(flex)
    command -v bison &>/dev/null || APT_PKGS+=(bison)
    for c in llvm-ar llvm-ranlib llvm-objcopy llvm-objdump; do
      command -v "$c" &>/dev/null || { APT_PKGS+=(llvm); break; }
    done
  fi
  APT_MISSING=()
  for p in "${APT_PKGS[@]}"; do
    dpkg -s "$p" &>/dev/null || APT_MISSING+=("$p")
  done
  if [[ ${#APT_MISSING[@]} -gt 0 ]]; then
    info "不足パッケージをインストール中: ${APT_MISSING[*]}"
    sudo apt-get update -qq
    sudo apt-get install -y --no-install-recommends "${APT_MISSING[@]}"
  fi

  # Ubuntu apt MinGW lacks -mcrtdll=ucrt; install llvm-mingw (UCRT) when needed.
  # Host arch matters: aarch64 (Orange Pi 等) には *-ubuntu-22.04-aarch64 を入れる。
  # x86_64 用バイナリを PATH に置くと Exec format error で
  # "cross compiler failed to link a trivial program" になる。
  if [[ "$BUILD_WINDOWS" == "true" ]]; then
    _need_llvm_mingw=true
    if command -v x86_64-w64-mingw32-gcc &>/dev/null \
        && x86_64-w64-mingw32-gcc --version &>/dev/null; then
      if printf 'int main(void){return 0;}\n' \
          | x86_64-w64-mingw32-gcc -mcrtdll=ucrt -x c -fsyntax-only - &>/dev/null; then
        _need_llvm_mingw=false
      else
        _probe=$(mktemp -d)
        printf 'int main(void){return 0;}\n' >"$_probe/t.c"
        if x86_64-w64-mingw32-gcc "$_probe/t.c" -o "$_probe/t.exe" &>/dev/null \
            && x86_64-w64-mingw32-objdump -p "$_probe/t.exe" | grep -Eiq 'ucrtbase|api-ms-win-crt-'; then
          _need_llvm_mingw=false
        fi
        rm -rf "$_probe"
      fi
    fi
    if [[ "$_need_llvm_mingw" == "true" ]]; then
      _ver=20261006
      case "$(uname -m)" in
        x86_64)        _llvm_host=x86_64 ;;
        aarch64|arm64) _llvm_host=aarch64 ;;
        *) die "Windows クロス用 llvm-mingw は x86_64 / aarch64 ホストのみ対応です (今: $(uname -m))" ;;
      esac
      _prefix="/opt/llvm-mingw-${_ver}-ucrt-ubuntu-22.04-${_llvm_host}"
      _gcc="$_prefix/bin/x86_64-w64-mingw32-gcc"
      # -x だけでは他アーキの ELF を弾けないので、実際に --version が通るか見る
      if [[ ! -x "$_gcc" ]] || ! "$_gcc" --version &>/dev/null; then
        info "UCRT 用 llvm-mingw ($_llvm_host ホスト) をインストール中..."
        _archive="llvm-mingw-${_ver}-ucrt-ubuntu-22.04-${_llvm_host}.tar.xz"
        sh scripts/download.sh \
          "https://github.com/mstorsjo/llvm-mingw/releases/download/${_ver}/$_archive" "/tmp/$_archive"
        sudo rm -rf "$_prefix"
        sudo tar -xJf "/tmp/$_archive" -C /opt
        rm -f "/tmp/$_archive"
        "$_gcc" --version &>/dev/null \
          || die "llvm-mingw の gcc を実行できません ($_gcc)。アーカイブとホストアーキを確認してください"
      fi
      sudo ln -sfn "$_prefix" /opt/llvm-mingw
      export PATH="/opt/llvm-mingw/bin:$PATH"
    fi
  fi

  # 対向アーキの -dev ライブラリ (multiarch)
  if [[ "$LINUX_CROSS" == "true" ]]; then
    if ! dpkg -s "libglfw3-dev:$APT_CROSS_ARCH" &>/dev/null || ! dpkg -s "libunwind-dev:$APT_CROSS_ARCH" &>/dev/null || ! cross_ios_deps_ready; then
      info "対向アーキ ($APT_CROSS_ARCH) の開発ライブラリをインストール中..."
      NATIVE_DPKG_ARCH="$(dpkg --print-architecture)"
      sudo dpkg --add-architecture "$APT_CROSS_ARCH" 2>/dev/null || true

      # 既存の apt ソースを native アーキに限定し、対向アーキ用のミラーを別ファイルで追加する。
      # (ports.ubuntu.com は amd64 を、archive.ubuntu.com は arm64 を配信しない → 404 回避)
      # 既に amd64-cross.list 等で対向アーキミラーがある場合は二重登録しない。
      _CROSS_LIST="/etc/apt/sources.list.d/lunaria-cross-$APT_CROSS_ARCH.list"
      _HAS_CROSS_MIRROR=false
      for _f in /etc/apt/sources.list /etc/apt/sources.list.d/*.list; do
        [[ -f "$_f" ]] || continue
        if grep -qE "^deb[[:space:]]+\[arch=$APT_CROSS_ARCH\]" "$_f"; then
          _HAS_CROSS_MIRROR=true
          break
        fi
      done
      if [[ "$_HAS_CROSS_MIRROR" == "false" && ! -f "$_CROSS_LIST" ]]; then
        _CODENAME="$(lsb_release -sc 2>/dev/null || echo noble)"
        [[ -f /etc/apt/sources.list ]] && \
          sudo sed -i "/^deb [^[]/ s|^deb |deb [arch=$NATIVE_DPKG_ARCH] |" /etc/apt/sources.list || true
        for _f in /etc/apt/sources.list.d/*.list; do
          [[ -f "$_f" ]] && \
            sudo sed -i "/^deb [^[]/ s|^deb |deb [arch=$NATIVE_DPKG_ARCH] |" "$_f" || true
        done
        for _f in /etc/apt/sources.list.d/*.sources; do
          [[ -f "$_f" ]] || continue
          grep -q "^Architectures:" "$_f" || sudo sed -i "/^Components:/a Architectures: $NATIVE_DPKG_ARCH" "$_f" || true
        done
        if [[ "$APT_CROSS_ARCH" == "arm64" ]]; then _MIRROR="http://ports.ubuntu.com/ubuntu-ports/"
        else _MIRROR="http://archive.ubuntu.com/ubuntu/"; fi
        sudo tee "$_CROSS_LIST" >/dev/null <<APT_EOF
deb [arch=$APT_CROSS_ARCH] $_MIRROR $_CODENAME main restricted universe multiverse
deb [arch=$APT_CROSS_ARCH] $_MIRROR $_CODENAME-updates main restricted universe multiverse
deb [arch=$APT_CROSS_ARCH] $_MIRROR $_CODENAME-security main restricted universe multiverse
APT_EOF
      elif [[ "$_HAS_CROSS_MIRROR" == "true" ]]; then
        info "対向アーキ ($APT_CROSS_ARCH) の apt ミラーは既にあるため追加しません"
        # 手動の amd64-cross.list 等と lunaria-cross-*.list が二重だと apt が大量警告する
        if [[ -f "$_CROSS_LIST" ]]; then
          for _f in /etc/apt/sources.list /etc/apt/sources.list.d/*.list; do
            [[ -f "$_f" && "$_f" != "$_CROSS_LIST" ]] || continue
            if grep -qE "^deb[[:space:]]+\[arch=$APT_CROSS_ARCH\]" "$_f"; then
              warn "重複ミラー $_CROSS_LIST を削除します ($_f を利用)"
              sudo rm -f "$_CROSS_LIST"
              break
            fi
          done
        fi
      fi
      sudo apt-get update -qq || true
      # 安全弁: 既存パッケージの削除 (Remv) を伴う場合は実行しない。
      # 対向アーキの libglib2.0-dev は python3:<cross> を要求し、native の python3 と
      # 同居できず python3 / ubuntu-server 等を丸ごと削除してしまう (実害あり)。
      # その場合は multiarch を諦め、後段の deb 展開 sysroot (インストールしない) を使う。
      apt_cross_install_safe() {
        local sim
        sim="$(sudo apt-get -s install -y --no-install-recommends "$@" 2>&1)" || return 1
        if grep -q '^Remv' <<<"$sim"; then
          warn "apt が既存パッケージの削除を要求するため中止: $*"
          return 1
        fi
        sudo apt-get install -y --no-install-recommends "$@"
      }
      apt_cross_install_safe \
        "${CROSS_DEV_PKGS[@]/%/:$APT_CROSS_ARCH}" \
        "${CROSS_RUNTIME_PKGS[@]/%/:$APT_CROSS_ARCH}" || \
        warn "対向アーキの -dev パッケージを multiarch で入れられません。個別に試し、無理なものは sysroot で賄います。"
      for p in "${CROSS_DEV_PKGS[@]}" "${CROSS_RUNTIME_PKGS[@]}"; do
        dpkg -s "$p:$APT_CROSS_ARCH" &>/dev/null || \
          apt_cross_install_safe "$p:$APT_CROSS_ARCH" || \
          warn "$p:$APT_CROSS_ARCH は multiarch では入れません (sysroot にフォールバック)"
      done
    fi
    # multiarch で GLFW/EGL が入らない場合 (panfork Mesa 等) は sysroot へフォールバック
    if ! cross_lib_path glfw >/dev/null || ! cross_lib_path EGL >/dev/null || ! cross_lib_path GLESv2 >/dev/null || ! cross_ios_deps_ready; then
      _EXISTING_SYSROOT="$SCRIPT_DIR/.cross-sysroot-$APT_CROSS_ARCH"
      if [[ -e "$_EXISTING_SYSROOT/usr/lib/$CROSS_TRIPLE/libglfw.so" \
         && -e "$_EXISTING_SYSROOT/usr/lib/$CROSS_TRIPLE/libEGL.so" \
         && -e "$_EXISTING_SYSROOT/usr/lib/$CROSS_TRIPLE/libGLESv2.so" ]] \
         && cross_ios_deps_ready "$_EXISTING_SYSROOT"; then
        CROSS_SYSROOT="$_EXISTING_SYSROOT"
        ensure_sysroot_glvnd "$APT_CROSS_ARCH" "$CROSS_SYSROOT"
        CROSS_LIB_FLAGS="$(cross_link_flags)"
        info "既存のクロス用 sysroot を再利用: $CROSS_SYSROOT"
      else
        warn "対向アーキの開発ファイルが不足しているため sysroot を準備します"
        setup_cross_sysroot "$APT_CROSS_ARCH"
      fi
    else
      # multiarch でも DT_NEEDED (libGLdispatch.so.0) 解決に -rpath-link が要る
      CROSS_LIB_FLAGS="$(cross_link_flags)"
    fi
  fi
fi

check_cmd() { command -v "$1" &>/dev/null || die "$1 が見つかりません。インストールしてください。"; }
check_cmd make
check_cmd git
check_cmd cmake
# iOS ゲスト用 dylib (ios_libcpp64 / MetalHost) のリンクに必要 (Linux ホストの apt: lld)
if [[ "$HOST_OS" == "Linux" ]]; then
  check_cmd clang
  find_ld64_lld() {
    local linker
    for linker in ld64.lld $(compgen -c 'ld64.lld-' | sort -Vu -r) /usr/lib/llvm-*/bin/ld64.lld; do
      if "$linker" --version &>/dev/null; then
        LD64_LLD="$linker"
        return 0
      fi
    done
    lld -flavor darwin --version &>/dev/null || return 1
    LD64_LLD="lld -flavor darwin"
  }

  if [[ -n "${LD64_LLD:-}" ]]; then
    $LD64_LLD --version &>/dev/null || die "LD64_LLD で指定されたリンカーを実行できません: $LD64_LLD"
  elif ! find_ld64_lld; then
    elevate=()
    if (( EUID != 0 )); then elevate=(sudo); fi
    info "iOS ゲスト用リンカーをインストール中: lld"
    if command -v dnf &>/dev/null; then
      if rpm -q lld &>/dev/null; then
        "${elevate[@]}" dnf reinstall -y lld
      else
        "${elevate[@]}" dnf install -y lld
      fi
    elif command -v apt-get &>/dev/null; then
      "${elevate[@]}" apt-get update -qq
      "${elevate[@]}" apt-get install -y --reinstall --no-install-recommends lld
      if ! find_ld64_lld; then
        # Debian/Ubuntu の lld は実体をバージョン付きパッケージに置く。
        versioned_lld=$(apt-cache depends lld | awk '$2 ~ /^lld-[0-9]+$/ {print $2; exit}')
        [[ -z "$versioned_lld" ]] || "${elevate[@]}" apt-get install -y --reinstall "$versioned_lld"
      fi
    else
      die "lld の自動導入には dnf または apt-get が必要です。LD64_LLD でも指定できます。"
    fi
    find_ld64_lld || die "lld のインストール後も Mach-O 用リンカーを実行できません。"
  fi
  export LD64_LLD
fi
if [[ "$UPLOAD" == "true" ]]; then check_cmd curl; check_cmd jq; fi
if [[ "$HOST_OS" == "Linux" && "$LINUX_CROSS" == "true" ]]; then
  for c in "$CROSS_TRIPLE-gcc" "$CROSS_TRIPLE-g++" "$CROSS_TRIPLE-objdump"; do check_cmd "$c"; done
  for l in glfw EGL GLESv2 GLdispatch asound bsd unwind ssl crypto z; do
    cross_lib_path "$l" >/dev/null || \
      die "対向アーキのライブラリが見つかりません: lib${l}.so (対応する -dev:$APT_CROSS_ARCH / libglvnd0:$APT_CROSS_ARCH を確認するか、--native-only でクロスを省略できます)"
  done
  # 未設定なら multiarch パス向けに -L/-rpath-link を組み立てる
  [[ -z "$CROSS_LIB_FLAGS" ]] && CROSS_LIB_FLAGS="$(cross_link_flags)"
fi
if [[ "$BUILD_WINDOWS" == "true" ]]; then
  for c in x86_64-w64-mingw32-gcc x86_64-w64-mingw32-g++ ninja zip curl bunzip2 zstd; do check_cmd "$c"; done
fi

# ── TLS/暗号ライブラリ (luna_ossl + mbedtls) の存在確認 ──
# 無いと CPPFLAGS が本物の OpenSSL ヘッダ (Windows 依存の ucrt64 等) を拾い、
# 最後のリンクで SHA1 / DES_ede3_cbc_encrypt などが undefined symbol になる。
for path in src/thirdparty/luna_ossl/{lo_core.c,lo_cipher.c,luna_ossl.h} \
            src/thirdparty/luna_ossl/openssl/{sha,des}.h \
            src/thirdparty/mbedtls/library/{sha1,des}.c \
            LICENSE LICENSE.musl LICENSE.unicode scripts/make-dist.sh scripts/download.sh; do
  [[ -s "$SCRIPT_DIR/$path" ]] \
    || die "必須ファイルがありません: $SCRIPT_DIR/$path。src/thirdparty/luna_ossl と mbedtls を git に追加して push し、ビルド先を更新してください (LICENSE* は配布物に同梱するため必須)。"
done

# ── サブモジュール ─────────────────────────────────────
info "サブモジュールを更新中..."
git submodule update --init --recursive

# ── framework リソース (WebView など Java UI のレイアウト解決に必要) ──
# Google の Android SDK Platform 31 から無改変で取り出す。導入済みなら何もしない。
# アーカイブの SHA1 は install-framework.sh が検証する。
if [[ "$INSTALL_FRAMEWORK" == "true" && ! -s runtime/framework-res/resources.arsc ]]; then
  FRAMEWORK_ZIP="${FRAMEWORK_ZIP:-${XDG_CACHE_HOME:-$HOME/.cache}/lunaria/platform-31_r01.zip}"
  if [[ ! -s "$FRAMEWORK_ZIP" ]]; then
    check_cmd curl
    info "Android SDK Platform 31 を取得中..."
    sh scripts/download.sh https://dl.google.com/android/repository/platform-31_r01.zip "$FRAMEWORK_ZIP" \
      || die "platform-31_r01.zip を取得できません"
  fi
  info "framework リソースを導入中..."
  sh scripts/install-framework.sh "$FRAMEWORK_ZIP" || die "install-framework.sh が失敗しました"
fi

# ── 再開 ────────────────────────────────────────────
# 成果物が完成するたびに、ソースとビルド条件のハッシュを .resume/<成果物名>.done に残す。
# 再実行時、ハッシュが同じ成果物は作り直さない。日付をまたいでも、使える成果物が
# 残っていれば前回の日付とタグを引き継ぐ (公開まで終わった前日以前の分は引き継がない)。
# コンパイラなど、ハッシュに入らないものを変えたときは --fresh を使う。
ARTIFACTS_DIR="$SCRIPT_DIR/_release_artifacts"
STATE_DIR="$ARTIFACTS_DIR/.resume"
RELEASE_FILES=()
SYSLIB_STATE=""

# src_hash <linux|windows|macos> — その成果物に影響するファイルの内容のハッシュ
src_hash() {
  local spec=(. ':(exclude)test' ':(exclude)docs' ':(exclude)shots' ':(exclude).github' ':(exclude).gitignore' ':(exclude)install.sh'
              ':(exclude)_make-release.sh' ':(exclude)_sync-release.sh' ':(exclude)scripts/download.sh')
  local extra=(src scripts)
  [[ "$1" == macos ]] || spec+=(':(exclude)scripts/*macos*' ':(exclude)scripts/osxcross.cmake' ':(exclude)scripts/mig-shim' ':(exclude)scripts/patches')
  [[ "$1" == windows ]] || spec+=(':(exclude)scripts/*-win*' ':(exclude)scripts/windows-*')
  (
    set -e   # 途中の失敗を見逃すと、変更のあるソースを「同じ」と誤判定する
    git ls-files -s -- "${spec[@]}"
    git diff --no-ext-diff --no-textconv --no-color --binary --ignore-submodules=untracked -- "${spec[@]}"
    git ls-files -z -o --exclude-standard -- "${extra[@]}" "${spec[@]:1}" | xargs -0 -r sha256sum
  ) | sha256sum | cut -d' ' -f1
}

# need_build <成果物> <種類> [ビルド条件...] — 前回の成果物が使えるなら 1 を返す
need_build() {
  local file="$1" kind="$2" conditions
  shift 2
  conditions=$({ printf '%s\n' "$INSTALL_FRAMEWORK" "$@"
                 env | grep -E '^(WIN_|MAC_|ANGLE_|DIST_|LLVM_MINGW=|SDKROOT=|OPENH264_SO=|CC=|CXX=|CFLAGS=|CXXFLAGS=|LDFLAGS=)' | sort || true
               } | sha256sum | cut -d' ' -f1)
  local hash
  hash=$(src_hash "$kind") || die "ソースのハッシュを計算できません"
  BUILD_KEY="$kind $hash $conditions"
  if [[ -s "$ARTIFACTS_DIR/$file" && "$(cat "$STATE_DIR/$file.done" 2>/dev/null)" == "$BUILD_KEY" ]]; then
    success "$file は前回完成済みのため再利用します"
    RELEASE_FILES+=("$ARTIFACTS_DIR/$file")
    return 1
  fi
  rm -f "$STATE_DIR/$file.done" "$ARTIFACTS_DIR/$file"
}

TODAY="$(date +%Y-%m-%d)"
DIST_DATE="" SESSION_TAG="" SESSION_AUTO=""
if [[ "$FRESH" != true && -s "$STATE_DIR/session" ]]; then
  read -r DIST_DATE SESSION_TAG SESSION_AUTO <"$STATE_DIR/session" || true
  if [[ "$DIST_DATE" != "$TODAY" ]]; then
    usable=false
    if [[ ! -e "$STATE_DIR/released" ]]; then
      for f in "$STATE_DIR"/*.done; do
        [[ -f "$f" ]] || continue
        read -r kind hash _ <"$f" || true
        [[ "$hash" == "$(src_hash "$kind")" ]] && { usable=true; break; }
      done
    fi
    [[ "$usable" == true ]] || DIST_DATE=""
  fi
fi
if [[ -z "$DIST_DATE" ]]; then
  rm -rf "$ARTIFACTS_DIR"
  DIST_DATE="$TODAY" SESSION_TAG="" SESSION_AUTO=""
else
  info "前回 ($DIST_DATE) のビルドを再開します (最初からやり直すには --fresh)"
fi
export DIST_DATE   # Makefile の DIST_DATE も同じ日付にする (途中で日付が変わっても名前がずれない)
mkdir -p "$STATE_DIR"
TAG="${TAG:-${SESSION_TAG:-$(date +%Y.%-m.%-d)}}"
info "TAG: $TAG"

# ── タグ (make dist は git describe でバージョンを決めるので先に作る) ──
[[ "$TAG" == "$SESSION_TAG" ]] || SESSION_AUTO=""
if ! git rev-parse -q --verify "refs/tags/$TAG" >/dev/null; then
  git tag "$TAG"
  SESSION_AUTO=auto
  info "ローカルタグ $TAG を作成しました"
elif [[ "$(git rev-parse "$TAG^{commit}")" != "$(git rev-parse HEAD)" ]]; then
  if [[ "$SESSION_AUTO" == auto && ! -e "$STATE_DIR/released" ]]; then
    # 失敗後に修正を取り込んだ場合。未公開の自作タグなので、修正後のコミットへ移す。
    git tag -f "$TAG" >/dev/null
    info "未公開のローカルタグ $TAG を現在のコミットへ移しました"
  else
    warn "タグ $TAG は現在のコミットと違うコミットを指しています"
  fi
fi
echo "$DIST_DATE $TAG $SESSION_AUTO" >"$STATE_DIR/session"

# 古い成果物を消してから作り、完成品を ARTIFACTS_DIR へ移す
make dist-clean >/dev/null 2>&1 || rm -f lunaria-*.tar.gz lunaria-*.zip lunaria-*.dmg
collect() {  # collect <ファイル名>
  [[ -f "$1" ]] || die "成果物が見つかりません: $1"
  mv "$1" "$ARTIFACTS_DIR/"
  RELEASE_FILES+=("$ARTIFACTS_DIR/$1")
  # syslib 無しで作った成果物は不完全なので、次回は作り直す
  [[ "$SYSLIB_STATE" == failed ]] || echo "$BUILD_KEY" >"$STATE_DIR/$1.done"
  success "$1 完成"
}

build_package() {
  local name="$1"
  shift
  local log="$ARTIFACTS_DIR/$name.log"
  local status
  info "ビルドログ: $log"
  if "$@" >"$log" 2>&1; then
    return 0
  else
    status=$?
  fi
  warn "ビルド失敗 ($name, 終了コード $status)"
  if grep -q "is not able to compile a simple test program" "$log"; then
    sed -n '/is not able to compile a simple test program/,/CMake will not be able to correctly generate/p' "$log" >&2
  elif ! grep -inEm1 -B3 -A6 '(^|[[:space:]])(fatal error:|error:|CMake Error|curl:|Killed|undefined reference|No rule to make target|cannot find -l|No space left on device)' "$log" >&2; then
    tail -n 20 "$log" >&2
  fi
  warn "全ログ: $log"
  warn "同じコマンドを再実行すると、完成済みの成果物を飛ばして $name から再開します"
  return "$status"
}

# guest 側 AArch64 libm 等。無くても動く (SVC thunk 経由になるだけ) ので失敗は許容
# NDK の取得 (数百 MB) は回線次第で途切れるので、make 側の再試行に加えて数回やり直す。
build_syslib() {
  local try
  [[ -z "$SYSLIB_STATE" ]] || return 0
  for try in 1 2 3; do
    make syslib guestlib && { SYSLIB_STATE=ok; return 0; }
    warn "syslib/guestlib のビルドに失敗 ($try/3)。取得済みの分から再開します。"
  done
  warn "syslib/guestlib をビルドできませんでした。無しで同梱します。"
  SYSLIB_STATE=failed
}

# 旧ビルドの runtime/ に残ったデコーダーを、対応するアーキ用に保存する。
cache_linux_openh264() (
  local decoder=runtime/libopenh264.so machine arch cached temp_dir= cache_tmp=
  trap 'if [[ -n "$temp_dir" ]]; then rm -rf "$temp_dir"; fi
        if [[ -n "$cache_tmp" ]]; then rm -f "$cache_tmp"; fi' EXIT
  if [[ ! -s "$decoder" ]]; then
    [[ -s "$decoder.bz2" ]] || return 0
    temp_dir=$(mktemp -d "${TMPDIR:-/tmp}/lunaria-openh264.XXXXXX")
    bunzip2 -c "$decoder.bz2" > "$temp_dir/decoder" || return 0
    decoder="$temp_dir/decoder"
  fi
  machine=$(LC_ALL=C readelf -h "$decoder" 2>/dev/null | sed -n 's/^[[:space:]]*Machine:[[:space:]]*//p') || return 0
  case "$machine" in
    AArch64) arch=linux-arm64 ;;
    'Advanced Micro Devices X86-64') arch=linux64 ;;
    *) return 0 ;;
  esac
  LC_ALL=C readelf -d "$decoder" 2>/dev/null | grep -F 'Library soname: [libopenh264.so.7]' >/dev/null || return 0
  cached="$OPENH264_CACHE_DIR/abi-7/$arch/libopenh264.so"
  if [[ ! -s "$cached" ]]; then
    mkdir -p "$(dirname "$cached")"
    cache_tmp=$(mktemp "$cached.XXXXXX")
    install -m 644 "$decoder" "$cache_tmp"
    mv "$cache_tmp" "$cached"
    info "OpenH264 をキャッシュに保存: $cached"
  fi
)

# ビルドツリー直下のアーキ依存成果物を消す (ネイティブ/クロスの混在防止)
# runtime/framework-res は取得物でありビルド成果物ではないので残す
reset_tree() {
  rm -rf lunaria lunaria.exe libdl.so libpthread.so
  if [[ -d runtime ]]; then find runtime -mindepth 1 -maxdepth 1 ! -name framework-res -exec rm -rf {} +; fi
}

# ─────────────────────────────────────────────────────────
# ① Linux / macOS ネイティブ (ホスト OS に対応する成果物)
# ─────────────────────────────────────────────────────────
case "$HOST_OS" in
  Linux)
    export OPENH264_CACHE_DIR="${OPENH264_CACHE_DIR:-${XDG_CACHE_HOME:-$HOME/.cache}/lunaria/openh264}"
    cache_linux_openh264
    NAME="lunaria-$DIST_DATE-linux-$HOST_ARCH"
    if need_build "$NAME.tar.gz" linux native; then
      info "ビルド中: $NAME.tar.gz (ネイティブ) ..."
      build_syslib
      reset_tree
      build_package "$NAME" make -j"$JOBS" dist DIST_NAME="$NAME" OPENH264_ARCH="$NATIVE_OPENH264" LB_ICU=0
      collect "$NAME.tar.gz"
    fi
    ;;
  Darwin)
    if [[ "$BUILD_MACOS" == "true" ]]; then
      NAME="lunaria-$DIST_DATE-macos-$HOST_ARCH"
      if need_build "$NAME.tar.gz" macos native "$(git describe --tags --always --dirty)"; then
        info "ビルド中: $NAME.tar.gz ..."
        make macos-deps
        build_syslib
        build_package "$NAME" make -j"$JOBS" dist DIST_NAME="$NAME" LB_ICU=0
        collect "$NAME.tar.gz"
      fi
    else
      warn "macOS ホストですが --macos が無いため macOS ビルドをスキップします。"
    fi
    ;;
  *) die "未対応のホスト OS: $HOST_OS (Linux / macOS のみ)" ;;
esac

# ─────────────────────────────────────────────────────────
# ①-B Linux クロス (aarch64 ホスト → x86_64 / x86_64 ホスト → aarch64)
# pkg-config はホスト用を指すので使わず、Makefile のライブラリ変数を直接渡す。
# ヘッダ (glfw/EGL/GLES/boost) は /usr/include にあり、アーキ固有のもの
# (libunwind 等) は gcc クロスが /usr/include/<triple> を自動で探す。
# ─────────────────────────────────────────────────────────
if [[ "$HOST_OS" == "Linux" && "$LINUX_CROSS" == "true" ]]; then
  NAME="lunaria-$DIST_DATE-linux-$CROSS_ARCH"
  _GCC_CROSS_LIB="$(ls -d /usr/lib/gcc-cross/$CROSS_TRIPLE/* 2>/dev/null | sort -V | tail -1 || true)"
  _CROSS_LPATH="/usr/lib/$CROSS_TRIPLE:/lib/$CROSS_TRIPLE:/usr/$CROSS_TRIPLE/lib"
  [[ -n "$_GCC_CROSS_LIB" ]] && _CROSS_LPATH="$_CROSS_LPATH:$_GCC_CROSS_LIB"
  if [[ -n "$CROSS_SYSROOT" ]]; then
    _CROSS_LPATH="$CROSS_SYSROOT/usr/lib/$CROSS_TRIPLE:$CROSS_SYSROOT/lib/$CROSS_TRIPLE:$_CROSS_LPATH"
    info "クロスリンクに sysroot を使用: $CROSS_SYSROOT"
  fi
  [[ -z "$CROSS_LIB_FLAGS" ]] && CROSS_LIB_FLAGS="$(cross_link_flags)"
  _IOS_INCLUDE="$CROSS_SYSROOT/usr/include"
  _IOS_LIBDIR="$CROSS_SYSROOT/usr/lib/$CROSS_TRIPLE"
  _MAKE_CROSS_ARGS=(
    dist
    "DIST_NAME=$NAME" "DIST_ARCH=$CROSS_ARCH" "OPENH264_ARCH=$CROSS_OPENH264"
    "CC=$CROSS_TRIPLE-gcc" "CXX=$CROSS_TRIPLE-g++"
    # ICU は任意依存。ホストの pkg-config でクロス用 ICU の有無を判定できない。
    "LB_ICU=0"
    "IOS_CPPFLAGS=-I$_IOS_INCLUDE -I$_IOS_INCLUDE/glib-2.0 -I$_IOS_LIBDIR/glib-2.0/include"
    "IOS_LIBS=-lplist-2.0 -lglib-2.0"
    "HOST_CPPFLAGS="
    "HOST_GL_LIBS=$CROSS_LIB_FLAGS -lEGL -lGLESv2"
    "HOST_WINDOW_LIBS=$CROSS_LIB_FLAGS -lglfw"
    "HOST_LIBC_LIBS=$CROSS_LIB_FLAGS -lbsd -lunwind"
    "LDFLAGS=$CROSS_LIB_FLAGS"
    "DYNARMIC_CMAKE_FLAGS=-DCMAKE_SYSTEM_NAME=Linux -DCMAKE_SYSTEM_PROCESSOR=$CROSS_ARCH -DCMAKE_C_COMPILER=$CROSS_TRIPLE-gcc -DCMAKE_CXX_COMPILER=$CROSS_TRIPLE-g++ -DBoost_INCLUDE_DIR=/usr/include -DBoost_NO_BOOST_CMAKE=ON"
  )
  if need_build "$NAME.tar.gz" linux "${_MAKE_CROSS_ARGS[@]}"; then
    info "ビルド中: $NAME.tar.gz (クロス: $CROSS_TRIPLE) ..."
    build_syslib
    reset_tree
    OBJDUMP="$CROSS_TRIPLE-objdump" \
    LIBRARY_PATH="${CROSS_SYSROOT:+$CROSS_SYSROOT/usr/lib/$CROSS_TRIPLE:$CROSS_SYSROOT/lib/$CROSS_TRIPLE:}${LIBRARY_PATH:-}" \
    DIST_LIB_DIRS="$_CROSS_LPATH" \
    build_package "$NAME" env -u OPENH264_SO make -j"$JOBS" "${_MAKE_CROSS_ARGS[@]}"
    collect "$NAME.tar.gz"
    reset_tree
  fi
fi

# ─────────────────────────────────────────────────────────
# ② Windows: Linux から mingw-w64 (UCRT) でクロスビルド
# ─────────────────────────────────────────────────────────
if [[ "$BUILD_WINDOWS" == "true" ]]; then
  if [[ "$HOST_OS" != "Linux" ]]; then
    warn "Windows クロスビルドは Linux ホストのみ対応です。スキップします。"
  else
    NAME="lunaria-$DIST_DATE-windows-x86_64"
    if need_build "$NAME.zip" windows; then
      info "ビルド中: $NAME.zip (mingw クロス) ..."
      # Guest AArch64 syslib はホスト非依存。先に作って dist-cross-win で再利用する。
      build_syslib
      build_package "$NAME" make dist-cross-win
      collect "$NAME.zip"
    fi
  fi
fi

# ─────────────────────────────────────────────────────────
# ③ macOS arm64 / Intel (x86_64)
# ─────────────────────────────────────────────────────────
if [[ ( "$BUILD_MACOS" == true || "$BUILD_MACOS_INTEL" == true ) && "$HOST_OS" == Linux ]]; then
  if [[ -n "$PKG" ]]; then
    cp "$PKG" "$ARTIFACTS_DIR/"
    RELEASE_FILES+=("$ARTIFACTS_DIR/$(basename "$PKG")")
  else
    mac_archs=()
    [[ "$BUILD_MACOS" == true ]] && mac_archs+=(arm64)
    [[ "$BUILD_MACOS_INTEL" == true ]] && mac_archs+=(x86_64)
    for mac_arch in "${mac_archs[@]}"; do
      NAME="lunaria-$DIST_DATE-macos-$mac_arch"
      need_build "$NAME.tar.gz" macos "$mac_arch" "$(git describe --tags --always --dirty)" || continue
      info "ビルド中: $NAME.tar.gz (クロス) ..."
      build_syslib
      reset_tree
      # 依存 (MAC_DEPS) / ANGLE_LIB_DIR はアーキ別。arm64 用の指定を Intel に流用しない。
      if [[ "$mac_arch" == x86_64 ]]; then
        # ANGLE_LIB_DIR(_X64) 未指定なら fetch-macos-deps.sh が x86_64 版 ANGLE を自動取得する (Electron 35 同梱)
        MAC_TARGET_ARCH=x86_64 ANGLE_LIB_DIR="${ANGLE_LIB_DIR_X64:-${ANGLE_LIB_DIR:-}}" MAC_DEPS="${MAC_DEPS_X64:-}" \
          build_package "$NAME" bash scripts/dist-cross-macos.sh "$NAME" "$JOBS"
      else
        MAC_TARGET_ARCH=arm64 build_package "$NAME" bash scripts/dist-cross-macos.sh "$NAME" "$JOBS"
      fi
      collect "$NAME.tar.gz"
      reset_tree
    done
  fi
fi

# ─────────────────────────────────────────────────────────
[[ ${#RELEASE_FILES[@]} -eq 0 ]] && die "リリース対象のファイルがありません"

if [[ "$UPLOAD" != "true" ]]; then
  echo ""
  success "=== ビルド完了 (--no-upload) ==="
  ls -lh "${RELEASE_FILES[@]}"
  exit 0
fi

# ─────────────────────────────────────────────────────────
# ④ GitHub Release 作成 & アップロード (curl + GitHub REST API)
# ─────────────────────────────────────────────────────────
if [[ -z "${GITHUB_TOKEN:-}" ]]; then
  HOSTS_YML="$HOME/.config/gh/hosts.yml"
  if [[ -f "$HOSTS_YML" ]]; then
    GITHUB_TOKEN=$(grep -A2 'github.com' "$HOSTS_YML" | grep 'oauth_token' | awk '{print $2}' | tr -d '"' || true)
  fi
fi
[[ -z "${GITHUB_TOKEN:-}" ]] && die "GITHUB_TOKEN が未設定です。export GITHUB_TOKEN=ghp_xxx を実行してください。"

GH_REPO=$(git remote get-url origin | sed -E 's|.*github\.com[:/]||; s|\.git$||')
GH_API="https://api.github.com"
info "リポジトリ: $GH_REPO"

if [[ "$AUTO_PUSH" == "true" ]]; then
  info "タグ '$TAG' をリモートに自動プッシュします..."
  git push -f origin "$TAG"
else
  read -rp "タグ '$TAG' をリモートにプッシュしますか? [y/N]: " ans
  [[ "${ans,,}" == "y" ]] && git push -f origin "$TAG"
fi

RELEASE_BODY=$(cat <<'EOF'
## Lunaria

An Android runtime that runs an APK on the desktop: AArch64 and ARM32 guest
code on dynarmic, the platform's Java on its own bytecode interpreter, and GLES
straight through to the host.

### Install (Linux / macOS)

```bash
curl -fsSL https://raw.githubusercontent.com/yui0/lunaria/master/install.sh | bash
```

### Linux (manual)
```bash
tar -xzf lunaria-*-linux-x86_64.tar.gz && cd lunaria-*-linux-x86_64   # or -aarch64
./lunaria /path/to/app.apk      # or .apkm / .xapk / .apks
```
The archive carries its own shim libraries, host libraries and fonts; it uses
the running system's C library.

### macOS (manual)
```bash
tar -xzf lunaria-*-macos-arm64.tar.gz   # Intel Mac: lunaria-*-macos-x86_64.tar.gz
open Lunaria.app   # or: ./Lunaria.app/Contents/MacOS/Lunaria /path/to/app.apk
```

### Windows
Unzip `lunaria-*-windows-x86_64.zip` and run `lunaria.exe /path/to/app.apk`.
EOF
)

# upload_release <repo> <token> <tag> <name>  — 既存 Release があればアセットを差し替える
upload_release() {
  local repo="$1" token="$2" tag="$3" name="$4"
  local auth="Authorization: Bearer $token" resp id upload_url
  resp=$(curl -sL -H "$auth" "$GH_API/repos/$repo/releases/tags/$tag")
  id=$(jq -r '.id // empty' <<<"$resp")
  if [[ -z "$id" ]]; then
    resp=$(curl -sL -X POST -H "$auth" -H "Content-Type: application/json" \
      "$GH_API/repos/$repo/releases" \
      -d "$(jq -n --arg t "$tag" --arg n "$name" --arg b "$RELEASE_BODY" \
            '{tag_name:$t,name:$n,body:$b,generate_release_notes:true,draft:false,prerelease:false}')")
    id=$(jq -r '.id // empty' <<<"$resp")
    [[ -z "$id" ]] && die "$repo: Release 作成失敗: $(jq -r '.message // .' <<<"$resp")"
    info "$repo: Release $tag を作成 (id=$id)"
  else
    info "$repo: Release $tag は既存 (id=$id) — 同名アセットを差し替えます"
    local assets aid aname
    assets=$(curl -sL -H "$auth" "$GH_API/repos/$repo/releases/$id/assets?per_page=100")
    for f in "${RELEASE_FILES[@]}"; do
      aname="$(basename "$f")"
      aid=$(jq -r --arg n "$aname" '.[] | select(.name==$n) | .id' <<<"$assets")
      [[ -n "$aid" ]] && curl -sL -o /dev/null -X DELETE -H "$auth" \
        "$GH_API/repos/$repo/releases/assets/$aid"
    done
  fi
  upload_url=$(jq -r '.upload_url // empty' <<<"$resp" | sed 's/{.*}//')
  if [[ -z "$upload_url" ]]; then   # 既存の場合は resp が空なので取り直す
    upload_url="https://uploads.github.com/repos/$repo/releases/$id/assets"
  fi
  local f
  for f in "${RELEASE_FILES[@]}"; do
    info "  アップロード中: $(basename "$f") → $repo"
    curl -fsSL -X POST -H "$auth" -H "Content-Type: application/octet-stream" \
      "${upload_url}?name=$(basename "$f")" --data-binary @"$f" >/dev/null
  done
  success "$repo: ${#RELEASE_FILES[@]} ファイルをアップロード完了"
}

upload_release "$GH_REPO" "$GITHUB_TOKEN" "$TAG" "Lunaria $TAG"

# ─────────────────────────────────────────────────────────
# ⑤ qBerryOS 同期 (--sync-os 指定時のみ): 同じアセットを別リポジトリの Release にも載せる
# ─────────────────────────────────────────────────────────
if [[ "$SYNC_OS" == "true" ]]; then
  SYNC_REPO="${SYNC_REPO:-yui0/qBerryOS}"
  SYNC_TOKEN="${QBERRYOS_TOKEN:-$GITHUB_TOKEN}"
  info "$SYNC_REPO へリリースを同期します..."
  upload_release "$SYNC_REPO" "$SYNC_TOKEN" "${SYNC_TAG_PREFIX:-lunaria-}$TAG" "Lunaria $TAG"
fi

touch "$STATE_DIR/released"
echo ""
success "=== リリース $TAG 完了 ==="
ls -lh "${RELEASE_FILES[@]}"
