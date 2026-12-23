# henge-ngx on the M5 iPad Pro

Investigation of [9016ae9](https://github.com/hartlco/henge-ngx/commit/9016ae9), 11 December 2026

These notes describe the December 11 test build. The fork later [shortened the boost after restoring a saved Mac to five seconds](https://github.com/hartlco/henge-ngx/commit/e6b863ba1911f13a6a2d68f8b4ec0827c74fd78c). See the [build 252 comparison](performance-vs-0.3.md#battery-and-input) for follow-up measurements.

**Start with the pauses in a workday.** How quickly does the next photo become sharp? Does the first swipe after reading respond instantly? Can you check Files and come straight back? These are good tests for a Mac you want to use all day. henge-ngx’s scheduler currently treats a saved desktop like a new boot and gives a brief key press and a fling the same boost duration.

I used the fork's prior iPad measurements, especially Capture One and Zen, to choose the workloads. I ran a cloned Sequoia desktop and the translator tests on a 16 GB M4 Mac. There was no physical iPad available. New results below measure the host process and an offscreen display. They cannot establish M5 battery life or touch-to-glass latency. The in-progress sleep changes were excluded.

**My first two experiments** would compare 6 and 8 GB in the same photo session and let the iPad auto-lock when the guest display sleeps. The biggest new lead is priority after restoring a saved Mac. A shorter boost cut modeled process energy from 151.2 to 34.3 J in a busy 25-second window without input. Both short-boost trials took over 200 ms to submit the first frame after a scroll. Keep this experimental until responsiveness and total work are checked.

## Settings to try today

| Choice | Starting point | When to change it |
|---|---|---|
| Guest | Sequoia, 4 vCPUs for a new Mac, 512 MB code cache | Keep a working CPU configuration. The lab below used six to match earlier runs. Compare export throughput before adding CPUs. |
| Guest RAM | Start at 6 GB on the 12 GB model or 8 GB on the 16 GB model | These are [henge-ngx's own suggestions](../ios/Henge/Hardware.swift). Test one step down under pressure or up if macOS swaps heavily and iPadOS has room. Shut down the guest before changing memory. |
| Screen | Fit this iPad at 60 Hz | Try Performance for sustained editing on battery and Retina for detail work. Keep screen choice fixed across a save and restore. |
| Desktop | Still wallpaper and the reversible Lighter macOS options that work under your current protection settings | Keep animation and transparency options that matter to your workflow. Avoid changing system protections for speed. |
| Keyboard | In [Keyboard settings](../ios/Henge/SettingsView.swift), map Control-Tab to the Mac app switcher if you use a hardware keyboard | Leave the mapping off if you rely on Control-Tab inside Mac apps. Keep Command-Tab for iPadOS. |
| Pointer | Use a trackpad or Touchscreen on battery | If you use volume buttons for mouse clicks, [Camera intercept](../ios/Henge/VolumeClicks.swift) keeps a live camera stream running. Other modes trade some click behavior for avoiding that cost. |
| Leaving henge-ngx | Explicit Pause for a durable stop | Test Instant Resume on a noncritical machine before depending on automatic saves during frequent app switches. |

The 256 and 512 GB models have 12 GB unified memory. The 1 and 2 TB models have 16 GB. At full-screen landscape size, [11-inch](https://support.apple.com/en-us/125406) Fit renders 1920 × 1320 versus 2420 × 1668 at Retina, about **37% fewer guest pixels**. [13-inch](https://support.apple.com/en-us/125407) Fit renders 1920 × 1440 versus 2752 × 2064, about **51% fewer**. Performance takes another 30–31% off Fit. These are geometry differences. They do not predict the percentage of energy saved. A native iPad control or Pencil overlay can update independently of how often macOS redraws the entire desktop.

The [12 GB iPad observations](https://github.com/hartlco/henge-ngx/issues/14) include 3.5–8 GB compressed and bursts of 150 MB/s read-back with an 8 GB guest. Those were earlier builds. The [512 MB cache change](../ios/Henge/JIT/JITBootstrap.swift) already reduced read-back by 30% in a reported comparison, and subsequent builds changed I/O caching. Re-measure before assuming the older bottleneck has the same size today.

## What I would build

Rank combines how often it helps, the size of the possible improvement and the risk of making the Mac less reliable. This revises the order in the [battery program](https://github.com/hartlco/henge-ngx/issues/34) to put active use and app switching ahead of small settled-idle savings. All benefits below are predictions for the M5.

| Rank | Change | Benefit | Effort / confidence | First test |
|---|---|---|---|---|
| 1 | Recommend memory from real sessions | Fewer stalls, shorter pauses and less risk of losing a session | Small / high for diagnosis, medium for speed | Compare 6 and 8 GB with one Capture One catalog, the same RAWs and the same export. Record p95 time to the next sharp preview, completed exports per minute, guest swap, henge-ngx read-back and Pause. |
| 2 | Let a sleeping Mac display release the iPad idle timer | Saves unattended screen time | Small / high for behavior | Check a desk left unattended, an active external display, playback, an export and the first input after unlock. |
| 3 | Give a restored desktop its own CPU boost | Cuts high-priority time after opening a saved Mac | Small / medium | Test 5 seconds against 90 only on restore. Check an immediate app launch and a first scroll after reading. Keep full boost on real input or load. |
| 4 | Let brief app switches cancel an automatic save | Faster return to work and fewer GB written | Medium / high | Switch to Files and back after 1, 3 and 10 seconds. Measure time to first working click, bytes written and whether the Mac can recover after termination. |
| 5 | End the scroll boost when motion stops | Lower active power while reading, with smooth scrolling | Medium / medium | Compare the existing 3 seconds against a motion-aware policy. Require lower energy per page without more long gaps or shorter travel. |
| 6 | Make background exports explicit | Stops unwanted work and makes real jobs dependable | Medium / high | Export a fixed batch, cancel once, deny background GPU access once, and compare output files with foreground results. |
| 7 | Keep the desktop sharp where it matters | Lower graphics load with accurate text and photo inspection | Small for profiles, large for a live mode change / medium | Compare Fit, Performance and Retina at the same 60 Hz. Compare 30 Hz separately. Include fine text, masks and trackpad targeting. |
| 8 | Measure disposable GPU resources and video copies | Potential memory relief in photo and video work | Medium to large / low until counted | Count recoverable bytes and copy time first. Prototype only if hundreds of MiB or sustained CPU time are recoverable. |

## What the lab showed

### A scroll needs a different boost from a key

[HvQos](../core/machine.c) reevaluates scheduling about every 100 ms. It keeps the whole VM fast for three seconds after input and can stay fast for load or a busy foreground thread. Pointer motion already has its own treatment. These are scheduling requests. Actual time on performance cores comes from a different counter.

I replayed 48 two-finger gestures on a long local Safari article in three balanced groups. Each group alternated two boost lengths in ABBA or BAAB order. Eight gestures per setting per group, roughly four seconds apart. The first run hit a download prompt because the lab server serves files as binary. I excluded the prompt, opened the article locally and verified scrolling from captured frames.

| Group | Host conditions | Process J at 3 s / 0.6 s | Frames submitted at 3 s / 0.6 s |
|---|---|---:|---:|
| 1 | Concurrent VM, memory pressure and page warm-up | 144.9 / 130.6 | 750 / 534 |
| 2 | Pressure and changing host load, including a 667 ms gap | 218.2 / 87.6 | 721 / 529 |
| 3 | Host recovering, pressure warning cleared during the group | 187.2 / 56.2 | 774 / 695 |

The shorter setting spent 20.1 seconds fast for input against 77.9 seconds at the default across the three groups. It submitted fewer frames in **all three**. One long gap was enough to upset a whole sample. A gap without input nearby can be a normal end to motion. The trace alone cannot say how far a gesture travelled. Treat these groups as a stress test and keep the default until a better test passes.

**Second pass with less host contention.** After a file restore with five seconds of startup priority and two warm-up gestures, I tested 3, 0.6, 1.8, 1.8, 0.6 and 3 seconds, in that order. Each block contained four gestures. Both system samples reported normal memory pressure and the host process had no compressed memory in those samples. Another VM started during the last 3-second block. The guest was still busy, with `PerfPowerServices` accounting for 69–77% of sampled activity.

| Hold after input | Modeled process energy in ~33 s | Performance-core CPU seconds | Submitted frames across 8 gestures | Median first submission | Gaps over 25 ms near input |
|---|---:|---:|---:|---:|---:|
| 3 s | 167.4 J | 32.7 | 783 | 42.0 ms | 3 |
| 1.8 s | 113.5 J | 23.0 | 776 | 44.8 ms | 7 |
| 0.6 s | 51.1 J | 10.5 | 769 | 42.7 ms | 3 |

At 1.8 seconds the process used 32% less modeled energy and submitted 0.9% fewer frames. The extra gaps warrant checking. At 0.6 seconds energy was lower still, but the stress run lost 22% of submissions across all groups. Eight gestures per setting cannot establish smoothness. The host can spend less energy simply by letting the background job do less work.

I would test 0.6 seconds for isolated keystrokes first. For flings, start at 1.8 seconds and extend up to the existing 3 seconds if movement continues or frame delivery falters. Track motion related to the gesture and cap extensions so unrelated animations cannot keep the Mac fast. Promote immediately on new input. Measure scroll distance, visible frame times and completed work on the iPad, including under memory pressure.

### A saved desktop gets cold-boot priority

A [file restore](../ios/Henge/Native/henge-vm.c) creates a fresh VM before restoring its state. The [scheduler](../core/machine.c) gives it a default 90 seconds of high priority and counts that time as input. Continuing the same paused VM in memory follows a different path. In the logs, “fast for input” can therefore mean **no user interaction at all**. Split out startup time before using these counters to characterize usage.

I restored and re-saved the same desktop four times in the order below. Each observation starts after loading RAM. For the first 25 seconds I sent no input, then one scroll with the normal three-second hold. The process consumed 26–28 CPU seconds during those 25 seconds, roughly one fully occupied core. This was a busy desktop with no user input. A settled desktop could have much less to gain.

| Startup boost | Modeled process energy, first 25 s | Performance-core CPU seconds | First frame submitted after scroll | Frames in 2 s |
|---|---:|---:|---:|---:|
| 90 s | 151.8 J | 26.0 | 65 ms | 97 |
| 5 s | 34.6 J | 5.4 | 234 ms | 89 |
| 5 s | 34.0 J | 4.7 | 215 ms | 88 |
| 90 s | 150.7 J | 25.8 | 229 ms | 89 |

**The 5-second setting averaged 34.3 J versus 151.2 J.** The difference was about 0.032 Wh per observation on this host. Performance-core time fell 80%, while total CPU time rose slightly. Slower background work could run longer. One 90-second trial was also slow to respond. Two samples per setting, different time spent saved, alternating scroll directions and another VM starting during the first trial make the latency effect inconclusive. The energy comparison excludes the actual restore and any deferred work.

A guest process worth checking is `PerfPowerServices`. It took 86% of sampled guest activity in one restore window, almost entirely at utility or lower QoS. It was also prominent during the first scroll test. It barely appeared in several earlier lab runs. First check whether this ever persists in the iPad's native log, then compare fresh and long-lived desktops. Do not remove the service based on one lab image.

**Next experiment.** Only after a successful file restore, end startup priority once the desktop is responsive and foreground work subsides. Preserve the normal busy-thread and real-input paths, including immediate promotion on a key or click. Test the first action at 0, 5, 15 and 60 seconds. Keep cold boot and installation unchanged. A global `HV_EFFICIENCY_GRACE_S=5` is useful for a controlled restore test but applies to cold boot too.

### Pause, save and restore have different costs

The initial 6 GB guest quiesced in 0.255 s. Its 2,469 MiB save to the external workspace took 63.68 s, including 63.39 s writing and 0.04 s waiting for compression. Four later 2,463–2,466 MiB saves to internal temporary storage took 1.98–2.51 s. Loading the snapshots took 0.77–1.62 s before the 25-second observation windows. These were successive states on different storage under varying pressure. They illustrate why the log needs separate timings. On the iPad, the [reported problem](https://github.com/hartlco/henge-ngx/issues/16) is often getting memory back from the OS.

## Implementation notes

**Memory.** [GuestMemory.prepare](../ios/Henge/Machines.swift) checks disk and address space. Neither tells you how much memory will stay resident. Use the existing [process and system samples](../core/dispatch.c) alongside [frame gaps](../core/scroll_trace.c). Show a single suggestion after repeated trouble in active windows, for example “This session stalled while iPadOS was reading memory back. Try 6 GB next shutdown.” Correlate with guest compression and swap through the Helper so a smaller guest does not simply move the problem inside macOS. System decompressions in the scroll trace include other apps. Keep process counters separate. Never change RAM under a paused Mac, and keep the virtual balloon experimental because this guest does not give the memory back until restart.

**Walk away.** [Sharing](../ios/Henge/Sharing.swift) already publishes display power changes. [SessionView](../ios/Henge/SessionView.swift) covers the Mac with black but also disables auto-lock while the session is open. Centralize the keep-awake decision, honor an active external session and explicit keep-awake work, and restore the prior behavior on wake and exit. Leave global brightness alone. This makes [#25](https://github.com/hartlco/henge-ngx/issues/25) useful independently of [full guest suspend](https://github.com/hartlco/henge-ngx/issues/24). Test them separately. Verify clock, input, network, sound and the next disk write after waking before enabling automatic guest sleep.

**Save and come back.** [InstantResume](../ios/Henge/InstantResume.swift) serializes save and continue on the same queue. Returning early can wait for a save and then discard it. First instrument how often this happens. For automatic background saves only, check a cancellation flag between [batches](../host/snapshot.c) when the same session returns. Drain outstanding operations, remove the partial file and resume only once. Keep explicit Pause durable. A delay before starting the save costs recovery time if iPadOS terminates henge-ngx, so prefer cancellation. [Recent iPad pauses](https://github.com/hartlco/henge-ngx/issues/16) took 13.8–15.4 seconds at 8 GB, with 2.7–3.3 GB read back. For save-ahead, count both changed 16 KiB pages and affected 4 MiB chunks. Sparse writes can invalidate most chunks. Include GPU, disk, network and shared-folder writes in the dirty set. Preserve disk identity and atomic publication.

**Keep working.** [BackgroundWork](../ios/Henge/BackgroundWork.swift) infers a job from one busy virtual CPU, allows a minute of quiet, and advances progress using elapsed time. The request starts as the scene goes inactive and the pending state is treated as active. Offer “Finish this export” in the foreground. Track completed outputs in a chosen folder or another real unit, validate the granted task before relying on background GPU access, and pause safely on refusal, cancellation or expiration. Apple describes [user initiation, GPU resources and accurate progress](https://developer.apple.com/documentation/BackgroundTasks/performing-long-running-tasks-on-ios-and-ipados). Keep an ordinary swipe home predictable.

**Thermal behavior.** [SessionView](../ios/Henge/SessionView.swift) already reads thermal state. Offer a reversible battery profile that reacts to sustained heat by cutting optional work first, including unnecessary long boosts. Use a cooldown before switching back. Keep the foreground brush, typing and pointer responsive. [The display](../devices/pvg_lite.c) advertises one mode at startup. Save the user’s preferred mode for the next cold start and preserve the mode in a restored display. Avoid quietly changing resolution during an edit.

**Graphics.** The [Metal renderer](../devices/pvg_metal.m) currently ignores the guest's `0x3f` discard hint. Count distinct backing allocations, aliases, last use, bytes and subsequent reads before releasing anything. Start with reconstructible host-owned copies after GPU completion. Never drop the guest's only up-to-date copy. [Metal can discard volatile storage](https://developer.apple.com/documentation/metal/mtlresource/setpurgeablestate%28_%3A%29) so restoration must handle an empty resource. Separately, [hardware decoding already works](https://github.com/hartlco/henge-ngx/issues/7). Measure [copy_picture](../devices/vt_host.c) before experimenting with surface sharing. Verify seeks, color, 10-bit video, reused buffers and snapshots.

## Make the iPad a better Mac

I would prototype these in order, starting with the option that also helps without a keyboard, Pencil or external screen.

1. **Pin one Mac window beside an iPad app.** Start with a focus button and a manual crop of the existing desktop texture. Reuse the zoom transform for input. A later Helper could report the front window’s bounds with permission. Show the full desktop whenever a dialog, menu or focus change would land outside the crop. This improves legibility in a narrow iPad window. The Mac still renders the desktop.
2. **Use Pencil as a precise pointing device.** Keep fingers as the Magic Trackpad. Route Pencil hover through the existing [absolute tablet](../ios/Henge/Hardware.swift), tip-down to a held left button, lift or cancellation to release, and squeeze to an optional right click. Show a temporary magnifier beside the tip for tiny controls. Map through zoom and letterboxing. Pressure-sensitive brushes would need a separate tablet protocol and guest app support.
3. **Turn the iPad into a photo console when docked.** Keep the single [external Mac surface](../ios/Henge/DisplayRouter.swift). Put a native, dark strip of user-mapped shortcuts on the iPad for rating, previous/next, before/after, brush size and undo. Use existing key events. A first version needs neither screen scraping nor a second guest display.
4. **Let Files take the first pass.** Cull and flag a camera card on the iPad with the VM parked. Pass only the selected originals or a manifest into a user-chosen [shared folder](../ios/Henge/Sharing.swift). Wake macOS for edits and export. Keep the catalog on the guest disk given the [reported shared-folder locking limits](https://github.com/hartlco/henge-ngx/issues/6). Test card removal and duplicates. The guest can stay off throughout the first selection.

**Small polish.** The optional About This Mac [identity table](../ios/Henge/DeviceIdentity.swift) stops at M4 iPads. Add the M5 names with tests for both sizes. Hardware reporting is separate from execution speed.

## What to defer

- [Low Power Mode](https://github.com/hartlco/henge-ngx/issues/20) looks attractive in percentage terms. The four lab runs averaged 18.5 → 11 mW of modeled process power at settled idle and 498 → 367.5 mW over the first ten minutes after login. The [original experiment](https://github.com/hartlco/henge-ngx/issues/11) changed a notification state, and several affected jobs overlap [later changes](https://github.com/hartlco/henge-ngx/issues/17). Retest on today's guest before investing in platform support. Do not add these savings together.
- A [persistent translator cache](https://github.com/hartlco/henge-ngx/issues/4), [larger TLB](https://github.com/hartlco/henge-ngx/issues/5), [per-vCPU steering](https://github.com/hartlco/henge-ngx/issues/13), [predictive cursor](https://github.com/hartlco/henge-ngx/issues/12) and [clean-page store](https://github.com/hartlco/henge-ngx/issues/14) all have measured limits. Revisit only with a new workload that hits one of them.
- Leave system protections, audio routing and disk durability out of the speed profile. The [prior experiments](https://github.com/hartlco/henge-ngx/issues/33) also give little reason to reduce vCPUs or idle vblank globally.

## How to decide on the M5

Use the same guest, fixed brightness, network, keyboard, screen mode and starting thermal state. Change one variable at a time in ABBA order. Separate cold login, a settled desktop, restore and active work. Use [Apple’s Power Profiler](https://developer.apple.com/documentation/Xcode/measuring-your-app-s-power-use-with-power-profiler) on battery. Record on the device away from Xcode for sleep tests. Charging reports zero overall system power and Xcode pairing interferes with sleep.

1. For 30 minutes, alternate a page of reading, a trackpad flick, typing and a window switch. Repeat with Zen and an identical download. Count actual on-screen frames, dropped input, page distance and energy per completed cycle.
2. Repeat a fixed photo batch with 6 and 8 GB. Log thermal state, guest swap, host process read-back, p95 preview latency, output count and energy per finished image. Verify identical edits and successful exports.
3. Leave the desk for 30 minutes and return. Test both a quiet desktop and an authorized export. Record time to lock, whole-device drain, time to usable input, and any lost work. Test a real termination and restore on a disposable Mac.

I would ship a default only after a repeatable improvement on that device, with no lost work or input, no visual errors, and no meaningful regression in p95 interaction latency.

## Method and limits

The [interval data](m5-ipad-measurements.csv) are from an isolated build with a lab-only input command for policy changes and counter snapshots. The M4 ran a cloned macOS 15.6.1 (24G90) desktop, six vCPUs, 6 GiB guest RAM, 512 MiB split JIT, 1920 × 1320 at 60 Hz with the iPad Metal path and an offscreen layer. I enabled grouped accesses, superblocks, the iOS CPU priority policy and scroll tracing. Guest power was fixed at 80% unplugged. This is a shared Mac with different memory accounting, storage and thermal behavior from the iPad.

For each gesture the lab sent 14 vertical moves of 45 sensor units at about 120 Hz, alternating direction, then waited four seconds in the scrolling runs. `process_j` is the difference of the Mac's `proc_pid_rusage` energy estimates. `perf_cpu_s` is actual performance-core CPU time. The four policy columns report elapsed seconds in each state, sampled every 100 ms. `fast_input_s` includes startup, `fast_load_s` covers load or foreground work, `slow_s` is background priority and `pointer_s` is pointer-only priority. [Scroll tracing](../core/scroll_trace.c) counts frames submitted in two seconds and gaps over 25 ms close to input. `first_ms` lists the delay to the first submitted frame for each gesture. A submission does not prove a changed frame or when the panel displayed it. `gaps25` counts gaps over 25 ms with input during the gap or in the previous 150 ms. `far25` counts the others. Both exclude the wait for the first frame. Energy covers the full `span_s`, including time between gestures. The stress groups are rows 1–4, 5–8 and 9–12 of `scroll_stress`. For each restore, sum the first two intervals to obtain the 25-second energy.

The isolated [JIT tests](../tests/test_jit.c) passed 11 programs × 2 seeds. The standalone [benchmark](../tests/test_bench.c) redeclares `t0` and `t1` for stats and timers. I fixed only the lab copy and timed the JIT call separately from the stats reads. Across 15 launches taking the best warm timings per launch, median JIT/native ratios were 2.04× for memory, 1.87× for calls, 1.79× for a tight loop and 1.04× for dispatch. These tiny loops are noisy. They do not predict a whole-app speedup.
