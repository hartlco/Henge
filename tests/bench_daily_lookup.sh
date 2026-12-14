#!/bin/bash
# Follow-up with an engine supporting HV_NATIVE_VIMAGE. The host callback
# takes trial index and setting, then waits for the switch to settle.
set -euo pipefail
export LC_ALL=C
client=$(cd "$(dirname "$1")" && pwd)/$(basename "$1")
test -x "$client" && test -x "$HENGE_DAILY_SWITCH"
run=$(mktemp -d /tmp/HengeDailyLookup.XXXXXX)
trap 'rm -rf "$run"' EXIT
cd "$run"
"$client" prepare
trial=0
for enabled in 0 1 1 0 1 0 0 1; do
    trial=$((trial+1))
    "$HENGE_DAILY_SWITCH" "$trial" "$enabled"
    echo "trial $trial $enabled"
    for batch in 0 1 2 3; do
        echo "batch $batch"
        "$client" pdf
        mkdir "out-$trial-$batch"
        { time -p sips --resampleWidth 768 --matchTo "/System/Library/ColorSync/Profiles/sRGB Profile.icc" \
            assets/*.jpg --out "out-$trial-$batch" > sips.log; }
        test "$(find "out-$trial-$batch" -name '*.jpg' -size +0 -type f | wc -l)" -eq 12
    done
    # Compare one complete PDF rendering and the final export batch in each trial.
    ln -s "out-$trial-3" export-1
    "$client" verify > "check-$trial"
    grep '^pixels ' "check-$trial" > "pixels-$trial"
    test "$(wc -l < "pixels-$trial")" -eq 30
    cmp pixels-1 "pixels-$trial"
    unlink export-1
    echo "verified $trial"
done
