# Streaming compression in everyday Mac tasks

[Issue 55](https://github.com/hartlco/henge-ngx/issues/55) asks how much
time henge-ngx can save by using iPad libraries. A ZIP archive exercises
streaming zlib. The [one-shot native helper](native-library-calls.md)
didn't get called in the earlier ZIP test. A stream can span many calls
with guest pointers, callbacks and a sliding window in between.

## Find the work first

We sampled translated user code across a disposable Mac-hosted guest
at roughly 1 ms intervals. Two common blocks in deflate's match search
looked up a halfword and branched, or loaded and compared a byte.
During five ZIP creations these two block starts accounted for 170
and 174 of 4,625 samples. Neither appeared during twelve extractions.
During a separate zlib benchmark the counts were 854 and 833 of 11,929.
These counts include other guest processes and exclude time outside
translated user code. They cannot be interpreted as wall-clock savings.
Profiling was disabled for the timed runs.

The experiment kept the entire zlib stream in macOS. An ordinary load
into a guest register that henge-ngx also uses as scratch space normally
writes the result into the virtual CPU. The following comparison loads
it right back. We tested keeping the result in that register as well.
This saves one reload without specializing the code for any library,
macOS version or program counter.

## Small archives and isolated streams

The [stream client](../tests/bench_zstream.c) processes 2 MiB of
generated log records with raw deflate and a 2 MiB raster with zlib
framing. Input and output buffers advance in 32 KiB chunks. Each trial
warms up once and times five compression and decompression runs per
fixture, including stream setup and teardown. It checks every round
trip and the harness compares compressed sizes and SHA-256 digests.

The [guest script](../tests/bench_zstream.sh) also times creating and
expanding a ZIP with ditto. The folder contains 12 JPEGs, a PDF, text
and 40,000 generated index records. The script compares the contents
recursively and checks 18 PDF pixel hashes after every trial. All
checks passed. The [raw times](streaming-compression.csv) are in ms.

The M5 iPad ran a six-CPU, 8 GiB macOS 15.8.3 guest. We held the three
image optimizations on and set HV_EFFICIENCY=off for this comparison.
Only load forwarding varied, in the order 01101001 then 10010110 in
one boot. Each acknowledged switch reset translations and was followed
by a five-second pause. Each entry is the median of eight trial medians
or eight individual archive times per setting. The last column counts
adjacent pairs with a lower time when enabled.

| M5 task | Off (ms) | On (ms) | Faster pairs |
| --- | ---: | ---: | ---: |
| Compress records | 33.877 | 33.307 | 7/8 |
| Expand records | 0.974 | 0.969 | 5/8 |
| Compress raster | 117.220 | 115.925 | 7/8 |
| Expand raster | 3.518 | 3.513 | 3/8 |
| Create ZIP | 286 | 281 | 7/8 |
| Extract ZIP | 41.5 | 40.5 | 4/8 |

ZIP creation improved by 1.0% and 1.9% in the individual passes.
Extraction changed direction between passes. In a separate four-CPU,
4 GiB macOS 15.6.1 guest on an M4 Mac, the two compression medians
fell by 0.5% and 1.4%. ZIP creation favored the change in only two of
four pairs there. There is no clear benefit for extraction or a basis
for a claim about battery life.

## Larger archives and everyday work

We repeated the two passes on a fresh M5 boot with 400,000 records
(about 49 MiB for the whole folder). The remaining work used the
[same clients as the color tests](jit-gather.md). Every trial
compared extracted files and 48 rendered images with the reference
in its pass. All comparisons passed. Thermal status remained normal.
See the [individual times](compression-daily.csv).

| M5 task | Off (ms) | On (ms) | Faster pairs |
| --- | ---: | ---: | ---: |
| Create larger ZIP | 954.5 | 941.5 | 7/8 |
| Extract larger ZIP | 93.0 | 93.5 | 4/8 |
| Illustrated PDF | 315.41 | 314.76 | 4/8 |
| Six license pages | 126.84 | 126.86 | 5/8 |
| Quick Look thumbnails | 237 | 233 | 6/8 |
| Resize and convert to sRGB | 292 | 291 | 5/8 |
| Edit and scroll text | 1,175.15 | 1,174.01 | 4/8 |

The saving was small but repeatable for ZIP creation, about 5 ms
for the smaller archive and 13 ms for the larger one. Both isolated
compression tests also improved in seven of eight pairs. The other
tasks give little evidence for a general speedup or slowdown. The
PDF and thumbnail tests measure the whole operation. We did not
attribute their time to specific compression functions.

## What ships

Build 238 enables `HV_LOAD_FORWARD=1` on iPad. To compare, shut down
the Mac, add `HV_LOAD_FORWARD=0` on a separate line in **Files → On My
iPad → henge-ngx → henge-env.txt**, then start the Mac again. Remove the
line and restart to restore the default. The Mac CLI remains opt-in.

* The [translator](../core/translate.c) looks for an ungrouped
  integer load into x6, x7 or x15 in an ordinary user block. It
  excludes writeback, vector, pair, atomic and forced slow accesses.
  The next instruction must explicitly read the register and be
  eligible for direct execution. No access is reordered or removed.
* A TLB refill retries the load. A full memory helper that returns
  to the next instruction reloads the result from the CPU state.
  The guest's canonical register value stays up to date in all cases.
* The [memory tests](../tests/test_mem.c) compare both settings
  against hardware, including signed loads, an overwritten base, an
  index used as the result, and a load across pages. They check the
  translated fast path shrinks and the split load reaches the helper.

## Repeat the measurements

On an Apple silicon Mac, build the clients and copy them into the
logged-in Mac guest with `bench_zip.sh` and `bench_zstream.sh`. This
run needs no controller.

```sh
make build/bench_daily build/bench_zstream
# In the guest
bash bench_zstream.sh ./bench_daily ./bench_zstream
```

Keep `bench_zip.sh` beside `bench_zstream.sh`. For paired runs copy
`bench_daily_sync.sh` and `bench_color_daily.sh` there too. Use the
[shared directory setup](jit-gather.md) with the three image settings
on, groups and superblocks enabled and efficiency scheduling off.
Start a new controller on the host for each pass and export its
printed session in the guest.

```sh
bash tests/bench_daily_sync.sh compression "$SHARE" "$HV_INPUT_FILE" guest.log
```

In the guest, time the small or large archive workload. Repeat each
with `HENGE_DAILY_REVERSE=1` and a fresh controller session. Save the
logs separately.

```sh
chmod +x bench_daily bench_zstream bench_daily_sync.sh
export HENGE_DAILY_SWITCH="$PWD/bench_daily_sync.sh"
bash bench_zstream.sh ./bench_daily ./bench_zstream > streams.log
# With a fresh controller session
HENGE_DAILY_ARCHIVE=1 bash bench_color_daily.sh ./bench_daily > large.log
```

On the host, verify the large archive results and export their timings.

```sh
python3 tests/report_color.py --archive large.log large-reverse.log > large.csv
```
