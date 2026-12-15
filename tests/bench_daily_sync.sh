#!/bin/bash
# Host: bench_daily_sync.sh profile|lookup|jit|compression|images SHARE INPUT LOG
# Guest: use the same script as HENGE_DAILY_MARK or HENGE_DAILY_SWITCH.
set -euo pipefail

if [[ $1 =~ ^[0-9]+$ ]]; then
    [[ $HENGE_DAILY_SESSION =~ ^daily\.[[:alnum:]]+$ ]]
    url="http://10.0.2.4/$HENGE_DAILY_SESSION"
    printf '%s\n' "$2" | curl -fsS --noproxy '*' -T - "$url/request-$1"
    for i in {1..240}; do
        if [[ $(curl -fs --noproxy '*' "$url/ack-$1") == "$1" ]]; then exit 0; fi
        sleep 0.5
    done
    echo "No acknowledgement for step $1" >&2
    exit 1
fi

mode=$1
input=$3
log=$4
[[ -d $2 && -f $input && -w $input && -f $log ]]
case "$mode" in
    profile) start=0; last=$((8*${HENGE_DAILY_ROUNDS:-1})) ;;
    lookup) start=1; last=8; knob=HV_NATIVE_VIMAGE ;;
    jit) start=1; last=8; knob=HV_JIT_GATHER ;;
    compression) start=1; last=8; knob=HV_LOAD_FORWARD ;;
    images) start=1; last=16 ;;
    *) exit 2 ;;
esac
dir=$(mktemp -d "$2/daily.XXXXXXXX")
echo "In the guest shell run export HENGE_DAILY_SESSION=${dir##*/}"
for ((step=start; step<=last; step++)); do
    request="$dir/request-$step"
    deadline=$((SECONDS+600))
    until [[ -s $request ]]; do
        if (( SECONDS >= deadline )); then echo "Missing step $step" >&2; exit 1; fi
        sleep 0.25
    done
    offset=$(wc -c < "$log")
    if [[ $mode == profile ]]; then
        echo "knob HV_VIMAGE_MARK $step" >> "$input"
        for attempt in {1..120}; do
            if tail -c "+$((offset+1))" "$log" | grep -F "vImage mark $step:" >/dev/null; then break; fi
            sleep 0.25
        done
        tail -c "+$((offset+1))" "$log" | grep -F "vImage mark $step:"
    elif [[ $mode == images ]]; then
        read -r bits < "$request"
        [[ $bits =~ ^[0-3]$ ]]
        refill=$((bits & 1))
        indexed=$((bits >> 1))
        printf 'knob HV_JIT_REFILL %s\nknob HV_INDEXED_STREAMS %s\n' "$refill" "$indexed" >> "$input"
        sleep 5
        tail -c "+$((offset+1))" "$log" | grep -F "input: knob HV_JIT_REFILL $refill"
        tail -c "+$((offset+1))" "$log" | grep -F "input: knob HV_INDEXED_STREAMS $indexed"
    else
        read -r enabled < "$request"
        [[ $enabled == 0 || $enabled == 1 ]]
        echo "knob $knob $enabled" >> "$input"
        sleep 5
        if tail -c "+$((offset+1))" "$log" | grep -F "no knob $knob"; then exit 1; fi
        if [[ $mode == jit || $mode == compression ]]; then
            tail -c "+$((offset+1))" "$log" | grep -F "input: knob $knob $enabled"
        fi
    fi
    echo "$step" > "$dir/ack-$step"
done
