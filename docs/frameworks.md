# Which Mac library calls would be worth moving to iPadOS?

See [JPEG, channel permutations and reading text](image-paths.md) for
the implementation and guest benchmarks that followed this survey.

For [issue 55](https://github.com/hartlco/Henge/issues/55), **start with
an explicit, reusable operation**. For documents, try recognizing text on
a page through Henge Helper. For photos, measure a cache of the existing
[shared previews](shared-image-previews.md). Both choices let the caller
request a host result. A guest app doing color-critical work still gets
its own decoder and color management.

For transparent acceleration in unmodified apps, the strongest new lead
is **the guest's JPEG decoder**. Profile its hot loops in the JIT. For
PDFs the [bounded table reads](jit-gather.md) already have an end-to-end
win on the M5. This survey adds benchmarks only. It changes no VM or
release settings.

## Where the time went

The same arm64 client ran natively on an M4 Mac with macOS 27.2 and in
a disposable Henge guest with macOS 15.6.1 (24G90), four virtual CPUs
and 4 GiB. Native zlib was on, JIT gather was off and the Mac host used
`HV_EFFICIENCY=off`. The table gives warm medians in milliseconds. These
are **separate executions** on different OS versions. The gaps include
differences in frameworks, hardware access, scheduling and translation.
They exclude the cost of a new bridge. They cannot establish an iPad
speedup. [Individual timings](frameworks-timings.csv) include every
measured round.

| Task | Guest | Native Mac | Rounds |
| --- | ---: | ---: | ---: |
| Accurate text recognition on one page | 376.13 | 66.56 | 5 |
| Fast text recognition on the same page | 108.96 | 22.20 | 5 |
| JPEG to 1,280-pixel thumbnail and draw | 127.02 | 32.51 | 7 |
| Full 12 MP decode, adjust, resize and JPEG encode | 183.98 | 62.40 | 7 |
| One Core ML prediction, CPU only | 1.91 | 0.22 | 15 |
| One Core ML prediction, automatic compute selection | 1.91 | 0.26 | 15 |

### Image I/O and Core Graphics

The original 4,000 × 3,000 JPEG produced the original native preview
CRC32 `213b3ef3` and guest preview CRC32 `0c13f1d7`. In the default path
opening the image took 0.35 ms in the guest. The first draw into an
sRGB RGBA bitmap took 147.89 ms because decoding can be deferred.
Forcing eager decode shifted the time to image creation (119.32 ms),
with 36.10 ms in the draw. The two modes produced different pixels even
on the same OS. Switching to eager decoding is not a fidelity fix.

To find the first difference we read the image provider on a separate
invocation before drawing. Both systems supplied packed 8-bit RGB with
an unused fourth byte. We stripped that byte and compared all 36 million
RGB values. We also passed the same native intermediate buffers to each
downstream stage in both systems.

| Comparison | Different bytes | Largest absolute difference |
| --- | ---: | ---: |
| Default JPEG provider before the draw | 18,234,278 | 5 |
| Eager JPEG provider before the draw | 4,696,626 | 3 |
| Default draw, 48 MB | 18,234,278 | 5 |
| Adjust identical RGBA input | 0 | 0 |
| Scale identical adjusted input with vImage | 0 | 0 |
| Preview after each system decoded its own input | 1,848,461 | 3 |
| Image I/O thumbnail at the same target size | 2,917,425 | 10 |
| Encode identical preview pixels to JPEG | 0 of 389,588 | 0 |

The mismatch is present **before adjustment and resizing**. This narrows
the boundary to Image I/O's decoded representation. It does not isolate
the JPEG transform, chroma reconstruction or color handling inside it.
A byte match on one scale and encode cannot establish compatibility for
other inputs, profiles, alpha layouts, flags or encoders. Scale took
23.22 ms guest versus 8.27 ms native, and encode took 9.77 versus 5.70 ms.
A host scale would have to move or map a 48 MB source and a 4.9 MB
destination. The everyday tasks below did not call this ARGB scaler.

The earlier M5 Quick Look traces also caught
`CGImageSourceCreateThumbnailAtIndex` in all four sampled runs. Henge
already uses iPadOS Image I/O for [explicit preview requests](../host/preview.m).
Before caching, measure how often a user reopens the same files. Key
entries by source identity, revision and rendering options. Recheck
orientation, color and invalidation on file replacement.

### Vision and Core ML

The OCR task draws eight distinct English lines on a 1,200 × 800 page.
Both modes recognized all eight lines exactly in every measured round on
both systems. A first accurate request took 5.8 s in the guest and 28.5 s
on the native Mac. The experiment did not isolate that startup delay.
For a real workflow, time the first page and a multi-page batch including
transfer and text results. Test photographed pages, columns, different
languages and confidence scores before assuming equivalent output.

The controlled Core ML task is a generated three-convolution image filter
with 3 × 128 × 128 float input and output. Both sides loaded the same
compiled package. We timed synchronous prediction, excluding model
loading, input creation and result checks. All 49,152 outputs were finite.
Compared with the native Mac, the maximum absolute difference was
`1.79e-7` with CPU-only execution and `7.32e-4` with all compute units
allowed. Peak output magnitude was about 0.275. Automatic selection does
not prove a specific accelerator ran. The observed outputs are stable
within each mode, but a general bridge cannot choose a tolerance for
the application.

## What real workloads called

In a separate instrumented guest, two passes of the
[everyday suite](vimage-convert.md) produced these application counts per
pass. The probe counted entries, including nested calls and queries. A
call count does not measure CPU time. The PDF and web intervals exercised
the system frameworks used by those tasks. No Capture One export or Zen
session was involved.

| Task | Calls in one pass | Implication |
| --- | --- | --- |
| AppKit editing and scrolling | 603 Compression stream calls, 5 one-shot decodes | Check stream costs before targeting one-shot decompression. |
| Create, extract and verify ZIP | 67 deflates and 78 inflates | A one-shot zlib helper will miss this workload. |
| 12 Quick Look thumbnails | 12 Image I/O thumbnails, 3,072 ARGB permutations, 2,103 deflates | The permutation calls each produced a single row averaging 384 pixels. |
| 12 PDF thumbnails and six zooms | 18 image draws, 5,460 permutations, 8,849 inflates | The permutations covered about 33 million output pixels in total. |
| WebKit article | 12 Image I/O thumbnails, 12,435 permutations, 797 Compression stream calls | Many short operations run within image rendering. |
| 12 sips exports | 12 Image I/O image creations and 12 destination finalizations | No calls to the ticket's ARGB scale, permute or vDSP multiply-add entries. |

**Core ML and OCR.** The test model hit the public
`MLModel.predictionFromFeatures:error:` method all 16 times in each mode
and pass. We saw zero entries to the seven monitored prediction methods
in the everyday tasks and both Vision OCR modes. Accurate OCR did load
a model. Across six requests it reached `BNNSFilterApplyBatch` 12,642
times, versus 960 for fast OCR. A public prediction hook would miss these
observed paths. This cannot rule out other model APIs, internal calls or
specialized applications.

**Accelerate.** The same six accurate requests made 50,496
`vDSP_vsmsa` calls, averaging 128 elements. For 128 elements the
[hot buffer test](frameworks-small-calls.csv) took about 19 ns in the
guest and 6 ns natively. Multiplying 8,416 calls per page by 19 ns gives
roughly 0.16 ms per page. This is a scale estimate using contiguous,
cache-hot inputs. It excludes validation, copying, cache misses and
dispatch. Per-call bridging looks unlikely to help. The PDF workload
merits a closer look at *larger* permutations. It had 1,758 non-query
calls in the 4,097–32,768 pixel bucket and 36 above it, without counting
any unclassified calls. Test the JIT first to avoid copying both planes.

**Compression.** The ZIP client made no observed `uncompress` or
one-shot Compression calls. Test guest deflate loops against larger
mixed archives before considering a stateful bridge. Streaming requires
preserving dictionaries, stream pointers, allocators, partial errors
and VM save/restore behavior across calls.

### What the counters cover

* A temporary Mac diagnostic build counted 61 public C and Objective-C
  entry points from the disposable guest's loaded system libraries.
  The probe ran at translated user block entry. It recorded aggregate
  counts and sizes, leaving the original call in place. Process-name
  prefixes selected the daily client, WebKit workers, Quick Look, sips,
  ditto and the test clients. Each pass included a five-second idle
  interval and an explicit control. All 11 expected calls per selected
  Accelerate, Compression and zlib control were seen.
* [Application counts](frameworks-calls.csv) use the relevant client
  group for each task. The unassigned column counts unresolved processes
  across the whole interval. [Sizes](frameworks-sizes.csv) count output
  pixels for vImage, elements for vDSP, input bytes for one-shot decodes
  and available input bytes for zlib streams. Repeated stream calls can
  count the same bytes more than once. Two WebKit passes missed 833 and
  1,831 permutation descriptors respectively. They are counted as
  unreadable, with no sizes inferred.
* The [selected library samples](frameworks-samples.csv) count running
  virtual CPU threads in translated user code, sampled about every
  millisecond and grouped by the guest library containing the translated
  block's start. Only a subset of libraries is shown. These samples cover
  the whole guest, including desktop services and startup. In the 12 MP
  photo intervals AppleJPEG accounted for 1,149 and 1,088 samples, and in
  the thumbnail intervals 493 and 434. Background model activity also
  appeared during idle. Use these samples for leads only. The first
  profiler ran out of block records, so we discarded its samples and
  repeated with a mapping indexed by JIT location.
* Timing runs used no active call or sampling probes. The diagnostic
  build and system addresses are not part of Henge. The clients below
  reproduce timings and boundary checks independently of the observer.

## How to repeat the stage tests

Build on an Apple silicon Mac. The Python dependencies are only for
making the synthetic fixture. We used Python 3.12 and coremltools 9.0.
The model is untrained and has no external data.

```sh
make build/bench_frameworks build/bench_small_calls
run=$(mktemp -d)
python3 -m venv "$run/env"
"$run/env/bin/python" -m pip install coremltools==9.0
"$run/env/bin/python" tests/make_bench_model.py "$run/filter.mlmodel"
xcrun coremlcompiler compile "$run/filter.mlmodel" "$run"
cp build/bench_frameworks build/bench_small_calls "$run/"
cp "$JPEG" "$run/photo.jpg"
cd "$run"
mkdir reference
for test in photo thumbnail cpu all fast accurate
do
    ./bench_frameworks "$test" --save > "$test.log" || exit 1
done
./bench_small_calls > small.log
```

Set `JPEG` to a local 4,000 × 3,000 8-bit RGB JPEG. The original fixture's
SHA-256 is `88b36b483876faa35cedd27553c46269a69aacb41b7e42085badce4b8ebeebbf`.
It is not bundled. Another JPEG tests the same stages with different
expected values. The reference directory contains actual pixels. Use
disposable inputs and keep the directory local. Run `photo` before
`thumbnail` because the latter also checks the previous preview's JPEG.

Copy the two binaries, JPEG, compiled model directory and reference
directory into an empty working directory in the guest. Use those exact
files for the comparison.

```sh
for test in photo thumbnail cpu all fast accurate
do
    ./bench_frameworks "$test" > "$test.log" || exit 1
done
./bench_small_calls > small.log
```

A `compare` line gives the stage, differing bytes, total bytes and maximum
absolute byte difference. A `prediction-error` line gives compute selection
(0 CPU, 1 automatic), peak error, mean absolute error and peak output
magnitude. An OCR line reports mode, round, elapsed milliseconds, detected
observations and exact lines. Round −1 is the first invocation. The small
call client prints operation, length, round, iterations and total nanoseconds.
