#!/bin/sh
# Export the C host API without exporting Dynarmic's C++ implementation.
# Usage: sh scripts/windows-exports.sh <nm> <output.def> <objects...>
# SPDX-License-Identifier: MPL-2.0
set -eu

[ $# -ge 3 ] || { echo "usage: windows-exports.sh <nm> <output> <objects...>" >&2; exit 1; }
nm=$1 output=$2
shift 2
tmp="$output.tmp.$$"
trap 'rm -f "$tmp" "$tmp.nm"' EXIT HUP INT TERM
"$nm" -g --defined-only "$@" >"$tmp.nm"
awk '
NF == 3 {
    kind = $2; name = $3
    if (name ~ /^(_Z|__|_GLOBAL_)/ || name !~ /^[A-Za-z_][A-Za-z0-9_]*$/) next
    if (length(kind) == 1 && index("TW", kind)) sym[name] = ""
    else if (length(kind) == 1 && index("BDRCV", kind)) sym[name] = " DATA"
}
END { for (name in sym) print "  " name sym[name] }
' "$tmp.nm" | LC_ALL=C sort >"$tmp"
[ -s "$tmp" ] || { echo "windows-exports: no C exports found" >&2; exit 1; }
{ echo EXPORTS; cat "$tmp"; } >"$output"
