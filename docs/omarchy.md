# Omarchy on iPad

## Updating henge-ngx

Starting with build 254, **Machines** offers **macOS** and **Omarchy**.
If you need files from a standalone Arch Linux installation, copy them to
**Shared** before updating. henge-ngx leaves its old disk and unfinished downloads
in place. You can no longer boot that disk or import its installer in henge-ngx.

Save your work, shut down the running guest and update henge-ngx in place. Your
existing Omarchy disk and settings carry over without a new download. A
paused Mac stays saved. Only one guest runs at a time.

## First start

Open **Machines → Omarchy** and allow 10 GiB of free space for setup.
Opening the tab makes no network request. Choose **Download & Install**
(1.20 GB) or use **Import Installer ZIP…** with the
[Omarchy 4.6.3 ARM64 ZIP](https://github.com/hartlco/henge-omarchy/releases/download/omarchy-4.6.3-1/Henge-Omarchy-ARM.zip).
Keep henge-ngx open until **Start Omarchy** appears. You can resume an interrupted
download. henge-ngx checks the size and SHA-256 of either copy. Enable JIT to boot.

Omarchy uses its own sparse disk at `Application Support/Omarchy/disk.img`. The
installer's 8 GiB filesystem is extended to 64 GiB on the first start.
It starts with two CPUs, 2 GB of memory and Retina enabled on iPad. Both
guests can read and write **Shared**. Keep copies of important work outside
henge-ngx. The Omarchy disk is excluded from device backups.

## Shortcuts and switching systems

The desktop runs Hyprland and Quickshell with Metal-backed OpenGL and Vulkan.
The Henge menu at the top opens Shared and shows CPU, memory and display
information. Click **Omarchy** beside Henge to open the Omarchy menu without
a keyboard. Omarchy's own bar is at the bottom. Use **Super + Space** to
open the menu, **Super + Enter** to open a terminal and `henge-check` to
check the desktop and GPU. The guest
logs in locally as `arch` with passwordless sudo.

Choose **Henge → Swap Left Alt and Super** in the
top-left menu to use the physical left Alt (Option) key for all Super
shortcuts. Try **Left Option + Space** for the menu or **Left Option + Return**
for Terminal. Left Command now sends Alt. Right Alt (AltGr), right Command
and the on-screen Alt and Super buttons keep their usual functions.

The swap starts off. It takes effect as soon as you release both left keys.
Omarchy remembers the choice on its own disk. Uncheck the same menu item
to undo it. Existing installations only need an in-place henge-ngx update.
Your macOS keyboard settings stay separate.

Tap with four fingers for henge-ngx's floating controls. Choose
**Power → Shut Down Omarchy** and wait for Machines before resuming a saved Mac.
Switching away pauses Omarchy in memory. If iPadOS closes henge-ngx, Omarchy
will start from disk next time. See the [separate image builder](https://github.com/hartlco/henge-omarchy/tree/omarchy-4.6.3-1)
for the package selection, recovery desktop and upgrade guidance.

## Choosing memory and CPUs

Shut down Omarchy and open **Machines → Omarchy**. Use **Memory** to choose
2–16 GB in 1 GB steps and **CPUs** to choose 1–4 virtual processors. henge-ngx
remembers the settings for the next start. A reboot from inside Linux keeps
the current configuration. Your Mac settings and any paused Mac stay separate.

Start with the original 2 GB and two CPUs. Increase memory if applications
run short, or add CPUs for work that can use several cores. Allocating more
memory than your device can sustain can cause iOS to close henge-ngx. Leave
space for the guest RAM file and at least 2 GB of free storage. If henge-ngx
cannot reserve the requested amount, choose a smaller size or free up space.

## Disk space

**If Omarchy asks for 10 GiB free to update**, run `df -h /` in Terminal.
Older builds gave Linux an 8 GiB disk, so even an empty disk was too small.
Back up important files to **Shared** and copy them outside the app. Shut down
Omarchy, update henge-ngx in place, then tap **Start Omarchy**. Keep the
existing app and disk. You don't need to download the installer again.

On the next boot, henge-ngx extends the disk and filesystem to 64 GiB,
even if the original disk is full. Run `df -h /` again and check **Avail**.
You can run `omarchy-update-requires-free-space` to repeat the updater's
check without installing any packages. It exits silently on success.

The disk is sparse. It uses iPad storage as Linux writes to it. At startup,
henge-ngx trims large unused regions to return space to the iPad. Linux
can't see how much physical storage is left, so check **Settings → General →
iPad Storage** before large installs.

If you use a custom device tree, run `sudo resize2fs /dev/vda` once instead.
Earlier versions of henge-ngx don't start a disk that has been extended.

## Updating Omarchy

Run `omarchy update` in a terminal. On 4.6.1 the menu can say there is
no update even when the command finds one. Check the installed version with
`omarchy-version`. The app's installer version applies to new machines.
Updating an existing machine uses the stable ARM64 packages inside Linux.

If you already updated to 4.6.3, shut down Omarchy and start it again in
build 272 or later. The boot overlay restores Henge's changes for rotation,
wallpapers, notifications and Firefox shortcuts. You can keep your disk.
Run `henge-check` to check the desktop and GPU. A future upgrade that changes
the compositor libraries may still require an [updated image or Henge build](https://github.com/hartlco/henge-omarchy#updating-an-existing-guest).

## Using the desktop

- **Henge** in the top left opens the shared folder, a terminal there, the
  screenshot tool, the video converter and system information. Omarchy CPU is
  averaged across the online virtual CPUs. Linux reserves some memory for
  the kernel and devices, so the total shown here is slightly smaller than
  your selection. Henge CPU measures the entire host
  process, where 100% is one core. The battery and thermal readings come from
  the host. The display row shows the pixel dimensions and Wayland scale.
  In a short window, open **Henge → System Information** for the readings.
  The desktop uses the host time zone when available.
- On iPad, turn on **Retina (HiDPI)** under **Machines → Omarchy** or
  use the display icon in the floating controls during a session. The
  change takes effect immediately and henge-ngx remembers it for Omarchy.
  Turn Retina off to reduce memory use and power consumption.
- **Shared** in henge-ngx's folder in Files is mounted read/write at `~/Shared`.
  Both systems see that folder. Extra folders added for a Mac stay separate.
  The screenshot command writes a PNG into Shared.
- The floating controls hide when the Omarchy panel appears. Choose
  **Henge → Show Henge Controls** or tap with four fingers to bring them back.
  Drag the handle to move them. The eye button and **Henge → Hide Henge
  Controls** hide them again. The controls include keyboard, text clipboard,
  gesture help and power.
- **Henge → Shut Down Omarchy…** asks for confirmation before requesting
  an orderly shutdown through the guest's existing noninteractive `sudo`
  access. If the guest refuses the request, the panel shows the error.
  You can still use **Power** in the floating controls.
- Move the pointer with one finger. Tap to click, hold and move to drag, tap
  with two fingers for a right-click, or slide two fingers to scroll.
- On iPad, hiding the controls in full screen asks iPadOS to capture the
  mouse or trackpad. This keeps movement going at the edges. In a window,
  with controls visible, or when iPadOS declines capture, Omarchy follows the
  iPad pointer directly. Clicks on henge-ngx controls stay in henge-ngx.
  To keep direct positioning in full screen too, tap **? → Follow iPad
  Pointer**. Choose **? → Capture in Full Screen** to restore the default.
  henge-ngx remembers this setting for Omarchy. The input log reports
  `Omarchy pointer relative` during capture and `Omarchy pointer absolute` while
  following iPadOS.
- **Text clipboard → Paste** places plain text from the device on the Wayland
  clipboard. Use Ctrl-V in an app or Ctrl-Shift-V in Terminal. **Copy from Omarchy**
  takes selected clipboard text back to the device. Transfers are explicit,
  support up to 1 MiB of UTF-8, and never run text as a command.
- The **Audio output** switch applies on the next boot. It uses one ALSA
  playback stream. henge-ngx does not forward the microphone.
- The guest uses outbound NAT and DHCP. The kernel and device tree live
  alongside the disk. See the [image update notes](https://github.com/hartlco/henge-omarchy#updating)
  before upgrading packages that could replace the patched compositor or shell.

## OpenGL and Vulkan

Choose **Henge → Check GPU Acceleration** or run `henge-gpu --check` in
Terminal. It checks Vulkan compute results, OpenGL and OpenGL ES drawing,
captured vertices, pixels and an OpenGL ES compute shader. The two
**Packed varying gradient verified** lines cover shader behavior used by Firefox.

Hyprland and the shell render through Mesa Zink, henge-ngx's Vulkan driver and
MoltenVK on the iPad GPU. Apps can use the same path for OpenGL and OpenGL ES
or use the Vulkan driver directly. Wayland clients share ordinary buffers
with Hyprland. The compositor copies damaged regions to the Metal display,
so full-screen changes still involve CPU work and memory transfers.

The experimental driver exposes a subset of Vulkan 1.3, OpenGL 3.1 and
OpenGL ES 3.1. It has no Vulkan conformance certification. Geometry shaders
and Vulkan buffer device addresses are unavailable. Some line, border and
logic operations have limitations. Mesa's CPU vertex path handles transform
feedback when Metal lacks it. Drawing, fragment shading and supported compute
shaders still run on the GPU. Apps requiring newer OpenGL or unsupported
Vulkan features may fail to start.

- Run `henge-software COMMAND` for one application using the distribution's
  software renderer. Compare `glxinfo -B` with `henge-software glxinfo -B`.
- For the labwc recovery desktop, create `~/.config/henge-recovery` and
  reboot. Remove that file and reboot to retry Hyprland. Check
  `~/desktop.log` and `systemctl --failed` for startup problems.
- The graphics device supports eight simultaneous Vulkan instances, including
  those opened by Zink. There is a 768 MiB allocation budget with up to 384 MiB
  of host-visible graphics memory. These pages are separate from guest RAM
  and are allocated on demand. The desktop helper reclaims resources
  when a client exits unexpectedly.

## Video

Open **Henge → Convert Video to Shared…**, pick a clip, choose H.264 or HEVC
and an optional size. The converter creates a new MP4 in Shared. Keep henge-ngx
open until it finishes. In Terminal the same converter is available as

```sh
henge-video --check
henge-video --height 720 ~/Shared/input.mp4 ~/Shared/smaller.mp4
henge-video --hevc ~/Shared/input.mp4 ~/Shared/converted.mp4
```

The included FFmpeg package can use the Henge VA-API driver directly.

```sh
LIBVA_DRIVER_NAME=henge ffmpeg -n \
    -init_hw_device vaapi=henge:/dev/dri/card0 \
    -hwaccel vaapi -hwaccel_device henge -hwaccel_output_format vaapi \
    -i input.mp4 -vf scale_vaapi=w=1280:h=720:format=nv12 \
    -c:v h264_vaapi -b:v 4M -c:a copy result.mp4
```

The video bridge uses VideoToolbox hardware codecs. Metal scales NV12
surfaces. A compatible VA-API transcode keeps decoded frames on the host.
mpv uses `vaapi-copy` for decoding and the Vulkan renderer to display the
result. It falls back to Wayland shared memory if Vulkan is unavailable.
Other applications must select a supported VA-API path to use the bridge.
Ordinary CPU codecs, filters and audio processing still run in the guest.

FFmpeg can also use Vulkan compute filters. This command runs a synthetic
eight-frame resize without writing a file.

```sh
ffmpeg -nostdin -init_hw_device vulkan=metal:0 -filter_hw_device metal \
    -f lavfi -i testsrc2=s=320x240:r=8 -frames:v 8 \
    -vf 'format=rgba,hwupload,scale_vulkan=w=160:h=120,hwdownload,format=rgba' \
    -f framemd5 -
```

Target progressive 8-bit 4:2:0 H.264 Constrained Baseline, Main or High and
HEVC Main clips. Hardware encoding needs iPadOS 17.4 or newer and compatible
hardware. HEVC output dimensions must be multiples of eight. Codec support
and maximum resolution vary by device. Use software FFmpeg for interlaced,
10-bit, HDR or unsupported inputs. The helper keeps the first video track
and the first audio track, copying AAC or encoding other audio to AAC.
It is intended for ordinary SDR video. Keep the original file.

## Display and power

The Metal desktop fills the henge-ngx window. Standard mode on iPad uses one
pixel per point. Retina mode fits the window to the panel's native pixels
and tells Wayland applications to render at 2×. For example, an 11-inch
iPad with a 2420 × 1668 panel gets a 1210 × 834 logical desktop in Retina
mode. Display Zoom, rotation, multitasking and the on-screen keyboard are
accounted for when sizing the output. A resize interrupt carries the new
dimensions and scale together. A static desktop needs no resize polling.

The logical desktop is limited to 320–2048 pixels per axis and 2,073,600
pixels total. The 2× render target can use up to 4096 pixels per axis and
8,294,400 pixels total. Large uploads and screenshots use strips of complete
rows in the existing 8 MiB transfer buffer. Only the last batch presents the
frame. The boot console uses its original 1280 × 864 mode.

The app selects the boot overlay by hashing the installed device tree.
The overlay mounts the matching private display, panel and graphics updates
read-only for the current boot. Customized files stay in place. No network
access is required. Its first process also extends the mounted ext4
filesystem to the size of `disk.img` and trims free space.

On the standard Henge session, `henge-omarchy.service` checks the five
desktop files against pacman's SHA-256 records and applies the patch to
copies under `/run`. A modified file, an existing mount or a patch that
no longer applies leaves the installed desktop in use. The original 4.6.1
image already has these changes on disk.

Two hooks, `99-henge-desktop.hook` and `01-henge-desktop.hook`, are added
under `/etc/pacman.d/hooks` without replacing existing files. They unmount
the copies before pacman replaces Omarchy and prepare new ones afterward.
They do nothing on a boot without the overlay. If an update is interrupted,
restart the guest to rebuild the overlay from the installed package.

The Omarchy kernel supports up to four CPUs. henge-ngx edits the
in-memory device tree for each non-default boot, leaving the installed
files untouched. The first 2 GiB retain the original layout, including the
reserved helper, video and display pages. Additional RAM starts at
0x120000000, above the Vulkan device. If a custom tree has a different
layout, use the original two CPUs and 2 GB. Omarchy uses up to 384 MiB
of the existing JIT mapping for its code cache. The Mac keeps its
configured size. Kernel timers and device interrupts wake
sleeping CPUs. The slower fallback poll
applies only to Linux. An active audio stream has a shorter deadline.
The desktop helper uses an interrupt for clipboard actions. VideoToolbox
sessions start on demand.

## Building and testing

The [image builder](https://github.com/hartlco/henge-omarchy) produces the
installer separately. Its release ZIP contains `Image`, `henge.dtb` and
`arch.hvsparse.xz`. Keep that last filename for compatibility with the
published disk format. The app reads only `Omarchy/installer.json` in its
signed bundle.

Build the display overlay from this repository on an Apple Silicon Mac with
Docker and an arm64 Linux builder. Run the following at the repository root.

```sh
bash tools/arch/build.sh
```

This builds the Henge panel, display initramfs, recovery compositor, private
Zink library and GPU check. It requires no guest disk or installer ZIP.
The build creates `build/omarchy/payload` with the display files and Vulkan
protocol marker. Xcode bundles the matching device tree, overlay, sources and
licenses under `Omarchy`, alongside `tools/omarchy/installer.json` and
`desktop.jpg`. Rebuild after changing `display-init.c`, `omarchy-overlay.sh`
or `omarchy.patch`. Xcode checks their combined hash for stale overlays. The recovery
compositor links against the version of libdisplay-info on the published
disk. Check that dependency again when updating the image.

Run the hardware tests on an Apple Silicon Mac with Metal and VideoToolbox.

```sh
make -j5 test test-arch-resources test-arch-pointer test-hardware-shortcuts test-scroll test-display-routing
make test-arch-installer
make -j5 HENGE_VULKAN=1 test-arch-vulkan
make -j5 test-arch-display build/test_arch_video build/test_vt_direct
build/test_arch_video
build/test_vt_direct
```

With an arm64 iPad simulator running, `make test-arch-vulkan-simulator`
runs the native graphics test against simulator Metal. Set
`SIMULATOR_UDID` if more than one device is booted. This checks the
transport, memory, textures and client cleanup without booting a guest.

On a disposable 4.6.3 guest, copy `tests/test_omarchy_overlay.sh` to Shared.
Run `bash ~/Shared/test_omarchy_overlay.sh` from a terminal. It checks all five
mounts, the Firefox launcher and the original package checksums underneath
the mounts. Repeat on an upgraded 4.6.1 guest and again after a reboot.

For an optional end-to-end test, put `tests/test_arch_guest.sh` in
Shared and run `bash ~/Shared/test_arch_guest.sh` from an Omarchy terminal on
an encoding-capable device. To check a specific boot, pass the CPU count and
memory in GB, e.g. `bash ~/Shared/test_arch_guest.sh 4 8`. It checks the
expanded root filesystem and Omarchy's update space requirement, then tests
Vulkan presentation, Zink, the OpenGL
software fallback and FFmpeg Vulkan scaling when GPU rendering is enabled,
then verifies video decode, encode, audio and resizing with synthetic media.
It is never installed or run on boot. Also check a cold boot, a second boot
with a saved file, pause and resume, keyboard and pointer input, both clipboard
directions, a screenshot, audio playback and clean shutdown before switching
back to macOS.
