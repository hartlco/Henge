// The Mac's built-in WebDAV client exposes creation dates that AppleVirtIOFS omits.
// Only mount in response to a menu click. Ejecting in Finder leaves the fast share alone.
#import <Foundation/Foundation.h>
#import "share.h"
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

static NSString *const PhotoDiskURL = @"http://" HV_SHARE_ADDR HV_PHOTO_PATH "/";

// Inspect the mount table without enumerating the network volume or waking up the card.
static BOOL photoDiskMounted(NSString *path) {
    struct statfs *mounts = NULL;
    int count = getmntinfo_r_np(&mounts, MNT_NOWAIT);
    BOOL found = NO;
    for (int i = 0; i < count; i++) {
        const struct statfs *fs = mounts + i;
        if (!strcmp(fs->f_mntonname, path.fileSystemRepresentation) && !strcmp(fs->f_fstypename, "webdav") &&
            !strcmp(fs->f_mntfromname, PhotoDiskURL.UTF8String) && (fs->f_flags & MNT_RDONLY)) {
            found = YES;
            break;
        }
    }
    free(mounts);
    return found;
}

// Called off the main thread. A nil result means this exact read-only mount is ready.
static NSString *mountPhotoDisk(NSString *path) {
    if (photoDiskMounted(path)) return nil;
    const char *point = path.fileSystemRepresentation;
    struct stat s, parent;
    if (mkdir(point, 0700) && errno != EEXIST) return @"The Mac couldn’t create the Henge Photos folder in your home folder.";
    // Never replace a file or link, hide a folder's contents, or mount over someone else's volume.
    NSArray *contents = nil;
    if (!lstat(point, &s) && S_ISDIR(s.st_mode) && s.st_uid == getuid() &&
        !stat(path.stringByDeletingLastPathComponent.fileSystemRepresentation, &parent) && s.st_dev == parent.st_dev)
        contents = [NSFileManager.defaultManager contentsOfDirectoryAtPath:path error:NULL];
    if (!contents || contents.count)
        return @"There’s already an item named Henge Photos in your home folder. Rename it or eject the existing disk and try again.";
    NSTask *task = [NSTask new];
    task.executableURL = [NSURL fileURLWithPath:@"/sbin/mount_webdav"];
    task.arguments = @[@"-S", @"-o", @"rdonly", @"-v", @HV_PHOTO_DISK, PhotoDiskURL, path];
    task.standardOutput = NSFileHandle.fileHandleWithNullDevice;
    task.standardError = NSFileHandle.fileHandleWithNullDevice;
    if ([task launchAndReturnError:NULL]) [task waitUntilExit];
    if (photoDiskMounted(path)) return nil;
    return @"Check that Henge is connected, then try again. You can still use Open Shared Folder.";
}
