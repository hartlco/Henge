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
   enter/exit` 9 ms apart and no `SYSTEM_SUSPEND`. Henge instead clears the property
   in the device tree before the kernel reads it (`host/dt_fixup.c`,
   `sleep_disabled()`), so the real PSCI path runs without the boot-arg.
2. **The PCI host bridge's `com.apple.pci.hostBridge.preventSleep` CPU assertion.**
   `IOPCIHostBridgeData` raises it for 45 s after a PCIe link/bridge interrupt. If a
   sleep attempt reaches the final policy check inside that window the PM cancels it
   and enters a dark wake; macOS retries on its next idle evaluation. A quiet guest
   (no network or USB activity) normally clears the window before the user asks to
   sleep. The assertion does not stop a suspend that has already passed the check.

## Henge's suspend and wake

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
- `hv_vm_continue` advances `cntvoff` by the wall time asleep, resets CPU 0 with
  `hv_cpu_reset_index` (MMU and caches off, MPIDR kept) and sets its PC to
  `sleep_entry`. The kernel's low reset vector finds the boot CPU's sleep token and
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
  reset the same port about 5,000 times in a row (13.6 and 14.6.1 in the lab, at
  every boot and every wake). Each reset posted an event, and the event ring
  overflowed. The model wrote on past the driver's dequeue pointer, so the driver's
  next TRB carried the wrong cycle bit and it missed every later event. The Enable
  Slot or Stop Endpoint after the storm then timed out after 2 s
  (`AppleUSBXHCICommandRing … timeout`), and the driver aborted the command ring
  and reset the controller, up to three times in one boot. On 14.6.1 the keyboard
  took its first report 10.4 s after a wake. Now a full ring takes an Event Ring
  Full Error in its last free slot and nothing more until the driver moves ERDP
  (`interrupter N's event ring is full` in the log). With the reset fix, the same
  boot does five resets per port, no controller reset and no command timeout, and
  the keyboard answers 1 s after a key wake.
- The app's `henge_vm_pause` refuses to snapshot a machine that is asleep; a sleeping
  Mac stays in memory and wakes where it is.

## Automatic sleep (issue #48)

Settings → Sleep defaults to five minutes on battery and Never when plugged
in. These deadlines belong to Henge. macOS can still put itself to sleep
earlier. Turning off the battery switch leaves its timer alone.

The session checks a monotonic clock once a second. Guest input (including
hardware keys, pointer motion, scrolling and touch), using the session
controls, returning to the foreground, a wake or a power-source change starts
a new interval. Turning off just the guest display does not count as sleep.
Henge leaves the iPad awake until the guest sleeps or the helper clears the
idle check. iPadOS decides exactly when to lock.

At the deadline the app sends Henge Helper a one-use ticket on its existing
status connection. The helper checks macOS power assertions with IOKit.
A display or system sleep blocker keeps the session awake and shows “The Mac
is busy” with a reason. Henge checks again after 15 seconds. An absent or old
helper, a failed lookup or an expired reply cannot authorize sleep or a
foreground save. The helper sends only the type of blocker.

A clear reply allows the helper to request sleep as the logged-in user. Henge
releases the iPad idle timer. If the Mac is still awake 60 seconds later,
Henge checks assertions again. Only a fresh clear reply allows Pause to save
and close the Mac. Start it again with Resume. This fallback works even with
“Resume where you left off” off. If the iPad locks first, Henge uses the
background save path. A busy Mac sent to the background can continue under
BackgroundWork until that task ends. A Mac already in guest sleep stays in
memory and never gets a snapshot. Closing Henge from the app switcher or
losing it to memory pressure can therefore lose that session.

### Test on an iPad

1. Save important work first. Start a Mac and check Details → Henge Helper.
   The menu bar helper should say On. Give an older helper a minute to update.
   If necessary, open Terminal in the Mac and use the setup button in Details.
   Allow local network access. Close Details to start the idle timer.
   Leave a recognizable window open and record `sysctl -n kern.boottime`
   in the Mac.
2. On battery with the default timeout, leave Henge in front. Move the
   pointer, tap or type near minute four. Check that five more idle minutes
   pass before Henge requests sleep. For a faster repeat use one minute.
   If macOS sleeps first, temporarily set its Lock Screen display timeout on
   battery to a longer interval. Unlock the iPad, then tap or press a key once.
   Allow up to ten seconds for the Mac to turn its display back on.
   Check the window and boot time. The log should show “macOS is asleep”
   and a wake with no save in between.
3. For the busy case, set one minute and run `caffeinate -di -t 120` in
   the Mac. At one minute the busy message should appear, with no pause.
   After two minutes the assertion expires and Henge should retry. Repeat
   with a video or export. Use `pmset -g assertions` to check the app
   actually holds a sleep assertion. Send Henge to the background during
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
   Henge should make no sleep request. Check that unplugging starts a fresh
   interval. With the Mac already asleep, lock and unlock the iPad. No save
   should appear.

### Battery comparison for #48

Use the same physical iPad, Mac, brightness, radios, screen settings and
similar starting charge and temperature. Start each 30-minute interval at
the last input after login has settled. Use five minutes for the Henge timer.
Keep the iPad Auto-Lock interval the same for all three runs. Record the
charge before and after each run and the actual sleep, lock or save time.
A run in which the guest sleeps on its own before the intended condition
doesn't measure that condition.

- **Guest display off only.** Turn off the battery switch. Run
  `caffeinate -i -t 1860` to keep the system awake while allowing its
  display to turn off. Confirm the guest display turns off and no sleep
  or save occurs. Let the assertion expire before the next run.
- **Guest sleep.** Enable the battery switch with the regular helper.
  Confirm the guest enters sleep and no snapshot is written.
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

The scheduled-wake (`pmset schedule wake`) test is still open on this kernel
(24G90): the guest's `ApplePL031RTC::setAlarmEnable` and
`AppleVirtualPlatformRTC::setAlarmEnable` are no-ops, so `pmset schedule wake`
does not program the PL031 match register; the AVP RTC plugin message the PM sends
would need the host-side identity service. The PL031 path is implemented and is
covered by the input/timeout tests; the five-kernel/installer matrix from the issue
is still to run.

## Tests

- `tests/test_exc.c`: `PSCI_FEATURES` for both `SYSTEM_SUSPEND` IDs and
  `NODE_HW_STATE`, an unknown ID returns `-1`, and `SYSTEM_SUSPEND` stores x1 in
  `sleep_entry` and halts with `HV_HALT_SLEEP`.
- `tests/test_dt_fixup.c`: a `/defaults/sleep-disabled` property is cleared in place
  (4-byte value, second pass no-op), and that fixup alone keeps the tree scan active.
