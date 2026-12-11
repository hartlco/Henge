# Boots with SIP disabled (lab)

Turning off System Integrity Protection is what unblocks the debloat work of
issue #15. With SIP on, `launchctl disable` of an Apple background daemon does
not survive a restart (launchd silently drops the override at boot) and
`launchctl bootout` of one is refused (error 150, "Operation not permitted while
System Integrity Protection is engaged").

The kernel's whole SIP state is one live variable, `csr_config`: every
`csr_check` — `csrutil`, launchd, everything — reads it on each call, with the
configuration bits (`CSR_ALLOW_*` in `bsd/sys/csr.h`) added on top of the
default. Henge already writes the guest's RAM directly (the identity fixup, the
`vmm-present` clear), and the lab's SIP switch uses the same power on the
configuration itself, per boot.

## The working mechanism: the live configuration

With `HV_SIP=0xNN` (off by default) the engine keeps the kernel's `csr_config`
at `0xNN & ~CSR_ALLOW_APPLE_INTERNAL`: `0x6f` for **Off** (the reading a real
Mac has after `csrutil disable`, which the kernel strips the AppleInternal bit
from), `0x2` for **Filesystem protections off** (`launchctl`'s bit). No reboot
side effects: it is only the RAM the boot built, and a Mac started with On (or
without `HV_SIP`) is untouched.

Where the variable is differs from build to build, and a fixed distance is how
the first version broke other macOS releases: `VBAR - 0x5CACB0` is 24G90's, and
on 25G83/26B123 it lands in `__TEXT_EXEC`, so writing `0x6f` there stopped the
boot. The engine now finds it the way the kernel itself uses it: `csr_check`
loads `csr_config` at its start, and that function has the same shape from
Darwin 22 through 27:

```
adrp x8, page          ; 22G120/23G93 start with bti c before this
ldr  w8, [x8, #off]    ; csr_config
and  w9, w8, #imm
orr  w10, w9, #8
mov  w11, #0x11
tst  w8, w11
csel w8, w9, w10, eq
bics wzr, w0, w8
cset w0, ne
ret
```

The engine copies the kernel's text a megabyte at a time, starting at
`VBAR_EL1` (16 MB is enough: every shipped kernel puts `csr_check` 4.6–5.8 MB
after the vectors), through CPU 0's own page tables. `host/csr.c` finds that
sequence and reads the `adrp`/`ldr` pair's target. It accepts it only when it
is below the vectors and in kernel space, then walks the tables for it and
writes the physical page (read-only to the guest after lockdown, which a
physical write does not care about). The write is re-applied every poll, so
`csr_bootstrap` setting 0 a few milliseconds later cannot win. If the function
cannot be found, the engine writes nothing and leaves SIP on: a Mac that does
not boot is worse than a Mac with SIP on.

The distances the shipped kernels have (for reading a `setcsr`/trace by hand):

| release | Darwin | `VBAR - csr_config` |
| --- | --- | --- |
| 22G120 | 22.6.0 | `0x5042B0` |
| 23G93 | 23.6.0 | `0x54B5C8` |
| 24G90 | 24.6.0 | `0x5CACB0` |
| 25G83 | 25.6.0 | `0x2370EA0` |
| 26B123 | 27.2.0 | `0x257DC08` |

The device-tree fixup is *not* relied on for this. Its route is documented
below because it is what a proper boot-time configuration would need.

## The device-tree route (background, not working yet)

XNU's `csr_bootstrap` (`bsd/kern/kern_csr.c`) runs at startup rank first and
takes a configuration from `/chosen/asmb "lp-sip0"` when firmware put one
there: a u64 whose low 32 bits are the `csr_config` bitfield. (The VMAPPLE
kernel does contain this path; its kernelcache names `lp-sip0`/`lp-sip1`.)
Henge's device-tree fixup can write such a property into the boot tree. This is
lab-only and off by default (`HV_SIP_DT=1` on top of `HV_SIP`): the live
variable above is what the app uses, and taking over `lp-stng` is not something
to do on a kernel whose local-policy handling has not been checked.

- The ADT is packed, so nothing can be resized: iBoot's own last pass over the
  tree re-emits `asmb` with each property's name from the live tree but its
  size from iBoot's model (lab, 2026-12-10), so a slot we resize comes back at
  its model size. The write takes over **`lp-stng`**, a u64 in the model — the
  name changes to `lp-sip0`, the size does not — and re-checks the slot every
  poll (including a raw name scan), so anything that restores it is rewritten
  within a millisecond. An `lp-sip0` already there is updated in place.
- With `HV_SIP=0x7f`, the boot tree and (in some boots) the kernel's own tree
  showed `/chosen/asmb "lp-sip0" = <7f00000000000000>`, and once the kernel read
  it as `1` (the stale `lp-stng` value), which is what `csr_config` held before
  the live mechanism above was found.

The open question there: `csr_bootstrap` has twice been seen to read the tree
before a device-tree write could land (the handoff, the re-emission and XNU's
startup are all inside a few milliseconds), and once with the *old* value of a
slot whose name we had changed. A reliable boot-time route would need the value
in place before iBoot emits the tree — the live configuration is what the lab
uses meanwhile.

## How to turn it on

- Settings, **System Integrity Protection**: On (default) / Filesystem
  protections off (`0x2`) / Off (`0x7f`), applied the next time a Mac starts.
- `Documents/henge-env.txt`: `HV_SIP=0x6f` (or `0x2`); the file wins over the
  Settings toggle.
- Autopilot: `env HV_SIP 0x6f` before the `mac` line.
- Native lab: `env HV_SIP=0x6f build/hengevm --rom … --disk … --aux … --ecid …`.
  The `setcsr 0xNN` input line writes the live value by hand (it finds the
  variable through the kernel's text and prints what it saw and what it wrote);
  `HV_SIP_DT=1` also runs the device-tree write, and `sipdump` logs the boot
  tree's `/chosen/asmb`.

Expected engine log lines, once the kernel's vectors are up:

```
hengevm: SIP: csr_config at VA 0xfffffe0017240350 (csr_check found in the kernel's text)
hengevm: SIP: the kernel's csr_config 0 -> 0x6f (VA 0xfffffe0017240350, PA 0x75240350)
```

## Validation (lab, 2026-12-10, native lab guest, Sequoia 24G90)

- With the live configuration at `0x6f`, `sudo launchctl bootout
  system/com.apple.accessoryupdaterd` no longer failed with error 150 (it
  returned 3, "No such process", the ordinary not-loaded answer), and
  `sudo launchctl kickstart -k system/com.apple.fseventsd` — a call that is
  refused with error 150 under SIP — returned success (`KICK 0`). The same two
  calls under SIP returned 150 before the write (measured in the same lab
  guest).
- `csrutil status` keeps saying "enabled" (its wording tracks something other
  than the gate; `csrutil status` said "enabled (Apple Internal)" while the
  live value was `0x7f`). The functional checks above are the evidence.
- The device-tree write was verified to place `lp-sip0 = 0x7f` in the boot
  tree, and the kernel's own tree (I/O Registry) showed it in one boot; the
  live mechanism is what is used because the boot-time read proved unreliable.
  It is now behind `HV_SIP_DT=1` for the lab.
- Henge Helper in the guest's menu bar reads `csr_get_active_config` and shows
  "System Integrity Protection: on / filesystem protections off / off /
  custom (0x…)" with a mark on the iPad glyph.
- The automatic path (the one the Settings toggle uses) logs, with no lab
  input at all: `SIP: csr_config at VA … (csr_check found in the kernel's
  text)`, then `SIP: the kernel's csr_config 0 -> 0x6f (VA …, PA …)` — and
  again a few milliseconds later, because `csr_bootstrap` had set the variable
  back to 0 in between. (`setcsr 0xNN` remains as a manual lab command that
  prints what it sees and writes.)
- The locator was checked against the kernelcaches of all five releases Henge
  installs (22G120, 23G93, 24G90, 25G83, 26B123): `build/test_csr` names each
  build's `csr_config` from its own `csr_check`.
- The first version's fixed `VBAR - 0x5CACB0` was 24G90's distance only. On
  the others it lands in `__TEXT_EXEC` — for 26B123 at `0x9E6B350`, an
  instruction in kernel text — and the engine's write stopped the Mac booting.
  That is the failure this locator replaces; an unknown kernel now leaves SIP
  on instead of being written to.

## What it unblocks

Now that the gate lets go, the debloat work can proceed. Henge Helper's menu
grows a **Background Services** submenu (the same `launchctl disable + bootout`
per job, one password prompt, remembered across restarts while SIP is off):

- Accessory Updates (`accessoryupdaterd`), the cold boot's CPU burst owner;
- Media Analysis (`photoanalysisd`, `mediaanalysisd`);
- Siri (`siriknowledged`, `sirittsd`, `siriinferenced`);
- Widgets (`chronod`);
- Update Checks (`softwareupdated`, and the user agent
  `SoftwareUpdateNotificationManager`) — Quiet Mac already stops the downloads,
  this stops the checks themselves. The agent was added after build 209's iPad
  log: with `softwareupdated` off it kept ~2% of a CPU busy for the whole
  session (11 s of CPU per 10 min, the largest process on an idle Mac). A Mac
  that had Update Checks off before shows the item on again (the group's `rev`
  went up), and one click turns the agent off too;
- Analytics (`analyticsd`, `rtcreportingd`).

`Reduce Background Work` turns them all off with one prompt; `Restore
Background Services` enables and loads back what it turned off. The items are
shown disabled until the Mac runs with SIP off (the Henge setting). Settings
that Quiet Mac could not write before, like Reduce Transparency, come next.

Earlier lab logs put the background services at roughly 15–20% of the Mac's
work, so the win is a cooler, longer-running idle Mac more than a faster one;
the cold-boot trustd burst would go away completely.

## Risk

SIP protects system files and processes from tampering. The lab guest is
disposable, but on an iPad that holds real data this is a real downgrade. If it
becomes a user-facing option it should be opt-in, off by default, and explained
as such.

## Regression checks

```sh
make build/test_csr && build/test_csr
make build/test_dt_fixup && build/test_dt_fixup
```

`test_csr` holds the five kernels' `csr_check` bodies and checks that each names
its own `csr_config`, and that a damaged function or a low target is refused.

The device-tree cases cover the `lp-stng` takeover (the name changes, the value
changes, the count and neighbours do not), the in-place update of an existing
`lp-sip0`, the refusals (no slot, wrong sizes, no `asmb`), the per-poll
enforcement after a restored slot, and the `boot_args` scan path.
