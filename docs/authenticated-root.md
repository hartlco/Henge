# Boot-time SIP and the authenticated root (lab)

Issue #31 asked whether henge-ngx can set the Mac's System Integrity Protection
configuration **before the kernel mounts the system volume**, so that a
one-time `csrutil authenticated-root disable` could unseal the system volume
and let unused daemons and assets be removed. It also asked whether the
auxiliary image is the guest's NVRAM and whether the VMAPPLE firmware takes
`boot-args` or `csr-active-config` from it.

The answers, from the lab on 24G90:

- **The aux is the guest's NVRAM, but it is not a boot channel.** The guest
  reads the `nvram` store in the aux (`nvram -p` shows the variables), but a
  guest `nvram` write is volatile: the store on disk is unchanged after a
  clean shutdown. The firmware does not use the store's `boot-args` for the
  kernel's command line either — a host-written `boot-args=debug=0x144` was
  visible to the guest's `nvram`, and `kern.bootargs` stayed empty.
  `csr-active-config` is neither exposed nor honoured.
- **The boot tree is the boot-time route.** XNU's `csr_bootstrap` reads
  `/chosen/asmb "lp-sip0"` for the configuration, and synthesizes
  `CSR_ALLOW_UNAUTHENTICATED_ROOT` (0x800) from **`lp-sip1`**, a u32 bool.
  The virtual Mac's `asmb` has no `lp-sip1`; henge-ngx takes over the 4-byte
  `AAPL,phandle` for it. A new handoff hook on CPU 0's thread patches the
  tree the moment the kernel's vectors appear, which wins the race the old
  1 ms scan lost: `csr_get_active_config` read **0x800** at boot with no live
  write.
- **The authenticated root can be disabled.** With the boot-time 0x800,
  `csrutil authenticated-root disable` succeeds in the guest (after its
  security-mode and authorization prompts). The next boot with SIP on reads
  0x800 from the persistent policy and reports "Authenticated Root status:
  disabled". The system volume still boots its sealed snapshot
  (`/dev/disk4s1s1`, read-only); the `/System` slimming is not reachable from
  the running system, and the lab stops there (see "What is left" below).

## The auxiliary NVRAM store

The aux image (after the 16 KB header) has two 512 KB NVRAM banks at
`0xa04000` and `0xa84000`. Each is Apple's CHRP v1/v2 store: a 16-byte header
(`5a 82`, size in 16-byte units, `"nvram"`), an Adler-32 over generation and
sections, a generation, then a `"common"` and a `"system"` section. Each
section is a 16-byte header and `key=value\0` entries; NUL and 0xFF runs are
escaped as `FF <count>`. The active bank is the one with the higher
generation. `build/ipad-efficiency/sip31/nvram.py` is the lab's reader/editor
(it follows asahi-nvram's v1v2 format).

The guest has an `AppleVirtIONVRAM` device and an `IODTNVRAM` stack; it reads
the store. A host edit adding `boot-args=debug=0x144` and
`csr-active-config=%00%08%00%00` to both banks was visible in the guest:

```
$ nvram boot-args
boot-args	debug=0x144
$ nvram csr-active-config
nvram: Error getting variable - 'csr-active-config': (iokit/common) data was not found
$ sysctl -n kern.bootargs
                      <- empty: iBoot did not pass the store's boot-args on
```

A guest `sudo nvram boot-args=debug=0x144` returns 0 and `nvram -p` shows it,
but a byte-for-byte comparison of the aux before and after the run finds the
`boot-args=` entry unchanged; the variable lives only in the guest's
AppleVirtIONVRAM until the next boot. With SIP on the same write is refused
(`not permitted`). So editing the aux is not a way to give the kernel or iBoot
a setting, and the NVRAM route is closed for both `boot-args` and the SIP
configuration.

## The boot tree's lp-sip0 and lp-sip1

`csr_bootstrap` (XNU's `bsd/kern/kern_csr.c`) does:

- `lp-sip0` (`/chosen/asmb`, u64) → the low 32 bits are `csr_config`;
- `lp-sip1` (u32 bool) → `CSR_ALLOW_UNAUTHENTICATED_ROOT` is ORed in when it
  is true, and **cleared when it is false**, even if `lp-sip0` has 0x800.

The virtual Mac's `asmb`, as `sipdump` shows it, is:

```
name(5), AAPL,phandle(4), lp-nsih(48), lp-spih(48), lp-stng(8),
lp-lpnh(48), lp-rpnh(48), lp-hrlp(1)
```

There is no `lp-sip1`. `host/dt_fixup.c` already takes over `lp-stng` for
`lp-sip0`; for `lp-sip1` it takes over the 4-byte `AAPL,phandle` in `asmb`
(the name changes, the size stays iBoot's model size, so iBoot's re-emission
keeps it). Nothing references `asmb`'s phandle. With `HV_SIP=0x800` and
`HV_SIP_DT=1`, the tree gets both:

```
hengevm: device tree: SIP configuration 0x800 written to /chosen/asmb lp-sip0 after 3.16 s
hengevm: device tree: SIP: asmb has no lp-sip1; took over AAPL,phandle for it (allows un- authenticated root) after 3.16 s
```

### Winning the handoff

The old device-tree write lost the race because iBoot creates the final tree
at the handoff and the kernel's startup is already running: the scan thread's
1 ms poll can be a few milliseconds late (lab, 2026-12-11: a write at 3.16 s
lost to a kernel that started at 3.0 s). `hv_dt_fixup_handoff()` is called
from `board_poll` on CPU 0's thread when the guest's `VBAR_EL1` first moves
into kernel space: it locks the scan's state, finds the tree `boot_args`
names, patches `lp-sip0`/`lp-sip1`, and only then lets the kernel continue.
The SIP write is therefore in the tree before `csr_bootstrap` runs. The live
write is turned off for this test with `HV_SIP_NO_LIVE=1`, and the guest's
own `csr_get_active_config` reads 0x800 at login (`share-dt`, `csrget`).

## Disabling the authenticated root

With the boot-time value at 0x800, run the command from a Terminal window in
the guest (its prompts need a tty; the lab types through `HV_INPUT_FILE`):
`sudo csrutil authenticated-root disable`. It asks "Allow booting unsigned
operating systems and any kernel extensions for OS …? [y/n]", then
"Authorized user:" (the lab's `lab` and its password). It answers:

```
Successfully disabled authenticated root requirement.
Restart the machine for the changes to take effect.
```

On the next boot with SIP on (no live tree write, no `HV_SIP_DT`), the
kernel's `csr_get_active_config` is still **0x800** — the command wrote the
LocalPolicy, not just the live configuration — and
`csrutil authenticated-root status` says **disabled**. The system volume,
however, still boots its sealed snapshot:

```
/dev/disk4s1s1 on / (apfs, sealed, local, read-only, journaled)
APFS Volume Disk (Role): disk4s1 (System)
Sealed: Yes
Snapshot Mount Point: /
```

`mount -uw /` is refused ("Operation not permitted"; the FS-protection bit
is not set), and the volume in the snapshot is read-only, so the files under
`/System` cannot be removed from that boot.

## What is left, and why the lab stops here

The bounded follow-up tried the obvious unseal routes on the same disk; they
reach a wall:

- The root is the **mounted** System snapshot (`/dev/disk4s1s1`), and
  `diskutil apfs deleteSnapshot` requires that the snapshot "must not be
  mounted". It cannot be removed from the running system.
- Mounting the live System volume (`disk4s1`) read-write does not change
  which volume boots; the next boot still uses the snapshot.
- `mount -uw /` is refused even with the live FS-protection bit (`0x6f`):
  the root is the read-only snapshot, not a protection the live value can
  turn off.
- The remaining route is the recovery OS (or changing the boot volume) to
  remove the snapshot, then boot the live volume. That is a separate lab
  project, it is the part most likely to produce an unbootable disk, and it
  has to be redone after every macOS update.

The payoff is also narrower than the issue's "battery and speed" labels:
the debloat's runtime saving is already there with SIP off (the daemons are
disabled); the removals only let the same debloat run with **SIP on**, which
is a security-posture win, not a new speed or battery win. On this VM the
sealed System volume blocks the one-time unseal without a recovery boot, so
the lab stops at the mechanism: boot-time SIP is proven and documented; the
`/System` slimming is not worth the recoveryOS/unbootable-disk cost for the
result.

The debloat itself is already done by henge-ngx Helper at runtime
(docs/sip-off.md); this lab was only about making the removals survive with
SIP on.

## How to use the lab

- Boot-time SIP, no live write: `HV_SIP=0x800 HV_SIP_DT=1 HV_SIP_NO_LIVE=1`
  on the native lab engine. `HV_SIP_DUMP=1` prints the held tree's `asmb`
  once (`sipdump` in the input file does the same on demand).
- The nvram editor: `python3 build/ipad-efficiency/sip31/nvram.py dump AUX`;
  `... set AUX boot-args=... csr-active-config=0x800` (the latter is not
  honoured by the firmware; kept for the record).
- The lab runs are `build/ipad-efficiency/sip31/run.py` (a clone per run,
  `DV_SIP`/`HV_SIP*` in the environment) and the `share-*` scripts; the
  successful sequence is `share-root6` (Terminal, `HV_INPUT_FILE` typing)
  followed by `share-check`.

## Risk

Disabling the authenticated root is a boot-policy change on a disposable
Mac; a bad policy makes the disk unbootable. Do this on a lab disk only,
with a restore path (a clone of the base aux/disk). `HV_SIP_DT`,
`HV_SIP_NO_LIVE` and `HV_SIP_DUMP` are lab-only; the app's SIP setting
continues to use the live variable in `host/vm.c`.

## Regression checks

```sh
make build/test_dt_fixup && build/test_dt_fixup
```

The SIP cases cover the `lp-stng` takeover, an existing `lp-sip0`, the 0x800
case with `lp-sip1`, the `AAPL,phandle` takeover when `lp-sip1` is absent,
the raw-slot repair, and the refusals; the boot-args cases are in the same
binary.
