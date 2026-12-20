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
# Omarchy 4.6.1 ships libdisplay-info.so.3. Newer packages link against
# .so.4, which would prevent the recovery desktop from loading. Build
# against the matching ABI in the disposable development root only.
tar -xzf /work/downloads/libdisplay-info-0.3.0.tar.gz -C devel/tmp
chroot devel bash -ec '
    cd /tmp/libdisplay-info-0.3.0
    meson setup --prefix=/usr --buildtype=release --wrap-mode=nodownload out
    meson install -C out'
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
    meson compile -C out -j 6
    readelf -d out/libwlroots-0.20.so | grep -F "[libdisplay-info.so.3]"
    /usr/lib/ld-linux-aarch64.so.1 --library-path "$PWD/out" /usr/bin/labwc --version'
install -Dm755 out/libwlroots-0.20.so /build/root/usr/local/lib/henge/libwlroots-0.20.so
install -Dm644 LICENSE /build/root/usr/local/share/henge/source/wlroots.LICENSE
