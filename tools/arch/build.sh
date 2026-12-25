#!/bin/bash
# Build only the Omarchy boot overlay. The installer lives in henge-omarchy.
set -euo pipefail
if (( $# > 1 )) || [[ $# == 1 && $1 != --display ]]; then
    echo "Usage: $0 [--display]" >&2
    exit 2
fi
src=$(cd "$(dirname "$0")" && pwd)
out="${OMARCHY_OUTPUT:-$src/../../build/omarchy}"
mkdir -p "$out/downloads"
out=$(cd "$out" && pwd)
stage=$(mktemp -d "$out/bundle.XXXXXX")
trap 'rm -rf "$stage"' EXIT

download() {
    local file="$out/downloads/${3:-${1##*/}}"
    if ! test -s "$file"; then
        curl --fail --location --retry 4 --proto '=https' --proto-redir '=https' "$1" -o "$stage/download"
        mv "$stage/download" "$file"
    fi
    echo "$2  $file" | shasum -a 256 -c -
}
download https://mirrors.dotsrc.org/archlinuxarm/aarch64/core/archlinuxarm-keyring-20240419-2-any.pkg.tar.xz \
    3cb36869edfe413672a6e932cc55d7f8386e1a9d3b38663cfb3bc6fe0d146e21
download https://gitlab.freedesktop.org/emersion/libdisplay-info/-/archive/0.3.0/libdisplay-info-0.3.0.tar.gz \
    2b467e3336aec63819d6aca28d7310d3dc7415b2b3a3c3a5aec9d3727053c078
download https://gitlab.freedesktop.org/wlroots/wlroots/-/archive/0.20.2/wlroots-0.20.2.tar.gz \
    972c7ac44b17828f4702bfae7cd8347346a3fb5b2c1076cfa2c3fcedac5ec343
download https://codeload.github.com/labwc/labwc/tar.gz/refs/tags/0.20.3 \
    1e70a5b74f149c5b47da76063dbdf967c44b2d7b6e94d3fdf65f70fc252f65c9 labwc-0.20.3.tar.gz
# The boot-time display update also carries Zink for installed GPU guests.
download https://codeload.github.com/KhronosGroup/Vulkan-Headers/tar.gz/refs/tags/v1.4.357 \
    7dc0dbcf1d49dd3d7da3761c251c6097dfbaac475321a4a8a99269d3d5abecdc Vulkan-Headers-1.4.357.tar.gz
download https://archive.mesa3d.org/mesa-25.1.9.tar.xz \
    412df33a1bb3c785ed698555a3972118a37c458e7accf6ae53f4bb87b3db454a

# Build the overlay and its corresponding source archive from one snapshot.
mkdir "$stage/src" "$stage/out"
cp "$src"/{Dockerfile,build.sh,build-wlroots.sh,build-labwc.sh,labwc.patch,build-display.sh} \
    "$src"/{henge.dts,display-init.c,omarchy-overlay.sh,omarchy.patch,pack-display.sh,pacman.conf,wlroots.patch} \
    "$src"/{henge-output.h,henge-composite.c,henge-helper.c,henge-convert.h,henge-video,metal-device.h,metal-wire.h} \
    "$src"/{helper-wire.h,henge-link.h,video-wire.h,va-driver.c,va-decode.h,va-hevc.h,va-scale.h} "$stage/src/"
mkdir "$stage/src/vulkan"
cp "$src"/vulkan/*.* "$src"/vulkan/henge-software "$stage/src/vulkan/"
docker build --platform linux/arm64 --iidfile "$stage/docker-id" - < "$stage/src/Dockerfile"
docker run --rm --platform linux/arm64 \
    -v "$stage/src:/work/guest:ro" -v "$out/downloads:/work/downloads:ro" -v "$stage/out:/out" \
    "$(cat "$stage/docker-id")" bash /work/guest/build-display.sh
test -s "$stage/out/display/display.cpio.gz"
test -s "$stage/out/graphics-v1"
if [[ -d "$out/payload" ]]; then mv "$out/payload" "$stage/previous"; fi
mv "$stage/out" "$out/payload"
(cd "$out/payload" && shasum -a 256 graphics-v1 display/*)
