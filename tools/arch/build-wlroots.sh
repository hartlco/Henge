#!/bin/bash
# Keep the signed Arch packages, including the stock compositor, intact.
# Build a private wlroots library against the same distribution in a throwaway
# copy. None of the development tools go into the guest filesystem.
set -euo pipefail
cd /build
test -f root/usr/lib/libwlroots-0.20.so
src=/work/guest
cp -a --reflink=auto root devel
pacman --config "$src/pacman.conf" --root /build/devel --hookdir /build/hooks --noconfirm \
    -S --needed gcc meson ninja pkgconf python wayland-protocols
tar -xzf /work/downloads/wlroots-0.20.2.tar.gz -C devel/tmp
cd devel/tmp/wlroots-0.20.2
patch -p1 < "$src/wlroots.patch"
cp "$src"/{henge-composite.c,metal-*.h} render/pixman/
cp "$src"/{henge-output.h,metal-wire.h} backend/headless/
# Current libinput headers add a camera-cover switch unknown to wlroots 0.20.
chroot /build/devel bash -ec '
    cd /tmp/wlroots-0.20.2
    meson setup --buildtype=release -Dc_args=-Wno-error=switch -Dexamples=false \
        -Dbackends=libinput,drm,x11 -Drenderers=[] -Dallocators=[] -Dxwayland=enabled out
    meson compile -C out -j 6'
install -Dm755 out/libwlroots-0.20.so /build/root/usr/local/lib/henge/libwlroots-0.20.so
install -Dm644 LICENSE /build/root/usr/local/share/henge/source/wlroots.LICENSE
chroot /build/root /usr/lib/ld-linux-aarch64.so.1 --library-path /usr/local/lib/henge /usr/bin/labwc --version

if (( DISPLAY_ONLY )); then exit 0; fi

# Use the guest's libva headers and ABI. Keep the signed FFmpeg and
# Mesa packages in place. The compositor does not load the video driver.
mkdir /build/devel/tmp/video
cp "$src"/{va-driver.c,va-decode.h,va-hevc.h,va-scale.h,video-wire.h} /build/devel/tmp/video/
chroot /build/devel gcc -std=gnu23 -Wall -Wextra -Werror -fPIC -shared -pthread -O2 -s \
    -o /tmp/video/henge_drv_video.so /tmp/video/va-driver.c
install -Dm755 /build/devel/tmp/video/henge_drv_video.so /build/root/usr/lib/dri/henge_drv_video.so
chroot /build/root ffmpeg -hide_banner -encoders > /build/encoders
for codec in h264_vaapi hevc_vaapi; do grep -q " $codec " /build/encoders; done
