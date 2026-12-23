# Guest sleep (issue #24)

`pmset sleepnow` and the Mac's own idle timer now suspend the guest with PSCI
`SYSTEM_SUSPEND`. A key, a touch, the PL031 alarm or the lab safety timeout wakes
it where it was: the same boot, desktop, disk, network and GPU state, with no cold
boot.

## What the kernel actually does

On arm64 the sleep path is not a call that returns. XNU's
`arm64_prepare_for_sleep(deep_sleep, cpu, entry_pa)`
(`osfmk/arm64/machine_routines_asm.s`) executes:

```
movz  x0, #0x000e
movk  x0, #0xc400, lsl #16      // PSCI SYSTEM_SUSPEND (0xc400000e)
mov   x1, x2                    // the reset vector's physical address
hvc   #0
b     .
```

so the CPU must restart at `entry_pa`, not continue after the `HVC`. The function
ID is `0xc400000e` (`0x8400000e` in the 32-bit form). `0x8400000d` is
`NODE_HW_STATE`, not suspend; the issue's text named it by mistake.

For a VM, `ml_arm_sleep` (`osfmk/arm64/cpu.c`) calls this with `deep_sleep = true`
and the CPU number; a non-boot CPU takes the `CPU_OFF` branch, and CPU 0 takes
`SYSTEM_SUSPEND`. The secondaries have already been `CPU_OFF`'d by
`IOCPUSleepKernel`.

## The two gates in the guest

1. **`/defaults/sleep-disabled`** in the device tree. `IOPMrootDomain` copies it into
   `gSleepDisabledFlag` at boot; while it is set, `sleepSystemOptions` returns
   `kIOReturnNotPermitted` (`0xe00002e2`). The `test_sleep_in_vm=1` boot-arg clears
   the flag, but it also makes `ml_arm_sleep` skip the PSCI call: with that arg the
   kernel calls `arm_init_cpu` and "just jumps straight to the CPU resume point"
   (the comment in `cpu.c`). That is why an early attempt saw `IOCPUSleepKernel
   enter/exit` 9 ms apart and no `SYSTEM_SUSPEND`. henge-ngx instead clears the property
   in the device tree before the kernel reads it (`host/dt_fixup.c`,
   `sleep_disabled()`), so the real PSCI path runs without the boot-arg.
2. **The PCI host bridge's `com.apple.pci.hostBridge.preventSleep` CPU assertion.**
   `IOPCIHostBridgeData` raises it for 45 s after a PCIe link/bridge interrupt. If a
   sleep attempt reaches the final policy check inside that window the PM cancels it
   and enters a dark wake; macOS retries on its next idle evaluation. A quiet guest
   (no network or USB activity) normally clears the window before the user asks to
   sleep. The assertion does not stop a suspend that has already passed the check.

## henge-ngx's suspend and wake

- `core/exception.c` answers `PSCI_FEATURES` for `0x8400000e`, `0xc400000e` (and
  `0x8400000d`) with success, and handles `SYSTEM_SUSPEND`: it stores `x1` in
  `cpu->sleep_entry`, logs the wake entry, and calls `hv_machine_halt(HV_HALT_SLEEP)`.
- `host/vm.c`'s `cpu0_thread` (the app) or the CLI's `cpu_thread` then runs
  `hv_vm_finish_pause()`: the kicker and the secondary threads are joined, the virtio
  workers, audio, GPU and video are quiesced, and the machine is marked paused. The
  disk is flushed. `hv_vm_sleep_wait` (CLI) or `start_sleep_monitor` (app) starts the
  wake thread.
- The wake thread polls every 100 ms for input (`hv_vm_wake_input`, called by every
  input function), a pending PL031 alarm (`hv_pl031_alarm_pending`), or
  `HV_SLEEP_TIMEOUT` (lab safety net). It then calls `hv_vm_continue`.
- `hv_vm_continue` moves the guest's counter on by the wall time asleep (for a
  13.x kernel it holds that step until the kernel's first `CPU_ON`; see Kernels
  and installers below), resets CPU 0 with `hv_cpu_reset_index` (MMU and caches
  off, MPIDR kept) and sets its PC to `sleep_entry`. The kernel's low reset vector finds the boot CPU's sleep token and
  restores the context there. The secondary threads are created again and wait for
  the kernel's `PSCI CPU_ON`, exactly as at boot.
- To macOS every wake from `SYSTEM_SUSPEND` is a **dark wake**. The platform gives
  no wake reason (`DarkWake from Invalid [CDNP]` in `pmset -g log`), and macOS
  sleeps again about 20 s later unless HID activity promotes the wake (`DarkWake to
  FullWake … due to HID Activity` or `UserActivity Assertion`). The user's own key
  isn't enough. macOS keeps the USB keyboard's port suspended (U3) through sleep and
  resumes it on its own schedule, 0.4–8 s after the wake in the lab, and a burst of
  reports read while it is still waking can go unnoticed. So `devices/xhci.c` signals
  USB remote wakeup when input waits on a suspended port. After a user wake, the
  kicker in `host/vm.c` taps F20 (a key nothing uses) once a second until 5 s after
  the Mac first takes a key report, for at most 15 s, and logs `wake: N wake keys;
  the Mac took key reports from T s`. An RTC or `HV_SLEEP_TIMEOUT` wake gets no taps
  and stays dark. Before this fix (issue #47 lab, 24G90), a key wake after a sleep
  with the display on (`pmset sleepnow`, Apple menu → Sleep) went back to sleep
  20 s later, and the old display-off retry never ran because no display-off had
  come. Whether the user's own key promoted a wake was down to timing.
- After a wake macOS powers the xHCI ports up again and resets each one before it
  re-enumerates the keyboard, trackpad and pointer. A port reset in
  `devices/xhci.c` reads PR set for 10 ms and then ends with one port event, as on a
  real root port. It used to end inside the write that started it, and macOS then
  reset the same port thousands of times in a row (14.6.1 in the lab, at every
  boot and every wake; 10,000 resets in about 4 s after one wake). Each reset
  posted an event, and the event ring overflowed. The model wrote on past the
  driver's dequeue pointer, so the driver's next TRB carried the wrong cycle bit
  and it missed every later event. The Enable
  Slot or Stop Endpoint after the storm then timed out after 2 s
  (`AppleUSBXHCICommandRing … timeout`), and the driver aborted the command ring
  and reset the controller again: five or six times in a boot and once or twice
  after a wake, on top of the one reset the driver always does when it starts. On
  14.6.1 the keyboard took its first report 10.4 s after a wake. Now a full ring
  takes an Event Ring Full Error in its last free slot and nothing more until the
  driver moves ERDP (`interrupter N's event ring is full` in the log). With the
  reset fix, 13.6 and 14.6.1 do five resets per port at each boot and wake, one
  controller reset (the start) and no command timeout, and the keyboard answers
  1 s after a key wake.
- The device-tree watcher (`host/dt_fixup.c`) re-patches the guest's tree every
  millisecond until the first frame reaches a display, for at most 120 s. A Mac
  that went to sleep before that kept it polling, at about 2 % of a host core
  (issue #47 lab, where the CLI shows no display). The watch now ends when the
  guest sleeps (`device tree: the Mac went to sleep N s into the watch`); the
  kernel has read the tree long before it can sleep.
- The app's ordinary Pause path still refuses a sleeping Mac. The wake thread
  owns both the recovery write and the restart, so they cannot race.

## Recovering a sleeping Mac

After the devices stop, the wake thread writes `resume.hsnap.part`, flushes
it and renames it to `resume.hsnap`. Input or an RTC alarm can interrupt the
write between RAM batches. The thread drains outstanding compression work
and removes the partial file before waking the Mac in memory. An interrupted
write is never offered as a saved session. A failed write leaves the live Mac
available to wake.

Ordinary Pause saves keep their version 1 format. A version 2 sleep save
adds a `SLEP` section with the kernel's wake entry. Restoring it uses the same
CPU reset and clock adjustment as a live wake. Continuing at the instruction
after `SYSTEM_SUSPEND` would leave the kernel spinning.

Before resuming, henge-ngx reads the CPU count and actual memory size from the
save and checks that the Mac, disk and hardware still match. If a check or
startup fails, the save stays available for Retry. On either kind of wake,
the engine creates all CPU threads before removing the save and allowing
guest execution. If removal fails, the guest cannot write to the disk.
**Start Up Fresh Instead** on the Macs screen requires confirmation and
discards the saved session, including unsaved work.

For a disposable CLI test, set `HV_SLEEP_SAVE` to an absolute file path.
After the log shows `sleep: saved for recovery`, end the process and start
it again with the same disk, settings, environment and `--resume` pointing
to that file. Keep disk identity checks enabled. The CLI leaves automatic
sleep saving off when the variable is unset.

## Kernels and installers (issue #47)

Each kernel was installed with the engine, set up in Setup Assistant (the Lab
account, no Apple Account) and run through three sleep cycles: one in the first
boot, two after a restart. A cycle runs `pmset sleepnow`, waits until the engine
logs `asleep`, measures the engine's host CPU for 20 s and sends a key 30 s
after the sleep (110 s in the cycle that first schedules a wake). A guest daemon
records the boot time, a marker file, the wake reason, the kernel and powerd
logs, network and disk after the wake, and whether the Mac is still awake 35 s
later. The host takes screenshots before and after. The runs are in
`build/ipad-efficiency/kernels47/runs` (see Lab).

| | 13.6 (22G120) | 14.6.1 (23G93) | 15.6.1 (24G90) | 26.6.2 (25G83) | 27.2 (26B123) |
|---|---|---|---|---|---|
| `PSCI_FEATURES(0xc400000e)` | 0 | 0 | 0 | 0 | 0 |
| `SYSTEM_SUSPEND` with a wake entry | yes | yes | yes | yes | yes |
| Same boot, desktop, network, disk after a key wake | 3/3 | 3/3 | 3/3 | 3/3 | 3/3 |
| Stayed awake (dark wake became a full wake) | 3/3 | 3/3 | 3/3 | 3/3 | 3/3 |
| Keyboard answers after the wake | 1.0 s | 1.0 s | 1.0 s | 0.4–1.0 s | 0.4–1.0 s |
| Host CPU asleep (20 s) | 0.00 % | 0.00 %* | 0.00–0.05 % | 0.00–0.05 % | 0.05–0.10 % |
| `IOCPUSleepKernel` enter → exit | 9–20 ms | 15–67 ms | 34–48 ms | 13–26 ms | 8–91 ms |
| Sleep notifications over 1 s | none | systemstats, powerd 9.1 s (once) | wifip2pd timed out, 30 s (once) | wifip2pd timed out, 30 s (once); timed, powerd 3.3 s | wifip2pd timed out, 30 s (once); seld 3.6–8.4 s |
| `hostBridge` preventSleep cancels | none | none | none | none | none |
| RTC driver | `ApplePL031RTC` | `AppleVirtualPlatformRTC` | `AppleVirtualPlatformRTC` | `AppleVirtualPlatformRTC` | `AppleVirtualPlatformRTC` |
| PL031 MR programmed | no (LR, IMSC only) | no (no PL031 driver loads) | no (same) | no (same) | no (no PL031 access at all) |
| Wake reason | DarkWake from Invalid | DarkWake from Invalid | DarkWake from Invalid | DarkWake from Invalid | DarkWake from Invalid |
| Clock right after a wake | yes, with the fix below (was: no) | yes | yes | yes | yes |
| Installer: time, suspend | 35 min alone, 56 min next to another, none | 33 min, none | 38 min, none | ~80 min (two at once), none | 118 min (two at once), none |

\* 1.8–2.2 % in sleeps that began within 120 s of a boot: the device-tree watcher
(above), fixed.

Per kernel:

- **13.6 (22G120)** counted no time asleep: after each wake its calendar was
  behind by the time slept (`kern.sleeptime` equals `kern.waketime`; two sleeps
  left it 144 s behind, and network time had not corrected it a minute later).
  The cause is in the guest kernel. 13.6 has no continuous hardware clock: at a
  wake it restarts `mach_absolute_time` where it stopped and takes the time
  asleep from the RTC driver's monotonic clock (`kern.monotonicclock_usecs`).
  `ApplePL031RTC` computes that clock as the RTC's reading at boot plus
  `mach_continuous_time()` since, and on 13.6 `mach_continuous_time()` is
  `mach_absolute_time()` plus the very time asleep being computed, so it always
  finds zero (the kernel logs `WARNING: last wake monotonic-sys time … is
  greater then current monotonic-sys time …, defaulting sleep time to zero`).
  The PL031 isn't read at a wake. 14.6.1 and later read the counter itself and
  get it right. henge-ngx now handles it in `hv_vm_continue`: for a kernel that
  never set up the AVP RTC (13.x) the counter resumes where it stopped and
  steps forward by the time asleep at the kernel's first `CPU_ON`, after its
  timebase restart (`wake: the guest's counter steps N s forward at its first
  CPU_ON`). `mach_absolute_time` then carries the sleep as after a pause, and
  the calendar with it. In the lab the clock was then 0 s off the host's after
  31, 110 and 31 s sleeps (before: −31, −114, −144 s), and every wake still
  stayed awake. On 13.6 `IOCPUSleepKernel` enter → exit now spans the sleep.
  13.6 also reports AC power at 0 % (it doesn't read henge-ngx's battery).
- **14.6.1 (23G93)** is where the xHCI reset storm showed (see above): before the
  fix the keyboard took its first report 10.4 s after one wake and the driver
  reset the controller five or six extra times per boot. On that engine one
  `pmset sleepnow` in a slow first boot (7 minutes) returned `0xe00002e2` after
  107 s; the retry slept, and it was not seen again.
- **15.6.1 (24G90)** went back to sleep after display-on key wakes before the
  dark-wake fix (see above). With it, five of five wakes stayed awake.
- **15.6.1, 26.6.2 and 27.2**: one sleep in three began about 30 s after `pmset
  sleepnow`, because `wifip2pd` (Wi-Fi peer-to-peer) let its sleep notification
  time out (`wifip2pd timed out(30000 ms)` in `pmset -g log`). The VM has no
  Wi-Fi. The sleep still happened, and app auto-sleep's 60 s check (issue #48)
  covers the delay.
- **26.6.2 (25G83)** asks for the full wake 160–990 ms after the wake. A `sync
  timed out: 5 sec` line before one sleep (also once on 15.6.1) did not stop it.
- **27.2 (26B123)**: behaves like 26.6.2. It loads no PL031 driver and never
  touches the PL031 (`HV_RTC_LOG=2` logged no access).

Installers: every restore OS queries `PSCI_FEATURES` for `0x84000002` and
`0xc400000e` (supported), starts three secondaries with `CPU_ON` and ends with
`SYSTEM_RESET` (13.6's was stopped by the host right after "Restore Finished");
none calls `SYSTEM_SUSPEND`. henge-ngx's device-tree fixup is off for installs, so
`sleep-disabled` stays set in the restore OS. App auto-sleep (issue #48) can't
act during an install: it needs a henge-ngx Helper answer, and an install never
snapshots. The first 13.6 install (old xHCI model) failed 31 minutes in when the
usbmux stream from the host to the restore OS lost a packet (`detected duplicate
packet`); the second try installed.

Setup Assistant in the lab: "Creating account…" hung with the guest's clock
stopped on 14.6.1 and 26.6.2 (8 minutes and more). 13.6 took seconds, and 27.2
about 3 minutes with its clock running. Stopping the VM and booting again
worked; the account existed and Setup Assistant went on at the Terms.

## Automatic sleep (issue #48)

Settings → Sleep defaults to five minutes on battery and Never when plugged
in. These deadlines belong to henge-ngx. macOS can still put itself to sleep
earlier. Turning off the battery switch leaves its timer alone.

The session checks a monotonic clock once a second. Guest input (including
hardware keys, pointer motion, scrolling and touch), using the session
controls, returning to the foreground, a wake or a power-source change starts
a new interval. Turning off just the guest display does not count as sleep.
henge-ngx leaves the iPad awake until the guest sleeps or the helper clears the
idle check. iPadOS decides exactly when to lock.

At the deadline the app sends henge-ngx Helper a one-use ticket on its existing
status connection. The helper checks macOS power assertions with IOKit.
A display or system sleep blocker keeps the session awake and shows “The Mac
is busy” with a reason. henge-ngx checks again after 15 seconds. An absent or old
helper, a failed lookup or an expired reply cannot authorize sleep or a
foreground save. The helper sends only the type of blocker.

A clear reply allows the helper to request sleep as the logged-in user. henge-ngx
releases the iPad idle timer. If the Mac is still awake 60 seconds later,
henge-ngx checks assertions again. Only a fresh clear reply allows Pause to save
and close the Mac. Start it again with Resume. This fallback works even with
“Resume where you left off” off. If the iPad locks first, henge-ngx uses the
background save path. A busy Mac sent to the background can continue under
BackgroundWork until that task ends. Full macOS sleep starts a recovery
save even with Instant Resume off. henge-ngx holds Auto-Lock while it writes
and requests background time if the app becomes inactive. iPadOS can still
end the process before the write finishes. Wait for the saving message to
clear and check for a warning before relying on recovery.

### Test on an iPad

1. Save important work first. Start a Mac and check Details → henge-ngx Helper.
   The menu bar helper should say On. Give an older helper a minute to update.
   If necessary, open Terminal in the Mac and use the setup button in Details.
   Allow local network access. Close Details to start the idle timer.
   Leave a recognizable window open and record `sysctl -n kern.boottime`
   in the Mac.
2. On battery with the default timeout, leave henge-ngx in front. Move the
   pointer, tap or type near minute four. Check that five more idle minutes
   pass before henge-ngx requests sleep. For a faster repeat use one minute.
   If macOS sleeps first, temporarily set its Lock Screen display timeout on
   battery to a longer interval. Unlock the iPad, then tap or press a key once.
   Allow up to ten seconds for the Mac to turn its display back on.
   Check the window and boot time. For a live wake after a completed save,
   look for `recovery: saved` and a wake with no file restore. Repeat with
   input while the save is being written. The same Mac should wake and
   neither a final nor a partial save should remain.
3. For the busy case, set one minute and run `caffeinate -di -t 120` in
   the Mac. At one minute the busy message should appear, with no pause.
   After two minutes the assertion expires and henge-ngx should retry. Repeat
   with a video or export. Use `pmset -g assertions` to check the app
   actually holds a sleep assertion. Send henge-ngx to the background during
   a busy interval and return. Look for at most one pause and one save.
4. To reproduce a Mac that stays awake, run
   `defaults write com.henge.helper SkipSleepRequest -bool true` in the Mac.
   This skips only the helper’s sleep call. Leave the guest display timeout
   longer than the test and set iPad Auto-Lock to five minutes or longer.
   After one idle minute plus a minute of grace, expect Pause, then Resume
   on the home screen. Check the same window and boot time. **Undo the test**
   with `defaults delete com.henge.helper SkipSleepRequest` and restore the
   original display settings.
5. Plug in with When Plugged In set to Never. Wait beyond the battery timeout.
   henge-ngx should make no sleep request. Check that unplugging starts a fresh
   interval. With the Mac already asleep, lock and unlock the iPad. Check
   that the app did not start a second save.
6. On a disposable Mac, leave an unsaved edit open and put macOS to sleep
   with Instant Resume off. Wait for `recovery: saved`, close henge-ngx from
   the app switcher, reopen it and choose Resume. Verify the edit, boot
   time, keyboard, disk writes, network and display. Repeat with Instant
   Resume on. An interrupted save must never be shown as complete.

### Battery comparison for #48

Use the same physical iPad, Mac, brightness, radios, screen settings and
similar starting charge and temperature. Start each 30-minute interval at
the last input after login has settled. Use five minutes for the henge-ngx timer.
Keep the iPad Auto-Lock interval the same for all three runs. Record the
charge before and after each run and the actual sleep, lock or save time.
A run in which the guest sleeps on its own before the intended condition
doesn't measure that condition.

- **Guest display off only.** Turn off the battery switch. Run
  `caffeinate -i -t 1860` to keep the system awake while allowing its
  display to turn off. Confirm the guest display turns off and no sleep
  or save occurs. Let the assertion expire before the next run.
- **Guest sleep.** Enable the battery switch with the regular helper.
  Confirm the guest enters sleep and one recovery save completes.
- **Fallback.** Use the temporary SkipSleepRequest preference above.
  Keep the guest display timeout above six minutes to prevent early sleep.
  Confirm the save completed. Remove the preference after resuming and
  restore any settings you changed.

In Settings → Log, share henge.log. Include the three start and end
percentages, elapsed times, build, device and any unexpected wakes.
Look for `[sleep]`, `[session]`, `[background]`, `[resume]` and the
battery readings under `[sharing]`. Record the battery loss in percentage
points on the issue. A simulated battery or host CPU time cannot establish
the iPad battery result.

## Lab

The harness is `build/ipad-efficiency/sleep24` (local, not committed): a cloned
macOS VM, `run.py`, and a guest script that runs at login. The useful runs:

- `HV_SLEEP_TIMEOUT=180` and no input: `guest requested sleep on cpu 0`, `asleep`,
  then `wake: HV_SLEEP_TIMEOUT`.
- `HV_INPUT_FILE` with a `key 30` line: `wake: input after 6.2 s asleep`; the same
  boot resumed (the marker file and `kern.boottime` unchanged, `sleeptime` set) and
  the guest's network and disk worked after the wake. The before/after screenshots
  show the same desktop and menu bar. `top` showed **0.0 % host CPU** 20 s into a
  60 s sleep (the wake thread polls every 100 ms). `HV_SLEEP_TIMEOUT` wakes CPU 0
  too, but it is a maintenance wake: macOS may go straight back to sleep (the same
  boot), so the round-trip test uses a key; the timeout is the lab's hang guard.
- Three sleep/wake cycles ran in one session; each `SYSTEM_SUSPEND` logged the same
  wake entry and each key woke the Mac.

The five-kernel matrix of issue #47 is in `build/ipad-efficiency/kernels47`
(local, not committed):

- `install.py VER` restores `ipsw/VER.ipsw` onto a fresh 64 GB disk with the
  engine and `HV_PSCI_LOG=1`. That boot of the restore OS is the installer test.
- `rec/boot.py` and `rec/step.sh` drive Setup Assistant by screenshots and clicks
  (the Lab account, no Apple Account, analytics off). The guest's volumes are
  encrypted with the VM's own SEP key and stay locked to the host, so the lab
  daemon goes in from the guest: `curl -s http://10.0.2.4/k47-install.sh | sudo sh`
  in Terminal.
- `matrix.py VER TAG` boots a clone with `share/`, where `k47.sh` runs as root at
  every boot, and plays the iPad: it waits for `asleep`, measures the engine's
  host CPU for 20 s, and sends a key 30 s later (100 s in the cycle that
  schedules a wake). `chain.sh` adds a `sample` of the engine at the first sleep.
  `HV_RTC_LOG=1` logs every guest write to the PL031 (`=2` also its DR reads), and
  `HV_XHCI_LOG=1` every xHCI register write and command. Before and after each
  cycle the daemon uploads `results/clock-…-GUESTDATE.txt`; the file's host time
  less the guest date in its name is the guest clock's error.

`pmset schedule wake` is accepted on every kernel, but no kernel arms an alarm
henge-ngx can see. 13.6 (`ApplePL031RTC`) writes LR and IMSC but never MR. 14.6.1
and later use `AppleVirtualPlatformRTC`: they leave the PL031 alone, and the AVP
RTC alarm stays disabled (`0xffffffffffffff`). Their PM hands the wake time to
the host's AVP RTC plugin, which henge-ngx doesn't implement, so a scheduled wake
never fires. That is issue #46. The matrix's scheduled-wake cycle ends with its
key after 100 s.

## Tests

- `tests/test_exc.c`: `PSCI_FEATURES` for both `SYSTEM_SUSPEND` IDs and
  `NODE_HW_STATE`, an unknown ID returns `-1`, and `SYSTEM_SUSPEND` stores x1 in
  `sleep_entry` and halts with `HV_HALT_SLEEP`. A held counter step moves every
  CPU's counter at the first `CPU_ON` and not at the second, and the started CPU
  starts from it.
- `tests/test_dt_fixup.c`: a `/defaults/sleep-disabled` property is cleared in place
  (4-byte value, second pass no-op), and that fixup alone keeps the tree scan active.
  After `hv_dt_fixup_stop_asleep` a fresh copy of the tree stays unpatched, and a
  second call is harmless (`test_stop_asleep`).
- `tests/test_devices.c`: a key for a keyboard whose port is in U3 moves only that
  port to Resume with a link change, once (`test_xhci_remote_wake`). A port reset
  reads PR set, then ends 10 ms later enabled in U0 with one port event, and a
  four-TRB event ring takes two events and an Event Ring Full Error, drops the
  next, and takes events again once ERDP moves (`test_xhci_port_reset`).
