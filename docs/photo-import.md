# Import originals from an SD card or Shared

Use **Henge Photos** when a Mac photo app has trouble reading dates on **My Shared Files**. It shows the same Shared folder and the folders you added in Henge. Opening it does not copy the whole card to the Mac.

1. In Henge, share the card’s photo folder or put the originals in **Shared**.
2. In the Mac menu bar, choose **Henge Helper → Open Photo Import Disk**. Finder opens **Henge Photos** in your home folder. If the menu item is missing after an update, leave the Mac running for a minute while the Helper updates.
3. If macOS asks for access to network volumes, allow the Helper and your photo app to read the disk. Henge uses a private connection between this Mac and the iPad. No photo server is exposed on your Wi-Fi network.
4. In Capture One, choose **Henge Photos** as the import source. In the folder picker, press **Command-Shift-G** and enter `~/Henge Photos` if you need the path. Select the card or image folder. Choose a writable destination on the Mac, such as a new folder in **Pictures**.

The disk is read-only. Copy the originals into your library or session before unplugging the card. Keep using **My Shared Files** for ordinary transfers, exports, or edits. To close the import disk, eject its connection in Finder. The sidebar can show it as `10.0.2.4`. Opening it again from the Helper remounts it.

## Which dates are available

The fast disk uses AppleVirtIOFS. The tested macOS driver requests file modification and status-change times but omits file creation time. The import disk uses macOS’s built-in WebDAV client. Henge supplies the source creation and modification times separately, to the nearest whole second available through this interface. When the source provides no creation date, the import disk uses the file’s modification time for that field.

Neither disk changes the original file or its embedded EXIF capture time. A local copy can receive a different filesystem creation time from macOS. If the warning persists, try a single original from the Mac’s internal disk and check its EXIF `DateTimeOriginal`. The [preview JPEGs](shared-image-previews.md) are separate files and omit camera metadata.
