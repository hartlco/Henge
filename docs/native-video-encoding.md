# Native video encoding for the macOS guest

When henge-ngx handles video decoding on iPadOS, it also handles H.264 and HEVC compression through its own `VTCompressionSession` instances. Mac apps use their usual VideoToolbox APIs. No Helper update or guest extension is required.

At device creation henge-ngx requests a hardware encoder for each codec, encodes one synthetic 1280 × 720 frame, drains the session and checks the compressed sample. It offers only the codecs that succeeded. If neither passes, macOS can still encode in software. Hardware compression requires iPadOS 17.4 or newer. Where Apple provides the whole virtual video device, that path remains in use.

henge-ngx wraps the Mac's mapped IOSurfaces in pixel buffers for VideoToolbox. It sends compressed samples in callback order with their timestamps and frame dependencies, negotiating the format with the Mac when it changes. The guest acknowledges each sample before the next one is sent. The direct path supports up to 16 sessions, 64 pending frames per session and 8 MiB per compressed frame. It accepts dimensions up to 4096 on each side with at most 4096 × 2304 pixels in total. The encoder can impose tighter limits. ProRes, tiles and multipass workflows are outside this test. A successful startup probe cannot guarantee a particular export resolution, profile or background availability. The guest application decides how to handle failures during an export.

## iPad check

1. Start the Mac from shutdown with the test build. Keep henge-ngx in the foreground. In QuickTime Player, open a short 1080p clip that includes motion and sound.
2. Use **File → Export As → 720p**. If the format selector is available, choose H.264 for one export and HEVC for the next. Give each a new name. Reopen both movies, scrub to the end and check motion, duration and audio sync.
3. For a repeatable alternative, put the input at `~/Movies/source.mp4` and run the following in the guest. Use fresh output filenames for repeats.

```sh
cd ~/Movies
time avconvert -s source.mp4 -o henge-avc.mov -p Preset960x540
time avconvert -s source.mp4 -o henge-hevc.mov -p PresetHEVCHighestQuality
```

4. Record 30 seconds of the Mac screen while scrolling and play the result. Leave the guest up for another 30 seconds before collecting both logs.
5. For a software comparison, add `HV_VT_ENCODE=0` to henge-ngx's `Documents/henge-env.txt`, fully quit and reopen henge-ngx, then cold boot and repeat. Keep the CPU count and source clip fixed. Remove that line and relaunch to restore automatic selection.

In `henge-native.log`, the line `direct H.264 hardware test frame: 0` or its HEVC equivalent confirms the synthetic frame. Look for `Mac accepted first direct` to verify actual guest output. Each encoder logs submitted, emitted, dropped and error counts when it closes. `encs` alone is a list query. Include both logs, the selected export format and any playback problems when reporting a result.

## Development

`make test` exercises the protocol without needing a hardware encoder. On a Mac with hardware H.264 and HEVC, run `make build/test_vt_direct && build/test_vt_direct` for the direct encoder test. It covers session reuse after reset, actual IOSurface input, format negotiation, fragmented output and draining.

On a Mac test host, use `HV_VT_OWN=1 HV_VT_ENCODE=direct` to exercise the iPad path. To simulate a decoder refusal instead, leave `HV_VT_OWN` unset and use `HV_VT_FAIL=avc1 HV_VT_ENCODE=direct`. Without the direct override, Mac hosts with henge-ngx decoding try Apple's separate paravirtual encoder session first and fall back to direct compression if neither codec passes there.
