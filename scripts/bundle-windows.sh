#!/usr/bin/env bash
# Collect the complete PE import closure beside lunaria.exe.
#
# WINDOWS_DLL_DIRS is a path-separated list of additional DLL directories.
# OBJDUMP may select a cross objdump. System DLLs remain provided by Windows;
# every other missing import is an error, rather than a broken distribution.
# SPDX-License-Identifier: MPL-2.0
set -euo pipefail
shopt -s nullglob

fail() { echo "bundle-windows: $*" >&2; exit 1; }
[[ $# -eq 1 ]] || fail "usage: bundle-windows.sh <stage-dir>"
stage=$(cd "$1" && pwd -P)
here=$(cd "$(dirname "$0")/.." && pwd -P)

# Windows components only. MinGW, GLFW and ANGLE are bundled.
declare -A system=()
for n in \
    advapi32.dll avrt.dll bcrypt.dll cabinet.dll cfgmgr32.dll comctl32.dll \
    comdlg32.dll crypt32.dll cryptbase.dll d3d9.dll d3d11.dll d3d12.dll \
    dcomp.dll dbghelp.dll dnsapi.dll dsound.dll dwmapi.dll dxgi.dll gdi32.dll \
    hid.dll imm32.dll iphlpapi.dll kernel32.dll kernelbase.dll mf.dll \
    mfplat.dll mfreadwrite.dll mfuuid.dll mmdevapi.dll mpr.dll msimg32.dll \
    msvcrt.dll ncrypt.dll normaliz.dll ntdll.dll ole32.dll oleaut32.dll \
    opengl32.dll powrprof.dll propsys.dll psapi.dll rpcrt4.dll secur32.dll \
    setupapi.dll shcore.dll shell32.dll shlwapi.dll ucrtbase.dll user32.dll \
    userenv.dll usp10.dll uxtheme.dll version.dll winhttp.dll wininet.dll \
    winmm.dll winspool.drv wintrust.dll wldap32.dll ws2_32.dll wtsapi32.dll; do
    system[$n]=1
done

objdump=${OBJDUMP:-}
[[ -n $objdump ]] || objdump=$(command -v x86_64-w64-mingw32-objdump || echo objdump)

directories=("$stage" "$stage/runtime" "$here/.deps/windows/bin")
# Prefer the cross toolchain that built lunaria.exe (llvm-mingw puts
# libc++.dll in $prefix/x86_64-w64-mingw32/bin; host gcc is useless here).
for tool in "${CXX:-}" "${CC:-}" x86_64-w64-mingw32-g++ x86_64-w64-mingw32-gcc gcc; do
    read -r tool _ <<<"$tool" || true
    [[ -n $tool ]] || continue
    if [[ $tool == /* && -f $tool ]]; then
        compiler=$tool
    else
        compiler=$(type -P "$tool" 2>/dev/null) || continue
    fi
    resolved=$(readlink -f "$compiler")
    bindir=${resolved%/*}
    directories+=("$bindir")
    # llvm-mingw layout: $prefix/bin/<triple>-g++ → $prefix/<triple>/bin/*.dll
    [[ -d $bindir/../x86_64-w64-mingw32/bin ]] && directories+=("$bindir/../x86_64-w64-mingw32/bin")
done
if [[ -n ${WINDOWS_DLL_DIRS:-} ]]; then
    sep=:
    [[ $WINDOWS_DLL_DIRS == *';'* ]] && sep=';'
    IFS="$sep" read -r -a extra <<<"$WINDOWS_DLL_DIRS"
    for d in "${extra[@]}"; do [[ -n $d ]] && directories+=("$d"); done
fi
directories+=(/mingw64/bin /ucrt64/bin /usr/x86_64-w64-mingw32/sys-root/mingw/bin
              /opt/llvm-mingw/x86_64-w64-mingw32/bin)

declare -A index=()
for directory in "${directories[@]}"; do
    [[ -d $directory ]] || continue
    for path in "$directory"/*; do
        [[ -f $path ]] || continue
        key=${path##*/}; key=${key,,}
        [[ $key == *.dll ]] || continue
        [[ -n ${index[$key]+x} ]] || index[$key]=$path
    done
done

queue=("$stage/lunaria.exe")
for path in "$stage"/runtime/*.dll; do queue+=("$path"); done
declare -A seen=()
while (( ${#queue[@]} )); do
    binary=${queue[${#queue[@]}-1]}
    unset "queue[${#queue[@]}-1]"
    real=$(readlink -f "$binary")
    [[ -n ${seen[$real]+x} ]] && continue
    seen[$real]=1
    # GNU objdump prints pei-x86-64; llvm-objdump (llvm-mingw) prints
    # coff-x86-64 for the same PE32+ image. LC_ALL=C keeps the label English.
    out=$(LC_ALL=C LANG=C "$objdump" -p "$binary") || fail "$objdump -p $binary failed"
    if ! grep -Eq 'file format (pei|coff)-x86-64([^[:alnum:]_]|$)' <<<"$out"; then
        fail "$binary: expected a Windows x86_64 PE binary"
    fi
    while read -r name; do
        [[ -n $name ]] || continue
        key=${name,,}
        if [[ -n ${system[$key]+x} || $key == api-ms-win-* || $key == ext-ms-win-* ]]; then
            continue
        fi
        source=${index[$key]:-}
        [[ -n $source ]] || fail "${binary##*/}: missing $name; set WINDOWS_DLL_DIRS"
        target=$stage/$name
        if [[ $(readlink -f "$source") != "$(readlink -f "$target")" ]]; then
            if [[ -e $target ]]; then
                fail "conflicting DLL copies: $target and $source"
            fi
            cp -p "$source" "$target"
        fi
        index[$key]=$target
        queue+=("$target")
    done < <(sed -n 's/.*DLL Name:[[:space:]]*\([^[:space:]]*\).*/\1/p' <<<"$out")
done
