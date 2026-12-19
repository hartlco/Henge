#!/bin/bash
# Called by make, only for builds with the optional Arch GPU. The Vulkan
# loader and the Arch image are never bundled in the iPad application.
set -euo pipefail
cd "$(dirname "$0")/../../.."
dir=build/arch-gpu
cache="$dir/downloads"
mkdir -p "$cache"
temp=$(mktemp -d "$dir/deps.XXXXXX")
trap 'rm -rf "$temp"' EXIT

fetch() {
    local url="$1" digest="$2" dest="$cache/$3"
    if ! test -s "$dest"; then
        curl --fail --location --retry 4 --proto '=https' --proto-redir '=https' "$url" -o "$temp/download"
        echo "$digest  $temp/download" | shasum -a 256 -c -
        mv "$temp/download" "$dest"
    else
        echo "$digest  $dest" | shasum -a 256 -c -
    fi
}

archive="MoltenVK-$1.tar"
case "$1" in
    registry)
        fetch https://raw.githubusercontent.com/KhronosGroup/Vulkan-Headers/v1.4.357/registry/vk.xml \
            264d0d7350e37d70c82407fb430d085040fc01a9a961d43dec8c2d6ed1dfd183 vk.xml
        python3 tools/arch/vulkan/generate.py "$cache/vk.xml" "$dir/generated"
        exit 0 ;;
    ios) sha=b5d947b1660e6e9fed40b9cd2387e160aaab9e80b775c0cef7e14059405178c1 ;;
    macos) sha=f95765a6229cb7b915990a2890ce12ebe36a730b021545d3d52ae69ce4c4024e ;;
    simulator)
        archive=MoltenVK-all.tar
        sha=562a15a29bc358446a56a4091c5f7e08f604184187c1d34f712148b61ef17276 ;;
    *) exit 2 ;;
esac
fetch "https://github.com/KhronosGroup/MoltenVK/releases/download/v1.4.2/$archive" "$sha" "$archive"
tar xf "$cache/$archive" -C "$temp" MoltenVK/LICENSE MoltenVK/MoltenVK/include MoltenVK/MoltenVK/static
mkdir -p "$dir/native-$1"
rm -rf "$dir/native-$1/MoltenVK"
mv "$temp/MoltenVK" "$dir/native-$1/"
