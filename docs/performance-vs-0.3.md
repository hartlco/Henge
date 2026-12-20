# Henge build 252 vs. upstream 0.3

20 December 2026 · [Upstream 0.3](https://github.com/Leviidev/Henge/releases/tag/0.3) (`3956a9f`) · [Fork build 252](https://github.com/hartlco/Henge/commit/4bb49ea6f1c6aeaecbd57e68b4f21e5cbb53c198) (`4bb49ea`)

**Keep the iPad defaults.** Bypassing the host disk cache cost time on the M4 Mac’s external drive. On its internal SSD, the fork kept the memory safeguards and beat 0.3 on ZIP and PDF in every pair. We have no direct M5 iPad comparison yet.

## Internal SSD, default disk settings

Times show **0.3 → 252**. Negative percentages mean less time on the fork.

| Guest task | After login | Change | After two more idle minutes | Change |
|---|---:|---:|---:|---:|
| ZIP and unpack a 5.7 MiB folder | 289 → 277 ms | −4% | 270.5 → 256.5 ms | −5% |
| Search and render a 12-page PDF | 415 → 370.5 ms | −11% | 386 → 348 ms | −10% |
| Resize and convert 12 JPEGs to sRGB | 344 → 332.5 ms | −3% | 307.5 → 303.5 ms | −1% |

Each build won two pairs for JPEG after login and two for startup (40.4 → 43.5 s). The later JPEG difference was only 3–5 ms.

**WebKit remained slower in three pairs.** One local page load and scroll took 3.60 → 3.82 s. During that check the host read about 8 → 57 MiB and had guest disk requests in progress for 52 → 300 ms. Some I/O overlapped CPU work, so we can’t attribute the entire gap to disk access. All eight WebKit checks matched.

## Original external-drive comparison

| Guest task | Defaults | Change | Both cached | Change |
|---|---:|---:|---:|---:|
| VM launch to login script signal | 104.2 → 113.4 s | +9% | 106.0 → 95.9 s | −10% |
| ZIP and unpack | 585 → 782 ms | +34% | 520 → 274 ms | −47% |
| PDF | 432 → 560 ms | +30% | 414 → 375 ms | −9% |
| JPEG export | 338 → 444 ms | +31% | 362 → 342 ms | −6% |
| Load and scroll a local WebKit page | 2.76 → 3.09 s | +12% | Snapshots differed | — |

With only the fork’s `HV_READ_CACHE` and `HV_WRITE_CACHE` changed to 1, the fork finished first in all four pairs for startup, ZIP and JPEG and three for PDF.

## What changed in the fork

- **[Direct writes](https://github.com/hartlco/Henge/commit/c55c95992e70b4889b1278d8995154b8104c883f) explain most of the ZIP gap.** Fork-only checks took 728 ms with both host caches off, 616 ms with only reads cached, 283 ms with only writes cached and 266 ms with both. With cached writes, iPadOS previously terminated Henge during a large extraction with an 8 GiB guest.
- **[Direct reads](https://github.com/hartlco/Henge/commit/a84633d6eb4e28c7c9229fff169ba562acf1099a) avoid duplicate caching.** In three SSD trials per setting, enabling the host read cache increased resident VM disk pages from 74 to 1,849 MiB (medians). These pages are reclaimable. macOS also caches files in guest RAM. The [shared-folder setting](https://github.com/hartlco/Henge/commit/9e3ee1c854b308d1eb0c304289e90d290d27e384) did not apply to the timed files in the guest’s own storage.
- **[Free-space recovery](https://github.com/hartlco/Henge/commit/9fa36866627997e92fb16cd10c1ee091dc7c9117) looked expensive on a fresh APFS clone.** Its first discard took 12.6 s. An ordinary first write also stalled. After that write, the same discard took under 1 ms. All startup discards together took a median 58 ms on the internal test image.

Allowing [temporary write buffering](https://github.com/apple-oss-distributions/xnu/blob/main/bsd/sys/fcntl.h) helped ZIP on the external drive (765 → 522 ms) but gave no advantage on the SSD (274 → 275 ms). Energy results varied. The experiment stayed out of the app.

## Battery and input

The Mac comparisons left the [iPad scheduling policy](../core/machine.c#L102-L135) off. They used cold boots and never exercised [five-minute idle sleep](../ios/Henge/GuestSleep.swift) or the [shorter restore boost](https://github.com/hartlco/Henge/commit/e6b863ba1911f13a6a2d68f8b4ec0827c74fd78c). Shortening the boost from 90 to 5 seconds roughly halved estimated process energy in a separate three-minute M4 test. This does not measure iPad battery life.

With that policy enabled on the Mac, unattended scripts ran at background priority after idle. A Shift keypress triggered the input boost in all six pairs. The median ZIP, PDF and JPEG batch took 6.95 s unattended and 1.05 s after the keypress.

## Image decoding and machine learning

The M5 iPad tests below isolate individual changes in the fork. The full 0.3 comparison above ran on a Mac.

- **Mac apps benefit automatically.** Henge groups [JPEG byte reads and pixel operations](image-paths.md#m5-ipad-pro) and speeds up [color table lookups](jit-gather.md#everyday-workloads). Pixel channel rearrangement took 14–41% less time and P3 to sRGB conversion took 15–18% less. A full 12 MP JPEG draw improved by about 1%. The [12-image export](jit-gather.md#retest-with-the-build-237-defaults) took 2.7% less time and the illustrated PDF took 7.2% less. Tested pixels matched.
- **Henge Helper can use iPadOS directly.** [Preview Shared Images](shared-image-previews.md) uses native JPEG and HEIC decoding and embedded RAW thumbnails. [Seven previews](https://github.com/hartlco/Henge/commit/1ce5a8b7e4820b7a3ce327ad98fd2612fb5b6ca1) took 459 ms on the iPad versus 1,265.5 ms in the guest. Full RAW development stays in the photo app. [Recognize Text in Image](image-paths.md#recognizing-text) uses Vision. After warm-up, accurate recognition on a 12-line English page took 127 ms versus 473 ms in the guest.
- **Capture One and Core ML.** Henge Helper’s optional [Machine Learning on the GPU](https://github.com/hartlco/Henge/commit/4d659c57c91c542a62fbd20149e70fa9879549e0) lets compatible Core ML models use the iPad GPU through Metal. In a separate lab test, a synthetic model went from 62 ms to 13 ms with GPU access, but took 91 ms when restricted to the CPU. The switch defaults to off and requires a guest restart. Capture One Enhanced Denoise motivated the change. Its speedup remains unmeasured.
- **Photo imports.** The read-only [Henge Photos disk](photo-import.md) supplies separate creation and modification dates for shared folders and SD cards to help with Capture One import warnings. It leaves originals and EXIF metadata untouched.

For video, supported iPads can [decode H.264, HEVC, VP9 and AV1](https://github.com/hartlco/Henge/commit/6f0cc54106fb973026a7fbf76ba87807b9bd4f3f) and [encode H.264 and HEVC](native-video-encoding.md) in hardware through VideoToolbox.

<details>
<summary>Measurements and checks</summary>

[Per-run measurements](performance-vs-0.3.csv) · [Test workloads](../tests/bench_daily.m)

We ran `hengevm --phone` on the Mac with each version’s iPad tuning defaults and a fixed 768 MiB JIT cache. Each boot used a macOS 15.6.1 clone, 4 virtual CPUs, 4 GiB RAM and 1920 × 1320 at 60 Hz. Startup includes a 20-second login script delay. Each build ran first twice per four pairs. After one warm-up per window, we took the median of three external or five internal trials per boot, then the median across boots. Percentages use unrounded times.

Compare builds within each column. The SSD test moved the first clone write outside the timer and staged the guest’s working files on internal storage. Missing blocks came from the read-only original. All timed ZIP, PDF and JPEG reads in the four SSD pairs came from the SSD. WebKit ran once afterward. Two earlier SSD runs of 0.3 crashed in the host Metal driver during repeated launches. One external 0.3 attempt also crashed. Failed runs are excluded.

Fork-only external cache checks used two boots per setting and reused one baseline (`p4-fork`). The temporary-write experiment added `F_NODIRECT` to the root disk’s `F_NOCACHE` writes. Three SSD rounds rotated that variant, the defaults and cached reads with iPad scheduling enabled. We sampled resident file pages at the end of each run. Energy uses the host’s process estimate over each batch, including checks between trials. Input trials used both orders in one boot after the same idle period.

Archives, JPEGs and PDF renders matched. One of eight WebKit checks in the external matched-cache round differed. Forcing a visible scroll bar reproduced the alternate pixels exactly. It reduced the page width from 900 to 885 pixels and moved the centered article by 7.5 pixels. The [updated benchmark](../tests/bench_daily.m#L249-L254) anchors the article at 60 pixels. All four reference images now match in both scroll bar modes. We left the original result unranked.

</details>
