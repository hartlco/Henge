/* A normal Mac client, run in a fresh directory by bench_daily.sh. No Henge
   dependency. The text, color-tagged photos and PDF are generated locally. */
#import <Accelerate/Accelerate.h>
#import <AppKit/AppKit.h>
#import <ImageIO/ImageIO.h>
#import <PDFKit/PDFKit.h>
#import <WebKit/WebKit.h>
#include <CommonCrypto/CommonDigest.h>
#include <time.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "failed line %d: %s\n", __LINE__, #x); exit(1); } } while (0)
enum { Count = 12, Width = 1536, Height = 1024 };
static NSString *const paragraph = @"On Friday our group followed the trail along the river, stopping at the "
    "old bridge to sketch the view. The next train leaves at noon. Please bring the field notes and a map.\n\n";

static NSURL *photo(int i) {
    return [NSURL fileURLWithPath:[NSString stringWithFormat:@"assets/frame%02d.jpg", i]];
}

static void prepare(void) {
    CHECK([NSFileManager.defaultManager createDirectoryAtPath:@"assets" withIntermediateDirectories:NO
                                                  attributes:nil error:NULL]);
    CGRect paper = CGRectMake(0, 0, 612, 792);
    CGContextRef pdf = CGPDFContextCreateWithURL((__bridge CFURLRef)[NSURL fileURLWithPath:@"assets/notes.pdf"], &paper, NULL);
    CHECK(pdf);
    NSMutableString *text = [NSMutableString string];
    for (int i = 0; i < Count; i++) @autoreleasepool {
        CGColorSpaceRef space = CGColorSpaceCreateWithName(i % 2 ? kCGColorSpaceDisplayP3 : kCGColorSpaceSRGB);
        CGContextRef ctx = CGBitmapContextCreate(NULL, Width, Height, 8, Width * 4, space,
                                                 kCGImageAlphaNoneSkipLast | kCGBitmapByteOrder32Big);
        CGColorSpaceRelease(space);
        CHECK(ctx);
        uint8_t *base = CGBitmapContextGetData(ctx);
        for (int y = 0; y < Height; y++) for (int x = 0; x < Width; x++) {
            uint8_t *p = base + (y * Width + x) * 4;
            p[0] = x / 7 + 11 * i;
            p[1] = y / 6 + 7 * i;
            p[2] = ((x + 50 * i) ^ y) / 8;
            p[3] = 255;
        }
        CGImageRef image = CGBitmapContextCreateImage(ctx);
        CGContextRelease(ctx);
        CHECK(image);
        CGImageDestinationRef file = CGImageDestinationCreateWithURL((__bridge CFURLRef)photo(i), CFSTR("public.jpeg"), 1, NULL);
        CHECK(file);
        CGImageDestinationAddImage(file, image, NULL);
        CHECK(CGImageDestinationFinalize(file));
        CFRelease(file);
        CGPDFContextBeginPage(pdf, NULL);
        CGContextDrawImage(pdf, CGRectMake(36, 396, 540, 360), image);
        CGImageRelease(image);
        [NSGraphicsContext saveGraphicsState];
        NSGraphicsContext.currentContext = [NSGraphicsContext graphicsContextWithCGContext:pdf flipped:NO];
        for (int j = 0; j < 5; j++) {
            [paragraph drawInRect:NSMakeRect(36, 32 + j * 70, 540, 60) withAttributes:@{NSFontAttributeName: [NSFont systemFontOfSize:13]}];
            [text appendString:paragraph];
        }
        [NSGraphicsContext restoreGraphicsState];
        CGPDFContextEndPage(pdf);
    }
    CGPDFContextClose(pdf);
    CGContextRelease(pdf);
    CHECK([text writeToFile:@"assets/trip.txt" atomically:YES encoding:NSUTF8StringEncoding error:NULL]);
}

static void identifyEntry(const char *name, uintptr_t pc) {
    uintptr_t page = pc & ~(uintptr_t)16383;
    unsigned char hash[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256((void *)page, 16384, hash);
    printf("%s +%04lx sha256 ", name, (unsigned long)(pc - page));
    for (size_t i = 0; i < sizeof hash; i++) printf("%02x", hash[i]);
    puts("");
}

static void identify(void) {
    identifyEntry("vImageConvert_AnyToAny", (uintptr_t)vImageConvert_AnyToAny);
    identifyEntry("vImageConverter_CreateWithCGImageFormat", (uintptr_t)vImageConverter_CreateWithCGImageFormat);
    identifyEntry("vImageConverter_CreateWithCGColorConversionInfo", (uintptr_t)vImageConverter_CreateWithCGColorConversionInfo);
}

/* A known call count at each size, including a separate scratch size query.
   All the source pixels are opaque, so RGBA -> BGRA is an exact swap. */
static void control(void) {
    CGColorSpaceRef rgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    vImage_CGImageFormat src = {8, 32, rgb, kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big, 0, NULL, 0};
    vImage_CGImageFormat dst = src;
    dst.bitmapInfo = kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little;
    vImage_Error error;
    vImageConverterRef cv = vImageConverter_CreateWithCGImageFormat(&src, &dst, NULL, 0, &error);
    CHECK(cv && !error);
    size_t sizes[][2] = {{256, 1}, {64, 64}, {1024, 768}};
    for (unsigned i = 0; i < 3; i++) {
        size_t w = sizes[i][0], h = sizes[i][1], n = w * h;
        uint8_t *in = malloc(n * 4), *out = malloc(n * 4);
        CHECK(in && out);
        for (size_t j = 0; j < n; j++) {
            in[4*j] = j;
            in[4*j+1] = j * 93;
            in[4*j+2] = j * 17 + 3;
            in[4*j+3] = 255;
        }
        vImage_Buffer a = {in, h, w, w * 4}, b = {out, h, w, w * 4};
        CHECK(vImageConvert_AnyToAny(cv, &a, &b, NULL, kvImageGetTempBufferSize | kvImageDoNotTile) >= 0);
        for (int r = 0; r < 8; r++) {
            memset(out, 0, n * 4);
            CHECK(vImageConvert_AnyToAny(cv, &a, &b, NULL, kvImageDoNotTile) == kvImageNoError);
            for (size_t j = 0; j < n; j++)
                CHECK(out[4*j] == in[4*j+2] && out[4*j+1] == in[4*j+1] &&
                      out[4*j+2] == in[4*j] && out[4*j+3] == 255);
        }
        free(in);
        free(out);
    }
    vImageConverter_Release(cv);
    CGColorSpaceRelease(rgb);
}

/* Compare rendered output across VM settings. Keep normalization, hashing
   and image reads outside the measured batches. */
static void fingerprint(CGImageRef image) {
    CHECK(image);
    size_t width = CGImageGetWidth(image), height = CGImageGetHeight(image);
    CHECK(width && height && width <= 4096 && height <= 4096);
    CGColorSpaceRef rgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef ctx = CGBitmapContextCreate(NULL, width, height, 8, 4 * width, rgb,
                                             kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big);
    CGColorSpaceRelease(rgb);
    CHECK(ctx);
    CGRect rect = CGRectMake(0, 0, width, height);
    CGContextClearRect(ctx, rect);
    CGContextDrawImage(ctx, rect, image);
    unsigned char digest[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256(CGBitmapContextGetData(ctx), (CC_LONG)(width * height * 4), digest);
    CGContextRelease(ctx);
    printf("pixels %zu %zu ", width, height);
    for (size_t i = 0; i < sizeof digest; i++) printf("%02x", digest[i]);
    puts("");
}

static void readPDF(BOOL verify) {
    PDFDocument *doc = [[PDFDocument alloc] initWithURL:[NSURL fileURLWithPath:@"assets/notes.pdf"]];
    CHECK(doc.pageCount == Count);
    for (NSUInteger i = 0; i < doc.pageCount; i++) @autoreleasepool {
        PDFPage *p = [doc pageAtIndex:i];
        CHECK([p.string containsString:@"bridge"]);
        NSImage *thumb = [p thumbnailOfSize:NSMakeSize(153, 198) forBox:kPDFDisplayBoxMediaBox];
        CHECK(thumb.size.height > 100 && thumb.size.width > 100);
        if (verify) fingerprint([thumb CGImageForProposedRect:NULL context:nil hints:nil]);
        if (i % 2) continue;
        NSImage *zoom = [p thumbnailOfSize:NSMakeSize(1224, 1584) forBox:kPDFDisplayBoxMediaBox];
        CHECK(zoom.size.width > 1000 && zoom.size.height > 1200);
        if (verify) fingerprint([zoom CGImageForProposedRect:NULL context:nil hints:nil]);
    }
}

static void verifyExports(void) {
    for (int i = 0; i < Count; i++) @autoreleasepool {
        NSString *file = [@"export-1" stringByAppendingPathComponent:photo(i).lastPathComponent];
        CGImageSourceRef src = CGImageSourceCreateWithURL((__bridge CFURLRef)[NSURL fileURLWithPath:file], NULL);
        CHECK(src);
        CGImageRef image = CGImageSourceCreateImageAtIndex(src, 0, NULL);
        CHECK(image && CGImageGetWidth(image) == 768 && CGImageGetHeight(image) == 512);
        fingerprint(image);
        CGImageRelease(image);
        CFRelease(src);
    }
}

// Exercise the guest's own typeset PDF as a control alongside our color-heavy fixture.
// Keep rendering times separate from checksumming and from launching the client.
static void document(BOOL verify) {
    NSString *path = NSProcessInfo.processInfo.environment[@"HENGE_DAILY_PDF"] ?:
        @"/Library/Documentation/License.lpdf/Contents/Resources/English.lproj/License.pdf";
    PDFDocument *doc = [[PDFDocument alloc] initWithURL:[NSURL fileURLWithPath:path]];
    CHECK(doc.pageCount >= 6);
    for (NSUInteger i = 0; i < 6; i++) @autoreleasepool {
        PDFPage *p = [doc pageAtIndex:i];
        CHECK(p.string.length);
        uint64_t start = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
        NSImage *zoom = [p thumbnailOfSize:NSMakeSize(1224, 1584) forBox:kPDFDisplayBoxMediaBox];
        CGImageRef image = [zoom CGImageForProposedRect:NULL context:nil hints:nil];
        CHECK(image && CGImageGetWidth(image) && CGImageGetHeight(image));
        if (verify) fingerprint(image);
        else printf("page %lu %.3f ms\n", (unsigned long)i,
                    (clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) - start) / 1e6);
    }
}

static void verifyThumbnails(void) {
    for (int i = 0; i < Count; i++) @autoreleasepool {
        NSString *file = [@"quick" stringByAppendingPathComponent:[photo(i).lastPathComponent
                                                                    stringByAppendingPathExtension:@"png"]];
        CGImageSourceRef src = CGImageSourceCreateWithURL((__bridge CFURLRef)[NSURL fileURLWithPath:file], NULL);
        CHECK(src);
        CGImageRef image = CGImageSourceCreateImageAtIndex(src, 0, NULL);
        CHECK(image && CGImageGetWidth(image) == 256 && CGImageGetHeight(image));
        fingerprint(image);
        CGImageRelease(image);
        CFRelease(src);
    }
}

static void pump(double duration) {
    [NSRunLoop.currentRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:duration]];
}

static NSWindow *show(NSView *view) {
    NSWindow *w = [[NSWindow alloc] initWithContentRect:view.frame styleMask:NSWindowStyleMaskTitled
                                                backing:NSBackingStoreBuffered defer:NO];
    w.releasedWhenClosed = NO;
    w.contentView = view;
    [w center];
    [w orderFrontRegardless];
    return w;
}

static void editText(BOOL measureEdits) {
    NSString *s = [NSString stringWithContentsOfFile:@"assets/trip.txt" encoding:NSUTF8StringEncoding error:NULL];
    CHECK(s.length > 8000);
    NSScrollView *scroll = [[NSScrollView alloc] initWithFrame:NSMakeRect(0, 0, 760, 540)];
    NSTextView *v = [[NSTextView alloc] initWithFrame:scroll.bounds];
    v.verticallyResizable = YES;
    v.maxSize = NSMakeSize(760, CGFLOAT_MAX);
    v.textContainer.containerSize = v.maxSize;
    scroll.documentView = v;
    NSWindow *w = show(scroll);
    v.string = s;
    v.font = [NSFont systemFontOfSize:15];
    uint64_t elapsed[20];
    for (int i = 0; i < 20; i++) {
        uint64_t start = measureEdits ? clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) : 0;
        NSRange found = [v.string rangeOfString:@"Friday"];
        CHECK(found.location != NSNotFound);
        [v insertText:@"Saturday" replacementRange:found];
        [v scrollRangeToVisible:found];
        [w displayIfNeeded];
        if (measureEdits) elapsed[i] = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) - start;
        pump(.04);
    }
    CHECK([v.string componentsSeparatedByString:@"Saturday"].count == 21);
    CHECK([v.layoutManager usedRectForTextContainer:v.textContainer].size.height > scroll.bounds.size.height);
    [w close];
    if (measureEdits)
        for (int i = 0; i < 20; i++) printf("edit %d %.3f ms\n", i, elapsed[i] / 1e6);
}

/* Exercise WebKit rendering and its content process without using a browser
   profile, the network, or a changing public site. */
static void browse(NSMutableArray<NSImage *> *snapshots) {
    /* Keep the article at x=60 in the 900-point view. Auto margins shift
       the text and photos when macOS reserves space for the scroll bar. */
    NSMutableString *html = [NSMutableString stringWithString:
        @"<!doctype html><meta charset=utf-8><style>body{margin:0 0 0 60px;width:780px;font:18px system-ui}"
         "img{width:100%;display:block}</style><h1>River walk</h1>"];
    for (int i = 0; i < Count; i++) {
        NSData *bytes = [NSData dataWithContentsOfURL:photo(i)];
        CHECK(bytes.length);
        [html appendFormat:@"<p>%@</p><img src='data:image/jpeg;base64,%@'>", paragraph,
                          [bytes base64EncodedStringWithOptions:0]];
    }
    [html appendString:@"<script>Promise.all([...document.images].map(i=>i.decode())).then(()=>window.ready=true)</script>"];
    WKWebViewConfiguration *config = [WKWebViewConfiguration new];
    config.websiteDataStore = WKWebsiteDataStore.nonPersistentDataStore;
    WKWebView *web = [[WKWebView alloc] initWithFrame:NSMakeRect(0, 0, 900, 600) configuration:config];
    NSWindow *w = show(web);
    [web loadHTMLString:html baseURL:nil];
    NSDate *deadline = [NSDate dateWithTimeIntervalSinceNow:90];
    __block BOOL ready = NO;
    while (!ready && deadline.timeIntervalSinceNow > 0) {
        pump(.15);
        if (!web.loading) [web evaluateJavaScript:@"window.ready===true && document.images.length===12"
                               completionHandler:^(id obj, NSError *err) { if (!err && [obj boolValue]) ready = YES; }];
    }
    CHECK(ready);
    for (int i = 0; i < Count; i++) @autoreleasepool {
        __block BOOL scrolled = NO, drawn = NO;
        NSString *js = [NSString stringWithFormat:@"document.images[%d].scrollIntoView();window.scrollY",i];
        [web evaluateJavaScript:js completionHandler:^(NSNumber *y, NSError *err) {
            CHECK(!err && y.doubleValue > i * 400);
            scrolled = YES;
        }];
        while (!scrolled && deadline.timeIntervalSinceNow > 0) pump(.02);
        CHECK(scrolled);
        pump(.08);
        if (i % 3 == 2) {
            [web takeSnapshotWithConfiguration:nil completionHandler:^(NSImage *image, NSError *err) {
                CHECK(!err && image.size.width >= 880 && image.size.height >= 580);
                [snapshots addObject:image];
                drawn = YES;
            }];
            while (!drawn && deadline.timeIntervalSinceNow > 0) pump(.02);
            CHECK(drawn);
        }
    }
    [w close];
}

/* Hash the visible article after timing. Leave the transient scroll bar
   and window margins outside the comparison. */
static void verifyWeb(NSArray<NSImage *> *snapshots) {
    CHECK(snapshots.count == Count / 3);
    for (NSImage *snapshot in snapshots) {
        CGImageRef image = [snapshot CGImageForProposedRect:NULL context:nil hints:nil];
        CHECK(image);
        size_t w = CGImageGetWidth(image), h = CGImageGetHeight(image);
        CGImageRef article = CGImageCreateWithImageInRect(image, CGRectMake(w / 20, 0, w - 2 * (w / 20), h));
        CHECK(article);
        fingerprint(article);
        CGImageRelease(article);
    }
}

int main(int argc, char **argv) {
    @autoreleasepool {
        CHECK(argc == 2);
        NSString *mode = @(argv[1]);
        if ([mode isEqual:@"--identify"]) { identify(); return 0; }
        NSMutableArray *snapshots = [mode isEqual:@"web-check"] ? [NSMutableArray array] : nil;
        uint64_t start = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
        if ([mode isEqual:@"control"]) control();
        else {
            [NSApplication sharedApplication];
            [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
            [NSApp finishLaunching];
            if ([mode isEqual:@"prepare"]) prepare();
            else if (snapshots || [mode isEqual:@"web"]) browse(snapshots);
            else if ([mode isEqual:@"pdf"]) readPDF(NO);
            else if ([mode isEqual:@"pdf-check"]) readPDF(YES);
            else if ([mode isEqual:@"document"]) document(NO);
            else if ([mode isEqual:@"document-check"]) document(YES);
            else if ([mode isEqual:@"thumbnails-check"]) verifyThumbnails();
            else if ([mode isEqual:@"verify"]) { readPDF(YES); verifyExports(); }
            else if ([mode isEqual:@"text"]) editText(NO);
            else if ([mode isEqual:@"text-steps"]) {
                for (int i = 0; i < 4; i++) @autoreleasepool { editText(YES); }
            }
            else return 2;
        }
        printf("%s ok %.3f ms\n", argv[1], (clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) - start) / 1e6);
        if (snapshots) verifyWeb(snapshots);
    }
    return 0;
}
