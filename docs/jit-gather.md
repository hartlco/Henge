# Sharing a page check within one color conversion row

[Issue 55](https://github.com/hartlco/henge-ngx/issues/55) started with a
question about moving Mac library calls to iPadOS. In the [row
study](vimage-rows.md), the caller often refilled the same input buffer
after each synchronous return. That rules out combining successive rows.
This experiment speeds up execution **inside** a row. The guest still
owns the converter, profile, pixels, scratch storage and return value.

## What changed

Sampling the RGB24 to BGRA8 conversion in a disposable guest found
several reads from the same table between short sequences of masks and
bit extracts. The arithmetic already executes as Arm instructions. Each
indexed read normally translates its guest address separately.

With `HV_GROUPS=1 HV_JIT_GATHER=1`, the [translator](../core/translate.c)
can check a 512-byte range once and use the resulting host base for
multiple 16-bit reads. No guest library addresses or symbols are needed.
Starting with iPad build 238, both are on by default. To compare, shut
down the virtual Mac, put `HV_JIT_GATHER=0` on its own line in
**Files → On My iPad → henge-ngx → henge-env.txt**, and start the Mac.
Remove that line and restart the Mac to restore the default. The Mac
command-line host still requires both settings to opt in.

* Each unsigned halfword load has an X-register index. The last writer
  must prove a value from 0 to 255 via a mask or a non-wrapping extract
  of up to eight bits. A mask of 510 also works for an unscaled byte
  offset. The highest byte read is at offset 511. A full 16-bit index
  still goes through ordinary translation.
* The proof looks back at most eight instructions. At least two reads
  must share an unchanged base. Only register-safe bitfield and mask
  instructions can separate them while the host base is live in x6.
  The optimization is limited to ordinary user blocks. It skips tracing,
  watchpoints, forced slow memory and alternative scratch allocation.
* The first read checks that the current readable TLB entry covers the
  range in one guest page. On failure the ordinary translation runs the
  original instructions in order. Checking the range does not fetch any
  table contents. Only actual accesses can fault. The optimized path
  keeps each load, index, shift, destination and program order.

[Assembly fixtures](../tests/stream_programs.S) and [host tests](../tests/test_stream.c)
compare memory and registers against native execution. Cases include
every byte value, unaligned bases, output overlapping the input, reversed
backing pages, a partially unmapped table with valid indices, and a final
fault with the preceding register writes intact. Negative tests cover
wider indices, modified registers, reserved scratch registers, disabled
groups and debugging modes.

## Everyday workloads

**The M5 PDF task took about 24 ms less.** All eight adjacent pairs
on each host favored the new path for the PDF and both color conversions.
The [trial data](jit-gather.csv) include two passes of eight trials per
host. Times below are medians across the eight trials for each setting,
in milliseconds. Change is the ratio of the two medians minus one.

| Workload | M5 off | M5 on | Change | Mac off | Mac on | Change |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| PDF search, thumbnails and zoom | 334.59 | 311.00 | −7.1% | 363.43 | 325.41 | −10.5% |
| WebKit article | 13,533 | 13,450 | −0.6% | 13,912 | 13,230 | −4.9% |
| RGB24 to BGRA8, P3 to sRGB | 6.733 | 5.504 | −18.2% | 7.535 | 6.132 | −18.6% |
| BGRA8 to BGRA8, P3 to sRGB | 8.142 | 6.885 | −15.4% | 9.063 | 7.599 | −16.1% |
| Pack channels in sRGB | 0.344 | 0.342 | −0.6% | 0.434 | 0.404 | −7.0% |

On the iPad the PDF time fell 8.6% on the first pass and 5.6% when
we reversed the order. The Mac-hosted PDF reductions were 10.5% and
9.4%. All six row references and 22 rendered images matched within
each pass on both hosts.

The WebKit result is sensitive to startup costs. The first Mac-hosted
trial took 25.2 seconds. With WebKit warmed and the order reversed, the
median of the four adjacent percentage changes was only −0.5% on Mac
and −0.6% on iPad. Packing won four of eight Mac pairs and five of eight
iPad pairs. Neither result supports a general browsing or packing claim.

These initial workloads used generated content. They did not measure
Capture One, subjective scrolling smoothness, battery life or sustained
performance.

## Retest with the build 237 defaults

The M5 ran the published 237 app and its macOS 15.8.3 guest. Both
indexed SIMD and JPEG byte reads stayed on. Only `HV_JIT_GATHER` varied.
We used the paired order below and its reverse in one boot, with a
five-second pause after each acknowledged change. Each trial primed
PDFKit, timed three batches and ran the AppKit text client once.
The [timings](color-daily.csv) include all trials, including slow
exports and a 2.74 s text run with the option enabled.

| Guest task | Off (ms) | On (ms) | Faster pairs |
| --- | ---: | ---: | ---: |
| Search, zoom and render the illustrated PDF | 336.20 | 311.90 | 8/8 |
| Extract text and render six pages of the Mac's license PDF | 125.68 | 124.85 | 5/8 |
| Quick Look thumbnails of 12 JPEGs | 242.50 | 236.50 | 5/8 |
| Resize and convert 12 JPEGs to sRGB with sips | 297.50 | 289.50 | 7/8 |
| Edit and scroll text | 1,194.28 | 1,190.57 | 3/8 |

These are medians of the trial medians. The illustrated PDF took 7.2%
less time. The smaller changes are less conclusive. After each trial,
all 48 normalized pixel hashes matched the first trial in that pass
(18 illustrated PDF renders, six license pages, 12 exports and 12
thumbnails). Quick Look and sips measurements include process launch.
The commands exercise system services and libraries without timing the
Finder or Preview user interfaces.

Thermal status stayed normal. The highest sampled translation cache
occupancy was 282 MiB off and 338 MiB on, within the 512 MiB limit.
The eviction counter stayed at 60 and there were no full cache flushes.
Each switch clears translations, so these short tests cannot predict
cache pressure during a long uninterrupted session.

### Does editing get slower?

One text run took twice as long as usual. We repeated the test with
[per-edit timing](color-edits.csv) in four passes. Each trial primed the
client, then ran four batches of 20 edits in a fresh process. Times cover
the search, insertion, scroll and synchronous AppKit display. They exclude
the 40 ms wait between edits and do not measure display scanout.

| Input during the trial | Off, median / p95 (ms) | On, median / p95 (ms) |
| --- | ---: | ---: |
| No keyboard events | 23.53 / 33.02 | 24.22 / 34.72 |
| Regular keyboard events | 6.82 / 9.38 | 6.78 / 9.27 |

Each cell summarizes 640 edits, including the first layout in each window.
Both conditions used the paired order and its reverse. Without keyboard
events, henge-ngx switched CPU scheduling classes at different times in
different trials. Median total process time, including pacing, was 5.19 s
off and 6.98 s on. This remains a concern for automated workloads.

To keep henge-ngx in the interactive scheduling class, the controller pressed
and released Control at the start of the warm-up and four more times at
1.5 s intervals. Median total time was 4.11 s off and 4.10 s on. Each
setting had eight edits over 25 ms. In a separate instrumented Mac guest,
two text runs each accounted for 3,072 fast reads across the VM. The
illustrated PDF interval accounted for 84,934,596. These counts do not
isolate scheduling from translation costs.

## Where the code runs

A separate instrumented Mac-hosted guest recorded cumulative counts at
task boundaries. Diagnostic code counted entries into a group, successful
range checks and individual fast loads. It was absent from both timing
builds. The [two passes](jit-gather-counts.csv) count the whole guest
between markers, including any background work. They indicate coverage,
not the fraction of total time spent in a function.

| Interval | Group attempts per pass | Fast reads, pass 1 | Fast reads, pass 2 |
| --- | ---: | ---: | ---: |
| Idle, five seconds | 0 | 0 | 0 |
| RGBA to BGRA control | 0 | 0 | 0 |
| Row benchmark, all modes and sizes | 85,139,886 | 340,559,472 | 340,559,352 |
| PDF search, thumbnails and zoom | 21,233,664 | 84,934,576 | 84,934,644 |
| Local WebKit article | 2,437,824 | 9,751,296 | 9,751,296 |
| Resize and convert 12 JPEGs with sips | 7,077,888 | 28,311,548 | 28,311,540 |

The export interval establishes that the optimization runs there. We
did not measure an export speedup. The control swaps channels without
a color space conversion.

## Measurement method

The paired M5 iPad Pro ran test build 235.55.7 with its existing macOS
15.8.3 guest, six virtual CPUs and 8 GiB. Both passes used the same boot.
The Mac host ran a fresh disposable macOS 15.6.1 guest for each pass,
with four virtual CPUs, 4 GiB and `HV_EFFICIENCY=off`. Each pass compares
settings within one boot. Leave the vImage observer disabled for timing.

The first pass uses off/on, on/off, on/off, off/on. The second reverses
each pair and opens the WebKit article once before the first trial. Each
switch asks the host to flush translated code, even when the value
repeats. After acknowledgement and a five-second settling period, each
trial warms the PDF and row workloads once.

* The [row test](../tests/bench_vimage_rows.c) measures 1,024 separate
  calls for a 1,536 × 1,024 image. Each trial reports the median of
  eight such sweeps per layout. Other batch sizes run as controls.
  All modes must match the single-row output, including padding.
* [PDFKit](../tests/bench_daily.m) finds text on 12 generated pages,
  renders 12 thumbnails and zooms six pages. Each trial uses the median
  of three timed runs. A separate render hashes all 18 images.
* WKWebView opens a local article in an ephemeral store, decodes 12
  JPEGs, scrolls to each and takes four snapshots. One timed run includes
  app setup, process startup, waiting for the UI and the snapshots. Hashing
  follows the timer and excludes 5% on each side for transient scrollbars.
  This measures a scripted task, not frame rate or network performance.

Each pass compares six row references and 22 rendered images per trial
against its first trial via SHA-256. The reference setting changes between
passes. No cross-version pixel equivalence is assumed.

## Reproduce

Run `make build/bench_daily build/bench_vimage_rows`. Boot a desktop
guest with `HV_GROUPS=1`, a shared directory, an existing `HV_INPUT_FILE`
and a fresh stderr log. On the Mac host, start one controller per pass.

```sh
bash tests/bench_daily_sync.sh jit "$SHARE" "$HV_INPUT_FILE" guest.log
```

Copy the two binaries and both shell scripts into a directory in the
guest. Run the session export command printed by the controller. For the
second pass start a new controller and use its new session export.

```sh
chmod +x bench_daily bench_vimage_rows bench_daily_sync.sh
export HENGE_DAILY_SWITCH="$PWD/bench_daily_sync.sh"
bash bench_daily_jit.sh ./bench_daily ./bench_vimage_rows > first.log
# After switching to the new controller session
HENGE_DAILY_REVERSE=1 bash bench_daily_jit.sh ./bench_daily ./bench_vimage_rows > reverse.log
```

For the iPad runs a device-side controller relayed the same requests
and checked henge-ngx's acknowledgement for each value. To generate a CSV
from the two guest logs, run the following on the host. Repeat
`--guest` for additional pairs of logs.

```sh
python3 tests/report_jit.py --guest Mac first.log reverse.log > trials.csv
```

To repeat the build 237 comparison, use the same controller in `jit`
mode with `HV_JIT_REFILL=1` and `HV_INDEXED_STREAMS=1`. Copy
`bench_color_daily.sh` and `bench_text_steps.sh` alongside the daily
client. Use a fresh session for each invocation. The licensed document
stays on the guest. If the English license is absent, set
`HENGE_DAILY_PDF` to a local PDF with six or more pages of text.

```sh
bash bench_color_daily.sh ./bench_daily > first-color.log
HENGE_DAILY_REVERSE=1 bash bench_color_daily.sh ./bench_daily > reverse-color.log
bash bench_text_steps.sh ./bench_daily > edits.log
HENGE_DAILY_REVERSE=1 bash bench_text_steps.sh ./bench_daily > edits-reverse.log
```

On the host, run the following command to verify the two passes and
write the individual timings.

```sh
python3 tests/report_color.py first-color.log reverse-color.log > color-daily.csv
```
