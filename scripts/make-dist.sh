#!/bin/sh
#
# Copyright © 2026 Yuichiro Nakada / Project Lunaria
#
# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at https://mozilla.org/MPL/2.0/.
#
# Stages a run-anywhere copy of the emulator and packs it.
#
# What makes a build portable is not the executable: it is everything the
# executable expects to find on the machine it was built on.  Three kinds of
# thing have to travel with it, and each was a reason a copied build did not
# start somewhere else:
#
#   runtime/    the Android shim libraries.  They are loaded by name, and the
#               launcher puts the bundle's own directory first.
#   lib/        the host libraries the executable and the shims were linked
#               against — GLFW, EGL/GLESv2, ALSA and so on.  The
#               C library itself is deliberately *not* bundled: a libc from
#               the build machine cannot be mixed with the loader on the
#               running one, so the bundle asks for a distribution no older
#               than the one it was built on and uses its libc.
#   fonts/      luna-ui's own fonts.  It looks for them relative to the
#               working directory, which for a launcher is wherever the user
#               happened to be standing.
#
# Usage: make-dist.sh <stage-dir> <os> [arch] [binary] [syslib-dir] [decoder]

set -eu

argv0="$0"
msg() { printf -- '%s: %s\n' "${argv0##*/}" "$@" 1>&2; }
err() { msg "$@"; exit 1; }

[ $# -ge 2 ] || err 'usage: make-dist.sh <stage-dir> <os> [arch]'
stage="$1"
os="$2"
arch="${3:-$(uname -m)}"

here=$(CDPATH= cd -- "$(dirname -- "$argv0")/.." && pwd) || err 'cannot find the tree'
cd "$here"

case "$os" in
    windows) executable=lunaria.exe ;;
    linux|macos) executable=lunaria ;;
    *) err "unknown os \"$os\"" ;;
esac
exe_suffix=
[ "$os" = windows ] && exe_suffix=.exe
binary="${4:-./$executable}"
syslib="${5:-syslib-arm64}"
decoder="${6:-}"
[ -f "$binary" ] || err "build the emulator first ($binary missing)"

rm -rf "$stage"
mkdir -p "$stage" "$stage/runtime" "$stage/lib" "$stage/fonts"

cp -p "$binary" "$stage/$executable"
cp -R ./keymaps "$stage/"
[ -f lunaria.conf.sample ] && cp -p lunaria.conf.sample "$stage/"
[ -f README.md ] && cp -p README.md "$stage/"
[ -f README.ja.md ] && cp -p README.ja.md "$stage/"
[ -f LICENSE ] && cp -p LICENSE "$stage/"
if [ "$os" = linux ]; then
    mkdir -p "$stage/scripts" "$stage/systemd"
    [ -f scripts/lunaria-server.sh ] && cp -p scripts/lunaria-server.sh "$stage/scripts/" && chmod 0755 "$stage/scripts/lunaria-server.sh"
    [ -f systemd/lunaria@.service ] && cp -p systemd/lunaria@.service "$stage/systemd/"
fi
mkdir -p "$stage/licenses"
# The macOS and Windows builds fetch musl ELF ABI headers.
if [ "$os" = macos ] || [ "$os" = windows ]; then
    cp -p LICENSE.musl "$stage/licenses/musl.txt"
fi
cp -p LICENSE.unicode "$stage/licenses/unicode.txt"
if [ "$os" = macos ]; then
    [ -s "${MAC_DEPS:-.deps}/lib/harfbuzz-LICENSE.txt" ] || err 'missing HarfBuzz license; run make macos-deps'
    cp -p "${MAC_DEPS:-.deps}/lib/harfbuzz-LICENSE.txt" "$stage/licenses/harfbuzz.txt"
    [ -d "${MAC_DEPS:-.deps}/moltenvk-licenses" ] || err 'missing MoltenVK source licenses; run make macos-deps'
    cp -R "${MAC_DEPS:-.deps}/moltenvk-licenses" "$stage/licenses/moltenvk"
fi
if [ "$os" = windows ]; then
    cp -p runtime/*.dll "$stage/runtime/" 2>/dev/null || true
    # Built together with the emulator (make cats-decoder): the Windows package
    # ships the FFmpeg-free decoders instead of relying on the host.
    [ -f "$stage/runtime/liblunaria_cats.dll" ] ||
        err 'runtime/liblunaria_cats.dll is missing; it is built with the emulator (make cats-decoder)'
else
    cp -p runtime/*.so "$stage/runtime/" 2>/dev/null || true
    cp -p runtime/*.dylib "$stage/runtime/" 2>/dev/null || true
    # A Linux build leaves ELF libraries (liblunaria_video.so, libopenh264.so)
    # in runtime/; a macOS bundle may only carry Mach-O ones.
    if [ "$os" = macos ]; then
        for _f in "$stage"/runtime/*.so; do
            [ -e "$_f" ] || continue
            case $(od -An -tx1 -N4 "$_f" | tr -d ' \n') in
                cffaedfe|cafebabe|feedfacf) ;;
                *) rm -f "$_f" ;;
            esac
        done
    fi
fi
[ -z "$decoder" ] || cp -p "$decoder" "$stage/runtime/"
# Android framework resources (scripts/install-framework.sh): the emulator reads them from
# runtime/framework-res next to itself; without them the layouts of Java UI such as a
# WebView dialog cannot be inflated.
if [ -s runtime/framework-res/resources.arsc ]; then
    cp -R runtime/framework-res "$stage/runtime/"
else
    echo 'warning: runtime/framework-res is missing (run scripts/install-framework.sh); the bundle will not show WebView dialogs' >&2
fi

# luna-browser, the WebView engine used when no Chrome is installed (and the
# fallback when Chrome does not start).  The emulator looks for it next to
# itself, or in an app bundle's Resources.  It is built by the Makefile's
# dist step; a tree without it still packs, with Chrome as the only engine.
if [ -f luna-browser/"luna-browser$exe_suffix" ]; then
    mkdir -p "$stage/luna-browser"
    cp -p luna-browser/"luna-browser$exe_suffix" "$stage/luna-browser/"
else
    msg 'luna-browser is not built: WebView content needs an installed Chrome'
fi

# The guest-side AArch64 system libraries, when they have been built.  Without
# them every libm call leaves the JIT for an SVC; with them the launcher finds
# the directory by name next to itself.
if [ -d "$syslib" ]; then
    mkdir -p "$stage/syslib-arm64"
    cp -p "$syslib"/*.so "$stage/syslib-arm64/" 2>/dev/null || true
fi

# --- fonts ----------------------------------------------------------------
for f in ../luna-shell/skins/fonts/web/Inter-Regular.ttf \
         ../luna-shell/skins/fonts/web/Inter-Bold.ttf \
         ../luna-shell/skins/fonts/LunaSymbols-Solid.otf \
         ../luna-shell/skins/fonts/LunaSymbols-Brands.otf; do
    [ -f "$f" ] && cp -p "$f" "$stage/fonts/"
done
# A CJK face, so Japanese, Korean and Chinese text in the emulator's own UI is
# not a row of boxes on a machine that has no system font for it.
for f in /usr/share/fonts/ja/TrueType/NotoSansCJKjp-Regular.otf \
         /usr/share/fonts/opentype/noto/NotoSansCJKjp-Regular.otf \
         /usr/share/fonts/google-noto-cjk/NotoSansCJK-Regular.ttc; do
    if [ -f "$f" ]; then cp -p "$f" "$stage/fonts/"; break; fi
done

# --- host libraries -------------------------------------------------------
#
# Everything the executable and the shims name, minus the set that has to come
# from the running system: the C library and its companions are matched to the
# kernel and to the dynamic loader that is already running this process.
bundle_linux() {
    _keep="$1"
    for _bin in "$stage/lunaria" "$stage/luna-browser/luna-browser" "$stage"/runtime/*.so; do
        [ -f "$_bin" ] || continue
        ldd "$_bin" 2>/dev/null | while read -r _name _arrow _path _rest; do
            [ "$_arrow" = '=>' ] || continue
            [ -f "$_path" ] || continue
            case "$_name" in
                libc.so.*|libm.so.*|libpthread.so.*|libdl.so.*|librt.so.*| \
                ld-linux*|libgcc_s.so.*|libresolv.so.*)
                    continue ;;
                # The shims in runtime/ resolve to the bundle's own copies.
                libjvm.so|libdl.so|libpthread.so|libc.so|libEGL.so|libz.so)
                    continue ;;
            esac
            [ -f "$_keep/$_name" ] && continue
            cp -Lp "$_path" "$_keep/$_name"
        done
    done
}


case "$os" in
    linux) bundle_linux "$stage/lib" ;;
    macos) bash scripts/bundle-macos.sh "$stage" ;;
    windows) bash scripts/bundle-windows.sh "$stage" ;;
    *)     err "unknown os \"$os\"" ;;
esac

# An empty lib/ would make the launcher put a directory that holds nothing on
# the search path; drop it instead, so "this build carries its libraries" and
# "this build uses the system's" are visible from the tree.
rmdir "$stage/lib" 2>/dev/null || true

msg "staged $(du -sh "$stage" | cut -f1) in $stage"
