# Boot args, and AMFI off (lab)

Issue #32 asked two things: whether henge-ngx can put
`amfi_get_out_of_my_way=1` in the guest's boot args, and whether that makes
the first launch of big apps measurably faster. The first is yes —
`HV_BOOTARGS=...` appends the string to the command line XNU copies out of
iBoot's `boot_args`, and the guest's own log shows it. The second is no, at
least on Sequoia 24G90: the flag does not stop AMFI's page-in code-signing
check. With SIP on, a binary whose signature has been corrupted and one with
no signature at all are still killed with the flag set; with SIP off,
henge-ngx's lab and debloat configuration, invalid code already runs. The flag's
only observed effect is on Sandbox's app bundle and container protections.
The lab A/B puts the remaining difference at the edge of this host's noise:
a possible ~5% shorter cold boot, and first-launch times that vary more
between two runs of the same arm than between the arms.

## How the command line is injected

The kernel does not read boot arguments from the device tree. XNU's
`PE_parse_boot_argn` reads `boot_args.CommandLine`, a string inside the
structure iBoot builds (`pexpert/pexpert/arm64/boot.h`): revisions and
version, `virtBase`, `physBase`, `memSize`, `topOfKernelData`, the six
`Boot_Video` words, `machineType`, `DeviceTreeP` and `DeviceTreeLength`,
then `CommandLine` at **+108**. iBoot fills it from NVRAM's `boot-args`.
XNU's `arm_init` copies the whole structure to its `const_boot_args` in its
first instructions, so the string has to be in iBoot's structure before the
kernel starts, or in that copy before anything parses it.

`host/dt_fixup.c` already watches guest RAM for the tree `boot_args` names.
The same scan now recognises the structure itself and appends
`HV_BOOTARGS`'s value to its command line, whole arguments only (so an
existing `-v` or `debug=0x144` keeps its place and is not appended again).
Once a structure is found, the scan also looks through the kernel's data
range — `physBase` to `topOfKernelData` — for the copy, by its
`DeviceTreeP`/length pair, and patches that too. The write is re-applied
every poll until the GPU draws, so an iBoot rewrite loses.

Lab, 2026-12-11, 24G90 (`build/ipad-efficiency/amfi/`):

```
hengevm: device tree: watching for the guest's tree (name "-", model "-", boot args appended)
hengevm: boot args: "amfi_get_out_of_my_way=1" written to boot_args at RAM +8b2c000 after 3.95 s
hengevm: boot args: boot_args-shaped structure at RAM +495e560 (after 3.95 s)
hengevm: boot args: "amfi_get_out_of_my_way=1" written to boot_args at RAM +495e560 after 3.95 s
hengevm: boot args: looked for the kernel's copy in RAM +a04000..+8b30000: 2 found
```

and in the guest:

```
$ sysctl -n kern.bootargs
amfi_get_out_of_my_way=1
$ sudo dmesg | grep 'Boot args:'
[   48.721620]: Boot args: amfi_get_out_of_my_way=1
```

(The engine found the structure about a tenth of a second before the kernel
started on this host; the guest's `kern.boottime` puts the handoff at engine
time ≈ 4.0 s.) The kernel's `Boot args:` line is the boot log evidence that
the flag took effect.

## What the flag does on 24G90

The 24G90 kernelcache's AMFI kext (`_initializeAppleMobileFileIntegrity`)
parses these boot arguments. `amfi_get_out_of_my_way` there logs *"library
validation will not mark external binaries as platform"*; the Sandbox kext
parses the same name and logs *"disabling app bundle & container protections
because amfi_get_out_of_my_way is set"*. Neither disables the page hash
check that the issue hoped to remove.

The functional test was a tiny ad-hoc-signed arm64 binary, `amfi-test`, and
two damaged copies: one with a byte flipped in `__TEXT` (the CDHash no
longer matches), and one with the signature removed. On the host (macOS 27,
SIP on) both are killed. In the lab guest:

| boot | corrupted signature | unsigned |
| --- | --- | --- |
| SIP on, no boot args | `Killed: 9` (137) | 137 |
| SIP on, `amfi_get_out_of_my_way=1` | 137 | 137 |
| SIP on, `amfi_get_out_of_my_way=1 amfi_allow_any_signature=1` | 137 | 137 |
| SIP off (`HV_SIP=0x6f`) | runs (0) | runs (0) |

`amfi_allow_any_signature` is the AMFI argument whose own log message is
*"signature enforcement disabled by boot-arg"*, and the page-in kills
survive it too. The kernel's own switch for process code-signing
enforcement, `cs_enforcement_disable=1`, was tried together with the AMFI
arguments above and stopped the guest booting in this lab (undefined
instruction at EL1, CPU spinning); it is not usable here. In short, this
kernel does not expose a boot argument that skips the page-in validation.

## SIP off already runs unsigned code

The last table row is the important one for henge-ngx: the SIP-off configuration
that the debloat work already uses makes AMFI permissive at runtime. The
corrupted and unsigned binaries run without any boot argument. So in the
configuration where the flag could be used, there is no page-in enforcement
left for it to remove.

## The other routes

- **The device tree.** `/chosen/boot-args` exists in the tree, but
  `PE_parse_boot_argn` reads `boot_args.CommandLine`, not the property. The
  tree route cannot change what the kernel parses.
- **NVRAM and the aux image.** With SIP off, `sudo nvram
  boot-args='amfi_get_out_of_my_way=1'` returns 0 and `nvram -p` shows the
  variable, but the aux image's own `boot-args=` entry (two copies in the
  NVRAM banks, at `0xa6426e`/`0xae426e` in the lab's aux) is unchanged after
  the shutdown, and a search of the whole aux finds no copy of the string.
  Whatever the guest keeps the variable in, it is not the aux store iBoot
  reads. With SIP on the same command is refused ("not permitted"). A persistent boot-args setting would need
  henge-ngx to emulate that device or to edit the aux store itself; the RAM write
  above is the route that works.
- **`spctl`.** On 24G90, `spctl --global-disable` and `spctl
  --master-disable` both return 1: "Globally disabling the assessment system
  needs to be confirmed in System Settings." Gatekeeper stays on. Even if it
  worked, it is the first-open assessment of a quarantined app, not AMFI's
  per-page validation, so it could not capture the page-in cost the issue is
  about. (The Background Services lab reached the same conclusion for
  Gatekeeper in `sip-off.md`.)

## A/B

Setup (`build/ipad-efficiency/amfi/run.py`, `share-ab/run.sh`): native lab
(`build/hengevm --phone`), 24G90, SIP off (`HV_SIP=0x6f`), 4 GB and 4 CPUs,
the issue #17 base disk with the background services off and the full
Discord 0.0.427 (520 MB) in `/Applications`. Every run cloned the base disk
and aux, booted, logged in, waited 120 s, then launched Safari and Discord
with `appfirst` (NSWorkspace; `window_s` is the first on-screen window of
the app's process) and shut down. Safari/Discord order alternated, and the
order of the arms was reversed in the second round, so each arm has one run
before and one after the other in each order. Two rounds: eight boots.

| run | flag | order | boot s | Safari window s | Discord window s | Safari CPU s | Discord CPU s |
| --- | --- | --- | --- | --- | --- | --- | --- |
| off-s1 | – | Safari first | 98 | 6.8 | 56.1 | 3.6 | 30.5 |
| on-s1 | on | Safari first | 94 | 5.6 | 33.5 | 2.5 | 22.1 |
| on-s2 | on | Safari first | 90 | 6.4 | 54.6 | 2.4 | 32.0 |
| off-s2 | – | Safari first | 101 | 6.0 | 35.4 | 2.6 | 13.5 |
| off-d1 | – | Discord first | 93 | 8.9 | 59.7 | 5.9 | 36.2 |
| on-d1 | on | Discord first | 94 | 8.1 | 56.5 | 5.1 | 27.2 |
| on-d2 | on | Discord first | 87 | 6.6 | 30.0 | 2.6 | 13.7 |
| off-d2 | – | Discord first | 93 | 10.2 | 53.2 | 6.3 | 28.6 |

| | off | on | change |
| --- | --- | --- | --- |
| boot, s (`kern.boottime` to login script) | 96.3 | 91.3 | −5.0 (5%) |
| Safari first window, s | 8.0 | 6.7 | −1.3 |
| Discord first window, s | 51.1 | 43.7 | −7.4 |
| Safari main process CPU, s | 4.6 | 3.1 | −1.5 |
| Discord main process CPU, s | 27.2 | 23.7 | −3.4 |

The flag arm is faster in three of the four pairs for boot and for each
app's first window, and Safari's main-process CPU is lower in all four
pairs (the exceptions are one boot at +1 s, one Safari at +0.4 s, and one
Discord at +19 s). But the within-arm spread is larger than the effect:
Discord's window ranges 35.4–59.7 s in the off arm and 30.0–56.5 s on,
Safari 6.0–10.2 s against 5.6–8.1 s, and boot 93–101 s against 87–94 s.
The host was also running a remote desktop session throughout; the arms
were alternated to spread that load, but they cannot cancel it. The Discord
first launch is bimodal in both arms (about 30–35 s or 53–60 s), which is
its first-run network work, not code signing; that alone swamps any
few-second difference.

What is left is consistent with the flag's known effect — fewer Sandbox
bundle and container checks at launch and login — not with AMFI page-in
validation. It is a few seconds of CPU at most, in a launch that takes tens
of seconds.

## What it means

henge-ngx can inject boot args without disturbing the boot, and that is a useful
lab capability. `amfi_get_out_of_my_way=1` is not an "AMFI off" switch on
Sequoia's 24G90: the page-in code-signing check stays, with SIP on and
without. In the SIP-off configuration the debloat work already runs, invalid
code already runs; there is nothing for the flag to remove. The measured
launch delta is at the noise floor; the boot delta is suggestive but not
large enough to justify turning the flag on by default. Recommendation: do
not ship an AMFI-off setting, and keep `HV_BOOTARGS` lab-only.

## How to use it

- Native lab: `env HV_BOOTARGS="amfi_get_out_of_my_way=1" build/hengevm
  --rom … --disk … --aux … --ecid …`
- `Documents/henge-env.txt` in the app: `HV_BOOTARGS=amfi_get_out_of_my_way=1`
  (the same file the SIP lab uses; the value may hold several arguments).
- Autopilot: `env HV_BOOTARGS amfi_get_out_of_my_way=1` before the `mac`
  line.
- Off by default. The write waits up to 600 s for a slow handoff, and the
  scan asks CPU 0's thread for the kernel-up signal (`hv_dt_fixup_kernel_up`)
  so its 1 ms search only runs from the handoff on.

## Risk

`amfi_get_out_of_my_way=1` disables Sandbox's app bundle and container
protections even where AMFI's signature check stays. Turned on together with
SIP off, invalid code runs. This is lab-only work on a disposable Mac; do not
expose it as a user setting without an explanation of what is lost.

## Regression checks

```sh
make build/test_dt_fixup && build/test_dt_fixup
```

The boot-args cases cover an empty line, an existing argument, a multi-argument
value (each token is matched, so a second poll appends nothing), the
8-byte-aligned kernel copy (found by its `DeviceTreeP`/length pair), the line
iBoot puts back, and the structure being left alone without `HV_BOOTARGS`.
The same binary's identity and SIP cases still pass.
