#!/bin/sh
# Install unmodified framework resources from Google's Android SDK Platform 31.
#
# Download: https://dl.google.com/android/repository/platform-31_r01.zip
# Usage: sh scripts/install-framework.sh platform-31_r01.zip [output-directory]
# Needs only unzip and sha1sum (or shasum on macOS).
set -eu

fail() { echo "install-framework: $*" >&2; exit 1; }
[ $# -ge 1 ] || fail "usage: install-framework.sh platform-31_r01.zip [output-directory]"
archive=$1
target=${2:-$(cd "$(dirname "$0")/.." && pwd)/runtime/framework-res}
sha1=ca5bcaa565cb37e9d287051d6dd0e49a5426ec29

command -v unzip >/dev/null || fail "missing unzip"
if command -v sha1sum >/dev/null; then
    sum=$(sha1sum "$archive" | awk '{print $1}')
elif command -v shasum >/dev/null; then
    sum=$(shasum -a 1 "$archive" | awk '{print $1}')
else
    fail "missing sha1sum (or shasum)"
fi
[ "$sum" = "$sha1" ] || fail "SDK Platform 31 archive checksum mismatch"

tmp=$(mktemp -d "${TMPDIR:-/tmp}/lunaria-framework.XXXXXX")
trap 'rm -rf "$tmp"' EXIT HUP INT TERM
unzip -p "$archive" android-12/android.jar >"$tmp/android.jar" || fail "android.jar not found in $archive"
mkdir -p "$target"
# unzip refuses absolute paths and strips ../ components.
unzip -qo "$tmp/android.jar" resources.arsc 'res/*' 'NOTICES/*' -d "$target" \
    || fail "cannot extract android.jar"
cat >"$target/SOURCE.txt" <<EOF
Android SDK Platform 31, revision 1
https://dl.google.com/android/repository/platform-31_r01.zip
SHA1 $sha1
resources.arsc, res/ and NOTICES/ copied without modification from android-12/android.jar
EOF
[ -s "$target/resources.arsc" ] || fail "resources.arsc missing after extraction"
echo "$target"
