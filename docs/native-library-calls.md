# Native zlib calls from a macOS guest

[Issue #55](https://github.com/hartlco/henge-ngx/issues/55) asks whether a Mac
app can spend less time in translated library code. The bridge uses
Darwin's arm64 `uncompress` from the host's public zlib. It needs no guest
agent, modified app, library injection or copy of macOS code in henge-ngx.
Starting with build 235, the bridge is enabled by default. Set
`HV_NATIVE_CALLS=0` before starting a VM to disable it. On iPad, add
that line to `henge-env.txt` in henge-ngx's Documents folder. Remove the line
to restore the default. A faster decompressor helps only if the app
actually calls that function.

## What runs natively

| Guest | Build | Entry offset within the 16 KiB page |
| --- | --- | --- |
| macOS 15.6.1 | 24G90 | `0x34dc` |
| macOS 15.8.3 | 24H241 | `0x04dc` |

With `HV_NATIVE_CALLS=1`, the translator checks the user-mode block,
shared-cache address range, instruction prefix, offset and SHA-256 of
the **entire entry page**. The build numbers identify the measured
images. They are never used as a substitute for matching the code.
Ordinary code-page invalidation also retires the helper. An unknown
page, a debugger stop or a trace stays on the normal translation path.
There is no symbol lookup in the execution loop.

The helper accepts a destination, an aligned 64-bit length in memory,
a source and a compressed byte count in x0 through x3. Both the compressed
input and output capacity must be between 1 byte and 32 KiB. It requires
ordinary user RAM with 16 KiB pages. It checks read and write permissions,
rejects executable or translated output pages, and rejects overlapping
physical ranges, including aliases of the length word.

1. Copy the input to private storage while the MMU walk sequence protects
   the mappings from completed remote invalidations. Keep guest addresses
   only. Release the barrier before calling zlib.
2. Decompress into private storage. A size error, corrupt input or
   allocation failure leaves the guest untouched. The original guest
   function supplies its own error code, length and any partial output.
3. Recheck the entry, every translation and permission, the input bytes,
   the length and pending requests before writing the first output byte.
   Copy only the produced bytes, update the length, set x0 to `Z_OK` and
   resume at the guest link register. Preserve guest FP state. A refusal
   continues at the first instruction in the original block.

Nothing in the bridge survives the call or needs to be saved in a snapshot.
The barriers cover address translation. They do not serialize applications
racing to modify the same data. The helper does not emulate instruction
tracing, a guest allocator, stack growth or time spent inside the library.
It cannot accelerate streaming zlib, a bundled codec or a framework that
manages objects and callbacks. Image and color processing remain untouched.
The [vImage workload study](vimage-convert.md) measures where real Mac
frameworks use a converter and how calls differ from one task to another.
The [framework survey](frameworks.md) isolates a JPEG pixel mismatch
and checks Image I/O, Core ML, Vision, Accelerate and compression calls
in everyday tasks. The [streaming study](streaming-compression.md)
checks where ZIP spends time and tests a translator change for deflate.

## Reproduce the comparison

On an Apple silicon Mac, run the engine tests and build the client.

```sh
make test
make test-vm-lifecycle
make build/bench_native_calls
```

Copy `build/bench_native_calls` into the guest. The client links to the
guest's system zlib. `./bench_native_calls --identify` prints the guest
entry offset and page hash. Check those against `core/native_calls.c`.
A new digest requires separate ABI and behavior checks.

In a running Mac test VM, write `knob HV_NATIVE_CALLS 0` or
`knob HV_NATIVE_CALLS 1` to `HV_INPUT_FILE`. The iPad test harness takes
the same command through Autopilot. Each setting clears translated code,
even when repeating an arm. Use the order **off, on, on, off, on, off,
off, on**, let the guest settle after each switch and run the same client
in each arm. Setting the environment variable before boot also works.

```sh
time -p ./bench_native_calls 180 > trial.txt
```

Each operation gets one untimed warm-up round. The client reports elapsed
milliseconds for the stated number of passes and the nearest-rank p95
in microseconds per decode. The same deterministic input, unaligned buffers,
output comparisons and CRCs run in both arms. Truncated output and invalid
checksums must match the guest's partial results. The 64–256 KiB cases and
standalone CRC32 are controls. The round trip includes compression, which
always runs in the guest.

With engine stats enabled, look for `native uncompress`. A line counts
successful and attempted entries, output bytes, payload bytes copied
(including input copied for rejected calls), fallback reasons, total
helper time and time inside zlib. The difference includes validation,
allocation and copying. It excludes the generated register spills and
dispatcher return. A hash miss emits no helper and adds no call count.
If an enabled run records no calls, do not attribute any timing change
to the bridge.

## What the experiment found

### Choosing the operation and limit

A preliminary Mac-hosted experiment intercepted Adler-32 and CRC32.
Calling into the host for short checksums was slower than the translated
loops. henge-ngx leaves both on the normal path.

The first iPad build (234.55.1) allowed up to 128 KiB per buffer. It ran
eight alternating 26-second trials with the usual CPU scheduling. At
32 KiB the median of per-round p95 decode times fell from 69.8 to 32.7 µs.
At 64 KiB it rose from 138 to 191 µs, and at 128 KiB from 283 to 399 µs.
A request arriving during a native decode can force the same decode to
run again in the guest. The median number of complete benchmark invocations
per trial fell from 98.5 to 86.5. Short batches, frequent process launches
and changes in CPU scheduling make these exploratory results noisy.
They motivated the 32 KiB cap and a separate fixed-work test.

On a disposable macOS 15.6.1 guest (four CPUs, 4 GiB) with the final cap,
eight trials of three rounds each reduced the median sum of timed sections
from 122.5 to 100.7 ms. The median 32 KiB batch fell from 3.11 to 2.26 ms.
Both guest versions matched the expected contents, lengths, error behavior
and checksums.

### Capture One

On the M5, the first build was enabled during Capture One launch and a
pass through ten DNGs at 100% zoom. The automation checked each selection
and restored the initial photo and zoom. The native-call counters recorded
**zero** entries during the pass. A 36-second stack sample at 20 ms intervals
caught a vImage conversion and lookup table, with only one sample per
frame. That is insufficient to identify a bottleneck. A sample can miss
short calls and cannot count invocations. There is no evidence here of a
preview speedup. No photos were exported. Zen was absent from the tested
guest application folders. Export and browser profiles remain open.

### Fixed work on the M5 iPad Pro

The second build (234.55.2) used the final 32 KiB limit, a macOS 15.8.3
guest, six virtual CPUs, 8 GiB guest RAM and a 512 MiB JIT cache. It
used `HV_EFFICIENCY=off` for this launch to hold henge-ngx's scheduling policy
constant. Each arm ran a single 180-round job. The round trip now uses
32 KiB blocks. Compare arms within this build only. The first experiment
used different scheduling, job sizes and a different time budget.

**Median elapsed time fell 18.0%, from 6.125 to 5.025 seconds.** Every
enabled trial finished faster than every disabled trial. The mixed job
includes checksum and compression work, timing and verification. The
compression plus decompression section alone improved 4.4% (5.668 to
5.418 ms per 16 round trips). CRC32 stayed within 0.4%.

| Trial | Bridge | Elapsed (s) | Process CPU (s) | Estimated CPU energy (J) |
| ---: | :--- | ---: | ---: | ---: |
| 1 | Off | 6.38 | 11.72 | 60.9 |
| 2 | On | 5.03 | 9.96 | 40.5 |
| 3 | On | 5.02 | 8.79 | 36.7 |
| 4 | Off | 6.11 | 8.78 | 45.8 |
| 5 | On | 5.87 | 10.20 | 45.4 |
| 6 | Off | 6.14 | 8.53 | 45.7 |
| 7 | Off | 6.10 | 8.50 | 45.5 |
| 8 | On | 5.00 | 6.92 | 34.8 |

Elapsed time is the guest's wall clock for the job. CPU and energy are
henge-ngx process deltas across two consecutive performance-log intervals
covering one job each (20.4–20.7 seconds including idle time, polling and
other guest activity). Median CPU time rose from 8.65 to 9.38 seconds.
Median estimated process CPU energy fell from 45.73 to 38.62 J. The
ranges overlap, and these counters do not measure screen or battery
energy. Thermal status stayed normal. The highest sampled process
physical footprint was 1600.6 MiB off and 1604.5 MiB on. The roughly
31-second sampling interval can miss transient peaks.

For each size, take the median across 180 rounds per trial, then the
median of four trials per arm. The p95 columns summarize individual
decode latency within a round. They do not measure user input latency.

| Output | Passes | Batch off (ms) | Batch on (ms) | p95 off (µs) | p95 on (µs) |
| --- | ---: | ---: | ---: | ---: | ---: |
| 256 B | 2048 | 3.136 | 2.255 | 1.54 | 1.12 |
| 1 KiB | 2048 | 4.760 | 3.233 | 2.33 | 1.58 |
| 4 KiB | 512 | 5.135 | 3.478 | 10.19 | 6.85 |
| 16 KiB | 128 | 3.200 | 2.260 | 27.18 | 17.56 |
| 32 KiB | 64 | 2.677 | 1.943 | 44.76 | 32.46 |
| 64 KiB | 32 | 2.650 | 2.643 | 89.57 | 89.64 |
| 128 KiB | 16 | 2.777 | 2.769 | 184.08 | 183.20 |
| 256 KiB | 8 | 2.737 | 2.731 | 352.94 | 350.62 |

The smallest measured size, 256 bytes, already benefited. There is no
measurement below it. The bridge handled 3,479,120 of 3,527,424 calls
across the enabled arms. The rest were 40,584 out-of-range calls, 7,680
interruptions and 40 deliberately induced zlib errors. No mapping failed
in this workload. The helper wrote 6.76 GB of output and copied 9.70 GB
of payload in total. Of 9.496 seconds in the helper, 8.713 seconds were
in host zlib. The remainder averaged 222 ns per attempted entry.

The engine tests exercise unmapped and read-only pages, physical aliases,
a changed input or length, pending interrupts, a remote TLB invalidation
and a remap between snapshot and commit. They also check floating-point
state and a second invocation after a destination remap. The lifecycle
suite covers pause and resume with the setting enabled. It does not force
a pause mid-decode.

The default covers only the two verified zlib pages and bounded buffers.
Further work should measure user-visible latency and energy with normal
CPU scheduling in an application that reaches the helper. Image operations
need separate pixel and color checks before any substitution.
