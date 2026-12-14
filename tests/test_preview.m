#import "preview.h"
#import <Foundation/Foundation.h>
#import <ImageIO/ImageIO.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#include <assert.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

static NSString *root, *card, *batch, *out;
static int remaining;

static int extra(const char *name) {
    if (strcmp(name, "Card") || !remaining) return -ENOENT;
    remaining--;
    // A second job must fail fast while this one is resolving a share.
    char reply[256];
    assert(hv_preview_handle(root.fileSystemRepresentation, NULL, "{}", 2, reply, sizeof reply) == 503);
    return open(card.fileSystemRepresentation, O_DIRECTORY);
}

static void fixture(NSString *file, UTType *type) {
    CGColorSpaceRef rgb = CGColorSpaceCreateWithName(kCGColorSpaceDisplayP3);
    CGContextRef ctx = CGBitmapContextCreate(NULL, 1600, 800, 8, 0, rgb, (CGBitmapInfo)kCGImageAlphaNoneSkipLast);
    CGContextSetRGBFillColor(ctx, 1, 0.3, 0, 1);
    CGContextFillRect(ctx, CGRectMake(0, 0, 1600, 800));
    CGImageRef image = CGBitmapContextCreateImage(ctx);
    NSURL *url = [NSURL fileURLWithPath:file];
    CGImageDestinationRef dest = CGImageDestinationCreateWithURL((__bridge CFURLRef)url, (__bridge CFStringRef)type.identifier, 1, NULL);
    assert(dest);
    NSDictionary *options = @{(id)kCGImagePropertyOrientation:@6, (id)kCGImagePropertyGPSDictionary:@{(id)kCGImagePropertyGPSLatitude:@40}};
    CGImageDestinationAddImage(dest, image, (__bridge CFDictionaryRef)options);
    assert(CGImageDestinationFinalize(dest));
    CFRelease(dest);
    CGImageRelease(image);
    CGContextRelease(ctx);
    CGColorSpaceRelease(rgb);
}

static NSMutableDictionary *job(NSString *file, NSString *relative, int slot) {
    struct stat st;
    assert(!stat(file.fileSystemRepresentation, &st));
    return [@{@"op":@"render", @"batch":batch, @"path":relative, @"slot":@(slot), @"size":@(st.st_size),
              @"seconds":@(st.st_mtimespec.tv_sec), @"nanos":@(st.st_mtimespec.tv_nsec),
              @"changed":@(st.st_ctimespec.tv_sec), @"changedNanos":@(st.st_ctimespec.tv_nsec)} mutableCopy];
}

static int render(NSDictionary *job) {
    NSData *body = [NSJSONSerialization dataWithJSONObject:job options:0 error:NULL];
    char reply[256];
    int status = hv_preview_handle(root.fileSystemRepresentation, extra, body.bytes, body.length, reply, sizeof reply);
    if (status == 200) {
        NSData *data = [NSData dataWithBytes:reply length:strlen(reply)];
        NSDictionary *record = [NSJSONSerialization JSONObjectWithData:data options:0 error:NULL];
        NSString *name = [NSString stringWithFormat:@"%02d.jpg", [job[@"slot"] intValue]];
        assert([record[@"file"] isEqual:name] && record[@"ms"]);
        NSURL *url = [NSURL fileURLWithPath:[out stringByAppendingPathComponent:name]];
        assert([record[@"bytes"] unsignedLongValue] == [NSData dataWithContentsOfURL:url].length);
        CGImageSourceRef src = CGImageSourceCreateWithURL((__bridge CFURLRef)url, NULL);
        assert(src && CFEqual(CGImageSourceGetType(src), (__bridge CFStringRef)UTTypeJPEG.identifier));
        NSDictionary *props = CFBridgingRelease(CGImageSourceCopyPropertiesAtIndex(src, 0, NULL));
        assert([props[(id)kCGImagePropertyPixelWidth] intValue] == 640 && [props[(id)kCGImagePropertyPixelHeight] intValue] == 1280);
        assert(!props[(id)kCGImagePropertyGPSDictionary]);
        assert([props[(id)kCGImagePropertyOrientation] intValue] <= 1);
        assert([props[(id)kCGImagePropertyProfileName] containsString:@"sRGB"]);
        CFRelease(src);
    }
    return status;
}

int main(void) {
    @autoreleasepool {
        NSFileManager *fm = NSFileManager.defaultManager;
        batch = NSUUID.UUID.UUIDString;
        char temp[PATH_MAX];
        assert(realpath(NSTemporaryDirectory().fileSystemRepresentation, temp));
        NSString *dir = [@(temp) stringByAppendingPathComponent:batch];
        root = [dir stringByAppendingPathComponent:@"Shared"];
        card = [dir stringByAppendingPathComponent:@"External"];
        out = [root stringByAppendingPathComponent:[@HV_PREVIEW_FOLDER stringByAppendingString:batch]];
        assert([fm createDirectoryAtPath:out withIntermediateDirectories:YES attributes:nil error:NULL]);
        assert([fm createDirectoryAtPath:card withIntermediateDirectories:YES attributes:nil error:NULL]);
        NSString *jpg = [root stringByAppendingPathComponent:@"test.jpg"], *heic = [card stringByAppendingPathComponent:@"test.heic"];
        fixture(jpg, UTTypeJPEG);
        fixture(heic, UTTypeHEIC);
        NSData *before = [NSData dataWithContentsOfFile:jpg];
        NSMutableDictionary *j = job(jpg, @"test.jpg", 1);
        assert(render(@{@"op":@"unknown"}) == 400);
        assert(render(@{@"op":@"complete"}) == 400);
        assert(render(@{@"op":@"complete", @"host":@1, @"guest":@0, @"skipped":@0,
                        @"first":@20, @"p95":@18, @"total":@21, @"cancelled":@NO}) == 204);
        assert(render(j) == 200);
        assert(render(j) == 409); // No overwriting an earlier result.
        assert([before isEqual:[NSData dataWithContentsOfFile:jpg]]);
        j[@"slot"] = @2;
        j[@"nanos"] = @(-1);
        assert(render(j) == 409);
        j = job(jpg, @"test.jpg", 2);
        j[@"changedNanos"] = @(-1);
        assert(render(j) == 409);
        j = job(jpg, @"test.jpg", HV_PREVIEW_COUNT + 1);
        assert(render(j) == 400);
        j[@"slot"] = @2;
        j[@"batch"] = @"../External";
        assert(render(j) == 400);
        assert(!symlink(card.fileSystemRepresentation, [root stringByAppendingPathComponent:@"link"].fileSystemRepresentation));
        assert(!symlink(heic.fileSystemRepresentation, [root stringByAppendingPathComponent:@"file"].fileSystemRepresentation));
        for (NSString *path in @[heic, @"../External/test.heic", @"link/test.heic", @"file", @"file\0more", @"./test.jpg"]) {
            j = job(heic, path, 2);
            assert(render(j) != 200);
            j[@"op"] = @"recognize";
            assert(render(j) != 200);
        }
        remaining = 1; // Card disappears between opening and publication.
        j = job(heic, @"Card/test.heic", 2);
        assert(render(j) == 409);
        remaining = 2;
        assert(render(j) == 200);
        NSString *bad = [root stringByAppendingPathComponent:@"bad.jpg"];
        assert([@"broken" writeToFile:bad atomically:YES encoding:NSUTF8StringEncoding error:NULL]);
        j = job(bad, @"bad.jpg", 3);
        assert(render(j) == 415);
        j[@"op"] = @"recognize";
        [j removeObjectsForKeys:@[@"slot", @"batch"]];
        j[@"quality"] = @42;
        assert(render(j) == 400);
        j[@"quality"] = @"fast";
        assert(render(j) == 415);
        j[@"nanos"] = @(-1);
        assert(render(j) == 409);
        assert(!truncate(bad.fileSystemRepresentation, HV_PREVIEW_MAX_BYTES + 1));
        assert(render(job(bad, @"bad.jpg", 3)) == 409);
        NSString *occupied = [out stringByAppendingPathComponent:@"03.jpg"];
        assert(!symlink(jpg.fileSystemRepresentation, occupied.fileSystemRepresentation));
        assert(render(job(heic, @"../External/test.heic", 3)) == 404);
        assert(render(job(jpg, @"test.jpg", 3)) == 409);
        assert([before isEqual:[NSData dataWithContentsOfFile:jpg]]);
        assert([fm destinationOfSymbolicLinkAtPath:occupied error:NULL]);
        batch = NSUUID.UUID.UUIDString;
        NSString *alias = [root stringByAppendingPathComponent:[@HV_PREVIEW_FOLDER stringByAppendingString:batch]];
        assert(!symlink(card.fileSystemRepresentation, alias.fileSystemRepresentation));
        assert(render(job(jpg, @"test.jpg", 3)) == 409);
        assert([fm removeItemAtPath:dir error:NULL]);
        puts("Shared previews, orientation, removal, bounds and isolation passed");
    }
}
