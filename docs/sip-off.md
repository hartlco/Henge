# Boots with SIP disabled (lab)

Turning off System Integrity Protection is what unblocks the debloat work of
issue #15. With SIP on, `launchctl disable` of an Apple background daemon does
not survive a restart (launchd silently drops the override at boot) and
`launchctl bootout` of one is refused (error 150, "Operation not permitted while
System Integrity Protection is engaged").

The kernel's whole SIP state is one live variable, `csr_config`: every
`csr_check` — `csrutil`, launchd, everything — reads it on each call, with the
configuration bits (`CSR_ALLOW_*` in `bsd/sys/csr.h`) added on top of the
default. henge-ngx already writes the guest's RAM directly (the identity fixup, the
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

## The device-tree route (issue #31: the boot-time value works)

XNU's `csr_bootstrap` (`bsd/kern/kern_csr.c`) runs at startup rank first and
takes a configuration from `/chosen/asmb "lp-sip0"` when firmware put one
there: a u64 whose low 32 bits are the `csr_config` bitfield. (The VMAPPLE
kernel does contain this path; its kernelcache names `lp-sip0`/`lp-sip1`.)
henge-ngx's device-tree fixup can write such a property into the boot tree. This is
lab-only and off by default (`HV_SIP_DT=1` on top of `HV_SIP`): the live
variable above is what the app uses. Issue #31 found why the boot-time value
was unreliable and made it work — see
[Boot-time SIP and the authenticated root](authenticated-root.md) — and the
short version is:

- `csr_bootstrap` clears `CSR_ALLOW_UNAUTHENTICATED_ROOT` (0x800) from
  `lp-sip0` unless `asmb "lp-sip1"` (a u32 bool) is true. The virtual Mac's
  `asmb` has no `lp-sip1`; the fixup takes over the 4-byte `AAPL,phandle`
  for it.
- The tree appears at the handoff, and a 1 ms scan can be a few
  milliseconds late. `hv_dt_fixup_handoff()` patches it from CPU 0's thread
  when the kernel's vectors appear, before `csr_bootstrap`; a boot with
  `HV_SIP=0x800 HV_SIP_DT=1 HV_SIP_NO_LIVE=1` reads `csr_get_active_config`
  0x800 at login.
- With that boot-time value, `csrutil authenticated-root disable` succeeds
  in the guest and the next boot with SIP on keeps 0x800 and reports the
  authenticated root disabled; the System volume still boots its sealed
  snapshot, so removing files from `/System` remains the open step.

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

The race is what issue #31 settled: the handoff hook above writes the tree on
CPU 0's thread as the kernel's vectors appear, so `csr_bootstrap` reads the
new value, and `lp-sip1` keeps 0x800 from being cleared. The live
configuration is still what the app's SIP setting uses.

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
- henge-ngx Helper in the guest's menu bar reads `csr_get_active_config` and shows
  "System Integrity Protection: on / filesystem protections off / off /
  custom (0x…)" with a mark on the iPad glyph.
- The automatic path (the one the Settings toggle uses) logs, with no lab
  input at all: `SIP: csr_config at VA … (csr_check found in the kernel's
  text)`, then `SIP: the kernel's csr_config 0 -> 0x6f (VA …, PA …)` — and
  again a few milliseconds later, because `csr_bootstrap` had set the variable
  back to 0 in between. (`setcsr 0xNN` remains as a manual lab command that
  prints what it sees and writes.)
- The locator was checked against the kernelcaches of all five releases henge-ngx
  installs (22G120, 23G93, 24G90, 25G83, 26B123): `build/test_csr` names each
  build's `csr_config` from its own `csr_check`.
- The first version's fixed `VBAR - 0x5CACB0` was 24G90's distance only. On
  the others it lands in `__TEXT_EXEC` — for 26B123 at `0x9E6B350`, an
  instruction in kernel text — and the engine's write stopped the Mac booting.
  That is the failure this locator replaces; an unknown kernel now leaves SIP
  on instead of being written to.

## What it unblocks

Now that the gate lets go, the debloat work can proceed. henge-ngx Helper's menu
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
shown disabled until the Mac runs with SIP off (the henge-ngx setting). Settings
that Quiet Mac could not write before, like Reduce Transparency, come next.

Earlier lab logs put the background services at roughly 15–20% of the Mac's
work, so the win is a cooler, longer-running idle Mac more than a faster one;
the cold-boot trustd burst would go away completely.

### Second round (issue #17)

The second round covers the work a fresh install still pays for after Setup
Assistant. The list is data now (`serviceGroupList` in
`tools/henge-helper.m`). Each group names its jobs by label. When the Helper
starts, it looks for each label in `/System/Library/LaunchDaemons`,
`/System/Library/LaunchAgents` and their `/Library/Apple/…` twins, where
XProtect and MRT keep theirs. A daemon goes to the `system` domain and an agent
to the user's `gui/UID` domain. A label the release doesn't have is skipped, so
one Helper works from Ventura to macOS 27, and a group with nothing on this Mac
isn't shown. A group can also carry a root command pair (Spotlight's `mdutil`).
The whole choice runs as one root script behind one password prompt. Each group
prints `henge-ok KEY` when all its steps took, and only those groups are
remembered as off. `Henge Helper --service-script KEY|all off|on` prints the
exact script, for a lab to run with `sudo`.

| Group | What it turns off (24G90 labels) | Share of the Mac's work in the iPad logs |
| --- | --- | --- |
| Spotlight Indexing | `mdutil -a -i off`; `spotlightknowledged` (and `.importer`, `.updater`) | 0.9% (`mds_stores`, `mdworker_shared`, `mdsync`, `mdbulkimport`) |
| Time Machine | `backupd-helper`, `backupd`, `TMHelperAgent` | ~0 (seen in 1 of 48 logs) |
| Crash Reports and Diagnostics | `ReportCrash` (user and root), `ReportPanic` (older releases), `ReportMemoryException`, `spindump`, `spindump_agent`, `tailspind`, `microstackshot_periodic`, `osanalyticshelper`, `SubmitDiagInfo` | 0.1% |
| Asset Downloads | `mobileassetd` | 1.1% (in 40 of 48 logs) |
| Suggestions and Usage Learning | `duetexpertd`, `BiomeAgent`, `biomesyncd`, `proactiveeventtrackerd`, `knowledge-agent`, `suggestd`, `parsecd`, `parsec-fbf` | 0.4% |
| Apple Intelligence | `intelligenceplatformd`, `intelligencecontextd`, `intelligenceflowd`, `generativeexperiencesd`, `privatecloudcomputed`, `knowledgeconstructiond`, `modelmanagerd`, `modelcatalogd`, `ModelCatalogAgent`; on 27 also `intelligencetasksd`, `GenerativeFunctions.agentstored`, `visualintelligenced` | 0.04% |
| Periodic Maintenance | `periodic-daily`, `-weekly`, `-monthly` | none: 15 and 27 have no such jobs, so it shows only where they exist |
| Malware Scans (XProtect), opt-in | `XProtect.daemon.scan` (and `.startup`), `XProtect.agent.scan` (and `.startup`), `MRTd`, `MRTa` | 0.45% (`XProtectRemediator*`, `XProtectPluginService`) |

The shares are of all guest CPU samples in 48 iPad logs (builds 171–211, the
users' own apps included). The six default groups add up to about 2.6%, while
the first round's groups took about 3% in the same logs.

Malware Scans is opt-in. `Reduce Background Work` leaves it alone, it sits
below its own line in the menu, and turning it off shows a caution alert that
spells out the downgrade. `Restore Background Services` puts it back with
everything else.

What was left out, and why:

- **`mds`, `corespotlightd`, the Spotlight app.** With indexing off, Spotlight
  still finds apps and settings. In the lab, Safari was the top hit for
  "Safari", with System Settings and Help results below it. `mds` is quiet
  without an index.
- **Gatekeeper.** On Sequoia, `spctl --global-disable` returns 1: "Globally
  disabling the assessment system needs to be confirmed in System Settings."
  The old `LSQuarantine` preference no longer works either. A test app with
  `LSFileQuarantineEnabled` still marked the file it wrote (`0081;…`) with the
  preference at 0, both right away and after a restart. So Gatekeeper stays on,
  and the opt-in group covers only XProtect's scans and MRT. Gatekeeper's own
  first-open checks (`XprotectService`, `syspolicyd`) took 0.37%.
- **`biomed`, `coreduetd`, `contextstored`.** These are system-wide stores
  that many frameworks write to. They used about 0% in the logs, which isn't
  worth the risk.
- **`diagnosticd`.** It runs only while something streams logs (`log
  stream`, Console). Turning it off would save nothing and break those.
- **`XprotectFramework.PluginService`.** Gatekeeper's checks may go through
  it, and a launch check that can't reach it might fail closed.
- **tailspin's kernel trace.** On the lab Mac, `tailspin info` said "disabled
  (default behavior)" and `ktrace info` showed kernel tracing off, so there is
  no per-event cost to remove. `tailspind` is still in the diagnostics group
  for the reports it collects.

Lab check (2026-12-11, 24G90, `HV_SIP=0x6f`, four boots of one clone of the
lab desktop; `build/ipad-efficiency/bg2/fourboot.py`, `share-t/run.sh`):

- **Boot 1.** Reduce Background Work's script and the Malware Scans script, as
  the Helper builds them, printed `henge-ok` for all 13 groups in 3 s. All 50
  jobs were disabled and unloaded, and `mdutil -as` read "Indexing disabled".
- **Boot 2** (after `shutdown -r`). All 50 jobs were still disabled, none
  loaded, and none of their processes ran.
  - Spotlight found apps.
  - Safari, System Settings, TextEdit, Notes and Finder opened and quit, and
    Safari loaded `https://example.com`.
  - A program that crashes ended at once (status 139) and left no report.
  - Shutting down through loginwindow's `kAEShutDown` (henge-ngx's Shut Down path)
    worked with `spindump` and the crash reporters off.
- **Boot 3.** Everything was still off. Restore's script printed `henge-ok`
  for every group. All 50 jobs were enabled and loaded again, and indexing
  went back on: Spotlight had indexed 282 apps again within 30 s.
- **Boot 4** (after a restart). Everything was enabled and running, as stock.

One oddity: a process named `softwareupdated` stays running while the
`com.apple.softwareupdated` job is disabled and unloaded. It was also there
before this round.

A/B (2026-12-11, `build/ipad-efficiency/bg2/bg.py`, the issue #11 harness):

- **Setup.** 24G90 with `HV_SIP=0x6f`, on battery, on the iPad graphics path
  with the iPad's core steering. Two base disks (`prep.py`) both started from
  the lab desktop:
  - `first`: only the first round off;
  - `all`: Reduce Background Work as of this round.
  Each disk then had one more boot to settle (and to clear Spotlight's index)
  before it was used.
- **Runs.** Two rounds, the order alternating.
- **Windows.** A is the 10 minutes after login; B is the 10 idle minutes after
  that.
- **Measures.** Guest busy CPUs (600% minus the stats' `wfi` idle, the native
  side of `henge_vm_idle_ns`), plus the host's CPU cores and modeled energy
  (`rumon`).

| | first round only | second round too | change |
| --- | --- | --- | --- |
| Boot to login, guest busy CPUs | 1.71, 1.66 | 1.53, 1.53 | −9% |
| Boot to login, host W | 4.74, 4.45 | 4.20, 4.37 | −7% |
| A, guest busy CPUs | 1.12, 0.98 | 0.91, 0.85 | −16% |
| A, host cores | 0.47, 0.47 | 0.42, 0.34 | −19% |
| A, host W | 0.097, 0.094 | 0.050, 0.078 | −33% |
| B (idle), guest busy CPUs | 0.083, 0.083 | 0.077, 0.077 | −7% |
| B (idle), host cores | 0.097, 0.102 | 0.094, 0.092 | −6% |

In window A, what went away by process (guest CPU seconds, the two runs each):

- `mobileassetd`: 8.9 and 10.0 → 0;
- `duetexpertd`: 8.2 and 8.3 → 0;
- `mdworker_shared`: 7.8 and 3.7 → 0;
- `BiomeAgent`: 2.6 and 6.9 → 0;
- `axassetsd`, which asks `mobileassetd` for accessibility assets: 11.2 and
  8.7 → 3.0 and 3.6.

The idle Mac was already near the floor after the first round, so the second
round mostly shortens the after-boot and after-login work. On a fresh install,
where Spotlight is still building its index, the after-login saving should be
larger; this lab disk's index was long settled.

### Third round (issue #19): what reaches the internet

The guest's network card is libslirp's NAT on the iPad's own connection, so a
packet a macOS daemon sends to Apple also wakes the iPad's Wi-Fi. The CPU
measurements above don't see that part. henge-ngx now counts it: the `[perf]` line
every 10 s carries `internet frames tx N, rx N, bytes tx N, rx N, radio wakes
N` (`hv_net_internet` in `host/net_slirp.c`).
- Counted: frames to or from addresses outside `10.0.2.0/24`.
- Not counted: the shared folder and the Helper's channel (`10.0.2.4`), and DNS,
  which goes to the iPad's caching resolver and has its own counters.
- A radio wake is such a frame after 2 s without one.
- Multicast and broadcast are left out: they are the guest's Bonjour, and an
  iPad app can't send them without the multicast entitlement.
The native `hengevm` prints the totals at exit.

Lab (2026-12-11, 24G90, `HV_SIP=0x6f`, on battery, `--phone`;
`build/ipad-efficiency/net19`):
- **Base.** The issue #17 `all` disk (Reduce Background Work as of build 212).
- **Capture.**
  - In the guest: `tcpdump -i pktap,en0 -k NPD`, which tags each packet with
    the process that sent it or got it.
  - On the host: `HV_NET_LOG=1`, with time stamps.
- **Windows.** The 10 minutes after login and an idle hour (`net.py`, `an.py`).
  The checks (`verify.py`, `share-v/run.sh`) turn the groups off, restart,
  capture the 10 minutes after login, run the app checks, and restore.
- **Radio wakes.** Frames to or from the internet, and DNS queries, after 2 s
  without one.
- **Not counted: Bonjour.** The lab Mac really sends Bonjour onto its LAN and
  gets answers; an iPad wouldn't, so they aren't counted.

Results (one run each):

| | base | Ads and Promotions and `idleassetsd` off (shipped) | push and iCloud off too (dropped) |
| --- | --- | --- | --- |
| 10 min after login: radio wakes per hour | 142 | 89 | 36 |
| 10 min after login: internet frames out per hour | 924 | 788 | 89 |
| 10 min after login: guest busy CPUs | 0.73 | 0.57 | 1.57 (a `heard` loop) |
| idle: radio wakes per hour | 14 | 14 (none of these send at idle) | 0 in 11 minutes |

The idle hour's 14 wakes break down by sender:
- `apsd`'s keep-alive: 6;
- DNS: 7;
- network time: 4;
- `cloudd`: 2.

(Some wakes include more than one sender.)

Per process in the base run (packets per hour, both directions):

| Process | 10 min after login | idle hour | what it is |
| --- | --- | --- | --- |
| `apsd` | 651 (270 KB) | 103 (45 KB) | Apple's push connection, kept open with a keep-alive |
| `promotedcontentd` | 296 | 0 | App Store, News and Stocks ads |
| `networkserviceproxy` | 225 (132 KB) | 0 | iCloud Private Relay's configuration |
| `nsurlsessiond` | 136 (63 KB) | 0 | background downloads for other daemons |
| `cloudd` | 101 | 50 (17 KB) | CloudKit |
| `adprivacyd` | 95 (DNS) | 0 | ad attribution |
| `amsengagementd` | 47 | 0 | App Store and Apple Music offers |
| `idleassetsd` | 36 | 0 | the aerial wallpapers' catalogue |
| `geod` | 36 | 0 | maps and place data (an XPC service, not a launchd job) |
| `timed` | 36 | 23 | network time |
| `mDNSResponder` | 249 | 43 | DNS for the others, plus Bonjour |

What the Helper gains:

| Group | Jobs (24G90 plist names) | Share of the Mac's work in the iPad logs |
| --- | --- | --- |
| Ads and Promotions (new) | `ap.promotedcontentd`, `ap.adprivacyd`, `amsengagementd`, `tipsd` | 0.14% |
| Asset Downloads, rev 2 | adds `idleassetsd` (aerial wallpapers and screen savers; macOS 27 has no such job) | 0.05% |

Push and iCloud were tried and dropped. An "iCloud and Push Notifications" group
covered:
- `apsd`, `cloudd`, `bird`;
- `identityservicesd`, `imagent` and the IDS agent;
- `networkserviceproxy`;
- the Find My and cloud-pairing jobs.

In the iPad logs those jobs come to 0.83% of the Mac's work, `cloudd` 0.43% and
`networkserviceproxy` 0.23%. With them off, the after-login traffic fell further:
36 radio wakes an hour in the 10 minutes after login, against 142. But daemons
that need them started looping:
- `financed`, `voicebankingd`, `heard` and `StatusKitAgent` burst to about 3.7
  busy CPUs every ten minutes or so.
- Once the cloud-pairing and IDS agents were really off as well, `heard` and
  `launchd` spun at 1.2 CPUs without a break. The four run on a stock Mac too,
  but they never showed up in the base run's CPU samples.
- Restore stopped it at once.

That costs far more than the group saved, so push and iCloud stay on.

The same check caught a flaw in the mechanism. `launchctl` takes a job's
`Label`, and three of those plists don't share it with their file name:
- `networkserviceproxy-osx.plist` is `com.apple.networkserviceproxy`;
- `cloudpaird.plist` is `com.apple.BTServer.cloudpairing`;
- `idsremoteurlconnectionagent.plist` is
  `com.apple.idsfoundation.IDSRemoteURLConnectionAgent`.

The first check disabled names that don't exist. The Helper now reads the label
from each plist. Every job in the first two rounds has a matching name, on 15 and
on 27.

What else was left on, and why:

- **AirDrop, Handoff and Continuity (`sharingd`, `rapportd`).** In 70 minutes
  they sent nothing that leaves the iPad, only Bonjour. They used 0.01% of the
  Mac's work in the iPad logs.
- **`nsurlsessiond`.** It carries background downloads for other jobs: the App
  Store, updates, `mobileassetd`, and any app's background session. Turning it
  off would break those.
- **`timed`, `mDNSResponder`, `trustd`.** Time, name lookups and certificate
  checks are needed.
- **A link that goes idle.** The issue proposed taking the guest's interface
  down after a quiet spell. An idle Mac makes about 14 radio wakes an hour, so
  there is nothing worth that risk: the shared folder and the Helper's channel
  share the interface.

What it is worth: the radio cost was never large.
- **At idle.** 14 wakes an hour, at a generous 0.1 J each, is under 0.5 mW.
  henge-ngx's own idle CPU on the iPad is 20–60 mW (build 210 logs).
- **After login.** About 24 wakes, so a few joules once per login.
- **The groups.** Their saving is mostly the guest CPU those daemons spend
  after login.
- **An iPad battery A/B.** The issue suggested 30 minutes idle with the network
  off and on. It can't resolve this: one battery percent is about 0.3 Wh,
  roughly 600 mW over 30 minutes.

Lab check of what shipped (`verify.py v3`, `safari.py s2`):
- **Off.** One script, 2 s, `henge-ok` for both groups. All 6 jobs were
  disabled and unloaded, and they were still off after the restart. None of
  the four looping daemons used any CPU.
- **Apps.**
  - The App Store opened.
  - Safari downloaded and unpacked a GitHub zip once Allow was clicked on its
    "Do you want to allow downloads on …?" prompt. Safari asks that for a
    site's first download with the groups on as well (`safari.py s1`).
  - With push and iCloud off as well (`verify.py v2`), `curl` downloaded a
    file and the shared folder read back 3 MB both ways, over virtio-fs and
    WebDAV.
- **Restore.** 2 s; all 6 jobs were enabled and loaded again.

## Risk

SIP protects system files and processes from tampering. The lab guest is
disposable, but on an iPad that holds real data this is a real downgrade. If it
becomes a user-facing option it should be opt-in, off by default, and explained
as such.

Turning off XProtect's scans on top of that removes the check for known malware
that is already on the Mac. That is why Malware Scans is its own opt-in item:
`Reduce Background Work` never touches it, its alert says what is lost, and
`Restore Background Services` turns it back on with one click.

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
