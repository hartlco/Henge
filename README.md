<p align="center">
  <img src="docs/icon.png" width="120" height="120" alt="henge-ngx">
</p>

<h1 align="center">henge-ngx</h1>

<p align="center">macOS on iPhone and iPad, with an optional Omarchy Linux desktop on iPad.</p>

<p align="center">
  <a href="#install">Install</a>
  ·
  <a href="#building">Build from source</a>
  ·
  <a href="docs/omarchy.md">Omarchy</a>
  ·
  <a href="docs/architecture.md">How it works</a>
  ·
  <a href="CHANGELOG.md">Changelog</a>
</p>

<p align="center">
  <a href="LICENSE"><img src="https://img.shields.io/github/license/hartlco/henge-ngx?style=flat-square&color=2E6BFF&labelColor=111111" alt="GPL-2.0-or-later"></a>
</p>

henge-ngx is my fork of [Leviidev’s Henge](https://github.com/Leviidev/Henge).
I’ve optimized it for everyday use on my **M5 iPad Pro with a Magic Keyboard**.

**I don’t provide prebuilt versions of the app.** If you have an Apple
Developer account, point your coding agent at this repository on your Mac and
ask it to [build and sign the app for your device](#building).

## What’s different from Henge

- **[Omarchy](docs/omarchy.md)** offers a lighter alternative to macOS. You get a
  full Linux desktop running Hyprland on Wayland with 2 GB of RAM and two virtual
  CPUs by default. Each system has its own disk and both can access **Shared**.
- **iPad display and input.** Choose **Retina** for native pixels or **More Space**
  for a 1408-point-wide desktop at 2×. Map Magic Keyboard shortcuts to macOS and
  choose between wheel steps and two-finger scrolling.
- **[Shared folders and menu bar helper](#sharing-with-the-mac).** Open folders
  from Files, iCloud Drive or an external drive directly in Finder. Use
  **henge-ngx Helper** in the Mac’s menu bar to open shared files, sync the
  clipboard or pause the Mac.
- **Performance and battery life.** The fork reduces duplicate disk caching
  and lets an idle Mac sleep to save power. It saves a recovery copy so you can
  resume the Mac if iPadOS closes the app.
- **Tailscale.** After built-in JIT starts, henge-ngx can [reconnect Tailscale](#reconnect-tailscale-after-jit)
  if it was connected before henge-ngx opened LocalDevVPN.

## Running macOS

- **Own emulator** — iOS gives apps no hypervisor, so henge-ngx runs the Mac's arm64 code through its own JIT, with its own MMU and devices. It doesn't use QEMU or Virtualization.framework.
- **Installs on the device** — Once you’ve built and installed henge-ngx, the app downloads Apple’s restore image and installs macOS directly on your device.
- **Graphics** — macOS draws through a virtual GPU, and henge-ngx replays its commands with Metal. Safari and Electron apps like Discord draw on it.
- **iPad screen** — Shut down macOS, tap your Mac in **Machines** and open **Screen → Resolution**. **Retina** uses the panel’s native pixels. **More Space** gives you a 1408-point-wide desktop at 2×. On an 11-inch iPad Pro with a 2420 × 1668 panel, that means 1408 × 970 points rendered at 2816 × 1940. Text is smaller and scaling can soften fine details. Both choices work independently of iPadOS Display Zoom.
- **Touch** — The screen is a Magic Trackpad 2: two fingers to scroll, and the Mac's own gestures work on it — three-finger swipes for Spaces and Mission Control and more. The volume buttons are its buttons: up clicks, down right-clicks, hold to drag. Esc, Tab, Control, Option and Command sit above the keyboard.
- **Keyboard and mouse** — On iPad, a Magic Keyboard or a Bluetooth keyboard and mouse drive the Mac directly. In Settings → Keyboard, opt in to Control-Tab for the Mac app switcher, Control-Q to quit the current Mac app, or Control-Space for Spotlight.
- **External display** — During a Mac session, connect a display with a video-capable USB-C cable or a USB-C/HDMI dock. The mode activates automatically: the monitor shows the Mac, while the iPhone or iPad keeps its trackpad and keyboard controls. Disconnect to return the image to the device. The existing guest resolution is preserved. On iOS 17–26 the same happens through an older iOS route, not yet tried on hardware; outside a Mac session the display mirrors the device. USB-C video is user-confirmed on an iPhone 17 Pro running iOS 27 (development build 0.1/2).

In the original project’s iPhone 17 Pro tests, macOS reached the lock screen in
about 15 seconds. Discord took about 15 seconds to open and could log in and send messages.

## Install

[Build henge-ngx](#building) on a Mac and install it from Xcode, or sideload your
own `henge-ngx.ipa` with SideStore or AltStore. For TrollStore or TrollStore Lite,
use `henge-ngx.tipa`. You need iOS or iPadOS 17 or later and an A14 or M1 chip
or newer. I test on iPadOS 27.

### Omarchy on iPad

If you [included Omarchy in your build](#building), open **Machines → Omarchy**
and tap **Download & Install**. The app downloads the 1.20 GB ARM64 installer ZIP from the
[Omarchy 4.6.3 GitHub release](https://github.com/hartlco/henge-omarchy/releases/tag/omarchy-4.6.3-1)
and checks its size and SHA-256 checksum. Allow 10 GiB of free space for setup.
If the download stops, tap **Resume Download** to continue.
You can also download `Henge-Omarchy-ARM.zip` from that release and choose
**Import Installer ZIP…**. Enable JIT and tap **Start Omarchy**.

You can install either system first. Shut down the running system before switching.
See the [Omarchy guide](docs/omarchy.md) for keyboard shortcuts, Retina settings
and experimental Metal acceleration for Vulkan, OpenGL and OpenGL ES.

### macOS

- **JIT** is required: StikDebug, TrollStore (which stops at iOS 17.0), TrollStore Lite (which needs a jailbreak), a jailbreak on its own, or the StikJIT helper built into henge-ngx (iOS 26 or later).
- **Storage:** about 43 GB free for macOS Sequoia. That's 17 GB for the download, which you can delete afterwards, and 26 GB for the Mac.
- **Memory:** a Mac gets 4, 6 or 8 GB. Sign henge-ngx with the increased memory limit entitlement if your certificate has it.

Then open the Install tab, pick macOS Sequoia 15.6.1, and keep henge-ngx open with the device plugged in. Tahoe 26.6.2 and macOS 27.2 are offered too: both install and run on an iPhone 17 Pro, though Tahoe's first setup is slow and macOS 27 is the slowest. Sonoma 14.6.1 and Ventura 13.6 are smaller downloads (14.1 and 12.3 GB) for devices short on storage: they install, set up, and run Safari (both tested on an iPhone 17 Pro). Monterey isn't offered yet: it installs, but its desktop never appears.

## Reconnect Tailscale after JIT

In Shortcuts on your iPad or iPhone, create a shortcut named **Henge Tailscale** with one action, **Tailscale → Connect**. In henge-ngx, turn on **Settings → JIT → Reconnect Tailscale after JIT**.

When henge-ngx opens LocalDevVPN for built-in StikJIT, it remembers whether Tailscale was connected. If it was, henge-ngx waits for the JIT helper to detach, then briefly opens Shortcuts to reconnect Tailscale and return. If you connect LocalDevVPN yourself before opening henge-ngx, it has no previous connection to restore.

## Sharing with the Mac

### Shared folders

Open **Finder → Locations → My Shared Files** to see the contents of
**Files → On My iPad → henge-ngx → Shared**. macOS mounts the folder directly
using virtio-fs, even before you install the helper.

To share another folder while the Mac is running, open **Details → Shared Folders**
in henge-ngx and tap **Share a Folder from Files**. Pick a folder on your iPad,
in iCloud Drive or on a connected drive or SD card. It appears inside
**My Shared Files**. Edits in macOS change the original files.

For photos, select that folder directly in your Mac app. Henge passes through
the original files, including their embedded capture dates. On macOS Sequoia
with a recognized shared-folder driver, it also reports each file's creation
date when the source provides one. The two dates can differ. An app that
copies a photo may give the new file a different creation date.

henge-ngx remembers these folders across Mac sessions. After reconnecting a
drive, open **Details** again. Swipe left on a folder there to stop sharing it.
Omarchy sees only the default **Shared** folder.

### henge-ngx Helper

Install the menu bar app once per Mac.

1. In macOS, select the U.S. keyboard layout and open Terminal.
2. In henge-ngx, open **Details → henge-ngx Helper** and tap **Type the Set Up Command**.
   If you have the older clipboard helper, tap **Type the Update Command** instead.
3. Press Return in Terminal and choose **Allow** when macOS asks for local network access.

The helper updates automatically with henge-ngx. Its controls live in the Mac’s menu bar.

- Choose **Open Shared Folder** to jump to your files. The helper also links
  `~/Henge` to **My Shared Files** if that path is available.
- Use **Sync Clipboard with iPad** to share text, links and images. Enable
  **Send iPad Copies to the Mac** in **Details** to paste what you copied on
  the iPad into macOS when you return to henge-ngx.
- Check the iPad’s thermal status, show or hide the floating controls, or
  choose **Pause Mac…**.
- Use **Lighter macOS** to reduce animations or **Quiet Mac** to stop automatic
  macOS and App Store downloads.

## Known limits

- Signing in to an Apple Account inside macOS fails with a verification error.
- Graphics are tested on macOS's own apps, Chrome, Firefox, VS Code and Discord. Other apps may draw wrongly.
- On macOS Sonoma, switching to a dynamic wallpaper (such as Sonoma) can stop the screen updating; opening any app brings it back. On Ventura, the Calendar icon in the Dock is missing its date.
- For the first few minutes after you log in, macOS is busy starting up in the background, so apps open more slowly.
- Only one Mac can start per launch. Quit henge-ngx and open it again to start another, and to start one again after restarting or shutting down macOS.
- iPadOS keeps some keyboard shortcuts for itself, such as Command-Tab.
- Two-finger scrolling can occasionally jump. For wheel scrolling, choose **Settings → Mouse and Trackpad → Hardware scrolling → Wheel steps**.
- It's emulation, so it runs slower than a real Mac.

## Screenshots

<table>
  <tr>
    <td align="center" colspan="3"><img src="Screenshots/ipad.jpg" alt="Discord on an iPad"><br><sub>iPad</sub></td>
  </tr>
  <tr>
    <td align="center" width="33%"><img src="Screenshots/macs.png" alt="Macs"><br><sub>Macs</sub></td>
    <td align="center" width="33%"><img src="Screenshots/trackpad.png" alt="Trackpad"><br><sub>Trackpad</sub></td>
    <td align="center" width="33%"><img src="Screenshots/install.png" alt="Install macOS"><br><sub>Install macOS</sub></td>
  </tr>
</table>

<sub>Captured on a Mac: the app's own screens with sample data, at iPad and iPhone sizes, showing a frame from henge-ngx's renderer.</sub>

## Building

Sign in to Xcode with your Apple Developer account, open this repository in
your coding agent on the Mac, and ask it to build the app.

> Read `README.md` and `ios/README.md`. Build henge-ngx for my iPad with both macOS
> and Omarchy. Use my Xcode development team and a unique bundle identifier.
> Sign the app and its JIT helper, then verify both signatures and check that
> the app includes `Omarchy/installer.json`.

### Manual build

Use Xcode 27 or later and `xcodegen`. The app takes StikJIT,
on-device pairing, libslirp and glib from a built [Husk](https://github.com/Leviidev/Husk)
checkout at `~/Documents/Coding/Husk`. Set `HUSK` to use another path.

A clean checkout builds the macOS option only. **To include Omarchy**, first run
`bash tools/arch/build.sh` from the repository root on an Apple silicon Mac with
Docker and an arm64 Linux builder. This builds the [display support](docs/omarchy.md#building-and-testing).
The guest installer downloads separately when you choose it in the app.

Prepare the dependencies from the repository root.

```bash
ios/scripts/fetch_deps.sh
tools/build_ios_restore.sh
make ios-lib
```

- **Install from Xcode.** Run `xcodegen generate` in `ios`, open `Henge.xcodeproj`,
  set your development team and `HENGE_BUNDLE_IDENTIFIER`, then run the Henge scheme
  on your device. See the [iOS build notes](ios/README.md) for signing and entitlements.
- **Package for sideloading.** Run `ios/scripts/package_ipa.sh` from the repository
  root to create `~/Desktop/henge-ngx.ipa`. Pass `--trollstore` for `henge-ngx.tipa`.

`make` builds the engine for the Mac, `build/hengevm`, and `make test` runs its tests.

## Licence

GPL-2.0-or-later. henge-ngx compiles in usbmuxd (GPLv2 or GPLv3) and code from Husk (GPL-2.0-or-later), so the shipped binary is a combined GPL work. It cannot go on the App Store. See [docs/licensing.md](docs/licensing.md).

macOS and the Mac's boot ROM are Apple's and aren't part of henge-ngx. henge-ngx downloads both from Apple when you install.
