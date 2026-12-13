# Which JIT lookups matter during a Safari scroll?

[Issue #53](https://github.com/hartlco/Henge/issues/53) proposes sharing a checked host address between iterations of a short read-only loop. **Measure ordinary address calculations first.** In one M4 lab run, only 20 of 12,928 busy vCPU samples (0.15%) landed on user-mode lookups inside such loops. Just one of the 20 came from Safari or WebKit.

## Where the samples landed

Across all guest processes and privilege levels, 1,896 samples (14.67% of busy samples) landed on one of the three lookup loads. Of the 1,253 user-mode hits, 953 loaded the adjustment that turns a guest address into a host address. The remaining 218 checked read permissions and 82 checked write permissions. A sample at an instruction cannot tell us how much time an optimization would save.

The table covers user mode. Single, grouped and fallback divide the lookup samples by the path the translator emitted. The loop columns count subsets of those same samples. The last column is a subset of the previous one.

| Process | JIT samples | Lookup samples | Single | Grouped | Fallback | In loop | Read-only loop |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| All processes | 5,719 | 1,253 | 1,118 | 132 | 3 | 111 | 20 |
| softwareupdated | 1,617 | 452 | 412 | 40 | 0 | 55 | 12 |
| WindowServer | 1,530 | 325 | 284 | 39 | 2 | 8 | 2 |
| WebKit web content | 498 | 62 | 54 | 8 | 0 | 3 | 0 |
| Safari | 439 | 58 | 53 | 5 | 0 | 1 | 1 |
| WebKit GPU | 31 | 3 | 2 | 1 | 0 | 0 | 0 |
| WebKit networking | 2 | 0 | 0 | 0 | 0 | 0 | 0 |

Background activity matters here. The software update daemon accounted for 452 user-mode lookups, compared with 123 across Safari and WebKit combined. Among those 123 browser samples, 109 were single checks and 83 were address-adjustment loads. The next measurement should separate the active app, WindowServer and background work, and check how often the same page can safely be reused across ordinary accesses.

## Method and limits

A local instrumented engine based on [7693b19](https://github.com/hartlco/Henge/commit/7693b193984b591a21fdb94c06c9216dde7d936d) ran a copy of macOS 15.6.1 (24G90) on an M4 Mac. The guest used four vCPUs, 4 GiB RAM, a 512 MiB JIT, grouped memory operations, superblocks and the iOS renderer offscreen at 1920 × 1320, 60 Hz. Safari scrolled a local article by five CSS pixels per animation callback for 1,800 callbacks, advancing 9,000 pixels in 30.133 seconds.

The analysis used four complete five-second intervals inside the scroll, estimated from the callback duration and the time the host received the result, with a one-second margin at both ends. The read-only loop counts were 5, 4, 5 and 6. The sampler attributed 8,969 busy samples to JIT code and 3,416 to host code. The other 543 samples stayed in the denominator after a failed thread-state query or a possible change in guest context or code generation. The engine evicted three code cache segments in the selected intervals.

The lab marked the tag and address-adjustment loads when [placing translated blocks](../core/translate.c). Each marker recorded the privilege level and whether the check covered a single access, a group or the plain copy used when a group fails. The [CPU activity sampler](../core/machine.c) read the running thread’s program counter about every fourth active tick alongside its guest process name. Names can be truncated and multiple processes with the same name are combined.

A loop here requires a conditional backward branch within the same translated block. The read-only subset allows ordinary single or paired loads, arithmetic, PC-relative instructions and prefetches. It excludes stores, ordered and atomic accesses, unprivileged loads and intervening branches. A site can be sampled even when the branch falls through. The test cannot prove a second iteration or reuse of the same 16 KiB page. Loops spanning blocks can be missed.

Marker checks passed for ten cases under both TLB layouts. The instrumented JIT, memory and MMU suites reported zero failures. The lab adds one byte per JIT word and samples running threads, so its elapsed time and memory use are unsuitable for comparing performance or battery cost. The instrumentation only ran in the local test executable. The iPad engine is unchanged.

## How this relates to the iPad stalls

The three longest recorded scroll gaps in build 222 on iPad were 242, 200 and 158 ms. The corresponding segment evictions took 2.2, 2.3 and 2.3 ms. Translation work amounted to 114.8, 73.1 and 51.5 ms across vCPUs. This counter can overlap other work. The last native stats interval showed 312 cumulative segment evictions and zero full flushes. The [repeat-translation counters](../core/dispatch.c) reset on each eviction, so the existing logs cannot identify the share of blocks rebuilt because of eviction.

On the M5, measure Safari, Zen and an editor separately and count same-page reuse before prototyping a loop optimization. Track translations across segment reuse separately to distinguish first-time translation from rebuilding recently evicted code.
