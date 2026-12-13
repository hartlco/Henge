// AppKit integration test for a graphical macOS session. Only the picker is
// scripted. Use the real panel buttons, renderer, file checks and completion.
#import "guest-preview.h"
#include <assert.h>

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

int main(void) {
    @autoreleasepool {
        NSApplication *app = NSApplication.sharedApplication;
        app.activationPolicy = NSApplicationActivationPolicyAccessory;
        [app finishLaunching];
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
        assert([fm removeItemAtPath:root error:NULL]);
        puts("Guest preview reruns, fresh inputs, picker and close/reopen passed");
    }
}
