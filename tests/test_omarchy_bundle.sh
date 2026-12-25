#!/bin/bash
# Exercise the Xcode resource phase without a device, compiler or network.
set -euo pipefail
unset HENGE_VULKAN
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
tools="$tmp/tools/omarchy"
app="$tmp/Henge.app"
src="$tmp/build/omarchy/payload"
gpu="$tmp/build/arch-gpu"
tree=e74203ab3939e5ae3f8699097d60b1731d4d84539f84fece6913dd050e201e6a.dtb
mkdir -p "$tools" "$tmp/tools/arch" "$app"/{ArchLinux,Omarchy} "$tmp/build/arch-wayland/payload"
cp tools/arch/{display-init.c,omarchy-overlay.sh,omarchy.patch} "$tmp/tools/arch/"
cp tools/omarchy/{bundle.sh,installer.json,desktop.jpg} "$tools/"
cp "$tools/installer.json" "$tmp/build/arch-wayland/payload/"
echo saved > "$app/henge-helper.tar.gz"

# A Mac-only build ignores an old payload and clears stale app resources.
bash "$tools/bundle.sh" "$app"
[[ ! -e "$app/ArchLinux" && ! -e "$app/Omarchy" ]]
[[ -s "$app/henge-helper.tar.gz" && -s "$tmp/build/arch-wayland/payload/installer.json" ]]

mkdir -p "$src/display" "$gpu/generated" "$gpu/native-ios/MoltenVK"
echo license > "$gpu/native-ios/MoltenVK/LICENSE"
echo '#define HVK_REVISION 0xdf686034u' > "$gpu/generated/vk-protocol.inc"
echo 0xdf686034u > "$src/graphics-v1"
for name in "$tree" display.cpio.gz labwc-source.tar.gz labwc.LICENSE mesa.LICENSE wlroots.LICENSE old.dtb; do
    echo "$name" > "$src/display/$name"
done
# A cached pre-resize overlay still passes the GPU protocol check.
if bash "$tools/bundle.sh" "$app" 2>/dev/null; then exit 1; fi
echo stale > "$src/display/display-init.sha256"
if bash "$tools/bundle.sh" "$app" 2>/dev/null; then exit 1; fi
cat "$tmp/tools/arch"/{display-init.c,omarchy-overlay.sh,omarchy.patch} | shasum -a 256 | cut -d' ' -f1 > "$src/display/display-init.sha256"
echo unused > "$src/installer.json"
echo unused > "$src/display/installer.zip"
mkdir "$app/ArchLinux"
bash "$tools/bundle.sh" "$app"
[[ ! -e "$app/ArchLinux" && ! -e "$app/Omarchy/display/old.dtb" ]]
[[ ! -e "$app/Omarchy/display/installer.zip" ]]
cmp "$app/Omarchy/installer.json" "$tools/installer.json"
cmp "$app/Omarchy/desktop.jpg" "$tools/desktop.jpg"
cmp "$app/Omarchy/display/$tree" "$src/display/$tree"
cmp "$app/Omarchy/display/display.cpio.gz" "$src/display/display.cpio.gz"
[[ $(find "$app/Omarchy" -type f | wc -l) -eq 9 ]]

# Changing either guest input requires a new overlay even when PID 1 matches.
for file in omarchy-overlay.sh omarchy.patch; do
    echo stale >> "$tmp/tools/arch/$file"
    if bash "$tools/bundle.sh" "$app" 2>/dev/null; then exit 1; fi
    cp "tools/arch/$file" "$tmp/tools/arch/"
done

# A Mac-only build can reuse a build directory with a complete overlay.
HENGE_VULKAN=0 bash "$tools/bundle.sh" "$app"
[[ ! -e "$app/Omarchy" && -s "$app/henge-helper.tar.gz" ]]

# A partial or incompatible overlay must fail the build.
echo mismatch > "$src/graphics-v1"
if bash "$tools/bundle.sh" "$app" 2>/dev/null; then exit 1; fi
echo 0xdf686034u > "$src/graphics-v1"
rm "$src/display/$tree"
if bash "$tools/bundle.sh" "$app" 2>/dev/null; then exit 1; fi
echo "Omarchy-only packaging, Mac-only fallback and incompatible overlay checks passed"
