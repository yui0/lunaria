#!/usr/bin/env bash
# Bundle the Mach-O dependency closure and use relocatable @rpath names.
# Usage: bash scripts/bundle-macos.sh <stage-dir>
# Runs with macOS's /bin/bash 3.2 (no associative arrays, no readlink -f).
set -euo pipefail

fail() { echo "bundle-macos: $*" >&2; exit 1; }
[[ $# -eq 1 ]] || fail "usage: bundle-macos.sh <stage-dir>"

# Like Python's Path.resolve() for an existing file: follow symlinks.
resolve_path() {
    local p=$1 link n=0 dir
    while [[ -L $p && $n -lt 40 ]]; do
        link=$(readlink "$p")
        case $link in /*) p=$link ;; *) p=$(dirname "$p")/$link ;; esac
        n=$((n + 1))
    done
    dir=$(cd "$(dirname "$p")" && pwd -P) || return 1
    printf '%s/%s\n' "$dir" "$(basename "$p")"
}

otool=${MAC_OTOOL:-otool}
install_name_tool=${MAC_INSTALL_NAME_TOOL:-install_name_tool}
stage=$(cd "$1" && pwd -P)
here=$(cd "$(dirname "$0")/.." && pwd -P)
libdir=$stage/lib
mkdir -p "$libdir"
deps=${MAC_DEPS:-$here/.deps}
search=("$stage/runtime" "$libdir" "$here/runtime" "$deps/lib")
browser=$stage/luna-browser/luna-browser

# Work queue of (destination, original) pairs, processed in order.
qdest=() qsrc=()
enqueue() { qdest+=("$1"); qsrc+=("$2"); }
enqueue "$stage/lunaria" "$here/lunaria"
# luna-browser is the WebView engine used when no Chrome is installed.  It is
# an executable one directory below the bundle root, so ../lib and ../runtime
# are where its bundled libraries are.
[[ -f $browser ]] && enqueue "$browser" "$here/luna-browser/luna-browser"
if [[ -d $stage/runtime ]]; then
    for p in "$stage"/runtime/*; do
        [[ -f $p ]] && enqueue "$p" "$here/runtime/${p##*/}"
    done
fi

# ANGLE loads its Vulkan driver through a manifest, so otool's dependency
# closure cannot discover it. Ship the driver and its own dependency closure.
driver=$deps/lib/libMoltenVK.dylib
manifest=$deps/lib/moltenvk_icd.json
[[ -f $driver && -f $manifest ]] || fail "missing MoltenVK driver; run make macos-deps"
cp -p "$driver" "$libdir/libMoltenVK.dylib"
enqueue "$libdir/libMoltenVK.dylib" "$driver"
sed -E 's#("library_path"[[:space:]]*:[[:space:]]*)"([^"\\]|\\.)*"#\1"./libMoltenVK.dylib"#' \
    "$manifest" >"$libdir/moltenvk_icd.json"
grep -q '"library_path"[[:space:]]*:[[:space:]]*"\./libMoltenVK\.dylib"' "$libdir/moltenvk_icd.json" \
    || fail "cannot rewrite library_path in $manifest"
# HarfBuzz is opened dynamically by the text renderer. Include its dependency
# closure explicitly so a clean Mac gets the same shaping as the build host.
shaper=$deps/lib/libharfbuzz.0.dylib
[[ -f $shaper ]] || fail "missing HarfBuzz; run make macos-deps"
cp -p "$shaper" "$libdir/libharfbuzz.0.dylib"
enqueue "$libdir/libharfbuzz.0.dylib" "$shaper"

NL=$'\n'
seen=$NL
is_seen() { [[ $seen == *"$NL$1$NL"* ]]; }

# A dylib lists its own install name among its load commands (the first
# line of `otool -L`); it is not something to be found and bundled.
install_id() {
    local out
    out=$("$otool" -D "$1") || fail "$otool -D $1 failed"
    printf '%s\n' "$out" | sed -n '2{s/^[[:space:]]*//;s/[[:space:]]*$//;p;}'
}

# Universal dylibs print a heading for each architecture. Only load-command
# lines carry a compatibility version; headings are not dependencies.
dependencies() {
    local out own=
    out=$("$otool" -L "$1") || fail "$otool -L $1 failed"
    if [[ $1 != "$stage/lunaria" && $1 != "$browser" ]]; then own=$(install_id "$1"); fi
    printf '%s\n' "$out" | sed -n 's/^[[:space:]]*\(.*\) (compatibility version.*/\1/p' \
        | while IFS= read -r name; do [[ $name == "$own" ]] || printf '%s\n' "$name"; done
}

resolve_dep() {  # resolve_dep <name> <source>
    local name=$1 source=$2 c candidates=()
    case $name in
        @loader_path/*) candidates=("$(dirname "$source")/${name#@loader_path/}") ;;
        @executable_path/*) candidates=("$here/${name#@executable_path/}") ;;
        @rpath/*) for c in "${search[@]}"; do candidates+=("$c/${name#@rpath/}"); done ;;
        *)
            candidates=("$name")
            if [[ ${MACOS_CROSS:-} == 1 ]]; then
                for c in "${search[@]}"; do candidates+=("$c/${name##*/}"); done
            fi ;;
    esac
    for c in "${candidates[@]}"; do
        if [[ -f $c ]]; then resolve_path "$c"; return 0; fi
    done
    return 1
}

add_rpath() {  # add_rpath <path> <rpath>; an existing rpath is fine
    local err
    if ! err=$("$install_name_tool" -add_rpath "$2" "$1" 2>&1 >/dev/null); then
        grep -qi duplicate <<<"$err" || fail "$err"
    fi
}

i=0
while (( i < ${#qdest[@]} )); do
    dest=${qdest[$i]} source=${qsrc[$i]}
    i=$((i + 1))
    is_seen "$dest" && continue
    seen+="$dest$NL"
    needs_rpath=false
    deplist=$(dependencies "$dest")
    while IFS= read -r name; do
        [[ -n $name ]] || continue
        case $name in /usr/lib/*|/System/*) continue ;; esac
        if [[ $name == "@rpath/${dest##*/}" || $name == "$source" || $name == "$dest" ]]; then
            continue  # own dylib ID
        fi
        needs_rpath=true
        original=$(resolve_dep "$name" "$source") || fail "missing dependency $name (from $source)"
        base=${original##*/}
        if [[ -f $stage/runtime/$base ]]; then target=$stage/runtime/$base; else target=$libdir/$base; fi
        [[ -e $target ]] || cp -p "$original" "$target"
        chmod u+w "$target"
        "$install_name_tool" -change "$name" "@rpath/${target##*/}" "$dest"
        enqueue "$target" "$original"
    done <<<"$deplist"
    if [[ $dest == "$browser" && $needs_rpath == true ]]; then
        add_rpath "$dest" @loader_path/../lib
        add_rpath "$dest" @loader_path/../runtime
    fi
    if [[ $dest != "$stage/lunaria" && $dest != "$browser" ]]; then
        "$install_name_tool" -id "@rpath/${dest##*/}" "$dest"
        # A dylib may need another bundled dylib before main() is entered.
        # System-only dylibs need no search paths; prebuilt universal drivers
        # can have insufficient load-command padding for unnecessary rpaths.
        if [[ $needs_rpath == true ]]; then
            add_rpath "$dest" @loader_path
            add_rpath "$dest" @loader_path/../lib
            add_rpath "$dest" @loader_path/../runtime
        fi
    fi
done

# Rewriting Mach-O load commands invalidates existing ARM64 ad-hoc signatures.
while IFS= read -r dest; do
    [[ -n $dest ]] || continue
    if [[ ${MACOS_CROSS:-} == 1 ]]; then
        rcodesign sign "$dest"
    else
        codesign --force --sign - "$dest"
    fi
done <<<"$seen"
