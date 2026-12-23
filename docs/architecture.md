# How henge-ngx works

A virtual Mac without a hypervisor: arm64 guest code runs through an arm64-to-arm64
JIT instead of hardware virtualization, so the same engine can run on iOS, where
apps have no hypervisor access. The engine is built and tested on the Mac
(`build/hengevm`) and linked into the iPhone app (`make ios-lib`).

[Measuring iPad efficiency](ipad-efficiency.md) covers repeatable desktop and
battery tests and the results of earlier scheduling, graphics and I/O experiments.

The guest's terminal power requests and iOS session cleanup are described in
[Guest shutdown](guest-shutdown.md). The lab's SIP-off boots, where the engine
finds and holds the kernel's live `csr_config`, are described in
[Boots with SIP disabled](sip-off.md). The lab's boot-args write, and whether
`amfi_get_out_of_my_way=1` turns AMFI's page-in checks off, are in
[Boot args, and AMFI off](amfi-off.md); the boot-time SIP write and the
authenticated-root experiment are in
[Boot-time SIP and the authenticated root](authenticated-root.md).

## Layout

- `core/`: guest CPU state, the block translator, the software MMU, and exceptions.
- `devices/`: the virtual Mac's devices (interrupt controller, timers, UART, RTC,
  config region, AES, PCIe with virtio block, network, input, sound and USB, and
  the virtual GPU).
- `host/`: what runs around the engine (memory, JIT region, disk files, the
  install and USB shims, and the Mac's command-line tool).
- `ios/`: the iPhone app. See [ios/README.md](../ios/README.md).
- `tests/`: instruction-level and block-level tests that run on the Mac.
- `third_party/`: the restore stack, from upstream sources. See
  [licensing.md](licensing.md).

## How the translator works

The guest and host are both arm64, so most guest instructions are copied into a
translated block unchanged. Only these are rewritten:

- loads and stores, which go through the guest MMU (an inline TLB, with a slow
  path for misses and device accesses);
- PC-relative instructions and branches, which get the guest PC filled in;
  same-page branches chain directly to the target block, including conditional
  ones, and cross-page branches check that the page still maps the same code.
  Indirect branches go through a small cache and fall back to the dispatcher,
  and returns go through a per-CPU return table;
- system register access, exceptions, and barriers that touch guest state, which
  call helpers;
- pointer-authentication instructions, which become a strip or a no-op, since the
  host's keys cannot be the guest's;
- any instruction that uses a register the translator reserves for itself; those
  registers are kept in the guest context instead. Guest x6, x7, x15, x18 and
  x28 are kept in the CPU context, so the host's x6, x7 and x15 are free scratch.

Each block has a hot part and a cold part, so the paths rarely taken don't sit
between the ones that are.

Guest and host both use 16 KB pages, so guest RAM maps onto host pages directly.

### Native SIMD loops

For short user-mode loops that read one buffer and write another, henge-ngx can
run the original ARM64 loads, vector operations and stores on host pointers.
This covers patterns used by macOS memory copies and some Accelerate routines.
The first iteration uses the usual translation. On a taken branch back to
the start, henge-ngx checks the input's read permission and the output's write
permission, and counts how many complete iterations fit in both current pages.
For a counter in a host register and a power-of-two decrement, it skips
setup when the counter has fewer than four decrements left. The original
branch decides when the loop ends.

The translator accepts only fixed strides and operations that cannot observe
the substituted pointers. It keeps the original access order even for
overlapping buffers. Every iteration checks for pending exits and invalidated
translations. Before leaving the loop henge-ngx restores the guest addresses.
Misses, device accesses and page crossings use the ordinary translation,
which can take a fault at the original instruction. `HV_STREAM_LOOPS=0`
disables the optimization. Kernel code, tracing and the forced slow memory
path always use the ordinary translation.

Buffers spaced a multiple of 256 MiB apart can map different pages to the
same software TLB slot. In this case only, henge-ngx walks the input page
again and keeps that read mapping as scratch for one run. The output
stays in the normal slot. Remote invalidation of **either** page clears
that slot's write tag, which the loop checks every iteration. The scratch
mapping is never looked up by a later run. Ordinary memory accesses use
the same TLB index and instruction sequence as before.

Run `make build/test_stream && build/test_stream` on an Apple silicon Mac
for register, memory and exception checks. For timings, build
`make build/bench_stream` and run the resulting macOS executable inside
the guest. Compare identical runs with the setting off and on. On the Mac
test host, `knob HV_STREAM_LOOPS 0` and `knob HV_STREAM_LOOPS 1` in
`HV_INPUT_FILE` each clear the translation cache. The benchmark discards
one warm-up per operation, prints milliseconds for the listed number of
passes and calculates a CRC32 outside the timed interval. Repeated tiles
and full 12-megapixel images exercise different working sets. The separate
`vDSP-conflict` case places two 1 MiB buffers exactly 256 MiB apart. It
measures that specific worst case and should be reported separately.

### Native library calls

The [native call bridge](native-library-calls.md) recognizes two verified
macOS zlib entry pages during translation. Eligible `uncompress` calls with
input and output buffers up to 32 KiB use the host's zlib by default.
The block still contains the original guest instructions for every
fallback. Set `HV_NATIVE_CALLS=0` to run all calls in the guest.

### WindowServer's refresh timers

WindowServer can lose the interval of its pointer timer when the CPUs are
held up while the screen stops updating. The timer then fires without a
pause whenever the screen changes, until the Mac restarts. The translator
recognizes the instructions that work out the timer's next time (macOS
15.6.1 and 15.8.3) and reads the interval from a field that keeps it. The
log says `macOS's display timers keep their interval` when it does. Set
`HV_DISPLAY_TIMER=0` to turn it off.

WindowServer also asks when the display last refreshed, to draw one
interval later. Refreshes stop while the screen does not change, and
Apple's paravirtual display never reports when a frame was shown, so after
a pause macOS gets the old time back. Its next drawing then stays overdue:
it tries thousands of times a second and shows next to nothing, for
seconds. The translator makes the time of asking count as a refresh (also
15.6.1 and 15.8.3), so the first drawing after a pause is due at once and
the next one an interval later. The log says `macOS's WindowServer waits
for the next refresh after a pause`. Set `HV_LAST_REFRESH=0` to turn it
off.

## Device model

The machine follows the memory map and devices of QEMU's open-source `vmapple`
machine (hw/vmapple in QEMU, GPL-2.0-or-later). That code is the reference for
device behaviour, and `devices/aes.c` takes its command and register layout from
it. Nothing here comes from Virtualization.framework.

## Graphics

macOS draws through Apple's paravirtual GPU. iOS has no ParavirtualizedGraphics
framework, so `devices/pvg_lite.c` takes the guest's command streams and
`devices/pvg_metal.m` replays them with Metal.

## The trackpad

The device's screen is the Mac's trackpad. It is presented to the guest as a
Magic Trackpad 2 on the xHCI USB bus (`devices/xhci.c`): Apple's vendor-defined
multitouch format, report ID 2 with a 12-byte prefix and nine bytes a finger,
in the pad's 8134 x 5206 sensor units. Because the guest's own multitouch
engine sees a real Apple pad, it does the pointing, the scrolling and the
gestures itself — the app sends only finger positions. Clicking is the volume
buttons' job on iPhone (`VolumeClicks.swift`): up left, down right, hold to drag.
The format follows the Linux kernel's
`hid-magicmouse` MT2 support and VoodooInput's Magic Trackpad II emulation.

## The boot ROM

The first code a virtual Mac runs is Apple's AVPBooter, which starts macOS or, for an
install, waits in DFU mode. It lives in macOS's system image, and since macOS 15 those are
encrypted, but the one in Apple's macOS 14.6.1 restore image is not, and its ROM runs later
versions. `ios/Henge/BootROM.swift` fetches it from Apple: the file is part of one
compressed block of that image, so one request of under a megabyte gets all of it. It then
checks the result against a SHA-256 hash. Nothing is decrypted.

## The guest's identity

`devices/cfg.c` holds the strings the boot ROM passes to the guest: the serial, a
model number and the SoC name — "About This Mac" reads the SoC name as its chip,
through `/product/product-soc-name` in the device tree (XNU's brand string). Two
more strings are hardcoded in the firmware's device tree: `/product/product-name`
("Apple Virtual Machine 1", the About title and System Information's Model Name)
and the root `model` (`VirtualMac2,1`, `hw.model`). When a Mac reports its host
(the app's *About This Mac* setting, or `--soc-name`/`--product-name`/`--model-id`),
`host/dt_fixup.c` rewrites those two in guest RAM while iBoot runs: iBoot verifies
the tree once at load and then fixes it up in place itself (serial, MACs, memory —
the firmware's placeholders are sized for that), so the kernel takes the edited
tree as it takes iBoot's own fixups. Nothing on disk changes. The tree is found by
the address `boot_args` names (`DeviceTreeP`, a virtual address: physical is
vaddr − virtBase + physBase) and by the product-name string itself, re-patched every
tick until the guest's GPU has drawn — by then the kernel has the tree in its registry.
The tree is Apple's ADT — no FDT magic: nodes of property and child counts, properties
of a 32-byte name, a size and a value (m1n1's adt.py documents it). The fixup rewrites
`product-name` and `model` by property name, leaving `compatible` (driver matching)
alone. The model identifier is opt-in: the app snaps it to the newest iPhone the guest
macOS recognises, same variant, so the About artwork follows (`DeviceIdentity.swift`);
macOS keys some hardware decisions off `hw.model`.

## Sharing

`host/share.c` is a small WebDAV server, because macOS has a WebDAV client built in. The
guest reaches it at 10.0.2.4, which the user-mode network hands to a Unix socket in the
app's storage: no TCP port is open, so other apps on the device can't reach it. Under
`/.henge/` it also has the clipboard and what it takes to install `tools/henge-agent.m`, a
small helper that runs inside macOS as a LaunchAgent, mounts the folder at `~/Henge` and
follows the clipboard. The app types the set up command but never presses Return: it can't
see what has the keyboard on the Mac.

## Installing macOS (no Mac needed)

`hengevm --install IPSW` (and the iOS app's Install macOS) install macOS on a
blank machine the way Virtualization.framework's installer does: the boot ROM
starts in DFU mode (cfg `run_installer`) and shows up as a USB device, and a
standard restore runs over that link. Apple's signing server personalizes the
boot chain for the machine's ECID, as for any Mac; nothing is decrypted or
patched on the host (encrypted images go to the guest as they are, and the
restore OS asks for its keys itself; the host only fetches the URL it names).

- The USB port: Apple's virtio USB device controller, PCI 0x106b:0x1a01 for the
  kernel (`AppleVirtIOUSBDeviceController`), and channel 0x100000 of the boot
  ROM's bdif MMIO transport for AVPBooter and iBoot (devices/virtio_usb.c,
  devices/bdif.c). Requests (host to guest) carry {u32 len, u8 endpoint, u8 type}
  and the data; responses {u8 type, u8 endpoint} and the data.
- The host side: libirecovery, usbmuxd and idevicerestore (third_party, upstream
  sources; the boot-ROM exploit is left out) linked against host/libusb_shim.c,
  a libusb whose one device is that port. usbmuxd sends 16 KB transfers (each
  request is one read on the device side), and ASR sends wait for a slow disk.
- iOS: tools/build_ios_restore.sh builds the same stack (with libplist,
  libimobiledevice, libtatsu, libzip, mbedtls for compiling only) and
  host/curl_shim.m puts libcurl's easy API on NSURLSession.
