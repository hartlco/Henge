# Interrupt delivery on an idle Mac

[Issue #62](https://github.com/hartlco/henge-ngx/issues/62) recorded an idle Mac using an extra host core after display wake on an M5 iPad. The guest read `ISR_EL1` roughly 900,000 times a second and took only about 275 interrupts a second. A lab reproduction on an M4 Mac traced the spin to a missed timer interrupt. The original iPad session had no per-CPU diagnostic, so the exact cause there remains unconfirmed.

## What went wrong

A CPU can consume a wake request (`exit_req`) while its interrupts are masked. The interrupt line stays high. If the code after `MSR DAIFClr` was already translated, the JIT could jump straight to it, checking only for a new wake request. The guest could mask interrupts again before the dispatcher saw the line.

The JIT now returns to the dispatcher at the instruction after the mask write when a line is pending. The dispatcher checks the new mask and delivers any interrupt it allows. Only empty `ISR_EL1` reads wait.

The device tests cover both ways to make the bad link. One translates the instruction after `DAIFClr #7` first, with the timer routed to FIQ as on the Mac. The other runs `MSR DAIF, Xt` twice, keeping IRQ masked on the first pass. Both give a virtual timer interrupt just one instruction boundary to get through. Run them with `make build/test_devices && build/test_devices`.

## Detecting a spin

With engine statistics enabled (the app default), `ISR_EL1 spin` in the log identifies the CPU, guest PC, IRQ or FIQ, DAIF, priority mask, pending interrupt ID and both timers. The trigger is 1,024 consecutive pending reads on one CPU without an interrupt. An empty read or an interrupt on that CPU restarts the count. Runs reaching the threshold less than a second apart share one report.

The counter runs only on `ISR_EL1` reads and reuses the CPU's existing interrupt total. It adds no clock reads or GIC locks below the threshold. The report reads the GIC's highest-priority pending register without acknowledging the interrupt. If the line changes before that sample, the GIC can return `INTID=1023` for no matching interrupt.

## Reproducing the spin

On a cloned macOS 15.6.1 (24G90) desktop, display sleep and wake alone did not reliably trigger the problem. On a translation cache miss for the idle path's `MSR DAIFClr, #7`, a lab build translated `PC + 4` first on the same thread. This reproduced the spin even before display sleep. The guest code, interrupt lines and timer deadlines were unchanged.

In a 31-second reproduction with the original JIT and the new diagnostic, all 16 reports across six CPUs showed the virtual timer pending as FIQ 27. At the hot read, DAIF was `0x3c0`, PMR was `0xff` and `CNTV_CTL` was `0x5` (enabled, unmasked and expired). The timer deadline had passed. A separate trace without rate limiting also caught occasional IRQ 1.

In one 10-second interval after wake the guest read `ISR_EL1` 1.11 million times/s, rewrote `CNTV_TVAL` 272,000 times/s and took 294 interrupts/s. The empty-poll count stayed at zero. With the fix, the dispatcher took the timer FIQ at the instruction after the mask write even with no new wake request.

## Measurements after display wake

Translating the next instruction first reproduced the spin on all four runs of the original engine. All 72 statistics intervals before the key test exceeded 100,000 `ISR_EL1` reads/s. About 98% of VM CPU time after wake ran on efficiency cores. The fixed engine showed no such intervals in four runs with the same translation order.

| Workload | Engine | CPU cores | Power | Median key to frame | 95th percentile | Over 250 ms |
|---|---|---:|---:|---:|---:|---:|
| Reproduction | Original | 1.167 | 143.6 mW | 69.2 ms | 262.4 ms | 4/48 |
| Reproduction | Fixed | 0.178 | 15.9 mW | 31.3 ms | 72.5 ms | 1/48 |
| Idle prompt | Original | 0.176 | 13.8 mW | 30.7 ms | 70.5 ms | 0/48 |
| Idle prompt | Fixed | 0.173 | 14.9 mW | 30.3 ms | 70.1 ms | 0/48 |
| Date loop | Original | 0.237 | 29.7 mW | 29.6 ms | 46.0 ms | 0/24 |
| Date loop | Fixed | 0.249 | 23.8 mW | 29.3 ms | 56.7 ms | 0/24 |

With normal translation order, neither build showed the sustained spin at an idle prompt or while Terminal printed the date every 16 seconds. The large power saving applies to the reproduced fault. One key took 600 ms with the fix. The guest submitted its swap at 599.6 ms and the engine logged no spin in that run.

### Test conditions

Each run restored the same desktop on a 16 GB M4 Mac. The guest saw battery power, six CPUs, 6 GB of RAM and a 2420 × 1668 display at 60 Hz. Both builds used the app's 512 MB JIT, background efficiency setting and the same keyboard and frame tracing. The baseline was `7443406`. Its engine and GIC sources match build 258 (`ccd6c91`). In the reproduction runs only, both builds translated the instruction after `DAIFClr` first.

The Mac turned its display off after two minutes. Shift woke it about three seconds later. Each run measured the VM process from 7 to 52 seconds after wake, then sent 12 single-letter keystrokes 3.75 seconds apart starting at 55 seconds. All 20 runs produced the same typed text. Key times run from injection to the first offscreen frame submission. They exclude presentation on a physical screen.

With A as the original and B as the fix, the reproduction and idle prompt each ran in both A–B–B–A and B–A–A–B order. The date loop ran A–B–B–A. The table shows medians of the per-run CPU and power averages. Key times pool all presses for each row and use the nearest rank for the 95th percentile.

The [per-run data](idle-interrupts.csv) also cover 50 to 5 seconds before display sleep. Host `proc_pid_rusage` samples gave CPU time (user plus system) and estimated process energy. Each difference divided by elapsed time gives cores or power. The P columns give the performance-core portion. A blank peak means `ISR_EL1` did not appear among the busiest registers before the key test.

## Five wakes in one session

In [four longer runs](idle-interrupts-wakes.csv) both builds used the diagnostic and normal translation order. Only the JIT fix differed. The order was A–B–B–A. Each run measured ten minutes from the first wake, including four more automatic sleep and wake cycles. Neither engine logged a spin.

Across each build's ten settled 45-second windows, median CPU use was 0.178 cores before and 0.171 after the fix. Estimated process power was 14.3 and 21.4 mW respectively. Over the full ten minutes, the original averaged 130.2 mW and the fix 146.6 mW. The fixed build used more estimated energy in both pairs. The time from display off through seven seconds after wake accounted for 85–89% of the energy, counting from the first wake.

After each ten-minute measurement, 48 more keys went through the same input test. All 192 key-down reports reached the virtual USB controller in under 0.25 ms. Median time to the first submitted frame was 30.3 ms before and 30.1 ms after the fix. No key took over 250 ms.

To check the cost of the transitions, another B–A–A–B comparison ran `pmset displaysleepnow` in the guest every 16 seconds and sent Shift three seconds after display off. Each run covered 12 complete intervals from one display off to the next. The original used an estimated 317.2 J and submitted 6,274 frames over 24 intervals. The fix used 317.6 J and submitted 5,897. That works out to 13.22 and 13.23 J per interval, or 50.6 and 53.9 mJ per submitted frame including all VM work. These tests establish no general battery saving outside the reproduced spin.

A separate six-wake trace counted returns to the dispatcher from the fixed mask writes. Of 239,517 returns, 238,545 found a deliverable interrupt and 972 found a masked line. None found both lines low.

## M5 iPad test with build 270

The idle spin did not recur in one unplugged session with the fix (`7ea74a6`). The M5 iPad ran macOS 15.8.3 (24H241) with six CPUs, 8 GiB of RAM and a 2816 × 1940 display at 60 Hz. Thermal state stayed normal. The Mac turned its display off at 166.30 s and back on at 196.24 s. It stayed dark for 29.94 s, compared with about 3 s in the original report.

| Time since app launch | Process CPU time | Average cores | Estimated CPU energy | Average CPU power |
|---|---:|---:|---:|---:|
| Before display off, 101.89–153.84 s | 5.397 s | 0.104 | 462 mJ | 8.9 mW |
| After wake, 205.33–257.07 s | 4.359 s | 0.084 | 367 mJ | 7.1 mW |

Each row uses the five complete `[perf]` intervals between 5 and 65 seconds from the corresponding display change. The [full sequence](idle-interrupts-ipad.csv) includes the intervening spikes. The interval containing wake averaged 1.16 cores. The next five ranged from 0.057 to 0.133 cores.

With `HV_STATS=10`, none of the 13 engine reports listed `ISR_EL1` among the 14 busiest registers and no CPU logged `ISR_EL1 spin`. The engine reports cover different intervals from the app samples. In the roughly 65-second report after wake, the guest took 375 interrupts/s, wrote `CNTV_TVAL` 2,011 times/s and spent 97% of its combined CPU time waiting for interrupts. The least busy register listed averaged just 4 operations/s. An unlisted register can still have occasional reads.

This confirms a return to idle in this session. A single wake cannot establish how often the fault recurs or how much battery the fix saves. The logs contain no paired key and frame timestamps for this test.

### Repeating the check

On battery with `HV_STATS=10`, leave Terminal visible on the same macOS 15.8.3 desktop. Try an idle prompt and then the [original Terminal workload](https://github.com/hartlco/henge-ngx/issues/58#issuecomment-7968255139) with `for n in {1..10}; do date; sleep 16; done`. Let the Mac turn its display off after two minutes. Wake it with Shift three seconds later, leave it alone for another minute, then type and pause the Mac.

Save `henge.log` and `henge-native.log` before relaunching. Ignore `[prev]` lines replayed from the last launch. Compare settled `[perf]` intervals on either side of the wake. Divide the change in `process CPU ms` by elapsed milliseconds for cores, and the change in `estimated process CPU energy mJ` by elapsed seconds for mW. Look for `ISR_EL1 spin` and high read rates for `S3_0_C12_C1_0`. The `ISR_EL1 polls` counter only counts waits on empty reads. It can stay at zero throughout a spin.
