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

Where the variable is: the VMAPPLE kernelcache (Sequoia 24G90) holds the real
exception vectors at unslid `0xfffffe0007d7f000` and `csr_config` at
`0xfffffe00077b4350`; at runtime the vectors are what the guest wrote to
`VBAR_EL1` (which Henge already tracks for its kernel log), so
`csr_config = VBAR_EL1 - 0x5CACB0`. The engine walks CPU 0's own page tables for
that address (`hv_mmu_walk`, the `dis` lab command uses it too) and writes the
physical page under its mapping; the page is read-only to the guest after
lockdown, which a physical write does not care about. It ignores the low
`VBAR_EL1` iBoot itself runs with and re-translates when the kernel's vectors
come up, then re-applies the write on every poll (`host/vm.c`): in the lab
`csr_bootstrap` set 0 a few milliseconds after the engine's first write, and
the next poll put the chosen value back — two `the kernel's csr_config 0 ->
0x6f` lines in the log. By the time launchd and `csrutil` run, the
configuration is the chosen one.

The device-tree fixup is *not* relied on for this. Its route is documented
below because it is what a proper boot-time configuration would need.

## The device-tree route (background, not working yet)

XNU's `csr_bootstrap` (`bsd/kern/kern_csr.c`) runs at startup rank first and
takes a configuration from `/chosen/asmb "lp-sip0"` when firmware put one
there: a u64 whose low 32 bits are the `csr_config` bitfield. (The VMAPPLE
kernel does contain this path; its kernelcache names `lp-sip0`/`lp-sip1`.)
Henge's device-tree fixup can write such a property into the boot tree:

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
  The `setcsr 0xNN` input line writes the live value by hand (it prints what it
  saw and what it wrote), and `sipdump` logs the boot tree's `/chosen/asmb`.

Expected engine log line, once the kernel's vectors are up:

```
hengevm: SIP: the kernel's csr_config 0 -> 0x6f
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
- Henge Helper in the guest's menu bar reads `csr_get_active_config` and shows
  "System Integrity Protection: on / filesystem protections off / off /
  custom (0x…)" with a mark on the iPad glyph.
- The automatic path (the one the Settings toggle uses) logs, with no lab
  input at all: `SIP: csr_config at PA 0x75240350 (VBAR 0xfffffe001780b000)`,
  then `SIP: the kernel's csr_config 0 -> 0x6f` — and again a few milliseconds
  later, because `csr_bootstrap` had set the variable back to 0 in between.
  (`setcsr 0xNN` remains as a manual lab command that prints what it sees and
  writes.)

## What it unblocks

Now that the gate lets go, the debloat work can proceed. Henge Helper's menu
grows a **Background Services** submenu (the same `launchctl disable + bootout`
per job, one password prompt, remembered across restarts while SIP is off):

- Accessory Updates (`accessoryupdaterd`), the cold boot's CPU burst owner;
- Media Analysis (`photoanalysisd`, `mediaanalysisd`);
- Siri (`siriknowledged`, `sirittsd`, `siriinferenced`);
- Widgets (`chronod`);
- Update Checks (`softwareupdated`) — Quiet Mac already stops the downloads,
  this stops the checks themselves;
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
make build/test_dt_fixup && build/test_dt_fixup
```

The device-tree cases cover the `lp-stng` takeover (the name changes, the value
changes, the count and neighbours do not), the in-place update of an existing
`lp-sip0`, the refusals (no slot, wrong sizes, no `asmb`), the per-poll
enforcement after a restored slot, and the `boot_args` scan path.
