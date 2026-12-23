# Where macOS uses vImage conversion

The [native library investigation](https://github.com/hartlco/henge-ngx/issues/55)
started with zlib. For Accelerate, the most useful next test is a document
with color images. In the PDF workload the converter appeared frequently
in the sampled stacks, and the same inputs also exercised the integer
lookup from the earlier experiment.

The observer in this branch is off by default. It leaves every conversion
in macOS. A guest `vImageConverterRef` can describe different color spaces,
alpha conventions, transforms and plane arrangements for the same buffer
sizes. Forwarding that pointer to iPadOS would be invalid. Dimensions alone
cannot identify a color transform. Build 235 on Frontpage is unchanged.

## Everyday tasks

We ran two passes in each of two logged-in macOS guests. The M5 iPad Pro
ran 15.8.3 (24H241) with six virtual CPUs, 8 GiB and henge-ngx's normal
scheduling. A disposable Mac-hosted guest ran 15.6.1 (24G90) with four
virtual CPUs and 4 GiB. The tests used the same deterministic inputs,
including twelve 1,536 × 1,024 JPEGs alternating between sRGB and Display P3.
The runs used real frameworks and utilities with generated content. The
WebKit test used a local page and an ephemeral data store, so network
latency, extensions and browser history played no role.

The table counts entries to `vImageConvert_AnyToAny` after removing
scratch-size queries. These are attempts, including calls whose result
is unknown. Neither column measures time saved. The two passes on each
machine agreed on every task's call count.

| Work per pass | M5 iPad | Mac host |
| --- | ---: | ---: |
| Decode the article, scroll to 12 images and take 4 WebKit snapshots | 22,563 | 22,666 |
| Search a 12-page PDF, render every thumbnail and 6 zoomed pages | 18,469 | 18,469 |
| Resize 12 JPEGs to 768 × 512 and match to sRGB with `sips` | 12,300 | 12,300 |
| Generate 12 Quick Look thumbnails at 256 pixels | 5,142 | 5,142 |
| Replace 20 words and scroll in a live AppKit text view | 16 | 15 |
| Create, extract and compare a ZIP archive with `ditto` | 0 | 0 |

On the iPad's second pass, all 22,563 WebKit, 18,469 PDF and 12,300 export
calls described single output rows. Of those, 22,544, 18,432 and 12,288
respectively exceeded 512 pixels. Quick Look behaved differently, with
5,130 small rows and 12 larger images. In a separate Capture One run on
the iPad, the process made 11,258 non-query calls during launch and 4,506
in the interval covering 20 preview switches and closing the app. All were
single rows of at most 512 pixels. The selected photo and zoom were restored.

The [counters for both passes](vimage-convert.csv) separate activity by
guest process. This matters when desktop services run at the same time.
The first Mac-hosted ZIP interval included 6,212 entries from other
processes. A five-second idle interval saw 324 non-query entries on that
guest and zero on the iPad.

### Checks and limits

- Each control pass made 24 explicit conversions and three size queries.
  The byte check verified an opaque RGBA to BGRA swap at three sizes.
  The observer counted every entry. On the first M5 pass the observer
  could not classify eight control descriptors and 2,047 PDF descriptors.
  The second pass classified every descriptor. The shape figures above
  use that pass. Unreadable descriptors are kept in the counts.
- The reader records only the first source and destination planes. It
  groups destination areas into 1–512, 513–16,384 and larger pixel counts.
  It does not read pixel data, follow the converter or write guest memory.
  A pending or partial call can still show up at entry. The counters have
  no return status or per-call timer.
- Two additional iPad passes with the observer off completed all checks.
  The PDF task took 2.11 and 0.33 seconds. The web task took 13.77 and
  13.18 seconds, including app startup, the scripted waits and snapshots.
  Caches and scheduling make two passes inadequate for a speed claim.
- In four separate iPad runs per task, guest `sample` at 3 ms recorded
  34–39 stack hits on the converter per PDF run, 6–15 per export and 2–4
  per Quick Look run. The PDF traces also included 11–17 hits per run
  on `vImageLookupTable_Planar8toPlanar16`. These counts can overlap
  across frames and threads. They do not measure a percentage of CPU
  time. The WebKit content processes were counted but were not sampled.

## Did the earlier native lookup help?

No consistent end-to-end benefit showed up. This follow-up tested the
**lookup** from `perf/55-vimage-lookup` (9d7adc4), which can run inside
the conversion path. The higher-level converter remained in macOS.
The comparison ran on the disposable Mac-hosted guest only.

| Median time per task | Guest lookup | Native lookup enabled |
| --- | ---: | ---: |
| PDF search, thumbnails and zoom | 377.7 ms | 388.8 ms |
| Export 12 JPEGs | 355 ms | 455 ms |
| Export process CPU time | 305 ms | 315 ms |

We set `HV_EFFICIENCY=off`, used the order **off, on, on, off, on,
off, off, on** in a single boot, cleared translations at each switch
and waited five seconds. Each trial discarded the first PDF and export
pair, then timed three pairs. The table gives the median of four trial
medians per setting. The PDF timer covered the client task. The export
timer covered the whole `sips` process and reported hundredths of a
second. The [individual measurements](vimage-lookup-daily.csv) show wide
variation. Trial medians for export ranged from 330 to 1,240 ms.
Every export reported that it could not find `AppleM2ScalerCSCDriver`
in the VM. All finished successfully, including the warm-ups.

After each trial the client rendered the 18 PDF images again, decoded
the 12 JPEGs from the last batch, normalized the images to sRGB RGBA
and hashed the pixels. All 30 hashes matched the first trial in every
comparison. Across enabled intervals, including warm-ups, validation and
any background work, 2,837,565 of 3,058,272 lookup attempts ran natively.
Mapping checks rejected 212,836 calls and interrupts rejected 7,871.
Of 1.285 seconds inside the helper, 0.261 seconds were in the library.

Keep the lookup disabled. The [row reuse experiment](vimage-rows.md)
checked converter creation and consecutive rows on both machines. In
PDFKit and WebKit on the iPad, matching calls reused the input address.
Each call still has to finish before the caller can refill its buffer.

## Reproduce the study

Build the client on Apple silicon and copy it and the shell script to
the guest. Name the executable `daily` for the process grouping below.

```sh
make build/bench_daily
make test
HV_PROFILE_VIMAGE=1 make test-vm-lifecycle
```

In the guest, `./daily --identify` prints each observed function's
16 KiB entry-page hash and offset. Both measured images have offset
`0x08b8` for `vImageConvert_AnyToAny` and distinct hashes. See
`core/native_calls.c`. An unknown page stays uninstrumented.
Run `HENGE_DAILY_ROUNDS=2 bash bench_daily.sh ./daily` in a graphical
session for the checks and timings without counters.

For counting, set the following on the host before VM startup.

```sh
export HV_PROFILE_VIMAGE=1
export HV_VIMAGE_PROCS='daily,com.apple.WebKit,QuickLook,quicklook,com.apple.quicklook,qlmanage,sips,ditto,Capture One,WindowServer,Finder,Preview'
```

The reporter expects this order. The first matching process-name prefix
wins. This uses henge-ngx's existing best-effort XNU process attribution.
Group zero includes the whole guest. Groups 1–12 are optional. Missing
process names contribute to the global unknown count. The counter lines
contain group numbers and aggregate counts only. The separate
[format samples](vimage-rows.md#what-we-know-about-the-formats) record
pixel layouts for the selected groups.

On the Mac host, start henge-ngx with a shared directory, an existing
`HV_INPUT_FILE` and stderr redirected to a fresh log. For a VM using
`--share "$SHARE"`, run this in another host terminal.

```sh
HENGE_DAILY_ROUNDS=2 bash tests/bench_daily_sync.sh profile "$SHARE" "$HV_INPUT_FILE" guest.log
```

In the guest shell, run the session export command printed by the host.
Copy the synchronization script into the guest next to the suite.

```sh
chmod +x daily bench_daily_sync.sh
export HENGE_DAILY_MARK="$PWD/bench_daily_sync.sh"
HENGE_DAILY_ROUNDS=2 bash bench_daily.sh ./daily
```

The callback signals the host over the guest's shared drive. Before
each task and once at the end, the host sends `knob HV_VIMAGE_MARK N`
and acknowledges the new `vImage mark N` line. The iPad test used
Autopilot for the same handshake. A marker reads cumulative counters
and keeps translations warm. Switching profiling itself with
`knob HV_PROFILE_VIMAGE 0` or `1` clears translated code.

On the host, extract one CSV per run. Check the control before
interpreting zeros in other tasks.

```sh
python3 tests/report_vimage.py guest.log --rounds 2
```

For the lookup comparison, keep the same guest client and scripts, but
run the host engine from 9d7adc4. Use `lookup` in place of `profile`
in the host synchronization command. Set the new session value in the
guest and run the following there.

```sh
export HENGE_DAILY_SWITCH="$PWD/bench_daily_sync.sh"
bash bench_daily_lookup.sh ./daily
```
