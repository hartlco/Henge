#!/bin/bash
# Called as root at boot and by pacman. The application supplies this script
# and the patch in a read-only mount. Only the two hook files outlive /run.
set -euo pipefail
export PATH=/usr/bin
umask 022
assets=/run/henge-omarchy
work=/run/henge-desktop
hooks=/etc/pacman.d/hooks
mapfile -t files < <(sed -n 's|^+++ b/||p' "$assets/omarchy.patch")

# Never remove a user's mount. Lazy detach lets readers finish using the old
# copy while pacman replaces the actual package, including on reinstall.
detach() {
    local file
    for file in "${files[@]}"; do
        if [[ /$file -ef $work/$file ]]; then
            umount -l "/$file" || return 1
        fi
    done
}

# Link a complete file into place without replacing an existing hook. These
# are inert when booting the same disk without Henge's current initramfs.
hook() {
    local path=$hooks/$1 when=$2 action=$3 tmp contents
    contents=$(cat <<EOF
[Trigger]
Operation = Install
Operation = Upgrade
Operation = Remove
Type = Package
Target = omarchy

[Action]
Description = Henge desktop ($action)
When = ${when}Transaction
Exec = /usr/bin/bash -c 'if test -f $assets/overlay.sh; then exec /usr/bin/bash $assets/overlay.sh $action; fi'
EOF
    )
    if [[ $when == Pre ]]; then contents+=$'\nAbortOnFail'; fi
    if [[ ! -e $path && ! -L $path ]]; then
        tmp=$(mktemp "$hooks/.henge-XXXXXX")
        printf '%s\n' "$contents" > "$tmp"
        chmod 644 "$tmp"
        ln -T "$tmp" "$path"
        rm "$tmp"
    fi
    [[ -f $path && ! -L $path ]] && cmp -s "$path" - <<< "$contents" || exit 0
}

case $1 in
    detach) detach; exit 0 ;;
    boot|apply) ;;
    *) exit 2 ;;
esac
[[ -f /usr/bin/omarchy && -x /usr/bin/patch ]] || exit 0
pacman-conf HookDir | grep -Exq '/etc/pacman.d/hooks/?' || exit 0
mkdir -p "$hooks"
hook 99-henge-desktop.hook Pre detach
hook 01-henge-desktop.hook Post apply

# Skip legacy images with the fixes already baked in, custom files and
# incompatible releases. Check the actual package, not just its version.
mtree=(/var/lib/pacman/local/omarchy-[0-9]*/mtree)
[[ ${#mtree[@]} == 1 && -f ${mtree[0]} ]] || exit 0
mkdir -p "$work"
cd "$work"
gzip -dc "${mtree[0]}" > mtree
for file in "${files[@]}"; do
    [[ -f /$file && ! -L /$file ]] || exit 0
    if mountpoint -q "/$file"; then exit 0; fi
    cp --parents "/$file" .
    digest=$(sha256sum "$file")
    grep -F "./$file " mtree | grep -Fq "sha256digest=${digest%% *}" || exit 0
done
if ! patch --force --fuzz=0 --no-backup-if-mismatch -p1 < "$assets/omarchy.patch"; then
    echo "henge: incompatible desktop, using packaged Omarchy" >&2
    exit 0
fi
# pacman's CheckSpace inspects the mount table *before* running its
# PreTransaction hooks. A read-only filesystem would veto every upgrade.
# Use ordinary package permissions on root-owned copies in writable tmpfs.
trap detach EXIT
for file in "${files[@]}"; do
    mount --bind -o nosuid,nodev "$file" "/$file"
done
trap - EXIT
