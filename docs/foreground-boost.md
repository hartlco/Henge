# Foreground boost on iPad

[Issue #52](https://github.com/hartlco/Henge/issues/52) asks whether macOS can finish a visible task sooner after input stops. Use build 222 or later for the trial. Build 221 can deadlock during frame sampling. The current scheduler remains the default pending latency and energy measurements on an M5 iPad.

## How to compare the two policies

In **Settings → Performance → Foreground boost (experimental)**, choose a mode before starting the Mac. Shut down the guest between changes. Continuing a Mac paused in memory keeps its existing policy.

| Mode | What happens |
| --- | --- |
| Off | The existing scheduler runs without additional frame sampling. |
| Measure | Metal records timing for guest frames. The existing scheduler stays in control. |
| Boost | The same sampling runs. A four-vCPU guest can get brief boosts. Other CPU counts, including six, run Measure. |

The corresponding `HV_EFFICIENCY_FRAME_BOOST` values are `off`, `measure` and `boost`. The usual input hold stays at three seconds. Startup, file restore, pointer motion and a single busy thread still use their existing rules.

When the usual decision is low priority, the trial looks for both of the following conditions.

* Smoothed foreground load and current work with known foreground QoS each reach 2.75 CPUs for at least 300 ms. Unknown samples and background indexing cannot qualify on their own.
* Metal recently presented two guest frames more than 1.5 refresh periods apart from their predecessors, with an on-time frame in the same 250 ms window. The last such signal must be at most 150 ms old. The test uses the configured 30, 60 or 120 Hz rate. Cursor-only updates, missing presentation times and gaps over 100 ms cannot trigger it.

The scheduler checks about every 100 ms. It requests up to 600 ms of extra priority, with at least three seconds between starts. Idle work ends the burst early. The underlying low-priority decision survives the burst, so moderate load cannot extend it indefinitely.

## Checks on the Mac

The deterministic replay in [test_devices.c](../tests/test_devices.c) holds the foreground load at 2.98 CPUs and the busiest thread at 76% for 200 evaluations, starting at low priority without input. It supplies two late frames per 100 ms.

| Configuration | Fast decisions out of 200 | Bursts |
| --- | ---: | ---: |
| Four CPUs, Off or Measure | 0 | 0 |
| Four CPUs, Boost | 42 | 7 |
| Six CPUs, Boost | 0 | 0 |

The tests also cover the transition to idle, a single busy thread, startup and restore, input during a burst, unknown QoS, background work, a steady half-rate video, old timestamps and display changes.

An integration check through `hv_qos_follow` with controlled CPU time deltas and guest QoS samples recorded 4,200 ms of extra priority in the four-CPU replay. Utility-only and unread samples produced zero bursts. The VM lifecycle suite passed at 30 Hz in Measure and at 120 Hz in Boost.

### Safari smoke test

The test host was an M4 Mac. A Sequoia 15.6.1 guest used four CPUs, 4 GB of RAM and a 1920 × 1320 display at 60 Hz. Safari ran 1,800 animation callbacks on a local article, scrolling five pixels per callback without additional user input.

The offscreen Metal layer supplied no positive presentation timestamps. A separate Metal check counted all 40 missing timestamps across 40 guest commits, with no extra samples for cursor movement. The release ignores missing timestamps for scheduling. For a host-only comparison, a separate lab executable used the time each guest frame went to Metal as a proxy. The values below come from Safari's animation callbacks inside the guest. They cannot establish display latency or iPad energy use.

| Mode | Distance | Elapsed | p95 callback gap | Gaps over 25 ms | Longest gap |
| --- | ---: | ---: | ---: | ---: | ---: |
| Measure | 9,000 px | 30.355 s | 19 ms | 24 | 190 ms |
| Boost | 9,000 px | 30.408 s | 18 ms | 23 | 291 ms |

Both runs used the same lab executable and separate copies of the same disk. Boost ran first. An earlier uninstrumented control is excluded. The candidate recorded ten bursts across the whole session, five before Safari launched. The small p95 difference, longer worst gap and essentially unchanged elapsed time in a single pair give no clear reason to change the default.

## M5 iPad control run on build 221

The guest started in Measure with six vCPUs, 8 GB of RAM and a 60 Hz display. All 19 scheduler reports recorded zero bursts and zero boost time. All 26 thermal readings and all 18 memory pressure readings were normal. The guest requested shutdown and the VM flushed its disks and released the machine.

All five two-second scroll traces began at high CPU priority. They recorded 38 gaps over 25 ms during scrolling. The longest gap was 500 ms and included 105 ms of shader compilation. Two other gaps of 342 ms and 283 ms included 171 ms and 156 ms of translation work respectively. These counters can overlap. They do not establish how much time a higher priority would save.

This run confirms that frame sampling works on the iPad. It provides no comparison of four-vCPU preview latency or energy per task. A six-vCPU guest stays on the control policy even when Boost is selected.

## Build 221 freeze and build 222 fix

The first four-vCPU run stopped reporting at 73 seconds, within the ordinary 90-second startup period. All seven reports showed Boost selected and zero bursts. The iPadOS report for this run identified a scene-update watchdog termination. The presenter held Henge's screen lock while registering a Metal callback. Core Animation was already running the previous callback, which waited for the same screen lock. This blocked the main thread during a layout update. The problem affects the shared sampling path in both Measure and Boost.

The second four-vCPU run also recorded zero bursts. Its final scroll trace counted 15 inputs and no submitted frames. A memory pressure warning occurred earlier. Without a second termination report, the cause of that exit remains unconfirmed.

Build 222 gives the callback a separate lock. Display changes and VM teardown invalidate the old generation under both locks. The callback never needs the screen lock and never calls Metal while holding the sampling lock. The [Metal lifecycle test](../tests/test_pvg_lifecycle.m) forces registration to wait for a prior callback, then delivers stale callbacks after reattachment and teardown. It timed out with the old locking and passed with the fix.

## M5 iPad retest and decision

[Build 222](https://builds.hartl.co/apps/henge-ios/builds/0.3.0-222) ran with Boost selected, four vCPUs, 8 GB of RAM and a 60 Hz display for about three minutes. All seven scroll traces showed frames. The VM continued across two returns from the background. The log ends during a third background interval with no recorded crash. Memory pressure and thermal readings stayed normal.

All 16 scheduler reports recorded zero bursts and zero boost time. The ordinary scheduler already requested high priority at the start of every scroll trace. The three longest gaps while scrolling (242, 200 and 158 ms) each included a code cache eviction and substantial translation work. These overlapping counters cannot establish the cause of the gaps.

Keep the experiment off main. This run supports the callback fix but provides no measurement of the benefit or energy cost of a burst. Before another trial, log which eligibility condition prevented a burst and select a workload that stays busy after input priority expires.

## M5 decision criteria

1. Use the same guest snapshot, RAM, display, refresh rate, brightness, charge state, image files and starting temperature. After the start or restore grace period, wait for the guest to settle at low priority. Keep input timing and scroll distance fixed.
2. Alternate Measure and Boost in ABBA and BAAB groups. Repeat at least 20 previews per mode on four CPUs. Run a separate six-CPU control and an idle interval per mode. Record completed work and elapsed time, including failed previews.
3. Time each preview from the same input to the first sharp frame using an external recording. Compute p95 across individual previews. Use the same image order and sharpness criterion in each run.
4. Save `henge.log` and `henge-native.log` from Henge's Documents folder for each run. Each `foreground boost` line reports the interval's p95 of presented gaps up to 100 ms, the number of longer gaps including idle, missing timestamps, and cumulative burst count and duration. Compare matched intervals. Never average interval percentiles. Use the recording to check for longer stalls during motion.
5. Record memory pressure and thermal transitions. Difference the process CPU energy counter across the task and divide by completed tasks. If unavailable, record that and use an external energy measurement. Keep CPU estimates separate from whole-device energy. Compare idle energy over equal periods.

Keep the feature off by default unless the M5 shows at least 10% lower p95 preview latency without a material energy or idle regression. Check for worse frame gaps, memory pressure or thermal throttling before rolling it out.
