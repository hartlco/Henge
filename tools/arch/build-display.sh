#!/bin/bash
# Called only by build.sh in a fresh, unprivileged arm64 Docker container.
set -euo pipefail
umask 022
src=/work/guest
test -d /out && test -f "$src/henge.dts" && test "$(uname -m)" = aarch64 || exit 1
mkdir /build
cd /build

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
# These two hooks require a live /proc in the temporary build root.
ln -s /dev/null hooks/21-systemd-tmpfiles.hook
ln -s /dev/null hooks/25-systemd-catalog.hook
pacman=(pacman --config "$src/pacman.conf" --root /build/root --hookdir /build/hooks --noconfirm)
"${pacman[@]}" -S base archlinuxarm-keyring labwc seatd xorg-xwayland xkeyboard-config wayland-utils libinput libxfixes
bash "$src/build-wlroots.sh"
bash "$src/build-labwc.sh"
bash "$src/vulkan/build.sh"

gcc -O2 -Wall -Wextra -Werror -s -DHVK_EXPECTED="$(cat /out/graphics-v1)" -o /build/henge-helper "$src/henge-helper.c" \
    $(pkg-config --cflags --libs gtk+-3.0 gtk-layer-shell-0)
bash "$src/pack-display.sh" /build/root/usr/local/lib/henge/libwlroots-0.20.so /build/henge-helper
