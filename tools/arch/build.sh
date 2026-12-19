#!/bin/bash
# Build the optional iOS Arch guest without mounting a filesystem on the Mac.
set -euo pipefail
case "${1:-}" in
    --display) display=1 ;;
    "") display=0 ;;
    *) echo "Usage: $0 [--display]" >&2; exit 2 ;;
esac
src=$(cd "$(dirname "$0")" && pwd)
out="${ARCH_OUTPUT:-$src/../../build/arch-wayland}"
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
download https://gitlab.freedesktop.org/wlroots/wlroots/-/archive/0.20.2/wlroots-0.20.2.tar.gz \
    972c7ac44b17828f4702bfae7cd8347346a3fb5b2c1076cfa2c3fcedac5ec343
download https://codeload.github.com/labwc/labwc/tar.gz/refs/tags/0.20.3 \
    1e70a5b74f149c5b47da76063dbdf967c44b2d7b6e94d3fdf65f70fc252f65c9 labwc-0.20.3.tar.gz
# The boot-time display update also carries Zink for installed GPU guests.
download https://codeload.github.com/KhronosGroup/Vulkan-Headers/tar.gz/refs/tags/v1.4.357 \
    7dc0dbcf1d49dd3d7da3761c251c6097dfbaac475321a4a8a99269d3d5abecdc Vulkan-Headers-1.4.357.tar.gz
download https://archive.mesa3d.org/mesa-25.1.9.tar.xz \
    412df33a1bb3c785ed698555a3972118a37c458e7accf6ae53f4bb87b3db454a
if (( display )); then
    # Match the GPU protocol already pinned to this installer.
    test -s "$out/payload/graphics-v1"
else
    download https://cdn.kernel.org/pub/linux/kernel/v6.x/linux-6.12.122.tar.xz \
        9996dbb27157f37ead16b49d64fef540a5a49e87165aeb129dd088d1dfc18f3a
fi

# Snapshot all inputs before the slow part. Editing source while an image
# builds must never change a running script or mix compositor versions.
mkdir "$stage/src" "$stage/out"
cp "$src"/{Dockerfile,build.sh,build-wlroots.sh,build-labwc.sh,labwc.patch,configure.sh,create-image.sh,desktop.sh,profile} \
    "$src"/{dawn.svg,henge.dts,display-init.c,pack-display.sh,kernel.config,pack.py,package.py,pacman.conf,wlroots.patch} \
    "$src"/{henge-output.h,henge-composite.c,henge-helper.c,henge-convert.h,henge-video,metal-device.h,metal-wire.h} \
    "$src"/{helper-wire.h,henge-link.h,video-wire.h,va-driver.c,va-decode.h,va-hevc.h,va-scale.h} "$stage/src/"
mkdir "$stage/src/vulkan"
cp "$src"/vulkan/*.* "$src"/vulkan/henge-software "$stage/src/vulkan/"
docker build --platform linux/arm64 --iidfile "$stage/docker-id" - < "$stage/src/Dockerfile"
if (( display )); then cp "$out/payload/graphics-v1" "$stage/out/"; fi
docker run --rm --platform linux/arm64 -e DISPLAY_ONLY="$display" \
    -v "$stage/src:/work/guest:ro" -v "$out/downloads:/work/downloads:ro" -v "$stage/out:/out" \
    "$(cat "$stage/docker-id")" bash /work/guest/create-image.sh
mkdir -p "$out/payload"
test -s "$stage/out/display/display.cpio.gz"
if [[ -d "$out/payload/display" ]]; then mv "$out/payload/display" "$stage/previous-display"; fi
mv "$stage/out/display" "$out/payload/display"
if (( display )); then
    (cd "$out/payload/display" && shasum -a 256 *)
    exit 0
fi
if [[ -n ${ARCH_PREVIEW:-} ]]; then
    cp "$ARCH_PREVIEW" "$stage/out/desktop.png"
fi
python3 "$stage/src/package.py" "$stage/out" "$out"
for f in Image henge.dtb arch.hvsparse.xz desktop.png graphics-v1 installer.json; do
    test -s "$stage/out/$f"
    mv "$stage/out/$f" "$out/payload/$f"
done
mv "$stage/out/packages.txt" "$out/packages.txt"
(cd "$out/payload" && shasum -a 256 Image henge.dtb arch.hvsparse.xz desktop.png)
