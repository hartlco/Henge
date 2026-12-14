#import "guest-preview.h"
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#include <sys/stat.h>
#include <fcntl.h>
#import <ImageIO/ImageIO.h>
#include <unistd.h>

@interface HengePreviews ()
@property(strong) NSPanel *panel;
@property(strong) NSTextField *status;
@property(strong) NSButton *stop, *show, *choose, *ipad, *mac;
@property(strong) NSURL *output;
@property(copy) NSArray<NSString *> *paths;
@property(copy) NSString *root;
@property(copy) HengePreviewRequest request;
@property(atomic) BOOL cancelled;
@property BOOL running, choosing, reopen;
@end

@implementation HengePreviews

static NSString *const PreviewPreference = @"UseIPadForPreviews";

+ (BOOL)useIPadByDefault {
    NSNumber *saved = [NSUserDefaults.standardUserDefaults objectForKey:PreviewPreference];
    return !saved || saved.boolValue;
}

+ (void)setUseIPadByDefault:(BOOL)enabled {
    [NSUserDefaults.standardUserDefaults setBool:enabled forKey:PreviewPreference];
}

static double elapsed(uint64_t start) {
    return (clock_gettime_nsec_np(CLOCK_MONOTONIC) - start) / 1e6;
}

static NSTextField *label(NSView *view, NSRect frame, NSString *text) {
    NSTextField *field = [NSTextField labelWithString:text];
    field.frame = frame;
    field.lineBreakMode = NSLineBreakByTruncatingMiddle;
    [view addSubview:field];
    return field;
}

- (void)chooseFrom:(NSString *)root request:(HengePreviewRequest)request {
    [NSApp activateIgnoringOtherApps:YES];
    if (self.choosing) return;
    if (self.running) {
        // A close cancels after the current file. Don't lose a menu click
        // during that interval or start another writer alongside it.
        if (self.panel) [self.panel makeKeyAndOrderFront:nil];
        else self.reopen = YES;
        return;
    }
    self.choosing = YES;
    BOOL local = !HengePreviews.useIPadByDefault;
    NSArray *paths = [self pickImages:root local:&local];
    self.choosing = NO;
    if (!paths.count) {
        [self.panel makeKeyAndOrderFront:nil];
        return;
    }
    self.paths = paths;
    self.root = root;
    self.request = request;
    [self startLocal:local];
}

- (NSArray<NSString *> *)pickImages:(NSString *)root local:(BOOL *)forceLocal {
    NSOpenPanel *picker = NSOpenPanel.openPanel;
    picker.directoryURL = [NSURL fileURLWithPath:root isDirectory:YES];
    picker.allowedContentTypes = @[UTTypeJPEG, UTTypeHEIC, UTTypeRAWImage];
    picker.allowsMultipleSelection = YES;
    picker.prompt = @"Make Previews";
    picker.message = [NSString stringWithFormat:@"Choose up to %d shared images. RAW files need an embedded preview.", HV_PREVIEW_COUNT];
    NSButton *local = [NSButton checkboxWithTitle:@"Render this batch on Mac" target:nil action:nil];
    local.state = *forceLocal ? NSControlStateValueOn : NSControlStateValueOff;
    picker.accessoryView = local;
    picker.accessoryViewDisclosed = YES;
    if ([picker runModal] != NSModalResponseOK) return nil;
    NSMutableArray *paths = [NSMutableArray array];
    NSString *prefix = [root stringByAppendingString:@"/"];
    for (NSURL *url in picker.URLs) {
        NSString *path = url.URLByResolvingSymlinksInPath.path;
        if (![path hasPrefix:prefix]) break;
        [paths addObject:[path substringFromIndex:prefix.length]];
    }
    if (!paths.count || paths.count != picker.URLs.count || paths.count > HV_PREVIEW_COUNT) {
        NSAlert *alert = [NSAlert new];
        alert.messageText = @"Choose images in the shared folder";
        alert.informativeText = [NSString stringWithFormat:@"Select up to %d images inside %@ or one of its shared folders.", HV_PREVIEW_COUNT, root];
        [alert runModal];
        return nil;
    }
    *forceLocal = local.state == NSControlStateValueOn;
    return paths;
}

- (void)chooseAgain:(id)sender {
    (void)sender;
    [self chooseFrom:self.root request:self.request];
}

- (void)repeatBatch:(NSButton *)sender {
    if (!self.running && !self.choosing && (sender == self.mac || sender == self.ipad))
        [self startLocal:sender == self.mac];
}

- (void)stopBatch:(id)sender {
    (void)sender;
    self.cancelled = YES;
    self.stop.enabled = NO;
    self.status.stringValue = @"Stopping after the current image…";
}

- (void)showFolder:(id)sender {
    (void)sender;
    [NSWorkspace.sharedWorkspace openURL:self.output];
}

- (void)windowWillClose:(NSNotification *)note {
    if (note.object != self.panel) return;
    self.panel = nil;
    self.paths = nil;
    if (self.running) self.cancelled = YES;
}

// Gather all versions before the first decode so a later slot cannot silently
// pick up a file changed while the earlier ones were being rendered.
static NSData *jobBody(NSString *root, NSString *path, NSString *batch, NSUInteger slot, BOOL accurate) {
    struct stat st;
    if (lstat([root stringByAppendingPathComponent:path].fileSystemRepresentation, &st) ||
        !S_ISREG(st.st_mode) || st.st_size <= 0 || st.st_size > HV_PREVIEW_MAX_BYTES) return nil;
    NSMutableDictionary *job = [@{@"op":batch ? @"render" : @"recognize", @"path":path, @"size":@(st.st_size),
                                  @"seconds":@(st.st_mtimespec.tv_sec), @"nanos":@(st.st_mtimespec.tv_nsec),
                                  @"changed":@(st.st_ctimespec.tv_sec), @"changedNanos":@(st.st_ctimespec.tv_nsec)} mutableCopy];
    if (batch) {
        job[@"batch"] = batch;
        job[@"slot"] = @(slot);
    } else {
        job[@"quality"] = accurate ? @"accurate" : @"fast";
    }
    return [NSJSONSerialization dataWithJSONObject:job options:0 error:NULL];
}

static NSDictionary *processImage(NSString *root, NSData *body, HengePreviewRequest request, BOOL recognize, BOOL *native) {
    if (!body.length || body.length > HV_PREVIEW_BODY) return nil;
    int status = 0;
    NSData *response = request ? request(body, &status) : nil;
    *native = status == 200;
    // A changed file or a lost share is not safe to retry. An older host,
    // a busy renderer or unavailable networking can use the same local codec.
    if (!*native && (!status || status == 404 || status == 503 || status == 415 || (recognize && status == 400))) {
        NSMutableData *reply = [NSMutableData dataWithLength:recognize ? HV_PREVIEW_REPLY : 256];
        status = hv_preview_handle(root.fileSystemRepresentation, NULL, body.bytes, body.length, reply.mutableBytes, reply.length);
        if (status == 200) {
            reply.length = strlen(reply.bytes);
            response = reply;
        }
    }
    if (status != 200 || !response.length || response.length >= HV_PREVIEW_REPLY) return nil;
    id result = [NSJSONSerialization JSONObjectWithData:response options:0 error:NULL];
    return [result isKindOfClass:NSDictionary.class] ? result : nil;
}

// Don't follow a replacement link or load an unbounded file from the shared
// folder. Retain only the image needed for the tile, not a full-size decode.
static NSImage *readTile(NSURL *url, NSNumber *size) {
    if (![size isKindOfClass:NSNumber.class] || !size.unsignedLongValue || size.unsignedLongValue > HV_PREVIEW_JPEG_MAX) return nil;
    int fd = open(url.fileSystemRepresentation, O_RDONLY | O_NOFOLLOW_ANY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return nil;
    struct stat st;
    NSMutableData *data = nil;
    if (!fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_size == size.longLongValue) {
        data = [NSMutableData dataWithLength:(NSUInteger)st.st_size];
        size_t pos = 0;
        while (pos < data.length) {
            ssize_t n = read(fd, (char *)data.mutableBytes + pos, data.length - pos);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) break;
            pos += n;
        }
        if (pos != data.length) data = nil;
    }
    close(fd);
    if (!data) return nil;
    CGImageSourceRef src = CGImageSourceCreateWithData((__bridge CFDataRef)data, NULL);
    if (!src) return nil;
    NSDictionary *options = @{(id)kCGImageSourceCreateThumbnailFromImageAlways:@YES,
                              (id)kCGImageSourceThumbnailMaxPixelSize:@324, (id)kCGImageSourceShouldCacheImmediately:@YES};
    CGImageRef image = CGImageSourceCreateThumbnailAtIndex(src, 0, (__bridge CFDictionaryRef)options);
    CFRelease(src);
    if (!image) return nil;
    NSImage *tile = [[NSImage alloc] initWithCGImage:image size:NSZeroSize];
    CGImageRelease(image);
    return tile;
}

- (NSButton *)button:(NSString *)title action:(SEL)action x:(CGFloat)x width:(CGFloat)width {
    NSButton *button = [NSButton buttonWithTitle:title target:self action:action];
    button.frame = NSMakeRect(x, 12, width, 34);
    [self.panel.contentView addSubview:button];
    return button;
}

- (void)startLocal:(BOOL)forceLocal {
    // Reruns remember only the selection. Take a new file snapshot and
    // create a fresh output directory even when the renderer is unchanged.
    NSArray<NSString *> *paths = self.paths;
    NSString *root = self.root;
    HengePreviewRequest request = self.request;
    if (!paths.count || self.running) return;
    uint64_t start = clock_gettime_nsec_np(CLOCK_MONOTONIC);
    self.cancelled = NO;
    self.running = YES;
    NSString *batch = NSUUID.UUID.UUIDString;
    self.output = [[NSURL fileURLWithPath:root isDirectory:YES] URLByAppendingPathComponent:[@HV_PREVIEW_FOLDER stringByAppendingString:batch] isDirectory:YES];
    CGFloat height = 90 + 140 * ((paths.count + 3) / 4);
    NSRect frame = NSMakeRect(0, 0, 700, height);
    if (!self.panel) {
        self.panel = [[NSPanel alloc] initWithContentRect:frame styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable
                                                backing:NSBackingStoreBuffered defer:NO];
        self.panel.releasedWhenClosed = NO;
        self.panel.hidesOnDeactivate = NO;
        self.panel.delegate = self;
        self.panel.title = @"Shared Image Previews";
        [self.panel center];
    } else {
        [self.panel setContentSize:frame.size];
        if (!NSContainsRect(self.panel.screen.visibleFrame, self.panel.frame)) [self.panel center];
        self.panel.contentView = [[NSView alloc] initWithFrame:frame];
    }
    NSView *view = self.panel.contentView;
    self.status = label(view, NSMakeRect(18, 49, 664, 22), @"Checking shared files…");
    self.stop = [self button:@"Cancel" action:@selector(stopBatch:) x:12 width:90];
    self.choose = [self button:@"Choose Images…" action:@selector(chooseAgain:) x:12 width:146];
    self.ipad = [self button:@"Run on iPad" action:@selector(repeatBatch:) x:164 width:122];
    self.mac = [self button:@"Run on Mac" action:@selector(repeatBatch:) x:288 width:122];
    self.choose.hidden = self.ipad.hidden = self.mac.hidden = YES;
    self.show = [self button:@"Show in Finder" action:@selector(showFolder:) x:550 width:136];
    self.show.enabled = NO;
    NSMutableArray<NSImageView *> *tiles = [NSMutableArray array];
    for (NSUInteger i = 0; i < paths.count; i++) {
        CGFloat x = 14 + (i % 4) * 169, y = height - 122 - (i / 4) * 140;
        NSImageView *tile = [[NSImageView alloc] initWithFrame:NSMakeRect(x, y, 162, 110)];
        tile.imageScaling = NSImageScaleProportionallyUpOrDown;
        [view addSubview:tile];
        [tiles addObject:tile];
        label(view, NSMakeRect(x, y - 22, 162, 19), [NSString stringWithFormat:@"%02zu  %@", i + 1, paths[i].lastPathComponent]);
    }
    [self.panel makeKeyAndOrderFront:nil];
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        if (mkdir(self.output.fileSystemRepresentation, 0700)) {
            dispatch_async(dispatch_get_main_queue(), ^{
                self.status.stringValue = @"Couldn’t create a folder for the previews.";
                [self finish];
            });
            return;
        }
        NSMutableArray *jobs = [NSMutableArray array];
        for (NSString *path in paths) {
            if (self.cancelled) break;
            [jobs addObject:jobBody(root, path, batch, jobs.count + 1, NO) ?: NSData.data];
        }
        NSUInteger host = 0, local = 0, failed = 0;
        NSMutableArray<NSNumber *> *times = [NSMutableArray array];
        __block double first = 0;
        for (NSUInteger i = 0; !self.cancelled && i < jobs.count; i++) @autoreleasepool {
            BOOL native = NO;
            uint64_t item = clock_gettime_nsec_np(CLOCK_MONOTONIC);
            NSDictionary *result = processImage(root, jobs[i], forceLocal ? nil : request, NO, &native);
            NSString *file = [NSString stringWithFormat:@"%02zu.jpg", i + 1];
            NSURL *url = [self.output URLByAppendingPathComponent:file];
            NSImage *image = [file isEqual:result[@"file"]] ? readTile(url, result[@"bytes"]) : nil;
            if (!image) failed++;
            else if (native) host++;
            else local++;
            dispatch_sync(dispatch_get_main_queue(), ^{
                if (image) tiles[i].image = image;
                else label(view, tiles[i].frame, @"Preview unavailable").alignment = NSTextAlignmentCenter;
                self.show.enabled = host + local > 0;
                self.status.stringValue = [NSString stringWithFormat:@"%zu of %zu   •   %zu on iPad   •   %zu on Mac   •   %zu skipped",
                                           i + 1, paths.count, host, local, failed];
                [view displayIfNeeded];
                if (image) {
                    if (!times.count) first = elapsed(start);
                    [times addObject:@(elapsed(item))];
                }
                NSLog(@"Henge preview %zu %@ render=%@ ms item=%.1f ms elapsed=%.1f ms", i + 1,
                      !image ? @"skipped" : native ? @"host" : @"guest", result[@"ms"], elapsed(item), elapsed(start));
            });
        }
        if (!host && !local) rmdir(self.output.fileSystemRepresentation);
        // Use the same whole milliseconds in the panel and native report.
        NSInteger total = (NSInteger)elapsed(start);
        [times sortUsingSelector:@selector(compare:)];
        NSNumber *p95 = times.count ? times[(times.count * 95 - 1) / 100] : @0;
        NSDictionary *summary = @{@"op":@"complete", @"host":@(host), @"guest":@(local), @"skipped":@(failed),
                                  @"first":@(first), @"p95":p95, @"total":@(total), @"cancelled":@(self.cancelled)};
        dispatch_async(dispatch_get_main_queue(), ^{
            if (!self.cancelled) self.status.stringValue = [self.status.stringValue stringByAppendingFormat:@"   •   %ld ms", (long)total];
            [self finish];
        });
        int status = 0;
        if (request) request([NSJSONSerialization dataWithJSONObject:summary options:0 error:NULL], &status);
    });
}

- (void)finish {
    self.running = NO;
    self.stop.hidden = YES;
    self.choose.hidden = self.ipad.hidden = self.mac.hidden = NO;
    if (self.cancelled) self.status.stringValue = self.show.enabled ? @"Stopped. Completed previews are still available." : @"Stopped.";
    if (self.reopen) {
        self.reopen = NO;
        [self chooseFrom:self.root request:self.request];
    }
}

@end

@interface HengeTextRecognition ()
@property(strong) NSPanel *panel;
@property(strong) NSTextView *text;
@property(strong) NSTextField *status;
@property(strong) NSButton *clipboardButton, *choose;
@property(copy) NSString *root;
@property(copy) HengePreviewRequest request;
@property BOOL running, choosing, reopen;
@end

@implementation HengeTextRecognition

- (NSString *)pickImage:(NSString *)root local:(BOOL *)local accurate:(BOOL *)accurate {
    NSOpenPanel *picker = NSOpenPanel.openPanel;
    picker.directoryURL = [NSURL fileURLWithPath:root isDirectory:YES];
    picker.allowedContentTypes = @[UTTypeJPEG, UTTypeHEIC, UTTypePNG];
    picker.prompt = @"Recognize Text";
    picker.message = @"Choose a shared image. Henge reads the text on iPad when available, or on this Mac.";
    NSButton *mac = [NSButton checkboxWithTitle:@"Recognize on Mac" target:nil action:nil];
    NSButton *quality = [NSButton checkboxWithTitle:@"Use accurate recognition (slower)" target:nil action:nil];
    NSStackView *options = [NSStackView stackViewWithViews:@[quality, mac]];
    options.orientation = NSUserInterfaceLayoutOrientationVertical;
    options.alignment = NSLayoutAttributeLeading;
    options.frame = (NSRect){NSZeroPoint, options.fittingSize};
    picker.accessoryView = options;
    picker.accessoryViewDisclosed = YES;
    if ([picker runModal] != NSModalResponseOK) return nil;
    NSString *prefix = [root stringByAppendingString:@"/"];
    NSString *path = picker.URL.URLByResolvingSymlinksInPath.path;
    if (![path hasPrefix:prefix]) {
        NSAlert *alert = [NSAlert new];
        alert.messageText = @"Choose an image in the shared folder";
        alert.informativeText = [NSString stringWithFormat:@"Select a JPEG, HEIC or PNG inside %@ or one of its shared folders.", root];
        [alert runModal];
        return nil;
    }
    *local = mac.state == NSControlStateValueOn;
    *accurate = quality.state == NSControlStateValueOn;
    return [path substringFromIndex:prefix.length];
}

- (void)makePanel {
    self.panel = [[NSPanel alloc] initWithContentRect:NSMakeRect(0, 0, 540, 380)
        styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskResizable
        backing:NSBackingStoreBuffered defer:NO];
    self.panel.delegate = self;
    self.panel.releasedWhenClosed = NO;
    self.panel.hidesOnDeactivate = NO;
    self.panel.contentMinSize = NSMakeSize(360, 200);
    [self.panel center];
    NSView *view = self.panel.contentView;
    self.status = label(view, NSMakeRect(18, 344, 504, 20), @"");
    self.status.autoresizingMask = NSViewWidthSizable | NSViewMinYMargin;
    NSScrollView *scroll = NSTextView.scrollableTextView;
    scroll.frame = NSMakeRect(18, 56, 504, 278);
    scroll.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
    scroll.borderType = NSBezelBorder;
    self.text = (NSTextView *)scroll.documentView;
    self.text.richText = NO;
    self.text.editable = NO;
    self.text.selectable = YES;
    self.text.font = [NSFont systemFontOfSize:15];
    self.text.textContainerInset = NSMakeSize(8, 8);
    [view addSubview:scroll];
    self.choose = [NSButton buttonWithTitle:@"Choose Another…" target:self action:@selector(chooseAgain:)];
    self.choose.frame = NSMakeRect(12, 12, 158, 32);
    [view addSubview:self.choose];
    self.clipboardButton = [NSButton buttonWithTitle:@"Copy Text" target:self action:@selector(copyText:)];
    self.clipboardButton.frame = NSMakeRect(414, 12, 114, 32);
    self.clipboardButton.autoresizingMask = NSViewMinXMargin;
    [view addSubview:self.clipboardButton];
}

- (void)chooseAgain:(id)sender {
    (void)sender;
    [self chooseFrom:self.root request:self.request];
}

- (void)chooseFrom:(NSString *)root request:(HengePreviewRequest)request {
    [NSApp activateIgnoringOtherApps:YES];
    if (self.choosing) return;
    if (self.running) {
        if (self.panel) [self.panel makeKeyAndOrderFront:nil];
        else self.reopen = YES;
        return;
    }
    self.choosing = YES;
    BOOL local = NO, accurate = NO;
    NSString *path = [self pickImage:root local:&local accurate:&accurate];
    self.choosing = NO;
    if (!path) {
        [self.panel makeKeyAndOrderFront:nil];
        return;
    }
    self.root = root;
    self.request = request;
    if (!self.panel) [self makePanel];
    self.panel.title = [@"Recognized Text — " stringByAppendingString:path.lastPathComponent];
    self.text.string = @"";
    self.status.stringValue = accurate ? @"Recognizing text… The first image may take a moment." : @"Recognizing text…";
    self.choose.enabled = self.clipboardButton.enabled = NO;
    self.running = YES;
    [self.panel makeKeyAndOrderFront:nil];
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        BOOL native = NO;
        NSData *body = jobBody(root, path, nil, 0, accurate);
        NSDictionary *result = processImage(root, body, local ? nil : request, YES, &native);
        NSString *text = [result[@"text"] isKindOfClass:NSString.class] ? result[@"text"] : nil;
        dispatch_async(dispatch_get_main_queue(), ^{
            self.running = NO;
            if (self.reopen) {
                self.reopen = NO;
                [self chooseAgain:nil];
                return;
            }
            if (!self.panel) return;
            self.text.string = text ?: @"";
            [self.text scrollRangeToVisible:NSMakeRange(0, 0)];
            self.choose.enabled = YES;
            self.clipboardButton.enabled = text.length > 0;
            self.status.stringValue = !text ? @"Couldn’t read this image. Check the file and try again." :
                !text.length ? (accurate ? @"No text found." : @"No text found. Try accurate recognition.") :
                native ? @"Recognized on iPad" : @"Recognized on Mac";
        });
    });
}

- (void)copyText:(id)sender {
    (void)sender;
    if (!self.text.string.length) return;
    NSPasteboard *board = NSPasteboard.generalPasteboard;
    [board clearContents];
    if ([board setString:self.text.string forType:NSPasteboardTypeString]) self.status.stringValue = @"Text copied";
}

- (void)windowWillClose:(NSNotification *)note {
    if (note.object != self.panel) return;
    self.panel = nil;
    self.text = nil;
    self.status = nil;
    self.choose = self.clipboardButton = nil;
}
@end
