# Boots with SIP disabled (lab)

Turning off System Integrity Protection is what unblocks the debloat work of
issue #15. With SIP on, `launchctl disable` of an Apple background daemon does
not survive a restart (launchd silently drops the override at boot) and
`launchctl bootout` of one is refused ("Operation not permitted while System
Integrity Protection is engaged"). On a real Mac, SIP is turned off from
recoveryOS with `csrutil`, which rewrites the booted volume group's LocalPolicy.
Henge cannot change the LocalPolicy — it edits the device tree in RAM instead.

## What the kernel reads

XNU's `csr_bootstrap` (`bsd/kern/kern_csr.c`) runs at startup rank first, before
almost anything else, and takes its configuration from `/chosen/asmb`:

- `lp-sip0` — a u64 whose low 32 bits are the `csr_config` bitfield
  (`CSR_ALLOW_*` in `bsd/sys/csr.h`). Apple's `csrutil disable` leaves `0x7f`
  in the LocalPolicy on Apple Silicon (`bputil -d` shows
  `SIP Status: Customized (sip0): 7f`; the kernel then strips the AppleInternal
  bit `0x10` on production units, so the active config reads `0x6f`). The
  firmware leaves `lp-sip0` out entirely when SIP is on, which the kernel
  treats as "fully restrictive" — that is the state Henge boots with today.
  (The VMAPPLE kernelcache contains this path: its strings include `lp-sip0`,
  `lp-sip1` and the "unexpected size" panic, and no
  `csrActiveConfig`-style boot-args path.)
- `lp-sip1` — a u32 bool that the kernel turns into
  `CSR_ALLOW_UNAUTHENTICATED_ROOT` (not needed for the debloat work; the fixup
  does not touch it, also because a wrong size would panic the kernel).

iBoot builds the `lp-*` properties of `/chosen/asmb` from the booted volume's
LocalPolicy just before it hands the tree over.

## The write, and how it survives iBoot

The ADT is packed, so the write cannot resize or append a property: **iBoot's
own last pass over the tree re-emits asmb with each property's name and value
from the live tree but its size from iBoot's model** (lab, 2026-12-10: a slot
resized to `{lp-sip0, 8}` inside `lp-rpnh`'s 84 bytes came back as one 48-byte
`lp-sip0` holding the value and the filler, which the kernel ignores). What
survives is a property whose model size already fits: **`lp-stng`, a u64**. The
fixup takes its slot over — the name changes to `lp-sip0` and the value becomes
the configuration, nothing else about the node changes — and checks it every
poll, so anything that re-emits or restores the slot is written again within a
millisecond. An `lp-sip0` already present is updated in place. The slot is also
enforced by a raw scan for its name, so it can be written as soon as it exists.
The measured result, with `HV_SIP=0x7f` in the lab: the boot tree and the
kernel's own tree hold

```
/chosen/asmb "lp-sip0" = <7f00000000000000>
```

`HV_SIP=0xNN` turns it on for the next boot (off by default):

- `Documents/henge-env.txt`: `HV_SIP=0x7f` — the configuration a real
  `csrutil disable` leaves. A smaller set works too, e.g. `HV_SIP=0x2`
  (`CSR_ALLOW_UNRESTRICTED_FS`).
- Autopilot: `env HV_SIP 0x7f` before the `mac` line.
- Settings, System Integrity Protection: On (default) / Filesystem
  protections off (`0x2`) / Off (`0x7f`), applied the next time a Mac starts.
- Native lab: `env HV_SIP=0x7f build/hengevm --rom … --disk … --aux … --ecid …`.

Nothing on disk changes: this is a boot-time edit of the tree in RAM. Removing
`HV_SIP` (and booting again) restores the machine's own policy, which is still
the one the installer created.

Expected log line (engine stderr, `henge.log` on the iPad):

```
hengevm: device tree: SIP configuration 0x7f written to /chosen/asmb lp-sip0 after 8.91 s
```

or, when it cannot be done:

```
hengevm: device tree: SIP: no /chosen/asmb to take an lp-sip0; leaving SIP as it is
hengevm: device tree: SIP: no 8-byte lp-stng in /chosen/asmb to carry an lp-sip0; leaving SIP on
hengevm: device tree: SIP: lp-sip0 is N bytes, not the u64 the kernel takes; leaving it
```

The `sipdump` input line logs the held tree's `/chosen/asmb` properties, both
`boot_args` DeviceTreeP candidates and every raw `lp-sip0` in RAM, for the lab.

## The open question (lab, 2026-12-10)

**The tree carries it; the kernel does not take it yet.** With the guest's own
device tree showing `lp-sip0 = <7f00000000000000>`, `csrutil status` still reads
enabled and `launchctl bootout` still fails with error 150. That rules out the
original worry (the write landing too late): the write happens at the handoff,
the kernel's vectors come up seconds later, the value is re-verified every poll
for 120 s, and the same tree's `/defaults/vmm-present` patch has long been
proven to reach the kernel's reads. The kernel's `csr_bootstrap` sees something
else, or looks somewhere else, and the next step is to instrument the guest
kernel's view of `/chosen/asmb` at `csr_bootstrap` time (or find the VMAPPLE
boot-policy input it actually reads). The engine-side mechanism above is what
was proven out along the way; `HV_SIP` should stay off until this is settled.

## What it unblocks

Planned, once a lab boot shows `csrutil status: disabled`:

- `launchctl bootout` of the cold boot's CPU burst owners (mostly
  `accessoryupdaterd`, which starts most of the first three minutes' trustd
  activity) and `launchctl disable` of the services that keep coming back:
  Photos and media analysis, the Siri services, chronod and the widget
  extensions, softwareupdated, analytics.
- Settings that Quiet Mac could not write before, like Reduce Transparency.

Earlier lab logs put the background services at roughly 15–20% of the Mac's
work, so the win is a cooler, longer-running idle Mac more than a faster one;
the cold-boot trustd burst would go away completely.

## Risk

SIP protects system files and processes from tampering. The lab guest is
disposable, but on an iPad that holds real data this is a real downgrade. If it
becomes a user-facing option it should be opt-in, off by default, and explained
as such.

## Validation

Lab, 2026-12-10, native lab guest (Sequoia 24G90) on the Mac, `HV_SIP=0x7f`:

- The engine wrote and kept `lp-sip0` in the boot tree
  (`SIP configuration 0x7f written to /chosen/asmb lp-sip0 after 8.91 s`), and
  `boot_args`' DeviceTreeP pointed at exactly that tree.
- The kernel's own device tree (`ioreg -l -p IODeviceTree`) showed
  `/chosen/asmb "lp-sip0" = <7f00000000000000>` — size 8, the value the kernel
  takes.
- `csrutil status` still read enabled; `sudo launchctl bootout
  system/com.apple.accessoryupdaterd` still failed with error 150. So the
  kernel's active configuration stayed 0.
- With the old resized-`lp-rpnh` scheme the kernel's tree showed the merged
  48-byte `lp-sip0` instead (which the kernel ignores; `lp-stng` is what
  survives iBoot's re-emission).
- Henge Helper's menu (the app inside the guest) carries the reading of
  `csr_get_active_config` — "System Integrity Protection: on / filesystem
  protections off / off / custom (0x…)" with a mark on the menu bar glyph —
  so the state can be watched in the guest while this is worked on.

## Regression checks

```sh
make build/test_dt_fixup && build/test_dt_fixup
```

The SIP cases cover the `lp-stng` takeover (the name changes, the value
changes, the count and neighbours do not), the in-place update of an existing
`lp-sip0`, the refusals (no slot, wrong sizes, no `asmb`), the per-poll
enforcement after a restored slot, and the `boot_args` scan path the boot
takes.
