#!/bin/bash
# Run in a logged-in Mac desktop. All inputs are generated in a new directory.
set -euo pipefail
export LC_ALL=C
client=$(cd "$(dirname "$1")" && pwd)/$(basename "$1")
test -x "$client"
run=$(mktemp -d /tmp/HengeDailyBench.XXXXXX)
trap 'rm -rf "$run"' EXIT
cd "$run"
"$client" --identify
"$client" prepare

index=0
mark() {
    printf 'mark %d %s\n' "$index" "$1"
    if [[ -n "${HENGE_DAILY_MARK:-}" ]]; then "$HENGE_DAILY_MARK" "$index" "$1"; fi
    index=$((index+1))
}
thumbnails() {
    mkdir "quick-$pass"
    qlmanage -t -s 256 -o "quick-$pass" assets/*.jpg > quick.log 2>&1 || { cat quick.log; return 1; }
    for f in assets/*.jpg; do test -s "quick-$pass/${f##*/}.png"; done
}
archive() {
    ditto -c -k assets "notes-$pass.zip"
    ditto -x -k "notes-$pass.zip" "unpacked-$pass"
    diff -qr assets "unpacked-$pass"
}
export_photos() {
    mkdir "export-$pass"
    sips --resampleWidth 768 --matchTo "/System/Library/ColorSync/Profiles/sRGB Profile.icc" \
        assets/*.jpg --out "export-$pass" > sips.log 2>&1 || { cat sips.log; return 1; }
    sips -g pixelWidth -g pixelHeight "export-$pass"/*.jpg > sizes.log
    test "$(grep -c 'pixelWidth: 768' sizes.log)" = 12
    test "$(grep -c 'pixelHeight: 512' sizes.log)" = 12
}
# The callback acknowledges a Henge counter snapshot before starting the timer.
for ((pass=1;pass<=${HENGE_DAILY_ROUNDS:-1};pass++)); do
    echo "pass $pass"
    for task in idle control text archive thumbnails pdf web export_photos; do
        mark "$task"
        case "$task" in
            idle) sleep 5 ;;
            archive|thumbnails|export_photos) { time -p "$task"; } ;;
            *) "$client" "$task" ;;
        esac
        echo "completed $task"
    done
done
mark end
