#!/bin/bash
# Run in a logged-in macOS guest with the controller described in docs/jit-gather.md.
set -euo pipefail
export LC_ALL=C
if [[ ${HENGE_DAILY_ARCHIVE:-0} == 1 ]]; then source "$(dirname "$0")/bench_zip.sh"; fi
daily=$(cd "$(dirname "$1")" && pwd)/$(basename "$1")
test -x "$daily"
test -x "$HENGE_DAILY_SWITCH"
run=$(mktemp -d /tmp/HengeColor.XXXXXX)
trap 'rm -rf "$run"' EXIT
cd "$run"
"$daily" prepare
if [[ ${HENGE_DAILY_ARCHIVE:-0} == 1 ]]; then prepare_zip 400000; fi
mkdir quick export-1
thumbs() {
    qlmanage -t -s 256 -o quick assets/*.jpg > quick.log 2>&1 || { cat quick.log; return 1; }
}
convert() {
    sips --resampleWidth 768 --matchTo "/System/Library/ColorSync/Profiles/sRGB Profile.icc" \
        assets/*.jpg --out export-1 > convert.log 2>&1 || { cat convert.log; return 1; }
}
TIMEFORMAT='elapsed %3R'
# Prime the services once before the paired trials.
thumbs
convert
"$daily" document
"$daily" pdf
trial=0
order=(0 1 1 0 1 0 0 1)
if [[ ${HENGE_DAILY_REVERSE:-0} == 1 ]]; then order=(1 0 0 1 0 1 1 0); fi
for enabled in "${order[@]}"; do
    trial=$((trial+1))
    "$HENGE_DAILY_SWITCH" "$trial" "$enabled"
    echo "trial $trial $enabled"
    if [[ ${HENGE_DAILY_ARCHIVE:-0} == 1 ]]; then time_zip; fi
    "$daily" pdf >/dev/null
    for repeat in 1 2 3; do
        "$daily" pdf
        "$daily" document
        rm -f quick/*.png export-1/*.jpg
        echo quick
        { time thumbs; } 2>&1
        echo export
        { time convert; } 2>&1
        for f in assets/*.jpg; do
            test -s "quick/${f##*/}.png"
            test -s "export-1/${f##*/}"
        done
    done
    "$daily" text
    {
        "$daily" verify
        "$daily" document-check
        "$daily" thumbnails-check
    } > images
    grep '^pixels ' images > "check-$trial"
    test "$(wc -l < "check-$trial")" -eq 48
    cmp check-1 "check-$trial"
    echo "verified $trial"
done
