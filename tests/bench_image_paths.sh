#!/bin/bash
# In a macOS guest with the "images" controller. The low bit enables
# byte refills, the high bit selects indexed SIMD streams.
set -euo pipefail
export LC_ALL=C
bench=$(cd "$(dirname "$1")" && pwd)/$(basename "$1")
daily=$(cd "$(dirname "$2")" && pwd)/$(basename "$2")
jpeg=$(cd "$(dirname "$3")" && pwd)/$(basename "$3")
test -x "$bench" && test -x "$daily" && test -r "$jpeg" && test -x "$HENGE_DAILY_SWITCH"
run=$(mktemp -d /tmp/HengeImages.XXXXXX)
trap 'rm -rf "$run"' EXIT
cd "$run"
"$daily" prepare
"$bench" draw "$jpeg" 2 >/dev/null
"$bench" thumb "$jpeg" 2 >/dev/null
"$bench" permute - 1 >/dev/null
trial=0
for setting in 0 1 3 2 2 3 1 0 3 2 0 1 1 0 2 3; do
    trial=$((trial+1))
    "$HENGE_DAILY_SWITCH" "$trial" "$setting"
    echo "trial $trial $setting"
    "$bench" draw "$jpeg" 11 > samples
    "$bench" thumb "$jpeg" 11 >> samples
    "$bench" permute - 17 >> samples
    awk '{print $1,$4}' samples | sort -u > "hash$trial"
    test "$(wc -l < "hash$trial")" -eq 5
    if [[ $trial == 1 ]]; then cat hash1; fi
    cmp hash1 "hash$trial"
    awk '{print $1,$2,$3}' samples
    "$daily" text
    "$daily" pdf
    "$daily" web-check > web
    grep '^web-check ok' web
    "$daily" pdf-check > pdf
    grep '^pixels ' pdf > "check$trial"
    grep '^pixels ' web >> "check$trial"
    test "$(wc -l < "check$trial")" -eq 22
    cmp check1 "check$trial"
    echo "verified $trial"
done
