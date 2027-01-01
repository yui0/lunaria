#!/bin/sh
# Download one file: sh scripts/download.sh <url> <output>
# The one place that decides how the build retries.  curl --retry alone does
# not cover receive errors such as 56, so the loop is here; it continues a
# partial file when the server allows it.  <output> appears only when complete.
set -eu
[ $# -eq 2 ] || { echo "usage: download.sh <url> <output>" >&2; exit 2; }
url=$1 out=$2 part=$2.part
tries=${DOWNLOAD_TRIES:-6}
command -v curl >/dev/null || { echo "download: missing curl" >&2; exit 1; }
mkdir -p "$(dirname "$out")"
rm -f "$part"   # an older partial file may belong to another version
try=1 delay=1
while :; do
    status=0
    if [ -s "$part" ]; then
        http=$(curl -fsSL --connect-timeout 20 --speed-limit 1 --speed-time 60 \
            -w '%{http_code}' -C - -o "$part" "$url") || status=$?
    else
        http=$(curl -fsSL --connect-timeout 20 --speed-limit 1 --speed-time 60 \
            -w '%{http_code}' -o "$part" "$url") || status=$?
    fi
    [ "$status" -ne 0 ] || break
    case "$status:$http" in
        33:*|22:416) rm -f "$part" ;;             # cannot continue: start over
        22:408|22:429|22:5??) ;;                  # the server may recover
        5:*|6:*|7:*|16:*|18:*|28:*|35:*|52:*|55:*|56:*|92:*) ;;
        *) try=$tries ;;                          # 404, disk full, ...
    esac
    if [ "$try" -ge "$tries" ]; then
        rm -f "$part"
        echo "download: failed (curl $status, HTTP ${http:-000}): $url" >&2
        exit 1
    fi
    echo "download: curl $status, retry $try/$((tries - 1)) in ${delay}s: $url" >&2
    sleep "$delay"
    try=$((try + 1)) delay=$((delay * 2))
done
[ -e "$part" ] || : > "$part"
mv -f "$part" "$out"
