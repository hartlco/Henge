<p align="center">
  <img src="docs/icon.png" width="120" height="120" alt="henge-ngx">
</p>

<h1 align="center">henge-ngx</h1>

<p align="center">macOS on your iPhone and iPad.</p>

<p align="center">
  <a href="#install">Install</a>
  ·
  <a href="docs/architecture.md">How it works</a>
  ·
  <a href="docs/performance-vs-0.3.md">Compared with Henge 0.3</a>
  ·
  <a href="CHANGELOG.md">Changelog</a>
</p>

<p align="center">
  <a href="LICENSE"><img src="https://img.shields.io/github/license/hartlco/henge-ngx?style=flat-square&color=2E6BFF&labelColor=111111" alt="GPL-2.0-or-later"></a>
</p>

Download macOS, install it on the device, and use it.

henge-ngx is a fork of [Henge by Leviidev](https://github.com/Leviidev/Henge), who
wrote the emulator it builds on. The fork focuses on the iPad: speed, battery life
and everyday use. Every change keeps its original author in the git history.

On iPad, choose **macOS** or [**Omarchy**](docs/omarchy.md) in **Machines**.
Omarchy runs Hyprland on Wayland, with experimental Metal acceleration for
Vulkan, OpenGL and OpenGL ES. You can install either system first. Each has
its own disk, and you can switch after shutting down the running guest.

- **Own emulator** — iOS gives apps no hypervisor, so henge-ngx runs the Mac's arm64 code through its own JIT, with its own MMU and devices. It doesn't use QEMU or Virtualization.framework.
- **Installs on the device** — henge-ngx downloads Apple's restore image and restores it the way a Mac does. No Mac needed, and nothing is decrypted or patched.
- **Graphics** — macOS draws through a virtual GPU, and henge-ngx replays its commands with Metal. Safari and Electron apps like Discord draw on it.
- **iPad screen** — Shut down macOS, tap your Mac in **Machines** and open **Screen → Resolution**. **Retina** uses the panel’s native pixels. **More Space** gives you a 1408-point-wide desktop at 2×. On an 11-inch iPad Pro with a 2420 × 1668 panel, that means 1408 × 970 points rendered at 2816 × 1940. Text is smaller and scaling can soften fine details. Both choices work independently of iPadOS Display Zoom.
- **Touch** — The screen is a Magic Trackpad 2: two fingers to scroll, and the Mac's own gestures work on it — three-finger swipes for Spaces and Mission Control and more. The volume buttons are its buttons: up clicks, down right-clicks, hold to drag. Esc, Tab, Control, Option and Command sit above the keyboard.
- **Keyboard and mouse** — On iPad, a Magic Keyboard or a Bluetooth keyboard and mouse drive the Mac directly. In Settings → Keyboard, opt in to Control-Tab for the Mac app switcher, Control-Q to quit the current Mac app, or Control-Space for Spotlight.
- **External display** — During a Mac session, connect a display with a video-capable USB-C cable or a USB-C/HDMI dock. The mode activates automatically: the monitor shows the Mac, while the iPhone or iPad keeps its trackpad and keyboard controls. Disconnect to return the image to the device. The existing guest resolution is preserved. On iOS 17–26 the same happens through an older iOS route, not yet tried on hardware; outside a Mac session the display mirrors the device. USB-C video is user-confirmed on an iPhone 17 Pro running iOS 27 (development build 0.1/2).
- **Sharing** — Copy and paste between macOS and the device, and a shared folder that shows up in Files and on the Mac.
- **Fits the screen** — On iPad, a new Mac gets a screen the shape of the iPad's, so there are no black bars.

On an iPhone 17 Pro, macOS reaches the lock screen in about 15 seconds. Discord installs, opens in about 15 seconds, logs in and sends messages.

## Install

There is no ready-made henge-ngx download yet. [Build it](#building) on a Mac, then install `henge-ngx.ipa` with SideStore or AltStore, or `henge-ngx.tipa` with TrollStore or TrollStore Lite. It needs iOS or iPadOS 17 or later, on an A14 or M1 chip or newer. The fork is developed and tested on an M5 iPad Pro with iPadOS 27; the iPhone results below come from the original project.

- **JIT** is required: StikDebug, TrollStore (which stops at iOS 17.0), TrollStore Lite (which needs a jailbreak), a jailbreak on its own, or the StikJIT helper built into henge-ngx (iOS 26 or later).
- **Storage:** about 43 GB free for macOS Sequoia. That's 17 GB for the download, which you can delete afterwards, and 26 GB for the Mac.
- **Memory:** a Mac gets 4, 6 or 8 GB. Sign henge-ngx with the increased memory limit entitlement if your certificate has it.

Then open the Install tab, pick macOS Sequoia 15.6.1, and keep henge-ngx open with the device plugged in. Tahoe 26.6.2 and macOS 27.2 are offered too: both install and run on an iPhone 17 Pro, though Tahoe's first setup is slow and macOS 27 is the slowest. Sonoma 14.6.1 and Ventura 13.6 are smaller downloads (14.1 and 12.3 GB) for devices short on storage: they install, set up, and run Safari (both tested on an iPhone 17 Pro). Monterey isn't offered yet: it installs, but its desktop never appears.

## Reconnect Tailscale after JIT

In Shortcuts on your iPad or iPhone, create a shortcut named **Henge Tailscale** with one action, **Tailscale → Connect**. In henge-ngx, turn on **Settings → JIT → Reconnect Tailscale after JIT**.

When henge-ngx opens LocalDevVPN for built-in StikJIT, it remembers whether Tailscale was connected. If it was, henge-ngx waits for the JIT helper to detach, then briefly opens Shortcuts to reconnect Tailscale and return. If you connect LocalDevVPN yourself before opening henge-ngx, it has no previous connection to restore.

## Sharing with the Mac

Do this once for each Mac: open Terminal on the Mac, then in henge-ngx open Details and tap **Type the Set Up Command**. Press Return on the Mac, and choose Allow when macOS asks about henge-ngx Helper and local networks. It needs the Mac's keyboard layout to be U.S.

Then a Henge folder in the Mac's home folder is the same folder as Files › henge-ngx › Shared. What you copy on the Mac is copied on the device too, and the paste button pastes from the device into the Mac.

## Known limits

- Signing in to an Apple Account inside macOS fails with a verification error.
- Graphics are tested on macOS's own apps, Chrome, Firefox, VS Code and Discord. Other apps may draw wrongly.
- On macOS Sonoma, switching to a dynamic wallpaper (such as Sonoma) can stop the screen updating; opening any app brings it back. On Ventura, the Calendar icon in the Dock is missing its date.
- For the first few minutes after you log in, macOS is busy starting up in the background, so apps open more slowly.
- Only one Mac can start per launch. Quit henge-ngx and open it again to start another, and to start one again after restarting or shutting down macOS.
- iPadOS keeps some keyboard shortcuts for itself, such as Command-Tab.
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

On a Mac with Xcode 27 or later and `xcodegen`. henge-ngx takes StikJIT, on-device pairing, libslirp and glib from a built [Husk](https://github.com/Leviidev/Husk) checkout at `~/Documents/Coding/Husk` (set `HUSK` to use another path):

```bash
ios/scripts/fetch_deps.sh
tools/build_ios_restore.sh
make ios-lib
ios/scripts/package_ipa.sh
```

That produces `~/Desktop/henge-ngx.ipa`, and `package_ipa.sh --trollstore` writes `henge-ngx.tipa`.

`make` builds the engine for the Mac, `build/hengevm`, and `make test` runs its tests.

## Licence

GPL-2.0-or-later. henge-ngx compiles in usbmuxd (GPLv2 or GPLv3) and code from Husk (GPL-2.0-or-later), so the shipped binary is a combined GPL work. It cannot go on the App Store. See [docs/licensing.md](docs/licensing.md).

macOS and the Mac's boot ROM are Apple's and aren't part of henge-ngx. henge-ngx downloads both from Apple when you install.
