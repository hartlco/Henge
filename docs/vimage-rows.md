# Can henge-ngx batch vImage calls across rows?

**Keep each call synchronous.** The M5 iPad guest reused the same input
address in all 81,735 matching pairs observed during PDF and web use.
The caller can fill that buffer with new pixels after every return. A
host helper would have to guess at future input or return before the
current output was ready. Neither preserves the guest API.

This follow-up to [issue 55](https://github.com/hartlco/henge-ngx/issues/55)
leaves the observer opt-in and all real vImage calls in macOS. No changes
to build 235 or its native zlib setting are needed.

## How the applications supply rows

We repeated the [everyday suite](vimage-convert.md) twice on each of
the same two guest versions. The signed iPad test build was 235.55.6.
The disposable Mac-hosted VM used `HV_EFFICIENCY=off`. The table sums
both passes on the iPad. Each task ran on the generated documents and
images from the suite.

| Task | Wide rows | Matching pairs | Same input address | Output advanced one stride | Both advanced |
| --- | ---: | ---: | ---: | ---: | ---: |
| PDF search, thumbnails and zoom | 36,864 | 36,828 | 36,828 | 25,980 | 0 |
| WebKit article, scroll and snapshots | 45,088 | 44,907 | 44,907 | 44,893 | 0 |
| Resize and convert JPEGs with sips | 24,576 | 24,540 | 12,275 | 11,855 | 0 |

An advancing destination alone would have given the wrong answer for
WebKit. On export, the input advanced by its stride in 12,263 pairs and
the output in 11,855, but the two never happened together. Neither guest
had a pair with both planes advancing or both moving back one stride in
these tasks. The text editor, ZIP and Quick Look tests had no qualifying
wide rows. The [per-pass counts](vimage-rows.csv) include missing data.
The iPad missed one web descriptor pair and 256 Quick Look pairs. The
Mac-hosted guest missed 564 PDF and 874 web pairs. These calls break
sequences and do not support any inference about adjacency.

### What the counters mean

* A wide row has one source row and one destination row of equal width
  above 512 pixels. Only the first plane on each side is observed.
* Each vCPU compares consecutive non-query entries. A pair matches when
  the address space, thread register, return address, nonzero converter
  handle, flags, width and both strides agree. A factory call, unreadable
  descriptor, other geometry or measurement boundary ends the run.
  Migration and intervening work can hide matches. Matching handles do
  not prove object lifetime, color profile identity or successful calls.
* `same_src` and `same_dst` count address reuse, regardless of contents.
  `next_src` and `next_dst` compare the increase with each descriptor's
  rowBytes. `both_next` and `both_prev` require both planes to move by
  their respective strides. `strips16` counts disjoint groups of 16 rows
  advancing together. Even that geometry would not prove readiness.
* As a positive control, the iPad ran the strip benchmark with observation
  on. It detected all 27,819 expected forward pairs and 1,740 complete
  strips. Each of three layouts contributed nine 1,024-row sweeps and
  one 67-row sweep, each with a separate converter for the small image.

### What we know about the formats

The same page verification used for the conversion function also covers
two public factory entries. They take the source and destination format
pointers in x0/x1 for `vImageConverter_CreateWithCGImageFormat` and x1/x2
for `vImageConverter_CreateWithCGColorConversionInfo`. The latter gets
its color mapping from a separate opaque object. The observer copies the
public descriptors only. No object, profile, scratch or pixel data is read.

The PDF interval included 8-bit RGB24 to premultiplied BGRA8 with
perceptual intent. WebKit included RGBX to XRGB, XRGB to BGRA8, and a
BGRA8 to BGRA8 color conversion. These are examples from the factories.
The probe does not intercept their return values or associate a factory
with an individual row. Equal layouts alone cannot select a native
transform.

## How much batching saves when the caller owns the image

The separate [benchmark](../tests/bench_vimage_rows.c) gives one converter
all the pixels of a generated 1,536 × 1,024 image. For each layout it
compares 1,024 single-row calls with 64 calls of 16 rows, 64 calls with
an explicit row-by-row copy into a strip, and one full-frame call.
The two color cases use named Display P3 and sRGB spaces with perceptual
intent. Packing stays in sRGB. We chose the profiles for the benchmark
because the application profiles are opaque.

| M5 macOS guest, median ms per image | One row | 16 rows | Copy then 16 | Full frame | Native iPadOS, one row |
| --- | ---: | ---: | ---: | ---: | ---: |
| RGB24 to BGRA8, P3 to sRGB | 6.740 | 6.621 | 6.723 | 6.610 | 2.075 |
| Premultiplied BGRA8, P3 to sRGB | 8.107 | 7.986 | 8.150 | 7.989 | 2.909 |
| RGBX to XRGB, sRGB | 0.349 | 0.222 | 0.373 | 0.212 | 0.173 |

The median **paired** savings from using strips directly were 0.119,
0.128 and 0.130 ms per image, respectively. With a staging copy, the
paired medians were losses of 0.007, 0.021 and 0.012 ms. The median of
the differences can differ from subtracting two column medians. Copying
also requires a caller that can defer output. Native iPadOS times exclude
any bridge, mapping checks, input copies and committing guest output.
They cannot predict a PDF or browser speedup.

All four methods agreed byte for byte with the one-row reference in
every run, including a 517 × 67 test with row padding, varying alpha in
the BGRA input and a three-row tail. All six SHA-256 reference hashes
matched across both macOS guests, native macOS and native iPadOS. This
covers only the tested inputs and profiles.

### Timing protocol and reproduction

1. Follow the [profiling setup](vimage-convert.md#reproduce-the-study),
   then use `python3 tests/report_vimage.py guest.log --rounds 2 --rows`.
   `formats` and `infos` count factory entries. `bad_format` counts failed
   reads or unsupported descriptors. Each selected process group logs up
   to 16 valid samples per vCPU per interval. Fields are bits per component,
   bits per pixel, hexadecimal bitmap flags and rendering intent, plus
   indicators for equal non-null color space addresses and a decode array.
   No guest addresses appear in these lines.
2. Run `make build/bench_vimage_rows`. Copy the binary to the guest. For
   the positive control, name it `daily` and take markers before and after
   running it. For timing, disable the observer. On iOS, compile the same
   C file into a test target and call `bench_vimage_rows(stderr)` on a
   worker thread. Link Accelerate, CoreGraphics and CoreFoundation.
3. Each invocation warms each method and runs eight balanced trials with
   `kvImageDoNotTile`. Scratch queries, allocations, output clearing and
   verification are outside the timer. The staged method includes the
   copy. On M5 the initial guest invocation varied from 6.6 to 56.8 ms
   for single-row RGB. We repeated both M5 tests with one full warm-up
   followed by four measured invocations. The table uses all 32 trials
   per method from those invocations, including a 67.4 ms RGB sample.
   The [raw nanoseconds](vimage-strips.csv) retain the initial and warm-up
   runs separately and the single invocation on each Mac path.

The [next experiment](jit-gather.md) profiles work **within one synchronous
row** and shares a page check across bounded table reads in the JIT.
The earlier [native lookup experiment](vimage-convert.md#did-the-earlier-native-lookup-help)
spent most of its helper time outside the library and showed no consistent
task-level gain.
