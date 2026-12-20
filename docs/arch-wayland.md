# Arch Linux ARM and Omarchy on Henge

## Omarchy on iPad

Build 252 adds **Machines → Omarchy**. Save your work, shut down the running
guest and update Henge in place. Keep at least 10 GiB (about 11 GB in
iPad Storage) free for setup.
Choose **Download & Install** (1.20 GB) or use **Import Installer ZIP…** with
the [Omarchy 4.6.1 ARM64 ZIP](https://github.com/hartlco/henge-omarchy/releases/download/omarchy-4.6.1-1/Henge-Omarchy-ARM.zip).
Keep Henge open until **Start Omarchy** appears. Enable JIT to boot it.

Omarchy uses its own 8 GiB sparse disk at `Application Support/Omarchy/disk.img`.
It starts with two CPUs, 2 GB of memory and Retina enabled on iPad.
Its downloads, boot files, CPU, memory, sound, pointer and display settings
are independent of Arch. Both guests can access the same **Shared** folder.
Only put files there that either guest may read or change. Keep copies of
important work outside Henge. Both Linux disks are excluded from backups.

The desktop runs Hyprland and Quickshell with Metal-backed OpenGL and Vulkan.
The Henge menu at the top opens Shared and shows CPU, memory and display
information. Click **Omarchy** beside Henge to open the Omarchy menu without
a keyboard. Omarchy's own bar is at the bottom. Use **Super + Space** to
open the menu, **Super + Enter** to open a terminal and `henge-check` to
check the desktop and GPU. The guest
logs in locally as `arch` with passwordless sudo.

Starting with build 253, choose **Henge → Swap Left Alt and Super** in the
top-left menu to use the physical left Alt (Option) key for all Super
shortcuts. Try **Left Option + Space** for the menu or **Left Option + Return**
for Terminal. Left Command now sends Alt. Right Alt (AltGr), right Command
and the on-screen Alt and Super buttons keep their usual functions.

The swap starts off. It takes effect as soon as you release both left keys.
Omarchy remembers the choice on its own disk. Uncheck the same menu item
to undo it. Existing installations only need an in-place Henge update.
The setting leaves Arch Linux and macOS unchanged.

Tap with four fingers for Henge's floating controls. Choose
**Power → Shut Down Omarchy** and wait for Machines before starting Arch or
resuming a saved Mac. See the [separate image builder](https://github.com/hartlco/henge-omarchy/tree/omarchy-4.6.1-1)
for the package selection, recovery desktop and upgrade guidance.

## First start with Arch Linux

Choose **Machines → Arch Linux**. Opening the tab leaves the network alone.
Allow 6 GiB of free space and keep Henge open during installation.

- **Download & Install** fetches the separate guest ZIP. Henge shows the
  size before you start. After an interruption, choose **Resume Download**. You
  can also remove the partial download to reclaim the space.
- **Import Installer ZIP…** opens Files. For builds using installer 1.0.0-2, use the
  [Arch Linux ARM installer with GPU drivers](https://github.com/hartlco/Henge/releases/download/arch-1.0.0-2/Henge-Arch-Linux-ARM.zip).
  Keep the file zipped. Once it is on the device, installation works offline.
  Build 243 requires its original installer. For a fresh install, update
  Henge first if you no longer have that ZIP.

Builds 244 through 250 download this ZIP from Frontpage. New builds use
[GitHub Releases](https://github.com/hartlco/Henge/releases/tag/arch-1.0.0-2)
for the same installer. Existing Arch disks need no download.

Both paths verify the size and SHA-256 against the manifest inside the signed
app. Henge removes its temporary files after installation and leaves your
original ZIP in Files. When the machine is ready, turn on JIT if needed and
select **Start Arch Linux**. You can install Arch before enabling JIT.

Henge creates one 8 GiB sparse ext4 disk in `Application Support/ArchLinux/disk.img`.
The initial files take about 2 GiB. The disk grows as you write data. Subsequent
starts use the installed kernel and disk offline, including after an app
update. Henge can restore missing boot files without replacing the disk.
To update Henge, save your work and tap with four fingers to show
the floating controls. Choose **Power → Shut Down Arch Linux**, wait for
Machines, then update Henge in place. Choose **Start Arch Linux**.
Both original guest images get the CPU, memory and Retina controls and the
helper shutdown fix without another download.
Guests installed from the GPU-enabled ZIP (1.0.0-2, introduced in build 244)
also receive the Firefox graphics fix. The original build 243 guest keeps
its software graphics stack.
The Arch directory is excluded from device backups.
Keep copies of important work outside Henge before removing the app.

Only one guest runs at a time. Shut down Arch to switch to Omarchy or
macOS. An already saved Mac keeps its own disk and Pause file. Switching away
from Henge pauses Arch in memory. If iPadOS terminates Henge, the next start
is a cold boot. Save work and use **Power → Shut Down Arch Linux** or the
guest's Henge menu before closing Henge. Force Stop can lose writes.

## Choosing memory and CPUs

Shut down Arch and open **Machines → Arch Linux**. Use **Memory** to choose
2–16 GB in 1 GB steps and **CPUs** to choose 1–4 virtual processors. Henge
remembers the settings for the next start. A reboot from inside Linux keeps
the current configuration. Your Mac settings and any paused Mac stay separate.

Start with the original 2 GB and two CPUs. Increase memory if applications
run short, or add CPUs for work that can use several cores. Allocating more
memory than your device can sustain can cause iOS to close Henge. Leave
space for the guest RAM file and at least 2 GB of free storage. If Henge
cannot reserve the requested amount, choose a smaller size or free up space.

## Using the desktop

- **Henge** in the top left opens the shared folder, a terminal there, the
  screenshot tool, the video converter and system information. Arch CPU is
  averaged across the online virtual CPUs. Linux reserves some memory for
  the kernel and devices, so the total shown here is slightly smaller than
  your selection. Henge CPU measures the entire host
  process, where 100% is one core. The battery and thermal readings come from
  the host. The display row shows the pixel dimensions and Wayland scale.
  In a short window, open **Henge → System Information** for the readings.
  The desktop uses the host time zone when available.
- On iPad, turn on **Retina (HiDPI)** under **Machines → Arch Linux** or
  use the display icon in the floating controls during a session. The
  change takes effect immediately and Henge remembers it for Arch.
  Standard mode uses less memory and power and is the default.
- **Shared** in Henge's folder in Files is mounted read/write at `~/Shared`.
  Both systems see that folder. Extra folders added for a Mac stay separate.
  The screenshot command writes a PNG into Shared.
- The floating controls hide when the Arch panel appears. Choose
  **Henge → Show Henge Controls** or tap with four fingers to bring them back.
  Drag the handle to move them. The eye button and **Henge → Hide Henge
  Controls** hide them again. The controls include keyboard, text clipboard,
  gesture help and power.
- **Henge → Shut Down Arch Linux…** asks for confirmation before requesting
  an orderly shutdown through the guest's existing noninteractive `sudo`
  access. If the guest refuses the request, the panel shows the error.
  You can still use **Power** in the floating controls.
- Move the pointer with one finger. Tap to click, hold and move to drag, tap
  with two fingers for a right-click, or slide two fingers to scroll.
- On iPad, hiding the controls in full screen asks iPadOS to capture the
  mouse or trackpad. This keeps movement going at the edges. In a window,
  with controls visible, or when iPadOS declines capture, Arch follows the
  iPad pointer directly. Clicks on Henge controls stay in Henge.
  To keep direct positioning in full screen too, tap **? → Follow iPad
  Pointer**. Choose **? → Capture in Full Screen** to restore the default.
  Henge remembers this setting for Arch. The input log reports
  `Arch pointer relative` during capture and `Arch pointer absolute` while
  following iPadOS.
- **Text clipboard → Paste** places plain text from the device on the Wayland
  clipboard. Use Ctrl-V in an app or Ctrl-Shift-V in Terminal. **Copy from Arch**
  takes selected clipboard text back to the device. Transfers are explicit,
  support up to 1 MiB of UTF-8, and never run text as a command.
- **Applications** opens the launcher. Ctrl-Alt-T starts a terminal. Super-E
  opens Files. Firefox, Thunar, Mousepad, Foot, mpv and FFmpeg are included.
  The **Audio output** switch applies on the next boot. ALSA uses one
  playback stream. There is no microphone or background audio service.
- The guest logs in locally as `arch` and permits passwordless `sudo` in
  the guest. The initial system uses outbound NAT and DHCP. No SSH service
  is enabled. Run `sudo pacman -Syu` in Arch to update user space. The
  Linux kernel and device tree live alongside the Arch disk.

## OpenGL and Vulkan

Open **Henge → Check GPU Acceleration** in Arch or run `henge-gpu --check`
in a terminal. The test verifies Vulkan compute results, draws triangles
through desktop OpenGL and OpenGL ES, checks the captured vertices and
pixels, and runs an OpenGL ES compute shader. It runs only on request.
On the updated driver, look for **Packed varying gradient verified** twice,
once for desktop OpenGL and once for OpenGL ES. This exercises the shader
pattern that could close the entire Firefox window on
[the Helium homepage](https://helium.computer/). Open Firefox normally
after updating. On an older build, quit all Firefox windows before running
`henge-software firefox https://helium.computer/` as a temporary workaround.

For interactive demos, use `vkcube --wsi wayland`, `es2gears_wayland` or
`glxgears`. Close the demo window when done.

Arch applications use the Linux Vulkan loader and a Henge driver. The
driver passes commands and shader code to MoltenVK on the iPad. MoltenVK
uses Metal to execute the work. Desktop OpenGL and OpenGL ES go through a
private build of Mesa Zink. Wayland applications can present their Metal
textures directly to the compositor. XWayland and incompatible surfaces
use a copy for presentation. The boot console and ordinary software-drawn
windows continue to work.

The experimental driver exposes a subset of Vulkan 1.3, OpenGL 3.1 and
OpenGL ES 3.1. It has no Vulkan conformance certification. Geometry shaders
and Vulkan buffer device addresses are unavailable. Some line, border and
logic operations have limitations. Mesa's CPU vertex path handles transform
feedback when Metal lacks it. Drawing, fragment shading and supported compute
shaders still run on the GPU. Apps requiring newer OpenGL or unsupported
Vulkan features may fail to start.

- Run `henge-software COMMAND` for one OpenGL application using Arch's
  stock software renderer. For example, compare `glxinfo -B` with
  `henge-software glxinfo -B`.
- To use software OpenGL after reboot, run `touch ~/.config/henge-software-gl`.
  Remove that file and reboot to restore Zink. The compositor setting is
  independent.
- For a Wayland presentation problem, try `HENGE_VK_COPY=1 vkcube --wsi wayland`.
  This still renders on the GPU but copies the result to the desktop.
- The graphics device supports eight simultaneous Vulkan instances, including
  those opened by Zink. There is a 768 MiB allocation budget with up to 384 MiB
  of host-visible graphics memory. These pages are separate from guest RAM
  and are allocated on demand. The desktop helper reclaims resources
  when a client exits unexpectedly.

## Video

Open **Henge → Convert Video to Shared…**, pick a clip, choose H.264 or HEVC
and an optional size. The converter creates a new MP4 in Shared. Keep Henge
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
Ordinary CPU codecs, filters and audio processing still run in Arch.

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

The desktop runs labwc on Wayland with XWayland support. A private wlroots
library submits damaged window regions, solid colors and cached textures
to Henge's Metal compositor. The desktop stays in a persistent texture
between updates. The normal Metal path has no continuous screen readback.
An explicit capture requests a readback. The Wayland compositor and the
application graphics driver have separate device probes.

The launcher probes the device and library before starting the Metal session.
It can use stock labwc on the kernel framebuffer if the device or compatible
library is missing. To request software composition for the next boot, run
`touch ~/.config/henge-software`. Remove that file and reboot to try Metal
again. The Henge menu shows the selected mode. Check `~/desktop.log` and
`systemctl --failed` for guest startup problems.

The Metal desktop fills the Henge window. Standard mode on iPad uses one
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
frame. The boot console and software fallback keep their 1280 × 864 mode.

The app selects a display initramfs by the SHA-256 of the installed device
tree. It mounts the matching private wlroots library and panel read-only for
the current boot. Customized files stay in place. For the two original
images, the matching labwc executable starts with a window placement fix
and then releases its temporary mount when the Wayland socket appears.
The installed executable remains available to pacman. Updated images built
from source launch the private labwc directly.

On installer 1.0.0-2, the same boot process mounts the updated private
Zink library read-only if the installed copy matches the released driver.
It also checks the installed `henge-gpu` before mounting the updated test.
This leaves customized drivers, Arch's system Mesa and the files on disk
intact. The update needs no network access.

The two released Linux kernels support up to four CPUs. Henge edits the
in-memory device tree for each non-default boot, leaving the installed
files untouched. The first 2 GiB retain the original layout, including the
reserved helper, video and display pages. Additional RAM starts at
0x120000000, above the Vulkan device. If a custom tree has a different
layout, use the original two CPUs and 2 GB. Arch uses up to 384 MiB
of the existing JIT mapping for its code cache. The Mac keeps its
configured size. Kernel timers and device interrupts wake
sleeping CPUs. The slower fallback poll
applies only to Linux. An active audio stream has a shorter deadline.
The desktop helper uses an interrupt for clipboard actions. VideoToolbox
sessions start on demand.

## Building and testing

From the repository root, with an arm64 Docker engine available on the Mac,
run the following before the normal iOS build.

```sh
bash tools/arch/build.sh
make -j5 build/ios/libhengevm.a
(cd ios && xcodegen generate)
```

The image builder uses an isolated Linux container. It compiles the arm64
kernel, device tree, private compositor library, Vulkan and VA-API drivers,
Mesa Zink and GTK panel. It verifies the kernel, wlroots, Mesa 25.1.9,
Vulkan headers and registry, and keyring downloads by SHA-256 and requires
signed Arch Linux ARM packages. The package repository is rolling.
`build/arch-wayland/packages.txt` records the installed versions. The image
contains the build inputs and package list in `/usr/local/share/henge/source`.

The builder checks the ext4 filesystem and XZ stream. It packages `Image`,
`henge.dtb` and `arch.hvsparse.xz` in
`build/arch-wayland/Henge-Arch-Linux-ARM.zip`. The app takes `installer.json`,
`desktop.png` and the small `display` directory from `build/arch-wayland/payload`.
To rebuild the boot-time display support, Zink and the GPU check for an
existing installer, use `bash tools/arch/build.sh --display`. This preserves
the installer URL, hash, ZIP and graphics protocol marker.
The `graphics-v1` marker enables the host driver. Make downloads the pinned
MoltenVK 1.4.2 static library and generates the Vulkan command definitions
from the same registry as the guest. The app includes the MoltenVK license.
If the guest and host protocols differ, regenerate the installer and rebuild.
Set `ARCH_PREVIEW` to a clean PNG of the guest desktop for the chooser.
Without an installer manifest the iOS build keeps its Mac-only interface.

The packager selects a versioned GitHub Release by the ZIP's SHA-256.
Unpublished ZIPs default to local import. To refresh the manifest for
an existing payload before signing Henge, run the following command.

```sh
python3 tools/arch/package.py build/arch-wayland/payload build/arch-wayland
```

When the ZIP changes, publish it under a new GitHub release tag and add
its SHA-256 and versioned asset URL to `RELEASE_URLS` in `tools/arch/package.py`.
Keep prior releases available for older app builds. To override the URL,
set `ARCH_INSTALLER_URL` to an HTTPS address ending in
`/Henge-Arch-Linux-ARM.zip`. An empty value selects local import only.

The installer checks the sparse stream and moves the completed machine into
place without replacing an existing disk. The kernel loader supplies a
fresh boot seed each time.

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

For an optional end-to-end test, put `tests/test_arch_guest.sh` in
Shared and run `bash ~/Shared/test_arch_guest.sh` from an Arch terminal on
an encoding-capable device. To check a specific boot, pass the CPU count and
memory in GB, e.g. `bash ~/Shared/test_arch_guest.sh 4 8`. It checks
Vulkan presentation, Zink, the OpenGL
software fallback and FFmpeg Vulkan scaling when GPU rendering is enabled,
then verifies video decode, encode, audio and resizing with synthetic media.
It is never installed or run on boot. Also check a cold boot, a second boot
with a saved file, pause and resume, keyboard and pointer input, both clipboard
directions, a screenshot, audio playback and clean shutdown before switching
back to macOS.
