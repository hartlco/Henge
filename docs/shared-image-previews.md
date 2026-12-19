# Shared image previews on iPad

For importing camera originals with their file dates, use the [photo import disk](photo-import.md).

In the macOS menu bar, open **Henge Helper → Preview Shared Images…**. Select up to 16 files in **My Shared Files**, including folders added in Henge. The Helper needs the AppleVirtIOFS disk and updates from the running Henge build. If the menu is missing, check the Helper version and the connection to Henge.

For text from a screenshot or document, use [Recognize Text in Image…](image-paths.md#reading-a-document-or-screenshot). It opens selectable text and leaves the shared folder unchanged.

**Use iPad for Previews** is checked by default in Henge Helper, just below **Preview Shared Images…**. Uncheck it to render new selections in macOS. The Helper remembers this choice between launches. In the file picker, **Render this batch on Mac** changes only the current run.

A contact sheet fills as the images arrive. Once the batch finishes, use **Run on iPad** or **Run on Mac** to render the same selection again without changing the saved default. The panel shows the elapsed time and how many images each system rendered. Use **Choose Images…** or the menu command to change the selection. Cancelling the picker keeps the previous results. While work is in progress, the menu command brings the active batch forward.

**Show in Finder** opens the new **Henge Previews** folder in the main share. Numbers on the tiles match the JPEG filenames. **Cancel** or closing the window stops after the current image. Finished files stay in the folder until you delete it. Each run uses a fresh folder.

The iPad uses Image I/O for JPEG and HEIC and requests an embedded thumbnail for camera RAW. The long edge is at most 1280 pixels. These are oriented, 8-bit SDR sRGB previews. Wide color, HDR, camera processing and the quality of embedded previews can differ from the original. Use the originals in Capture One or other Mac apps for editing, critical color and export. Files over 64 MiB or 110 megapixels, dimensions over 20,000 pixels, unavailable media and unsupported formats may be skipped.

## Comparing the two paths

1. Use a disposable selection with a rotated JPEG, HEIC, wide-color or HDR photos, and RAW files from the camera you actually use. Check orientation and framing against the originals. Include a file without an embedded thumbnail.
2. Leave the panel open. After a warm-up, run **Run on iPad**, **Run on Mac**, **Run on Mac**, **Run on iPad**. Keep display brightness and VM settings fixed. The default renderer only affects the initial run of each new selection.
3. Check the counts on the panel. A host failure can fall back to macOS. Exclude mixed batches from speed comparisons. Henge logs the counts, time from starting the batch to drawing its first successful tile, per-image p95 including shared disk I/O and tile drawing, and total time. Look for `henge: previews:` in the native log. With up to 16 successes, nearest-rank p95 is the slowest. These times exclude picker interaction and physical display scanout. Reporting requires a working connection.
4. Compare memory and energy on the target iPad over repeated batches, including idle runs of the same duration. Record thermal state and memory warnings. The process CPU energy counter covers all of Henge and cannot establish battery cost by itself.
5. Check cancellation, removing a shared folder mid-batch, and switching apps. Change an original between runs and verify the next preview reflects the change.

## Implementation

Only the Helper's explicit command requests previews. The guest sends a bounded JSON descriptor per file to the existing private share server. The renderer accepts one job at a time, opens inputs relative to the share or a currently shared folder without following symlinks, checks the selected version and rechecks the file after decoding. The only output is a new numbered JPEG in a UUID batch folder created by the guest. The completion record returns a filename, byte count and render time. The batch report contains counts and timings only. The same renderer runs locally for comparison or if host processing is unavailable.
