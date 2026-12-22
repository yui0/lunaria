#!/bin/sh
# Turn the pre-rendered scripts/lunaria-icon.png (1024x1024) into an .icns.
# Usage: sh scripts/make-icon.sh OUT.icns
# The PNG is drawn by scripts/make-icon.py, needed only to change the artwork.
set -eu

fail() { echo "make-icon: $*" >&2; exit 1; }
[ $# -eq 1 ] || fail "usage: make-icon.sh OUT.icns"
out=$1
master=$(cd "$(dirname "$0")" && pwd)/lunaria-icon.png
[ -s "$master" ] || fail "missing $master"

if [ "${MACOS_CROSS:-}" = 1 ]; then
    be32() {  # 32-bit big-endian integer
        # shellcheck disable=SC2059
        printf "$(printf '\\%03o\\%03o\\%03o\\%03o' \
            $(($1 >> 24 & 255)) $(($1 >> 16 & 255)) $(($1 >> 8 & 255)) $(($1 & 255)))"
    }
    size=$(($(wc -c <"$master")))
    # ic10 contains a 1024px PNG, including its alpha channel.
    { printf icns; be32 $((size + 16)); printf ic10; be32 $((size + 8)); cat "$master"; } >"$out"
    exit 0
fi

work=$(mktemp -d "${TMPDIR:-/tmp}/lunaria-icon.XXXXXX")
trap 'rm -rf "$work"' EXIT HUP INT TERM
iconset=$work/Lunaria.iconset
mkdir "$iconset"
for size in 16 32 128 256 512; do
    for scale in 1 2; do
        px=$((size * scale))
        name=icon_${size}x${size}
        [ "$scale" = 1 ] || name=$name@2x
        if [ "$px" = 1024 ]; then
            cp "$master" "$iconset/$name.png"
        else
            sips -z "$px" "$px" "$master" --out "$iconset/$name.png" >/dev/null
        fi
    done
done
iconutil -c icns "$iconset" -o "$out"
