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
- The app's `henge_vm_pause` refuses to snapshot a machine that is asleep; a sleeping
  Mac stays in memory and wakes where it is.

## The app

`henge_vm_sleeping()` exposes the engine's state. While it is true, the session
draws a black screen over the Mac's last frame and, with Settings > Sleep > "Let the
Mac sleep on battery" on, sets `isIdleTimerDisabled = false` so iPadOS can lock the
screen. The first key or touch goes through the engine's input path, which sets the
wake request; the Mac resumes and the app restores the screen and the idle timer.
macOS's own idle timer (System Settings > Battery) decides when to sleep; the
setting only stops Henge from keeping the iPad awake. If the guest cannot sleep,
Pause / Instant Resume still save it when Henge leaves the foreground.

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
