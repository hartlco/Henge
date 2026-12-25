#!/bin/bash
# Developer smoke test, run manually inside a disposable Omarchy desktop.
# The build scripts do not install this test. All generated media stays
# under a private temporary directory and all audio samples are silent.
set -euo pipefail
tmp=$(mktemp -d)
trap 'rm -rf -- "$tmp"' EXIT
cd "$tmp"
test "$(uname -m)" = aarch64
test -n "$WAYLAND_DISPLAY"
# The installer contains an 8 GiB filesystem. Check the mounted root, since
# expanding only the virtual block device still leaves updates blocked.
test "$(df -B1 --output=size / | tail -1)" -gt "$((63 << 30))"
env -u OMARCHY_UPDATE_FORCE omarchy-update-requires-free-space
echo "Omarchy root expanded and update space check passed"
if (( $# )); then
    [[ $# = 2 && $1 =~ ^[1-4]$ && $2 =~ ^([2-9]|1[0-6])$ ]] || {
        echo "Usage: $0 [CPUs memoryGB]" >&2
        exit 2
    }
    test "$(getconf _NPROCESSORS_ONLN)" = "$1"
    requested=$(( $2 * 1024 * 1024 ))
    available=$(awk '/^MemTotal:/ {print $2}' /proc/meminfo)
    # The kernel and the fixed video, display and helper pages reserve RAM.
    (( available < requested && available > requested - 512 * 1024 ))
    echo "Booted with $1 CPUs and $available KiB usable of $2 GiB"
fi
# The boot-time compatibility mount on the stock Omarchy image must be
# gone before pacman or any application opens the installed compositor.
if findmnt -rn --mountpoint /usr/bin/labwc; then
    echo "Temporary labwc mount still active after Wayland startup" >&2
    exit 1
fi
if [[ ${HENGE_OPENGL:-} == 1 ]]; then
    henge-helper --gpu-probe
    timeout 45 henge-gpu --check
    timeout 30 vkcube --wsi wayland --c 60 --width 641 --height 317
    if [[ -n ${DISPLAY:-} ]]; then
        timeout 30 vkcube --wsi xcb --c 60 --width 439 --height 251
        glxinfo -B > accelerated
        grep -q 'OpenGL renderer.*Henge Metal' accelerated
        henge-software glxinfo -B > fallback
        grep -q 'OpenGL renderer.*llvmpipe' fallback
    fi
    # A solid color should keep its RGBA value across a Vulkan resize.
    ffmpeg -nostdin -v error -xerror -f lavfi -i color=red:s=64x48 -frames:v 1 \
        -vf format=rgba -f rawvideo color.rgba
    ffmpeg -nostdin -v error -xerror -init_hw_device vulkan=metal:0 -filter_hw_device metal \
        -f lavfi -i color=red:s=128x96 -frames:v 1 -vf \
        'format=rgba,hwupload,scale_vulkan=w=64:h=48,hwdownload,format=rgba' -f rawvideo resized.rgba
    test "$(wc -c <resized.rgba)" -eq $((64 * 48 * 4))
    test "$(sha256sum <color.rgba)" = "$(sha256sum <resized.rgba)"
    echo "FFmpeg Vulkan resize matched the reference frame"
fi
unset DISPLAY
test "$(findmnt -rn -o FSTYPE --target "$HOME/Shared")" = virtiofs
test -r /dev/henge-helper
for app in foot thunar mousepad fuzzel wl-copy wl-paste mpv firefox; do
    command -v "$app" >/dev/null
done
if [[ -e /dev/snd/pcmC0D0p ]]; then
    for rate in 44100 48000; do
        timeout 6 aplay -q -D hw:0,0 -t raw -f S16_LE -c 2 -r "$rate" -d 1 /dev/zero
    done
    echo "ALSA stereo playback passed"
fi
henge-video --check >caps 2>&1 || { cat caps; exit 1; }
grep -q Henge caps
grep -q VAEntrypointVLD caps
grep -q VAEntrypointVideoProc caps
grep -q VAEntrypointEncSlice caps
device=/dev/dri/card0
hw=(-init_hw_device "vaapi=henge:$device" -hwaccel vaapi -hwaccel_device henge -hwaccel_output_format vaapi)
check_decode() {
    ffmpeg -v error -xerror -i "$1" -an -vf format=nv12 -f framemd5 reference
    ffmpeg -v error -xerror "${hw[@]}" -i "$1" -an -vf hwdownload,format=nv12 -f framemd5 decoded
    test "$(sha256sum <reference)" = "$(sha256sum <decoded)"
    rm reference decoded
    echo "Matching decoded frames for $1"
}
# The first clip exercises CAVLC and multiple reference frames.
ffmpeg -v error -xerror -f lavfi -i testsrc2=s=640x360:r=30000/1001 \
    -f lavfi -i anullsrc=r=48000:cl=stereo -frames:v 24 -c:v libx264 \
    -profile:v baseline -refs 3 -c:a aac -shortest "test source.mp4"
check_decode "test source.mp4"
henge-video --hevc "test source.mp4" hevc.mp4
check_decode hevc.mp4
henge-video --height 180 hevc.mp4 small.mp4
check_decode small.mp4
probe() {
    ffprobe -v error -select_streams v:0 -show_entries stream="$2" -of default=nw=1:nk=1 "$1"
}
test "$(probe hevc.mp4 codec_name)" = hevc
test "$(probe small.mp4 codec_name)" = h264
test "$(probe small.mp4 width)" = 320
test "$(probe small.mp4 height)" = 180
test "$(probe small.mp4 nb_frames)" = 24
test "$(probe small.mp4 avg_frame_rate)" = 30000/1001
test "$(ffprobe -v error -select_streams a:0 -show_entries stream=codec_name -of default=nw=1:nk=1 small.mp4)" = aac
cp small.mp4 keep.mp4
if henge-video hevc.mp4 small.mp4 2>refused; then exit 1; fi
test "$(sha256sum <small.mp4)" = "$(sha256sum <keep.mp4)"
echo "Omarchy desktop, hardware decode, encode, scaling and overwrite protection passed"
