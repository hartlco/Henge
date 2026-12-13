// Compiled for the iPad and the menu bar Helper. Only the iPad needs to resolve
// extra shares. The Mac already sees them as folders on its virtio-fs volume.
#import "preview.h"
#import <Foundation/Foundation.h>
#import <ImageIO/ImageIO.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <sys/stat.h>
#include <unistd.h>
#if TARGET_OS_IOS
#import <UIKit/UIKit.h>
#include <os/proc.h>
#endif

static atomic_flag busy = ATOMIC_FLAG_INIT;
static atomic_uint generation;
static atomic_bool suspended;

void hv_preview_monitor(void) {
#if TARGET_OS_IOS
    // The share server lasts for the life of the app. Invalidate work even
    // when the app has resumed by the time Image I/O returns.
    NSNotificationCenter *nc = NSNotificationCenter.defaultCenter;
    [nc addObserverForName:UIApplicationDidEnterBackgroundNotification object:nil queue:nil usingBlock:^(NSNotification *note) {
        (void)note;
        suspended = true;
        generation++;
    }];
    [nc addObserverForName:UIApplicationWillEnterForegroundNotification object:nil queue:nil usingBlock:^(NSNotification *note) {
        (void)note;
        suspended = false;
    }];
    [nc addObserverForName:UIApplicationDidReceiveMemoryWarningNotification object:nil queue:nil usingBlock:^(NSNotification *note) {
        (void)note;
        generation++;
    }];
#endif
}

static bool available(unsigned start) {
#if TARGET_OS_IOS
    if (os_proc_available_memory() < 192 * 1024 * 1024) return false;
#endif
    return !suspended && start == generation;
}

// Permit just JPEG and HEIC decodes. For camera RAW ask for an embedded
// thumbnail only. Never ask the host to develop the original.
static NSData *thumbnail(NSData *data, unsigned start) {
    NSDictionary *options = @{(id)kCGImageSourceShouldCache: @NO};
    CGImageSourceRef src = CGImageSourceCreateWithData((__bridge CFDataRef)data, (__bridge CFDictionaryRef)options);
    if (!src) return nil;
    NSString *type = (__bridge NSString *)CGImageSourceGetType(src);
    UTType *uti = type ? [UTType typeWithIdentifier:type] : nil;
    BOOL raw = [uti conformsToType:UTTypeRAWImage];
    CGImageRef image = NULL;
    if (raw || [uti conformsToType:UTTypeJPEG] || [uti conformsToType:UTTypeHEIC]) {
        size_t index = CGImageSourceGetPrimaryImageIndex(src);
        NSDictionary *props = CFBridgingRelease(CGImageSourceCopyPropertiesAtIndex(src, index, NULL));
        uint64_t w = [props[(id)kCGImagePropertyPixelWidth] unsignedLongLongValue];
        uint64_t h = [props[(id)kCGImagePropertyPixelHeight] unsignedLongLongValue];
        if (w && h && w <= 20000 && h <= 20000 && w * h <= 110000000 && available(start)) {
            options = @{(id)kCGImageSourceCreateThumbnailFromImageAlways: @(!raw),
                        (id)kCGImageSourceCreateThumbnailWithTransform: @YES,
                        (id)kCGImageSourceThumbnailMaxPixelSize: @1280,
                        (id)kCGImageSourceShouldCacheImmediately: @YES};
            image = CGImageSourceCreateThumbnailAtIndex(src, index, (__bridge CFDictionaryRef)options);
        }
    }
    CFRelease(src);
    if (!image) return nil;
    size_t width = CGImageGetWidth(image), height = CGImageGetHeight(image);
    // Flatten into SDR sRGB. Don't copy private EXIF/GPS or rotate twice.
    CGColorSpaceRef rgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef ctx = width <= 1280 && height <= 1280 && available(start) ?
        CGBitmapContextCreate(NULL, width, height, 8, 0, rgb, (CGBitmapInfo)kCGImageAlphaNoneSkipLast) : NULL;
    CGColorSpaceRelease(rgb);
    if (ctx) CGContextDrawImage(ctx, CGRectMake(0, 0, width, height), image);
    CGImageRelease(image);
    if (!ctx) return nil;
    image = CGBitmapContextCreateImage(ctx);
    CGContextRelease(ctx);
    if (!image) return nil;
    NSMutableData *out = [NSMutableData data];
    CGImageDestinationRef dest = CGImageDestinationCreateWithData((__bridge CFMutableDataRef)out, (CFStringRef)UTTypeJPEG.identifier, 1, NULL);
    BOOL ok = NO;
    if (dest) {
        NSDictionary *encoding = @{(id)kCGImageDestinationLossyCompressionQuality: @0.85};
        CGImageDestinationAddImage(dest, image, (__bridge CFDictionaryRef)encoding);
        ok = CGImageDestinationFinalize(dest);
        CFRelease(dest);
    }
    CGImageRelease(image);
    return ok && out.length && out.length <= HV_PREVIEW_JPEG_MAX ? out : nil;
}

static int openInput(int root, HvPreviewFolder extra, NSString *path) {
    NSArray *parts = [path componentsSeparatedByString:@"/"];
    for (NSString *part in parts)
        if (!part.length || [part isEqual:@"."] || [part isEqual:@".."] || [part isEqual:@".henge"]) return -1;
    if ([path rangeOfString:@"\0"].location != NSNotFound) return -1;
    int base = extra ? extra([parts.firstObject fileSystemRepresentation]) : -ENOENT;
    if (base < 0 && base != -ENOENT) return -1;
    if (base >= 0) {
        if (parts.count == 1) {
            close(base);
            return -1;
        }
        path = [path substringFromIndex:[parts.firstObject length] + 1];
    }
    int fd = openat(base >= 0 ? base : root, path.fileSystemRepresentation, O_RDONLY | O_CLOEXEC | O_NOFOLLOW_ANY | O_NONBLOCK);
    if (base >= 0) close(base);
    return fd;
}

static int render(int root, HvPreviewFolder extra, NSDictionary *job, char *reply, size_t capacity) {
    uint64_t then = clock_gettime_nsec_np(CLOCK_MONOTONIC);
    unsigned start = generation;
    NSString *path = job[@"path"], *batch = job[@"batch"];
    if (![path isKindOfClass:NSString.class] || ![batch isKindOfClass:NSString.class] ||
        ![[[NSUUID alloc] initWithUUIDString:batch].UUIDString isEqual:batch]) return 400;
    for (NSString *key in @[@"slot", @"size", @"seconds", @"nanos", @"changed", @"changedNanos"]) {
        NSNumber *n = job[key];
        if (![n isKindOfClass:NSNumber.class] || ![n isEqualToNumber:@(n.longLongValue)]) return 400;
    }
    long long slot = [job[@"slot"] longLongValue];
    if (slot < 1 || slot > HV_PREVIEW_COUNT) return 400;
    if (!available(start)) return 503;

    int fd = openInput(root, extra, path);
    if (fd < 0) return 404;
    struct stat st;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size < 1 || st.st_size > HV_PREVIEW_MAX_BYTES ||
        st.st_size != [job[@"size"] longLongValue] || st.st_mtimespec.tv_sec != [job[@"seconds"] longLongValue] ||
        st.st_mtimespec.tv_nsec != [job[@"nanos"] longLongValue] ||
        st.st_ctimespec.tv_sec != [job[@"changed"] longLongValue] || st.st_ctimespec.tv_nsec != [job[@"changedNanos"] longLongValue]) {
        close(fd);
        return 409;
    }
    // Read a bounded snapshot. mmap can fault if a card vanishes or a file is truncated.
    NSMutableData *data = [NSMutableData dataWithLength:(NSUInteger)st.st_size];
    size_t pos = 0;
    while (pos < data.length && available(start)) {
        ssize_t n = read(fd, (char *)data.mutableBytes + pos, MIN(1024 * 1024, data.length - pos));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        pos += n;
    }
    close(fd);
    if (!available(start)) return 503;
    if (pos != (size_t)st.st_size) return 409;
    NSData *jpeg = thumbnail(data, start);
    if (!available(start)) return 503;
    if (!jpeg) return 415;

    // Re-resolve after decoding to catch replacement or a share being revoked.
    fd = openInput(root, extra, path);
    if (fd < 0) return 409;
    struct stat now;
    BOOL same = !fstat(fd, &now) && now.st_dev == st.st_dev && now.st_ino == st.st_ino &&
        now.st_size == st.st_size && now.st_mtimespec.tv_sec == st.st_mtimespec.tv_sec &&
        now.st_mtimespec.tv_nsec == st.st_mtimespec.tv_nsec &&
        now.st_ctimespec.tv_sec == st.st_ctimespec.tv_sec &&
        now.st_ctimespec.tv_nsec == st.st_ctimespec.tv_nsec;
    close(fd);
    if (!same) return 409;

    // The caller can only choose a slot in an existing batch under the main
    // share. Publish atomically and never replace a file (even a symlink).
    NSString *dir = [@HV_PREVIEW_FOLDER stringByAppendingString:batch];
    int out = openat(root, dir.fileSystemRepresentation, O_DIRECTORY | O_NOFOLLOW_ANY | O_CLOEXEC);
    if (out < 0) return 409;
    char name[16];
    snprintf(name, sizeof name, "%02lld.jpg", slot);
    NSString *temp = [@".henge-" stringByAppendingString:NSUUID.UUID.UUIDString];
    const char *tmp = temp.fileSystemRepresentation;
    fd = openat(out, tmp, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    BOOL ok = NO;
    if (fd >= 0) {
        size_t written = 0;
        while (written < jpeg.length) {
            ssize_t n = write(fd, (const char *)jpeg.bytes + written, jpeg.length - written);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) break;
            written += n;
        }
        // AppleVirtIOFS supports hard links even when exclusive rename is
        // unavailable. linkat publishes a complete file and fails on collision.
        ok = !close(fd) && written == jpeg.length && available(start) && !linkat(out, tmp, out, name, 0);
        unlinkat(out, tmp, 0);
    }
    close(out);
    if (!ok) return 409;
    double ms = (clock_gettime_nsec_np(CLOCK_MONOTONIC) - then) / 1e6;
    snprintf(reply, capacity, "{\"file\":\"%s\",\"bytes\":%zu,\"ms\":%.2f}", name, (size_t)jpeg.length, ms);
    return 200;
}

// No filenames or user-supplied strings in native diagnostics.
static int report(NSDictionary *job) {
    for (NSString *key in @[@"host", @"guest", @"skipped", @"first", @"p95", @"total", @"cancelled"]) {
        NSNumber *n = job[key];
        if (![n isKindOfClass:NSNumber.class] || n.doubleValue < 0 || n.doubleValue > INT_MAX) return 400;
    }
    int host = [job[@"host"] intValue], guest = [job[@"guest"] intValue], skipped = [job[@"skipped"] intValue];
    if ((int64_t)host + guest + skipped > HV_PREVIEW_COUNT) return 400;
    fprintf(stderr, "henge: previews: host %d, guest %d, skipped %d, first %d ms, p95 %d ms, total %d ms%s\n",
            host, guest, skipped, [job[@"first"] intValue], [job[@"p95"] intValue], [job[@"total"] intValue],
            [job[@"cancelled"] boolValue] ? ", cancelled" : "");
    return 204;
}

int hv_preview_handle(const char *root, HvPreviewFolder extra, const void *body, size_t length,
                      char *reply, size_t capacity) {
    if (!body || !length || length > HV_PREVIEW_BODY || !reply || capacity < 128) return 400;
    if (atomic_flag_test_and_set(&busy)) return 503;
    int status = 400;
    @autoreleasepool {
        NSData *data = [NSData dataWithBytes:body length:length];
        id job = [NSJSONSerialization JSONObjectWithData:data options:0 error:NULL];
        if ([job isKindOfClass:NSDictionary.class] && [job[@"op"] isEqual:@"complete"]) {
            status = report(job);
        } else if ([job isKindOfClass:NSDictionary.class] && [job[@"op"] isEqual:@"render"]) {
            int dir = open(root, O_RDONLY | O_DIRECTORY | O_NOFOLLOW_ANY | O_CLOEXEC);
            if (dir >= 0) {
                status = render(dir, extra, job, reply, capacity);
                close(dir);
            } else status = 404;
        }
    }
    atomic_flag_clear(&busy);
    return status;
}
