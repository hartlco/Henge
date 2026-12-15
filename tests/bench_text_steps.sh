#!/bin/bash
# Time edits through AppKit display, without the 40 ms pacing delay.
set -euo pipefail
daily=$(cd "$(dirname "$1")" && pwd)/$(basename "$1")
run=$(mktemp -d /tmp/HengeEdits.XXXXXX)
trap 'rm -rf "$run"' EXIT
cd "$run"
"$daily" prepare
trial=0
order=(0 1 1 0 1 0 0 1)
if [[ ${HENGE_DAILY_REVERSE:-0} == 1 ]]; then order=(1 0 0 1 0 1 1 0); fi
for enabled in "${order[@]}"; do
    trial=$((trial+1))
    "$HENGE_DAILY_SWITCH" "$trial" "$enabled"
    echo "trial $trial $enabled"
    "$daily" text >/dev/null
    "$daily" text-steps > timings
    test "$(grep -c '^edit ' timings)" -eq 80
    cat timings
    echo "verified $trial"
done
