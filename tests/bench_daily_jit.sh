#!/bin/bash
# Compare two JIT settings in one boot. The host acknowledges every switch,
# including repeated settings, so both modes start with cold translations.
set -euo pipefail
export LC_ALL=C
daily=$(cd "$(dirname "$1")" && pwd)/$(basename "$1")
rows=$(cd "$(dirname "$2")" && pwd)/$(basename "$2")
test -x "$daily" && test -x "$rows" && test -x "$HENGE_DAILY_SWITCH"
run=$(mktemp -d /tmp/HengeDailyJIT.XXXXXX)
trap 'rm -rf "$run"' EXIT
cd "$run"
"$daily" prepare
# A second pass reverses each pair and primes WebKit before measuring.
# Keep the first pass separate so first-use costs remain visible.
order=(0 1 1 0 1 0 0 1)
if [[ ${HENGE_DAILY_REVERSE:-0} == 1 ]]; then
    order=(1 0 0 1 0 1 1 0)
    "$daily" web-check > /dev/null
fi
trial=0
for enabled in "${order[@]}"; do
    trial=$((trial+1))
    "$HENGE_DAILY_SWITCH" "$trial" "$enabled"
    echo "trial $trial $enabled"
    "$daily" pdf > /dev/null
    "$rows" > /dev/null
    "$rows" > "rows-$trial"
    grep '^rows reference ' "rows-$trial" > "references-$trial"
    test "$(wc -l < "references-$trial")" -eq 6
    cmp references-1 "references-$trial"
    grep '^rows time .* row ' "rows-$trial"
    for batch in 1 2 3; do "$daily" pdf; done
    "$daily" web-check > "web-$trial"
    grep '^web-check ok ' "web-$trial"
    "$daily" pdf-check > "pdf-$trial"
    grep '^pixels ' "pdf-$trial" > "images-$trial"
    test "$(wc -l < "images-$trial")" -eq 18
    grep '^pixels ' "web-$trial" >> "images-$trial"
    test "$(wc -l < "images-$trial")" -eq 22
    cmp images-1 "images-$trial"
    echo "verified $trial"
done
