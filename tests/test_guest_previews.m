// AppKit integration test for a graphical macOS session. Only the picker is
// scripted. Use the real panel buttons, renderer, file checks and completion.
#import "guest-preview.h"
#import "guest-request.h"
#include <assert.h>
#include <sys/mount.h>

@interface HengePreviews (Test)
@property(readonly) NSPanel *panel;
@property(readonly) NSURL *output;
@property(readonly) NSButton *choose, *ipad, *mac;
@property(readonly) NSTextField *status;
@property(readonly) BOOL running;
@end

@interface ScriptedPreviews : HengePreviews
@property(copy) NSArray<NSString *> *selection;
@property NSInteger picks;
@end

@implementation ScriptedPreviews
- (NSArray<NSString *> *)pickImages:(NSString *)root local:(BOOL *)local {
    (void)root;
    self.picks++;
    (void)local; // Accept the proposed default just like confirming without a change.
    return self.selection;
}
@end

static void waitForBatch(ScriptedPreviews *controller) {
    NSDate *timeout = [NSDate dateWithTimeIntervalSinceNow:30];
    do {
        assert(timeout.timeIntervalSinceNow > 0);
        [NSRunLoop.currentRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.03]];
    } while (controller.running);
    assert(controller.panel && !controller.ipad.hidden && !controller.mac.hidden && !controller.choose.hidden);
}

static NSData *result(NSURL *folder) {
    NSData *image = [NSData dataWithContentsOfURL:[folder URLByAppendingPathComponent:@"01.jpg"]];
    assert(image.length);
    return image;
}

static void writeImage(NSString *file, unsigned char shade) {
    NSBitmapImageRep *bitmap = [[NSBitmapImageRep alloc] initWithBitmapDataPlanes:NULL pixelsWide:40 pixelsHigh:30
        bitsPerSample:8 samplesPerPixel:3 hasAlpha:NO isPlanar:NO colorSpaceName:NSCalibratedRGBColorSpace bytesPerRow:0 bitsPerPixel:0];
    memset(bitmap.bitmapData, shade, bitmap.bytesPerPlane);
    NSData *data = [bitmap representationUsingType:NSBitmapImageFileTypeJPEG properties:@{}];
    assert([data writeToFile:file atomically:YES]);
}

@interface HengeTextRecognition (Test)
@property(readonly) NSPanel *panel;
@property(readonly) NSTextView *text;
@property(readonly) NSButton *choose, *clipboardButton;
@property(readonly) NSTextField *status;
@property(readonly) BOOL running;
@end

@interface ScriptedText : HengeTextRecognition
@property BOOL local, accurate;
@property(copy) NSString *selection;
@end

@implementation ScriptedText
- (NSString *)pickImage:(NSString *)root local:(BOOL *)local accurate:(BOOL *)accurate {
    (void)root;
    *local = self.local;
    *accurate = self.accurate;
    return self.selection;
}
@end

static void waitForText(ScriptedText *controller) {
    NSDate *timeout = [NSDate dateWithTimeIntervalSinceNow:90];
    while (controller.running) {
        assert(timeout.timeIntervalSinceNow > 0);
        [NSRunLoop.currentRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.03]];
    }
}

static NSString *pageLine(int row) {
    return [NSString stringWithFormat:@"Library reading room reservation number %d", 720 + row];
}

static void writePage(NSString *file) {
    NSBitmapImageRep *page = [[NSBitmapImageRep alloc] initWithBitmapDataPlanes:NULL pixelsWide:1400 pixelsHigh:1000
        bitsPerSample:8 samplesPerPixel:4 hasAlpha:YES isPlanar:NO colorSpaceName:NSCalibratedRGBColorSpace bytesPerRow:0 bitsPerPixel:0];
    [NSGraphicsContext saveGraphicsState];
    NSGraphicsContext.currentContext = [NSGraphicsContext graphicsContextWithBitmapImageRep:page];
    [NSColor.whiteColor setFill];
    NSRectFill(NSMakeRect(0, 0, 1400, 1000));
    for (int i = 0; i < 12; i++) {
        NSString *line = pageLine(i);
        [line drawAtPoint:NSMakePoint(48, 906 - i * 78)
           withAttributes:@{NSFontAttributeName:[NSFont systemFontOfSize:44], NSForegroundColorAttributeName:NSColor.blackColor}];
    }
    [NSGraphicsContext restoreGraphicsState];
    assert([[page representationUsingType:NSBitmapImageFileTypePNG properties:@{}] writeToFile:file atomically:YES]);
}

static void testText(NSString *root) {
    NSString *file = [root stringByAppendingPathComponent:@"page.png"];
    writePage(file);
    NSArray *before = [NSFileManager.defaultManager contentsOfDirectoryAtPath:root error:NULL];
    ScriptedText *t = [ScriptedText new];
    t.selection = @"page.png";
    __block int calls = 0, failure = 0;
    HengePreviewRequest post = ^NSData *(NSData *body, int *status) {
        calls++;
        id job = [NSJSONSerialization JSONObjectWithData:body options:0 error:NULL];
        assert([job[@"op"] isEqual:@"recognize"] && !job[@"slot"] && !job[@"batch"]);
        assert([job[@"quality"] isEqual:failure == 409 ? @"accurate" : @"fast"]);
        if (failure) {
            *status = failure;
            return failure == 200 ? [@"{\"text\":[]}" dataUsingEncoding:NSUTF8StringEncoding] : nil;
        }
        NSMutableData *data = [NSMutableData dataWithLength:HV_PREVIEW_REPLY];
        *status = hv_preview_handle(root.fileSystemRepresentation, NULL, body.bytes, body.length, data.mutableBytes, data.length);
        assert(*status == 200);
        char small[256];
        assert(hv_preview_handle(root.fileSystemRepresentation, NULL, body.bytes, body.length, small, sizeof small) == 413);
        data.length = strlen(data.bytes);
        return data;
    };
    [t chooseFrom:root request:post];
    [t chooseFrom:root request:post];
    assert(!t.clipboardButton.enabled);
    waitForText(t);
    assert(calls == 1 && [t.status.stringValue containsString:@"iPad"]);
    assert(t.clipboardButton.enabled && t.text.selectable && !t.text.editable);
    assert(t.text.string.length > 256 && [t.text.string containsString:@"reading room"]);
    failure = 400; // A host that only knows the preview operation.
    [t.choose performClick:nil];
    waitForText(t);
    assert(calls == 2 && [t.status.stringValue containsString:@"Mac"] && t.text.string.length > 256);
    t.accurate = YES;
    failure = 409; // Changed input. Never fall back to another version.
    [t.choose performClick:nil];
    waitForText(t);
    assert(calls == 3 && !t.text.string.length && !t.clipboardButton.enabled);
    t.accurate = NO;
    failure = 200; // Reject malformed success.
    [t.choose performClick:nil];
    waitForText(t);
    assert(calls == 4 && !t.text.string.length && !t.clipboardButton.enabled);
    t.local = YES;
    t.selection = @"one.jpg"; // Blank white image
    [t.choose performClick:nil];
    waitForText(t);
    assert(calls == 4 && [t.status.stringValue hasPrefix:@"No text found."] && !t.clipboardButton.enabled);
    t.local = NO;
    [t chooseFrom:root request:post];
    [t.panel close];
    waitForText(t);
    assert(!t.panel && !t.text);
    NSArray *after = [NSFileManager.defaultManager contentsOfDirectoryAtPath:root error:NULL];
    assert([[NSSet setWithArray:before] isEqual:[NSSet setWithArray:after]]);
    puts("Text recognition, old host fallback, stale and empty results, close and no output files passed");
}

// Optional end-to-end run in a Henge guest. The standard test never uses
// the network or a shared disk. Only this generated page is timed.
static int compareText(BOOL accurate) {
    NSString *root = @"/Volumes/My Shared Files";
    struct statfs fs;
    if (statfs(root.fileSystemRepresentation, &fs) || strcmp(fs.f_fstypename, "AppleVirtIOFS") ||
        strcmp(fs.f_mntonname, root.fileSystemRepresentation)) {
        fputs("Run the comparison in a Henge Mac with My Shared Files mounted.\n", stderr);
        return 2;
    }
    NSString *name = [NSUUID.UUID.UUIDString stringByAppendingPathExtension:@"png"];
    NSString *file = [root stringByAppendingPathComponent:name];
    writePage(file);
    ScriptedText *t = [ScriptedText new];
    t.accurate = accurate;
    t.selection = name;
    __block int code;
    HengePreviewRequest post = ^NSData *(NSData *body, int *status) {
        NSData *reply = request(@"POST", @HV_PREVIEW_PATH, @"application/json", body, status, NULL);
        code = *status;
        return reply;
    };
    BOOL ok = YES;
    const BOOL local[] = {NO, YES, YES, NO, NO, YES, NO, YES, YES, NO};
    for (unsigned i = 0; i < sizeof local / sizeof *local; i++) @autoreleasepool {
        code = 0;
        t.local = local[i];
        uint64_t start = clock_gettime_nsec_np(CLOCK_MONOTONIC);
        [t chooseFrom:root request:post];
        waitForText(t);
        double ms = (clock_gettime_nsec_np(CLOCK_MONOTONIC) - start) / 1e6;
        int matches = 0;
        for (int j = 0; j < 12; j++) {
            NSString *line = pageLine(j);
            if ([t.text.string containsString:line]) matches++;
        }
        printf("ocr %u %s %d %.3f %d %lu\n", i + 1, t.local ? "guest" : "host", code, ms, matches, (unsigned long)t.text.string.length);
        if (matches != 12 || (!t.local && code != 200)) ok = NO;
    }
    [t.panel close];
    return unlink(file.fileSystemRepresentation) || !ok;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        NSApplication *app = NSApplication.sharedApplication;
        app.activationPolicy = NSApplicationActivationPolicyAccessory;
        [app finishLaunching];
        if (argc == 3 && !strcmp(argv[1], "--compare-ocr") &&
            (!strcmp(argv[2], "fast") || !strcmp(argv[2], "accurate"))) return compareText(!strcmp(argv[2], "accurate"));
        if (argc != 1) return 2;
        char tmp[PATH_MAX];
        assert(realpath(NSTemporaryDirectory().fileSystemRepresentation, tmp));
        NSString *root = [@(tmp) stringByAppendingPathComponent:NSUUID.UUID.UUIDString];
        NSFileManager *fm = NSFileManager.defaultManager;
        assert([fm createDirectoryAtPath:root withIntermediateDirectories:NO attributes:nil error:NULL]);
        NSString *original = [root stringByAppendingPathComponent:@"one.jpg"];
        writeImage(original, 0);
        assert(HengePreviews.useIPadByDefault);
        ScriptedPreviews *p = [ScriptedPreviews new];
        p.selection = @[@"one.jpg"];
        __block int hostCalls = 0;
        HengePreviewRequest request = ^NSData *(NSData *body, int *status) {
            NSDictionary *job = [NSJSONSerialization JSONObjectWithData:body options:0 error:NULL];
            if ([job[@"op"] isEqual:@"complete"]) {
                *status = 204;
                return nil;
            }
            hostCalls++;
            char reply[256];
            *status = hv_preview_handle(root.fileSystemRepresentation, NULL, body.bytes, body.length, reply, sizeof reply);
            return *status == 200 ? [NSData dataWithBytes:reply length:strlen(reply)] : nil;
        };
        [p chooseFrom:root request:request];
        [p chooseFrom:root request:request]; // active batch only gets focus
        assert(p.picks == 1);
        waitForBatch(p);
        NSURL *first = p.output;
        NSData *before = result(first);
        assert(hostCalls == 1 && [p.status.stringValue containsString:@"1 on iPad"]);

        [p.mac performClick:nil];
        waitForBatch(p);
        NSURL *second = p.output;
        assert(hostCalls == 1 && [p.status.stringValue containsString:@"1 on Mac"]);
        assert(![first isEqual:second] && [before isEqual:result(second)]);

        writeImage(original, 255);
        [p.ipad performClick:nil];
        waitForBatch(p);
        assert(hostCalls == 2 && p.picks == 1);
        assert(![p.output isEqual:second] && ![before isEqual:result(p.output)]);
        assert([before isEqual:result(first)] && [before isEqual:result(second)]);

        p.selection = nil;
        NSURL *last = p.output;
        [p chooseFrom:root request:request]; // menu while completed, then cancel picker
        assert(p.picks == 2 && p.panel && [last isEqual:p.output] && !p.running);
        p.selection = @[@"one.jpg"];
        HengePreviews.useIPadByDefault = NO;
        [p.choose performClick:nil];
        waitForBatch(p);
        assert(p.picks == 3 && ![last isEqual:p.output]);
        assert(hostCalls == 2 && [p.status.stringValue containsString:@"1 on Mac"]);
        [p.ipad performClick:nil];
        waitForBatch(p);
        assert(hostCalls == 3 && !HengePreviews.useIPadByDefault);
        HengePreviews.useIPadByDefault = YES;

        [p chooseFrom:root request:request];
        [p.panel close]; // reopen while the worker is still winding down
        [p chooseFrom:root request:request];
        waitForBatch(p);
        assert(p.picks == 5 && [p.status.stringValue containsString:@"1 on iPad"]);
        [p.panel close];
        assert(!p.panel);
        testText(root);
        assert([fm removeItemAtPath:root error:NULL]);
        puts("Guest preview reruns, fresh inputs, picker and close/reopen passed");
    }
    return 0;
}
