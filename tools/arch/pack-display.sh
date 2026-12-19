#!/bin/bash
# Called in the same arm64 builder as build-wlroots.sh. Make an optional
# boot-time display bundle for both published installer device trees.
set -euo pipefail
src=/work/guest
out=/out/display
dir=$(mktemp -d)
trap 'rm -rf "$dir"' EXIT
mkdir -p "$dir"/{dev,newroot} "$out"
gcc -static -Os -s -Wall -Wextra -Werror -o "$dir/init" "$src/display-init.c" -lz
install -m755 "$1" "$dir/libwlroots-0.20.so"
install -m755 "$2" "$dir/henge-helper"
install -m755 /build/devel/tmp/labwc-0.20.3/out/labwc "$dir/labwc"
install -m755 /build/root/usr/local/lib/henge/gl/lib/libgallium-25.1.9.so "$dir/libgallium.so"
install -m755 /build/root/usr/local/bin/henge-gpu "$dir/henge-gpu"
install -m644 /build/devel/tmp/wlroots-0.20.2/LICENSE "$out/wlroots.LICENSE"
(
    cd /build/root/usr/local/share/henge/source
    cat mesa.LICENSE
    for file in mesa-licenses/* mesa-licenses/exceptions/*; do
        [[ -f "$file" ]] || continue
        printf '\n\n%s\n\n' "$file"
        cat "$file"
    done
) > "$out/mesa.LICENSE"
cd "$dir"
touch -d @0 . dev newroot init libwlroots-0.20.so henge-helper labwc libgallium.so henge-gpu
find . -print0 | LC_ALL=C sort -z | cpio --null --quiet --reproducible -o -H newc | gzip -n -9 > "$out/display.cpio.gz"
size=$(stat -c %s "$out/display.cpio.gz")
(( size <= 8 * 1024 * 1024 ))
# Base trees remain unchanged on disk. Switch only when the installed tree
# exactly matches one used to generate this pair. SPI 6 is reserved by Henge.
for version in 1 2; do
    if [[ $version == 1 ]]; then
        sed '/    vulkan@30230000 {/,/^    };/d' "$src/henge.dts" > base.dts
    else
        cp "$src/henge.dts" base.dts
    fi
    dtc -I dts -O dtb -o base.dtb base.dts
    hash=$(sha256sum base.dtb | cut -d' ' -f1)
    tree="$out/$hash.dtb"
    cp base.dtb "$tree"
    fdtput -t x "$tree" /chosen linux,initrd-start 0 76000000
    fdtput -t x "$tree" /chosen linux,initrd-end 0 "$(printf '%x' $((0x76000000 + size)))"
    fdtput -t i "$tree" /graphics@30200000 interrupts 0 6 4
done
