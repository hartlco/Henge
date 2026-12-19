#!/bin/bash
# Keep the signed package on disk. This build of the same upstream release
# runs only on Henge's own desktop when the installed package still matches.
set -euo pipefail
src=/work/guest
cd /build/devel/tmp
tar -xzf /work/downloads/labwc-0.20.3.tar.gz
cd labwc-0.20.3
patch -p1 < "$src/labwc.patch"
chroot /build/devel bash -ec '
    cd /tmp/labwc-0.20.3
    meson setup --prefix=/usr --buildtype=release --wrap-mode=nodownload \
        -Dman-pages=disabled -Dlabnag=disabled -Dxwayland=enabled out
    meson compile -C out -j 5
    strip out/labwc
    out/labwc --version'
# Include the complete corresponding sources, license and build instructions
# alongside the executable, independent of the rolling package repository.
mkdir -p /out/display
tar --mtime=@0 --sort=name --owner=0 --group=0 -czf /out/display/labwc-source.tar.gz \
    -C /work/downloads labwc-0.20.3.tar.gz -C "$src" .
install -m644 LICENSE /out/display/labwc.LICENSE
if (( ! DISPLAY_ONLY )); then
    install -Dm755 out/labwc /build/root/usr/local/lib/henge/labwc
    install -Dm644 /work/downloads/labwc-0.20.3.tar.gz /build/root/usr/local/share/henge/source/labwc-0.20.3.tar.gz
fi
