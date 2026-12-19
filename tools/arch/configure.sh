#!/bin/bash
# Runs inside the builder, against the new Arch filesystem only.
set -euo pipefail
umask 022
cd /build/root
test -e usr/lib/os-release
chmod 755 . dev sys proc var var/lib var/lib/pacman var/lib/pacman/sync
ln -sfn ../usr/lib/os-release etc/os-release
echo henge > etc/hostname
echo LANG=C.UTF-8 > etc/locale.conf
printf '127.0.0.1 localhost\n::1 localhost\n127.0.1.1 henge\n' > etc/hosts
echo 'Server = https://mirrors.dotsrc.org/archlinuxarm/$arch/$repo' > etc/pacman.d/mirrorlist
printf '/dev/vda / ext4 defaults,noatime 0 1\n' > etc/fstab
echo 'Henge /home/arch/Shared virtiofs rw,nosuid,nodev,nofail 0 0' >> etc/fstab
: > etc/machine-id
mkdir -p etc/systemd/{network,system/getty@tty1.service.d} etc/sudoers.d
cat > etc/systemd/network/20-wired.network <<'NET'
[Match]
Driver=virtio_net

[Network]
DHCP=ipv4
IPv6AcceptRA=no
LinkLocalAddressing=no
NET
ln -sfn ../run/systemd/resolve/stub-resolv.conf etc/resolv.conf
chroot . systemctl enable systemd-networkd.service systemd-resolved.service getty@tty1.service
chroot . systemctl mask serial-getty@ttyAMA0.service
chroot . systemctl set-default multi-user.target
cat > etc/systemd/system/getty@tty1.service.d/autologin.conf <<'GETTY'
[Service]
ExecStart=
ExecStart=-/usr/bin/agetty --autologin arch - ${TERM}
GETTY
if ! chroot . id arch >/dev/null 2>&1; then
    chroot . useradd -u 1000 -m -G wheel -s /bin/bash arch
fi
install -d etc/udev/rules.d
echo 'SUBSYSTEM=="uio", ATTR{name}=="henge-metal", SYMLINK+="henge-metal", OWNER="arch", MODE="0600"' > etc/udev/rules.d/70-henge-metal.rules
echo 'SUBSYSTEM=="uio", ATTR{name}=="henge-video", SYMLINK+="henge-video", OWNER="arch", MODE="0600"' > etc/udev/rules.d/70-henge-video.rules
echo 'SUBSYSTEM=="uio", ATTR{name}=="henge-helper", SYMLINK+="henge-helper", OWNER="arch", MODE="0600"' > etc/udev/rules.d/70-henge-helper.rules
echo 'SUBSYSTEM=="uio", ATTR{name}=="henge-vulkan", SYMLINK+="henge-vulkan", OWNER="arch", MODE="0600"' > etc/udev/rules.d/70-henge-vulkan.rules
echo 'arch ALL=(ALL:ALL) NOPASSWD: ALL' > etc/sudoers.d/arch
chmod 0440 etc/sudoers.d/arch
bash /work/guest/desktop.sh
# The signed distribution public key is sufficient to verify downloads.
# No private keys, entropy files or per-installation identifiers in the seed.
install -d -m700 etc/pacman.d/gnupg
gpg --batch --yes --output etc/pacman.d/gnupg/pubring.gpg --dearmor usr/share/pacman/keyrings/archlinuxarm.gpg
rm -f etc/pacman.d/gnupg/pubring.kbx*
echo '68B3537F39A313B3E574D06777193F152BDBE6A6:6:' | chroot . gpg --homedir /etc/pacman.d/gnupg --import-ownertrust
chroot . gpg --homedir /etc/pacman.d/gnupg --check-trustdb
rm -f etc/pacman.d/gnupg/{S.*,random_seed,pubring.gpg~} var/lib/systemd/random-seed
cat > etc/systemd/sleep.conf <<'SLEEP'
[Sleep]
AllowSuspend=no
AllowHibernation=no
SLEEP
