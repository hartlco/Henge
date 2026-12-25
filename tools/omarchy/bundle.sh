#!/bin/bash
# Called by Xcode with the built iOS app, never a guest's data directory.
set -euo pipefail
app=${1:?Expected the built .app directory}
[[ -d "$app" && "$app" == *.app ]] || exit 1
assets=$(cd "$(dirname "$0")" && pwd)
build="$assets/../../build"
src="$build/omarchy/payload"
gpu="$build/arch-gpu"
dst="$app/Omarchy"

# An incremental build can still contain the former two-guest layout.
rm -rf "$app/ArchLinux" "$dst"
[[ -d "$src" && ${HENGE_VULKAN:-1} != 0 ]] || exit 0  # Mac-only build

# The Omarchy disk supplies its own Vulkan driver and base tree.
# The overlay and host must both speak the protocol pinned by that disk.
tree=e74203ab3939e5ae3f8699097d60b1731d4d84539f84fece6913dd050e201e6a.dtb
revision=$(awk '/^#define HVK_REVISION/ {print $3}' "$gpu/generated/vk-protocol.inc")
if [[ "$revision" != 0xdf686034u || "$revision" != "$(cat "$src/graphics-v1")" ]]; then
    echo "error: Omarchy GPU protocol mismatch. Rebuild with bash tools/arch/build.sh." >&2
    exit 1
fi

# A cached overlay can match the GPU but lack the disk resize or desktop patches.
init_hash=$(cat "$assets/../arch"/{display-init.c,omarchy-overlay.sh,omarchy.patch} | shasum -a 256 | cut -d' ' -f1)
if [[ ! -s "$src/display/display-init.sha256" || "$init_hash" != "$(cat "$src/display/display-init.sha256")" ]]; then
    echo "error: Omarchy boot overlay is out of date. Rebuild with bash tools/arch/build.sh." >&2
    exit 1
fi

copy() {
    if [[ ! -s "$1" ]]; then
        echo "error: Missing Omarchy resource $1" >&2
        exit 1
    fi
    cp "$1" "$2"
}

# Allow only the signed manifest, preview, display update and its notices.
# The installer and the guest's boot files stay outside the app.
mkdir -p "$dst/display"
copy "$assets/installer.json" "$dst/"
copy "$assets/desktop.jpg" "$dst/"
copy "$gpu/native-ios/MoltenVK/LICENSE" "$dst/MoltenVK-LICENSE.txt"
for file in "$tree" display.cpio.gz wlroots.LICENSE labwc.LICENSE labwc-source.tar.gz mesa.LICENSE; do
    copy "$src/display/$file" "$dst/display/"
done
