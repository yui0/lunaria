#!/usr/bin/env bash
# Cross-build the .app (arm64 by default; MAC_TARGET_ARCH=x86_64 for Intel Macs) using a prepared macOS dependency prefix.
set -euo pipefail
cd "$(dirname "$0")/.."
fail() { echo "macOS cross: $*" >&2; exit 1; }
export CMAKE_TOOLCHAIN_FILE="$PWD/scripts/osxcross.cmake"
[[ -s "$CMAKE_TOOLCHAIN_FILE" ]] || fail "missing toolchain file $CMAKE_TOOLCHAIN_FILE; restore it from the Lunaria source tree"
export MACOS_CROSS=1
MAC_TARGET_ARCH=${MAC_TARGET_ARCH:-arm64}
case "$MAC_TARGET_ARCH" in arm64|x86_64) ;; *) fail "unsupported MAC_TARGET_ARCH=$MAC_TARGET_ARCH (arm64|x86_64)";; esac
export MAC_TARGET_ARCH
source scripts/setup-macos-cross.sh
SDKROOT=$(realpath -e "$SDKROOT")
MAC_OPENSSL=$(realpath -e "$MAC_OPENSSL")
# An explicit prefix supplies prebuilt dependencies. Otherwise build a separate
# dependency tree with the target compilers and the Linux host's CMake.
prepared=${MAC_DEPS:-}
MAC_DEPS=$(realpath -m "${MAC_DEPS:-.deps-cross-macos-$MAC_TARGET_ARCH}")
export SDKROOT MAC_OPENSSL MAC_DEPS OSXCROSS_SDKROOT="$SDKROOT"
for path in "$SDKROOT/usr/lib/libz.tbd" "$MAC_OPENSSL/include/openssl/ssl.h"; do
    [[ -s "$path" ]] || fail "missing $path"
done
cc=$(command -v "${MAC_CC:-oa64-clang}") || fail 'missing osxcross oa64-clang'
cxx=$(command -v "${MAC_CXX:-oa64-clang++}") || fail 'missing osxcross oa64-clang++'
triple=$("$cc" -dumpmachine)
case "$MAC_TARGET_ARCH:$triple" in
    arm64:arm64-apple-darwin*|arm64:aarch64-apple-darwin*|x86_64:x86_64-apple-darwin*) ;;
    *) fail "unexpected compiler target $triple for $MAC_TARGET_ARCH";;
esac
export MAC_OTOOL=${MAC_OTOOL:-$triple-otool}
export MAC_INSTALL_NAME_TOOL=${MAC_INSTALL_NAME_TOOL:-$triple-install_name_tool}
for tool in "$MAC_OTOOL" "$MAC_INSTALL_NAME_TOOL" rcodesign; do
    command -v "$tool" >/dev/null || fail "missing $tool"
done
export MAC_AR=${MAC_AR:-llvm-ar}
command -v "$MAC_AR" >/dev/null || fail "missing $MAC_AR"
if [[ -n "$prepared" ]]; then
    for path in "$MAC_DEPS"/lib/{libglfw3.a,libEGL.dylib,libGLESv2.dylib,libMoltenVK.dylib,libharfbuzz.0.dylib,moltenvk_icd.json}; do
        [[ -s "$path" ]] || fail "missing $path"
    done
fi
[[ ${1:-} != --check ]] || exit 0
export CC="$cc" CXX="$cxx"
export MACOSX_DEPLOYMENT_TARGET=13.0
if [[ -z "$prepared" ]]; then
    sh scripts/fetch-macos-deps.sh
    sh scripts/build-macos-glfw.sh
fi
make -j"$2" dist "DIST_NAME=$1" "DIST_ARCH=$MAC_TARGET_ARCH" LUNA_OS_NAME=Darwin \
    LB_ICU=0 CMAKE=cmake MACOS_CROSS=1 "CC=$cc" "CXX=$cxx" "MAC_SDK=$SDKROOT" \
    "MAC_DEPS=$MAC_DEPS" "MAC_OPENSSL=$MAC_OPENSSL" OPENH264_SO=runtime/libopenh264.dylib
