# Native video encoding for the macOS guest

When Henge handles video decoding itself, it can open a separate Apple VideoToolbox host session for encoding. Mac apps use their usual VideoToolbox APIs. No Helper update or guest extension is required.

At device creation Henge checks the host's paravirtual encoder list. It tries H.264 and HEVC at 1280 × 720, acknowledges pixel buffer negotiation, prepares each encoder and reads `UsingHardwareAcceleratedVideoEncoder`. The two probes share a one-second reply budget. Only confirmed hardware codecs appear in the guest list. Where Apple provides the whole video device, the usual Apple path remains in use.

Henge routes requests and replies by session UUID and message type. Encoder input uses the existing IOSurface mappings over guest memory. Apple returns compressed samples to the guest. The encoder route is limited to 16 live sessions and the operations observed for ordinary video encoding. ProRes, tiles and multipass workflows are outside this test. A successful startup probe cannot guarantee a particular export resolution, profile or background availability. The guest application decides how to handle failures during an export.

## iPad check

1. Start the Mac from shutdown with the test build. Keep Henge in the foreground. In QuickTime Player, open a short 1080p clip that includes motion and sound.
2. Use **File → Export As → 720p**. If the format selector is available, choose H.264 for one export and HEVC for the next. Give each a new name. Reopen both movies, scrub to the end and check motion, duration and audio sync.
3. For a repeatable alternative, put the input at `~/Movies/source.mp4` and run the following in the guest. Use fresh output filenames for repeats.

```sh
cd ~/Movies
time avconvert -s source.mp4 -o henge-avc.mov -p Preset960x540
time avconvert -s source.mp4 -o henge-hevc.mov -p PresetHEVCHighestQuality
```

4. Leave the guest up for another 30 seconds so the message totals reach `henge-native.log`. Look for `native H.264 encoder probe: 0 (hardware)` or the HEVC equivalent. The probe shows availability. Increasing `efrm` and `Eemt` counts during the export show frame traffic. `encs` alone is a list query. `Henge decoded` lines confirm the existing decoder is active.
5. For a software comparison, add `HV_VT_ENCODE=0` to Henge's `Documents/henge-env.txt`, fully quit and reopen Henge, then cold boot and repeat. Remove that line and relaunch to restore automatic selection. This switch applies to the mixed device only.

If neither probe passes, Henge leaves encoding to the guest and logs whether the app can prepare its own hardware compression sessions. Those diagnostic sessions never receive guest frames. Include both logs, the selected export format and any playback problems when reporting a result.

## Development

`make test` exercises the protocol without needing a hardware encoder. On a Mac test host, `HV_VT_OWN=1` selects Henge's decoder. To test automatic selection after a decoder refusal, leave `HV_VT_OWN` unset and use `HV_VT_FAIL=avc1`. The encoder must still pass the real hardware probe.
