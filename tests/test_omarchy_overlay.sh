#!/bin/bash
# Run in a disposable, unmodified 4.6.3 Henge desktop. Repeat after
# "omarchy update" on 4.6.1 and after reinstalling the Omarchy package.
set -euo pipefail
systemctl is-active --quiet henge-omarchy.service
# "omarchy update" may return while the replacement shell is starting.
timeout 30 bash -c 'until omarchy-shell shell ping 2>/dev/null; do sleep 1; done'
test -x /usr/bin/omarchy-launch-webapp
files=(/usr/share/omarchy/shell/{Ui/OverlayWindow,plugins/background/Background,services/BackgroundIntro,plugins/notifications/Service}.qml
       /usr/bin/omarchy-launch-webapp)
for file in "${files[@]}"; do
    [[ $file -ef /run/henge-desktop$file ]]
    findmnt -rn --mountpoint "$file" -O rw >/dev/null
    [[ ! -w $file ]]
done
grep -Fq 'resizeGuard.running' "${files[0]}"
grep -Fq '1920 / Math.max' "${files[1]}"
grep -Fq 'property bool cover: false' "${files[2]}"
grep -Fq 'visible: hasSomethingToShow || takesKeyboard' "${files[3]}"

# Exercise the launcher without opening a browser or contacting a server.
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
printf '#!/bin/sh\necho firefox.desktop\n' > "$tmp/omarchy-cmd-default-browser"
printf '#!/bin/sh\necho "$@"\n' > "$tmp/firefox"
chmod +x "$tmp"/*
url='https://example.invalid/path?q=1&x=2'
[[ $(PATH="$tmp:$PATH" omarchy-launch-webapp "$url") == "--new-window $url" ]]

# A non-recursive read-only bind exposes the actual disk without interrupting
# the desktop. Keep the extra mount private to the test process.
sudo unshare --mount /usr/bin/bash -eu -o pipefail -c '
    root=$(mktemp -d)
    trap "umount \"$root\"; rmdir \"$root\"" EXIT
    mount --bind -o ro / "$root"
    cd "$root"
    for file in "$@"; do
        digest=$(sha256sum ".$file")
        gzip -dc var/lib/pacman/local/omarchy-[0-9]*/mtree |
            grep -F ".$file " | grep -Fq "sha256digest=${digest%% *}"
    done
    cd /
' bash "${files[@]}"
echo "Five desktop fixes active with original package files on disk"
