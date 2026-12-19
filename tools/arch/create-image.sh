#!/bin/bash
# Called only by build.sh in a fresh, unprivileged arm64 Docker container.
set -euo pipefail
umask 022
src=/work/guest
test -d /out && test -f "$src/kernel.config" && test "$(uname -m)" = aarch64 || exit 1
mkdir /build
cd /build
if (( ! DISPLAY_ONLY )); then
    tar xf /work/downloads/linux-6.12.122.tar.xz
    cd linux-6.12.122
    cp "$src/kernel.config" .config
    make ARCH=arm64 olddefconfig
    make -s -j"$(nproc)" ARCH=arm64 KBUILD_BUILD_USER=henge KBUILD_BUILD_HOST=arm64 Image
    cp arch/arm64/boot/Image /out/
    dtc -I dts -O dtb -o /out/henge.dtb "$src/henge.dts"
    cd /build
fi

# Use Arch Linux ARM's pinned public key. Every package, including the
# keyring installed in the guest, must have a valid package signature.
mkdir -m 700 keys
mkdir -p root/{dev,sys,proc,var/lib/pacman/sync} hooks cache
bsdtar -xOf /work/downloads/archlinuxarm-keyring-20240419-2-any.pkg.tar.xz \
    usr/share/pacman/keyrings/archlinuxarm.gpg | gpg --batch --homedir /build/keys --import
echo '68B3537F39A313B3E574D06777193F152BDBE6A6:6:' | gpg --homedir /build/keys --import-ownertrust
for repo in core extra alarm aur; do
    curl -fsSL --retry 4 --proto '=https' --proto-redir '=https' \
        "https://mirrors.dotsrc.org/archlinuxarm/aarch64/$repo/$repo.db" -o "root/var/lib/pacman/sync/$repo.db"
done
mknod -m 666 root/dev/null c 1 3
mknod -m 666 root/dev/zero c 1 5
mknod -m 666 root/dev/urandom c 1 9
# Let the guest's first boot handle the two hooks that need a live /proc.
ln -s /dev/null hooks/21-systemd-tmpfiles.hook
ln -s /dev/null hooks/25-systemd-catalog.hook
pacman=(pacman --config "$src/pacman.conf" --root /build/root --hookdir /build/hooks --noconfirm)
if (( DISPLAY_ONLY )); then
    "${pacman[@]}" -S base archlinuxarm-keyring labwc seatd xorg-xwayland xkeyboard-config wayland-utils libinput libxfixes
else
    "${pacman[@]}" -S base archlinuxarm-keyring foot ttf-dejavu sudo nano less which xkeyboard-config \
        seatd xorg-xwayland thunar mousepad labwc gtk-layer-shell fuzzel wayland-utils swaybg tumbler grim \
        ffmpeg libva-utils alsa-utils mpv firefox wl-clipboard noto-fonts-emoji vulkan-tools mesa-utils
fi
"${pacman[@]}" -Q > /out/packages.txt
bash "$src/build-wlroots.sh"
bash "$src/build-labwc.sh"
bash "$src/vulkan/build.sh"

gcc -O2 -Wall -Wextra -Werror -s -DHVK_EXPECTED="$(cat /out/graphics-v1)" -o /build/henge-helper "$src/henge-helper.c" \
    $(pkg-config --cflags --libs gtk+-3.0 gtk-layer-shell-0)
bash "$src/pack-display.sh" /build/root/usr/local/lib/henge/libwlroots-0.20.so /build/henge-helper
if (( DISPLAY_ONLY )); then exit 0; fi
bash "$src/configure.sh"
cp root/usr/local/share/henge/dawn.png /out/desktop.png
install -d root/usr/local/share/henge/source
cp -R "$src"/* /out/packages.txt linux-6.12.122/COPYING root/usr/local/share/henge/source/
cp linux-6.12.122/LICENSES/preferred/GPL-2.0 root/usr/local/share/henge/source/
mke2fs -q -d root -t ext4 -F -b 4096 -i 32768 -m 0 -L HengeArch \
    -E lazy_itable_init=1,lazy_journal_init=1 arch.raw 8G
e2fsck -fn arch.raw
python3 "$src/pack.py" arch.raw | xz --check=crc32 -T4 -6 -c > /out/arch.hvsparse.xz
xz -t /out/arch.hvsparse.xz
