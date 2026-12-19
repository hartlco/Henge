#!/bin/bash
# Called after build-wlroots.sh. /build/devel is a disposable copy with
# the same headers and runtime ABI as the signed distribution packages.
set -euo pipefail
cd /build
src=/work/guest
pacman --config "$src/pacman.conf" --root /build/devel --hookdir /build/hooks --noconfirm \
    -S --needed bison flex python-mako python-pyyaml python-packaging vulkan-headers python-ply \
    glslang spirv-tools libx11 libxcb
mkdir -p devel/tmp/gpu
cp "$src/metal-wire.h" devel/tmp/
cp "$src"/vulkan/{*.c,*.h,*.comp} devel/tmp/gpu/
# Use the registry and C headers from the same release. The rolling
# distribution headers can drop provisional types used by installed ICDs.
tar xf /work/downloads/Vulkan-Headers-1.4.357.tar.gz -C devel/tmp/gpu --strip-components=1 \
    Vulkan-Headers-1.4.357/include Vulkan-Headers-1.4.357/registry/vk.xml
python3 "$src/vulkan/generate.py" devel/tmp/gpu/registry/vk.xml devel/tmp/gpu
awk '/^#define HVK_REVISION/ {print $3}' devel/tmp/gpu/vk-protocol.inc > devel/tmp/gpu/revision
test -s devel/tmp/gpu/revision
if (( DISPLAY_ONLY )); then
    # Existing disks keep their Vulkan ICD and must speak this exact protocol.
    cmp /out/graphics-v1 devel/tmp/gpu/revision
else
    cp devel/tmp/gpu/revision /out/graphics-v1
fi
chroot devel bash -ec '
    cd /tmp/gpu
    gcc -std=gnu11 -Iinclude -O2 -s -fPIC -shared -pthread -fvisibility=hidden -fno-strict-aliasing \
        -Wall -Wextra -Werror -Wno-unused-parameter -Wl,-z,defs \
        -o libhenge-vulkan.so driver.c $(pkg-config --libs x11-xcb xcb-shm wayland-client)
    glslangValidator -V check.comp --vn check_shader -o check-spv.h
    gcc -std=gnu11 -Iinclude -Wall -Wextra -Werror -O2 -s -o henge-gpu check.c -lvulkan -lEGL -lOpenGL'
install -Dm755 devel/tmp/gpu/libhenge-vulkan.so root/usr/local/lib/henge/libhenge-vulkan.so
install -Dm755 devel/tmp/gpu/henge-gpu root/usr/local/bin/henge-gpu
install -Dm755 "$src/vulkan/henge-software" root/usr/local/bin/henge-software
install -d root/usr/share/vulkan/icd.d
cat > root/usr/share/vulkan/icd.d/henge.aarch64.json <<'JSON'
{
    "file_format_version": "1.0.0",
    "ICD": {
        "library_path": "/usr/local/lib/henge/libhenge-vulkan.so",
        "api_version": "1.3.0"
    }
}
JSON

# Newer Zink requires nullDescriptor, which the Apple backend lacks.
# A private GLVND vendor provides the older compatible implementation.
# Leave stock libgbm, the loader and the distribution's software GL intact.
tar xf /work/downloads/mesa-25.1.9.tar.xz -C devel/tmp
mesa=devel/tmp/mesa-25.1.9
patch -d "$mesa" -p1 < "$src/vulkan/mesa.patch"
patch -d "$mesa" -p1 < "$src/vulkan/feedback.patch"
patch -d "$mesa" -p1 < "$src/vulkan/varyings.patch"
chroot devel bash -ec '
    cd /tmp/mesa-25.1.9
    meson setup --prefix=/usr/local/lib/henge/gl --libdir=lib --buildtype=release \
        -Dplatforms=x11,wayland -Dgallium-drivers=zink -Dvulkan-drivers= -Dllvm=disabled \
        -Dglx=dri -Degl=enabled -Dgles1=enabled -Dgles2=enabled -Dglvnd=enabled \
        -Dglvnd-vendor-name=henge -Dgallium-va=disabled -Dgallium-vdpau=disabled \
        -Dglx-direct=true -Dgbm=enabled -Dvideo-codecs= -Dbuild-tests=false \
        -Dlibunwind=disabled -Dxmlconfig=enabled -Dvalgrind=disabled \
        -Dshared-glapi=enabled -Dgallium-extra-hud=false out
    meson compile -C out -j 6
    DESTDIR=/tmp/gl-install meson install -C out'
prefix=usr/local/lib/henge/gl
(
    cd devel/tmp/gl-install
    tar cf - "$prefix"/lib/{libgallium-25.1.9.so,libEGL_henge.so.0*,libGLX_henge.so.0*,dri} "$prefix"/share/glvnd
) | tar xf - -C root
echo "/$prefix/lib" > root/etc/ld.so.conf.d/henge-gl.conf
chroot root ldconfig
for lib in usr/local/lib/henge/libhenge-vulkan.so "$prefix/lib/libEGL_henge.so.0" "$prefix/lib/libGLX_henge.so.0"; do
    chroot root /usr/lib/ld-linux-aarch64.so.1 --list "/$lib"
done
install -Dm644 "$mesa/docs/license.rst" root/usr/local/share/henge/source/mesa.LICENSE
cp -R "$mesa/licenses" root/usr/local/share/henge/source/mesa-licenses
