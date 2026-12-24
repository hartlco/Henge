# Measuring iPad efficiency

Before starting a new experiment, check the results below and follow the same procedure on both builds.

1. Keep macOS, the starting disk, RAM, CPU count, display mode, refresh rate, brightness, audio, network and charger state fixed. Record thermal state at both ends.
2. Change one thing. Run both orders, for example A–B–B–A and B–A–A–B. Let a hot iPad cool before the next pair.
3. Measure ten minutes after login and ten more idle on the same desktop. Record which guest processes ran, host CPU seconds, energy and wakeups. Separate display sleep and full guest sleep from an idle desktop.
4. Repeat a fixed job. Check that the output, scroll distance and number of inputs match. Record total CPU and energy for the job, time to completion, median and 95th-percentile input delay, and how often the delay exceeded 250 ms.
5. On the iPad, measure battery change over a long enough unplugged session for the percentage to move several points. Check the first interaction after reading, switching apps and waking. An offscreen Metal submission only establishes when henge-ngx submitted the frame. Use presentation timestamps on a physical screen to measure the rest.

## Input priority on iPad

Typing, clicking and scrolling renew the same three-second CPU priority boost. Moving the pointer alone still uses a separate priority. The [M5 iPad test for #38](https://github.com/hartlco/henge-ngx/issues/38#issuecomment-7703139689) tried shorter holds for typing and scrolling. Battery savings varied with the workload, and the 95th-percentile delay from a key press to its visible result increased in all seven comparable pairs. We removed the battery option and kept the standard hold.

## A Mac using a whole core at idle

For [issue #62](https://github.com/hartlco/henge-ngx/issues/62), check for `ISR_EL1 spin` and high read rates for `S3_0_C12_C1_0`. The empty-poll count can be zero while a timer interrupt stays pending. Fixing interrupt delivery saved about one core when the lab reproduced the fault. Ordinary display wakes often showed no spin on either build. See the [measurements and iPad test procedure](idle-interrupts.md).

## What earlier tests ruled out

The figures below come from controlled Mac runs. Power is the host OS estimate for the henge-ngx process. It excludes the iPad display and other device costs. The linked local reports live under the ignored `build/ipad-efficiency` directory. The numbers here are sufficient to interpret the results without those files.

| Experiment | Measured result | Consequence |
|---|---|---|
| Four and six virtual CPUs | In four Sequoia boots on build 126, the settled language chooser used 1.10 and 1.09 CPU seconds per second respectively. Both submitted about 12 frames/s during wheel input. Interrupt counts varied. [CPU trials](../build/ipad-efficiency/macos-guest/cpus-results.json) | Choose CPU count for the workload. Fewer CPUs alone did not reliably reduce idle work. |
| Lower priority for all secondary CPUs | In 18 graphical trials, Default and Utility increased paired idle-and-scroll process power by 1.12% and 0.61%. Utility slowed a six-worker decode by 11.2% and used 4.4% more modeled energy. [Scheduling](../build/ipad-efficiency/secondary-qos/report.md) | Preserve foreground priority during work. Test any shorter boost with a fixed amount of work. |
| Skip quiet display interrupts | With the framebuffer cursor, the normal, half and quarter policies produced 54.8, 27.5 and 13.9 interrupts/s. Quiet CPU use stayed at 1.06–1.07 cores. The quarter policy reduced paired input frame rate by 27.2%. [Display measurements](../build/ipad-efficiency/quiet-display/report.md) | Keep the requested refresh cadence. Test an explicitly selected lower display mode separately. |
| Broad changes to translated register use | Reusing registers saved 19–21% CPU in two LZ4 cases. In six full Sequoia comparisons, modeled process power increased 0.3% and submissions per scroll burst rose 0.4%. [Decoder](../build/ipad-efficiency/copy-registers/report.md) and [full guest](../build/ipad-efficiency/progress.md) | Validate local speedups in a whole desktop workload before claiming a battery gain. |
| Disable Sequoia smart audio routing | Desktop CPU remained within 0.12–0.19 cores either way. Safari video could crash its media process with routing off. [Reason for retiring the setting](../tools/guest-audio-routing.sh) | Leave routing enabled. Restore it on a Mac still using the retired setting. |
| Read ahead at startup | Advising the first 64 MiB in 243 ranges took 2.47–2.52 seconds on USB. The chooser appeared after 91.45 seconds with advice and 89.18 seconds without it. Both pairs used more energy with advice. [Startup trials](../build/ipad-efficiency/storage-reads/hints.json) | Keep ordinary reads. Report storage type and measure any first-write penalty from cloning a disk separately. |
| Disable detailed engine counters | Across four boots at `9a54d5c`, disabling them brought the chooser up 2.3% and 3.9% earlier. Quiet power changed in opposite directions and one scroll run submitted six fewer frames. [Counter trials](../build/ipad-efficiency/branch-cost/engine-stats.json) | Keep diagnostics available for investigating actual stalls. |
| Extend secondary CPU polling from 10 to 100 ms | Early timeouts fell from 218–219/s to 13/s in two settled windows. Modeled power rose 2.1% and 2.2% and an 80 ms timer fired later. [Polling](../build/ipad-efficiency/parked-timers/comparison.json) and [timer checks](../build/ipad-efficiency/parked-timers/fixture-results.json) | Measure deadline handling separately from polling frequency. A lower wake count alone is insufficient. |

When opening a follow-up, link the earlier experiment, identify what has changed since that run and name the user-visible result that would justify shipping it.
