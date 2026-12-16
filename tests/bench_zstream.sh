#!/bin/bash
# Run once, or supply HENGE_DAILY_SWITCH to compare two settings in paired trials.
set -euo pipefail
export LC_ALL=C
source "$(dirname "$0")/bench_zip.sh"
daily=$(cd "$(dirname "$1")" && pwd)/$(basename "$1")
stream=$(cd "$(dirname "$2")" && pwd)/$(basename "$2")
work=$(mktemp -d /tmp/HengeStreams.XXXXXX)
trap 'rm -rf "$work"' EXIT
cd "$work"
"$daily" prepare
prepare_zip 40000
TIMEFORMAT='elapsed %3R'
trial=0
order=(baseline)
if [[ -n ${HENGE_DAILY_SWITCH:-} ]]; then
    order=(0 1 1 0 1 0 0 1)
    if [[ ${HENGE_DAILY_REVERSE:-0} == 1 ]]; then order=(1 0 0 1 0 1 1 0); fi
fi
for enabled in "${order[@]}"; do
    trial=$((trial+1))
    if [[ $enabled != baseline ]]; then "$HENGE_DAILY_SWITCH" "$trial" "$enabled"; fi
    echo "trial $trial $enabled"
    "$stream" 5 > "stream-$trial"
    cat "stream-$trial"
    awk '/^stream / {print $2, $3, $6, $7}' "stream-$trial" > "digest-$trial"
    test "$(wc -l < "digest-$trial")" -eq 10
    cmp digest-1 "digest-$trial"
    time_zip
    "$daily" pdf-check > verify
    grep '^pixels ' verify > "check-$trial"
    test "$(wc -l < "check-$trial")" -eq 18
    cmp check-1 "check-$trial"
    echo "verified $trial"
done
