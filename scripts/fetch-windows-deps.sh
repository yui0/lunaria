#!/bin/sh
# SPDX-License-Identifier: MPL-2.0
# Download MSYS2 UCRT64 packages and their runtime dependency closure.
# Usage: sh scripts/fetch-windows-deps.sh <deps-dir>
# Needs curl, awk, sha256sum (or shasum) and tar with zstd support.
set -eu

fail() { echo "windows-deps: $*" >&2; exit 1; }
[ $# -eq 1 ] || fail "usage: fetch-windows-deps.sh <deps-dir>"
mkdir -p "$1"
root=$(cd "$1" && pwd)
cache="$root/packages"
mkdir -p "$cache"
repo="https://repo.msys2.org/mingw/ucrt64/"
prefix="mingw-w64-ucrt-x86_64-"
TAB=$(printf '\t')

download() {  # download <url> <target>
    [ -f "$2" ] && return 0
    curl -fL --connect-timeout 20 --retry 3 -o "$2.part" "$1" || fail "download failed: $1"
    mv "$2.part" "$2"
}

sha256() {
    if command -v sha256sum >/dev/null; then sha256sum "$1" | awk '{print $1}'
    else shasum -a 256 "$1" | awk '{print $1}'; fi
}

tmp=$(mktemp -d "$cache/tmp.XXXXXX")
trap 'rm -rf "$tmp"' EXIT HUP INT TERM

# Repository metadata selects matching versions for the entire closure.
download "${repo}ucrt64.db" "$tmp/ucrt64.db"
mkdir "$tmp/db"
tar xf "$tmp/ucrt64.db" -C "$tmp/db" || fail "cannot extract ucrt64.db"

# One line per package: NAME<TAB>FILENAME<TAB>SHA256SUM<TAB>DEPENDS (space separated)
find "$tmp/db" -mindepth 2 -maxdepth 2 -name desc -exec awk -v RS= '
function flush() { if (n != "") print n "\t" f "\t" s "\t" d; n = f = s = d = "" }
FNR == 1 { flush() }
{
    c = split($0, L, "\n"); key = L[1]; gsub(/%/, "", key)
    if (key == "NAME") n = L[2]
    else if (key == "FILENAME") f = L[2]
    else if (key == "SHA256SUM") s = L[2]
    else if (key == "DEPENDS") for (i = 2; i <= c; i++) d = d (d == "" ? "" : " ") L[i]
}
END { flush() }
' {} + >"$tmp/index"
[ -s "$tmp/index" ] || fail "empty UCRT64 repository database"

# GNU regex was removed from the current database but remains archived.
# Lunaria uses its regex ABI, so retain this known UCRT package.
if ! grep -q "^${prefix}libgnurx${TAB}" "$tmp/index"; then
    printf '%s\t%s\t%s\t\n' "${prefix}libgnurx" "${prefix}libgnurx-2.5.1-3-any.pkg.tar.zst" \
        6b48bc9def347aaa70ebd06a35a5b3399182277ee5d57f9d9f8701d3acc01dc9 >>"$tmp/index"
fi

# Resolve the dependency closure (version constraints are dropped).
awk -F '\t' -v roots="${prefix}angleproject ${prefix}glfw ${prefix}zlib ${prefix}libgnurx ${prefix}vulkan-headers" '
{ F[$1] = $2; S[$1] = $3; D[$1] = $4 }
END {
    np = split(roots, P, " ")
    while (np > 0) {
        name = P[np]; delete P[np]; np--
        sub(/[<>=].*/, "", name)
        if (name in seen) continue
        seen[name] = 1
        if (!(name in F)) { print name > "/dev/stderr"; exit 1 }
        print name "\t" F[name] "\t" S[name]
        m = split(D[name], Q, " ")
        for (i = 1; i <= m; i++) P[++np] = Q[i]
    }
}
' "$tmp/index" >"$tmp/closure" 2>"$tmp/missing" \
    || fail "package missing from UCRT64 repository: $(cat "$tmp/missing")"

while IFS="$TAB" read -r name file sum; do
    archive="$cache/$file"
    download "$repo$file" "$archive"
    if [ "$(sha256 "$archive")" != "$sum" ]; then
        rm -f "$archive"
        fail "checksum mismatch: $file; retry the download"
    fi
    echo "windows-deps: extracting $name"
    tar tf "$archive" >"$tmp/entries" || fail "cannot list $file"
    if grep -q '^ucrt64/' "$tmp/entries"; then
        tar xf "$archive" -C "$root" ucrt64 || fail "cannot extract $file"
    fi
done <"$tmp/closure"

# Boost is used only for headers by Dynarmic; no Windows Boost DLLs needed.
archive="$cache/boost_1_90_0.tar.bz2"
download "https://archives.boost.io/release/1.90.0/source/boost_1_90_0.tar.bz2" "$archive"
tar xf "$archive" -C "$root" --strip-components=1 boost_1_90_0/boost || fail "cannot extract Boost"
mkdir -p "$root/include"
# Prefer the release archive so a cgit outage doesn't block Windows builds.
elf_sha=ebfb1791bae850a20dbd4ede3908365d63a38c3677f89397d36ea5a706ec6f4a
if [ ! -f "$root/include/elf.h" ] || [ "$(sha256 "$root/include/elf.h")" != "$elf_sha" ]; then
    if ! curl -fL --connect-timeout 20 --max-time 90 -o "$tmp/musl.tar.gz" \
            "https://musl.libc.org/releases/musl-1.2.5.tar.gz" ||
       ! tar xOf "$tmp/musl.tar.gz" musl-1.2.5/include/elf.h >"$tmp/elf.h" ||
       [ "$(sha256 "$tmp/elf.h")" != "$elf_sha" ]; then
        echo "windows-deps: musl archive unavailable or invalid, trying cgit" >&2
        download "https://git.musl-libc.org/cgit/musl/plain/include/elf.h?h=v1.2.5" "$tmp/cgit-elf.h"
        [ "$(sha256 "$tmp/cgit-elf.h")" = "$elf_sha" ] || fail "invalid musl elf.h"
        mv "$tmp/cgit-elf.h" "$tmp/elf.h"
    fi
    mv "$tmp/elf.h" "$root/include/elf.h"
fi
echo "MSYS2 UCRT64 + Boost 1.90.0" >"$root/.ready"
