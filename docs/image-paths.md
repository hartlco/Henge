# JPEG and channel permutations in henge-ngx

This follow-up to the [framework measurements](frameworks.md) covers two
parts of [issue 55](https://github.com/hartlco/henge-ngx/issues/55). The JPEG
and vImage experiments leave the Mac's decoder, color management and vector
instructions in place.

## Image loop optimizations

Starting with iPad build 237, henge-ngx enables both optimizations by default.
Build 236 and the Mac command-line host default to both off.

To compare on iPad, shut down the virtual Mac. In **Files → On My iPad →
henge-ngx**, edit `henge-env.txt` one level above **Shared**. Add either or
both lines below, then start the Mac again.

```text
HV_INDEXED_STREAMS=0
HV_JIT_REFILL=0
```

Remove those lines and start the Mac again to restore the defaults.
The runtime knob command also lets you change either switch during a
test and invalidates translated blocks.

* `HV_JIT_REFILL=1` lets the memory group planner start a fresh read
  group after a conditional branch in a user-mode superblock. It covers
  unsigned-offset byte loads on one base. For simple intervening arithmetic
  the checked pointer can stay in a scratch register. A group never
  crosses a branch. A failed page check takes the ordinary loads in
  guest order so the first fault still names the right byte. This needs
  `HV_GROUPS=1` and `HV_SUPERBLOCKS=1`.
* `HV_INDEXED_STREAMS=1` extends the existing SIMD loop translation to
  one input and one output addressed by a common byte offset. The loop
  compares a lookahead against its element limit. Both complete ranges
  must fit their mappings. A shared TLB slot is resolved using the
  effective addresses, including the index. The generated loop tests
  for invalidation and exit requests on every iteration and reconstructs
  both address temporaries, the original bases and the guest flags.
  This needs `HV_STREAM_LOOPS=1`, already the default.

Sampling the JPEG draw found both indexed table reads and a smaller loop
refilling a bit buffer. The byte optimization addresses the refill. It
does not assume the decoder's tables fit one page. The larger vImage
workloads spent almost all sampled time in an indexed SIMD loop shuffling
64 bytes per iteration. Neither optimization depends on a library address,
an OS build or a particular channel map.

## Measurements

### M5 iPad Pro

The paired 11-inch M5 ran henge-ngx test build 235.55.11 (8567457) on
iPadOS 27.3. Its macOS 15.8.3 guest used six virtual CPUs and 8 GiB
of RAM. A host controller alternated both switches together during
one boot, in the order off, on, on, off, on, off, off, on. Each
acknowledged change was followed by a five-second pause. Each trial
timed 13 draws, 13 thumbnails and 17 samples for each vImage size.
Each vImage sample ran 64 permutations. The text and PDF clients ran
once per trial.

| Guest task, median trial time in ms | Original | Both enabled | Faster pairs |
| --- | ---: | ---: | ---: |
| Full 4,000 × 3,000 JPEG draw | 118.86 | 117.72 | 3 of 4 |
| 1,280-pixel JPEG thumbnail and draw | 103.85 | 102.50 | 4 of 4 |
| Permute 8,192 × 1 | 0.0442 | 0.0262 | 4 of 4 |
| Permute 1,023 × 32 | 0.2769 | 0.2387 | 4 of 4 |
| Permute 1,024 × 256 | 1.9373 | 1.4947 | 4 of 4 |
| Edit and scroll text | 1,200.81 | 1,212.18 | 1 of 4 |
| Read a PDF | 346.55 | 347.35 | 2 of 4 |

The strongest transparent improvement was channel permutation. The
largest buffer saved about 0.44 ms across 64 calls. Any benefit to a
whole application depends on how much time it spends permuting pixels.
JPEG changes were small and the two broader tasks were within 1% in
either direction. The two JPEG hashes, all three padded channel buffers
and 18 PDF renders matched in every trial. The five image hashes also
matched the Mac-hosted runs.

### Mac-hosted image tasks

The M4 host ran macOS 27.2. Each run used a new disposable macOS 15.6.1
guest with four virtual CPUs and 4 GiB of RAM. Native zlib and the
existing SIMD loops were on. JIT gather was off and the Mac host used
`HV_EFFICIENCY=off`.

Two runs alternated the original translator and both experiments in
opposite orders. The table gives the median of eight trial medians per
setting. JPEG times include a fresh Image I/O source and the actual
draw into sRGB memory. Each channel permutation time covers **64 calls**
on padded ARGB8888 buffers. Hashing and checking the output are outside
the timed section. [Trial medians](image-paths.csv) are in milliseconds.

| Guest operation | Original | Both enabled | Faster pairs |
| --- | ---: | ---: | ---: |
| Full 4,000 × 3,000 JPEG draw | 152.90 | 146.11 | 5 of 8 |
| 1,280-pixel JPEG thumbnail and draw | 126.21 | 120.54 | 7 of 8 |
| Permute 8,192 × 1 | 0.0503 | 0.0319 | 8 of 8 |
| Permute 1,023 × 32 | 0.3421 | 0.2768 | 8 of 8 |
| Permute 1,024 × 256 | 2.1479 | 1.8377 | 8 of 8 |

The vImage result repeated across all three sizes. A full JPEG draw
varied enough that its median alone is weak evidence. Every measured
JPEG output matched its reference SHA-256. All permutations also matched
an independent per-channel reference, including row padding.

### Separating the two switches

A third boot ran 16 trials covering all four combinations. Each row
reports the median of four trial medians in milliseconds. The final
three tasks ran once per trial and include process startup. Text and
web timing also include deliberate waits in the client.

| Mac guest task | Both off | Byte refills | Indexed SIMD | Both on |
| --- | ---: | ---: | ---: | ---: |
| JPEG draw | 136.77 | 137.43 | 132.24 | 136.81 |
| JPEG thumbnail | 119.67 | 114.34 | 116.54 | 115.79 |
| Permute 8,192 × 1 | 0.0500 | 0.0494 | 0.0317 | 0.0291 |
| Permute 1,023 × 32 | 0.3469 | 0.3300 | 0.2656 | 0.2693 |
| Permute 1,024 × 256 | 2.1084 | 2.0754 | 1.7811 | 1.8028 |
| Edit and scroll text | 2,604 | 2,365 | 2,302 | 2,491 |
| Read a PDF | 379 | 360 | 376 | 372 |
| Web page and snapshots | 14,243 | 13,371 | 13,676 | 13,443 |

The indexed loop accounts for the repeatable permutation gain. Pooling
both indexed settings, enabling byte refills cut thumbnail time by 2.3%
and increased full draw time by 1.2%. This leaves the frequent indexed
table reads as work for a future JPEG experiment. All 18 PDF renders
and four web snapshots matched in every trial. The first run of the
PDF client was unusually slow and remains in the data. Treat differences
in these broader tasks as exploratory.

In the [trial data](image-paths.csv),
`ab` and `reverse` are the two paired Mac runs, `daily` is the four-way
comparison and `ipad` is the physical M5. Blank fields mean a task was
omitted in that run.

## Reproduce

Build the clients on the host.

```sh
make build/bench_jpeg build/bench_daily build/test_stream
build/test_stream
```

For the independent-switch comparison, start a disposable guest with
the settings above, a writable share and an existing input file named
by `HV_INPUT_FILE`. Save the VM log. On the host run

```sh
bash tests/bench_daily_sync.sh images "$SHARE" "$HV_INPUT_FILE" guest.log
```

Copy the binaries, the two scripts and a JPEG into the guest. The
[framework test](frameworks.md) describes the 12 MP fixture. In the
guest, run the session export command printed by the host controller,
then run

```sh
export HENGE_DAILY_SWITCH="$PWD/bench_daily_sync.sh"
bash bench_image_paths.sh ./bench_jpeg ./bench_daily ./photo.jpg > trials.log
```

The low bit in each trial is the byte refill switch and the high bit is
the indexed stream switch. The controller acknowledges both changes and
waits five seconds, including on repeated settings. The script checks
the hashes of both JPEG draws, three channel permutations, 18 PDF
renders and four web snapshots before printing each verification line.
For an individual client run, use `bench_jpeg draw photo.jpg 11`,
`bench_jpeg thumb photo.jpg 11` or `bench_jpeg permute - 17`.
