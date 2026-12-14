/* Run in an empty scratch directory. The photo and prediction checks use
   native reference data in a subdirectory. Only aggregate values go to stdout. */
#import <Accelerate/Accelerate.h>
#import <AppKit/AppKit.h>
#import <CoreML/CoreML.h>
#import <ImageIO/ImageIO.h>
#import <Vision/Vision.h>
#include <time.h>
#include <zlib.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "failed line %d: %s\n", __LINE__, #x); exit(1); } } while (0)
static double now(void) { return clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) * 1e-6; }
static unsigned checksum(NSData *d) { return (unsigned)crc32(0, d.bytes, (uInt)d.length); }

static NSData *reference(NSString *name, NSData *bytes, BOOL save) {
    NSString *path = [@"reference" stringByAppendingPathComponent:name];
    if (save) {
        CHECK([bytes writeToFile:path options:NSDataWritingWithoutOverwriting error:nil]);
        return bytes;
    }
    NSData *original = [NSData dataWithContentsOfFile:path];
    CHECK(original.length == bytes.length && bytes.length);
    return original;
}

static void difference(const char *name, NSData *a, NSData *b) {
    CHECK(a.length == b.length);
    const uint8_t *p = a.bytes, *q = b.bytes;
    size_t count = 0;
    int peak = 0;
    for (size_t i = 0; i < a.length; i++) {
        int delta = abs(p[i] - q[i]);
        count += delta != 0;
        if (delta > peak) peak = delta;
    }
    printf("compare %s %zu %zu %d\n", name, count, a.length, peak);
}

enum { W = 4000, H = 3000, PW = 1280, PH = 960, N = W*H*4, P = PW*PH*4 };

static void adjust(uint8_t *restrict out, const uint8_t *restrict in) {
    for (size_t i = 0; i < N; i++) out[i] = in[i] > 231 ? 255 : in[i] + 24;
}

static void scale(const void *in, void *out) {
    vImage_Buffer a = {(void *)in, H, W, W * 4}, b = {out, PH, PW, PW * 4};
    CHECK(vImageScale_ARGB8888(&a, &b, NULL, kvImageDoNotTile) == kvImageNoError);
}

static NSData *encode(CGContextRef context) {
    CGImageRef image = CGBitmapContextCreateImage(context);
    NSMutableData *data = [NSMutableData data];
    CGImageDestinationRef dest = CGImageDestinationCreateWithData(
        (__bridge CFMutableDataRef)data, CFSTR("public.jpeg"), 1, NULL);
    CHECK(image && dest);
    CGImageDestinationAddImage(dest, image, NULL);
    CHECK(CGImageDestinationFinalize(dest));
    CFRelease(dest);
    CGImageRelease(image);
    return data;
}

static CGImageRef imageFrom(NSData *data, BOOL eager) {
    CGImageSourceRef src = CGImageSourceCreateWithData((__bridge CFDataRef)data, NULL);
    CHECK(src);
    NSDictionary *options = eager ? @{(__bridge NSString *)kCGImageSourceShouldCacheImmediately: @YES} : nil;
    CGImageRef image = CGImageSourceCreateImageAtIndex(src, 0, (__bridge CFDictionaryRef)options);
    CHECK(image && CGImageGetWidth(image) == W && CGImageGetHeight(image) == H);
    CFRelease(src);
    return image;
}

static void provider(NSData *jpg, BOOL eager, BOOL save) {
    // Read the provider in a separate invocation, before drawing. Exclude padding and
    // unused X bytes from comparisons of four-channel packed RGB.
    CGImageRef image = imageFrom(jpg, eager);
    NSData *raw = CFBridgingRelease(CGDataProviderCopyData(CGImageGetDataProvider(image)));
    size_t stride = CGImageGetBytesPerRow(image), bpp = CGImageGetBitsPerPixel(image);
    CGImageAlphaInfo alpha = CGImageGetAlphaInfo(image);
    printf("provider %d %zu %zu %u %zu\n", eager, bpp, stride, (unsigned)CGImageGetBitmapInfo(image), raw.length);
    CHECK(bpp == 32 && CGImageGetBitsPerComponent(image) == 8);
    CHECK(stride >= W * 4 && raw.length / H >= stride);
    CHECK(alpha == kCGImageAlphaNoneSkipFirst || alpha == kCGImageAlphaNoneSkipLast);
    BOOL little = (CGImageGetBitmapInfo(image) & kCGBitmapByteOrderMask) == kCGBitmapByteOrder32Little;
    int skip = alpha == kCGImageAlphaNoneSkipFirst ? 0 : 3;
    NSMutableData *packed = [NSMutableData dataWithLength:W*H*3];
    uint8_t *p = packed.mutableBytes;
    for (size_t y = 0; y < H; y++) {
        const uint8_t *q = (const uint8_t *)raw.bytes + stride*y;
        for (size_t x = 0; x < W; x++, q += 4)
            for (int j = 0; j < 4; j++) if (j != skip) *p++ = q[little ? 3 - j : j];
    }
    difference(eager ? "eager-rgb" : "lazy-rgb", packed, reference(eager ? @"provider" : @"lazy", packed, save));
    CGImageRelease(image);
}

static void photo(BOOL save) {
    NSData *jpg = [NSData dataWithContentsOfFile:@"photo.jpg"];
    CHECK(jpg.length);
    CGColorSpaceRef rgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGBitmapInfo fmt = kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big;
    NSMutableData *full = [NSMutableData dataWithLength:N], *edit = [NSMutableData dataWithLength:N];
    NSMutableData *preview = [NSMutableData dataWithLength:P];
    CGContextRef ctx = CGBitmapContextCreate(full.mutableBytes, W, H, 8, W*4, rgb, fmt);
    CGContextRef pr = CGBitmapContextCreate(preview.mutableBytes, PW, PH, 8, PW*4, rgb, fmt);
    CHECK(ctx && pr);
    CGRect frame = CGRectMake(0, 0, W, H);
    for (int eager = 0; eager < 2; eager++) {
        for (int r = -1; r < 7; r++) @autoreleasepool {
            double t = now();
            CGImageRef image = imageFrom(jpg, eager);
            double a = now();
            CGContextDrawImage(ctx, frame, image);
            CGImageRelease(image);
            double b = now();
            adjust(edit.mutableBytes, full.bytes);
            double c = now();
            scale(edit.bytes, preview.mutableBytes);
            double d = now();
            NSData *out = encode(pr);
            double e = now();
            if (r >= 0) printf("photo %d %d %.3f %.3f %.3f %.3f %.3f %.3f %08x %08x %08x %08x %zu\n",
                               eager, r, a-t, b-a, c-b, d-c, e-d, e-t, checksum(full), checksum(edit),
                               checksum(preview), checksum(out), out.length);
        }
        if (!eager) {
            NSData *original = reference(@"draw", full, save);
            difference("draw", full, original);
            NSData *nativeEdit = reference(@"edit", edit, save);
            NSData *nativePreview = reference(@"preview", preview, save);
            difference("preview", preview, nativePreview);
            // Give each downstream operation exactly the native input.
            adjust(edit.mutableBytes, original.bytes);
            difference("same-draw-adjust", edit, nativeEdit);
            scale(nativeEdit.bytes, preview.mutableBytes);
            difference("same-edit-scale", preview, nativePreview);
            memcpy(preview.mutableBytes, nativePreview.bytes, P);
            NSData *encoded = encode(pr);
            printf("same-preview-encode %08x %zu\n", checksum(encoded), encoded.length);
        }
    }
    provider(jpg, YES, save);
    CGContextRelease(ctx);
    CGContextRelease(pr);
    CGColorSpaceRelease(rgb);
}

/* Time the preview API at the same target size, including rendering
   into a defined color space. A thumbnail is a different quality policy. */
static void thumbnail(BOOL save) {
    NSData *jpg = [NSData dataWithContentsOfFile:@"photo.jpg"];
    CHECK(jpg.length);
    NSMutableData *out = [NSMutableData dataWithLength:P];
    CGColorSpaceRef rgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef ctx = CGBitmapContextCreate(out.mutableBytes, PW, PH, 8, PW*4, rgb,
                                            kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big);
    CHECK(ctx);
    NSDictionary *options = @{(__bridge NSString *)kCGImageSourceCreateThumbnailFromImageAlways: @YES,
                              (__bridge NSString *)kCGImageSourceThumbnailMaxPixelSize: @(PW)};
    for (int r = -1; r < 7; r++) @autoreleasepool {
        double t = now();
        CGImageSourceRef src = CGImageSourceCreateWithData((__bridge CFDataRef)jpg, NULL);
        CHECK(src);
        CGImageRef pic = CGImageSourceCreateThumbnailAtIndex(src, 0, (__bridge CFDictionaryRef)options);
        CHECK(pic && CGImageGetWidth(pic) == PW && CGImageGetHeight(pic) == PH);
        double a = now();
        CGContextDrawImage(ctx, CGRectMake(0, 0, PW, PH), pic);
        double b = now();
        printf("thumbnail %d %.3f %.3f %.3f %08x\n", r, a-t, b-a, b-t, checksum(out));
        CGImageRelease(pic);
        CFRelease(src);
    }
    difference("thumbnail", out, reference(@"thumbnail", out, save));
    provider(jpg, NO, save);
    // Check an encoded file byte for byte with the native preview as input.
    NSData *native = [NSData dataWithContentsOfFile:@"reference/preview"];
    CHECK(native.length == P);
    memcpy(out.mutableBytes, native.bytes, P);
    NSData *file = encode(ctx);
    if (save) reference(@"jpg", file, YES);
    NSData *expected = [NSData dataWithContentsOfFile:@"reference/jpg"];
    CHECK(expected.length);
    printf("encoded-identical %d %zu %zu\n", [file isEqualToData:expected], file.length, expected.length);
    CGContextRelease(ctx);
    CGColorSpaceRelease(rgb);
}

enum { Side = 128, Elements = 3 * Side * Side };
static void predict(BOOL save, BOOL automatic) {
    NSError *err = nil;
    MLModelConfiguration *config = [MLModelConfiguration new];
    config.computeUnits = automatic ? MLComputeUnitsAll : MLComputeUnitsCPUOnly;
    NSURL *url = [NSURL fileURLWithPath:@"filter.mlmodelc"];
    double load = now();
    MLModel *model = [MLModel modelWithContentsOfURL:url configuration:config error:&err];
    if (!model) fprintf(stderr, "model load failed %ld\n", (long)err.code);
    CHECK(model);
    printf("load %d %.3f\n", automatic, now()-load);
    NSArray *shape = @[@3, @(Side), @(Side)];
    MLMultiArray *x = [[MLMultiArray alloc] initWithShape:shape dataType:MLMultiArrayDataTypeFloat32 error:&err];
    CHECK(x && x.count == Elements);
    for (int i = 0; i < Elements; i++) x[i] = @(((i * 13 + i / 117) & 255) / 255.0f);
    MLDictionaryFeatureProvider *input = [[MLDictionaryFeatureProvider alloc]
        initWithDictionary:@{@"pixels":x} error:&err];
    CHECK(input);
    NSData *first = nil;
    for (int r = -1; r < 15; r++) @autoreleasepool {
        double t = now();
        id<MLFeatureProvider> prediction = [model predictionFromFeatures:input error:&err];
        double elapsed = now()-t;
        MLMultiArray *out = [prediction featureValueForName:@"result"].multiArrayValue;
        CHECK([out.shape isEqual:shape] && out.dataType == MLMultiArrayDataTypeFloat32);
        NSMutableData *canonical = [NSMutableData dataWithLength:Elements*sizeof(float)];
        float *values = canonical.mutableBytes;
        for (int i = 0; i < Elements; i++) {
            values[i] = out[i].floatValue;
            CHECK(isfinite(values[i]));
        }
        if (!first) first = canonical;
        printf("predict %d %d %.4f %08x\n", automatic, r, elapsed, checksum(canonical));
    }
    NSData *base = reference(automatic ? @"all" : @"cpu", first, save);
    const float *a = first.bytes, *b = base.bytes;
    double peak = 0, magnitude = 0, error = 0;
    for (int i = 0; i < Elements; i++) {
        double delta = fabs(a[i]-b[i]);
        peak = fmax(peak, delta);
        magnitude = fmax(magnitude, fabs(a[i]));
        error += delta;
    }
    CHECK(magnitude > 0);
    printf("prediction-error %d %.9g %.9g %.9g\n", automatic, peak, error/Elements, magnitude);
}

static void recognize(BOOL accurate) {
    CGColorSpaceRef rgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef ctx = CGBitmapContextCreate(NULL, 1200, 800, 8, 4800, rgb, (CGBitmapInfo)kCGImageAlphaPremultipliedLast);
    CHECK(ctx);
    [NSGraphicsContext saveGraphicsState];
    NSGraphicsContext.currentContext = [NSGraphicsContext graphicsContextWithCGContext:ctx flipped:NO];
    [NSColor.whiteColor setFill];
    NSRectFill(NSMakeRect(0, 0, 1200, 800));
    for (int i = 0; i < 8; i++) {
        NSString *line = [NSString stringWithFormat:@"River bridge inspection report %d", 180+i];
        [line drawAtPoint:NSMakePoint(50, 700-i*86)
           withAttributes:@{NSFontAttributeName:[NSFont systemFontOfSize:46],
                            NSForegroundColorAttributeName:NSColor.blackColor}];
    }
    [NSGraphicsContext restoreGraphicsState];
    CGImageRef image = CGBitmapContextCreateImage(ctx);
    CHECK(image);
    for (int i = -1; i < 5; i++) @autoreleasepool {
        VNRecognizeTextRequest *request = [VNRecognizeTextRequest new];
        request.recognitionLevel = accurate ? VNRequestTextRecognitionLevelAccurate : VNRequestTextRecognitionLevelFast;
        request.recognitionLanguages = @[@"en-US"];
        NSError *err = nil;
        double t = now();
        VNImageRequestHandler *handler = [[VNImageRequestHandler alloc] initWithCGImage:image options:@{}];
        BOOL ok = [handler performRequests:@[request] error:&err];
        double elapsed = now()-t;
        if (!ok) fprintf(stderr, "recognition failed %ld\n", (long)err.code);
        CHECK(ok);
        NSMutableSet *hits = [NSMutableSet set];
        for (VNRecognizedTextObservation *o in request.results) {
            NSString *s = [o topCandidates:1].firstObject.string;
            for (int j = 0; j < 8; j++) {
                NSString *expected = [NSString stringWithFormat:@"River bridge inspection report %d", 180+j];
                if ([s isEqualToString:expected]) [hits addObject:s];
            }
        }
        printf("ocr %d %d %.3f %zu %zu\n", accurate, i, elapsed, request.results.count, hits.count);
    }
    CGImageRelease(image);
    CGContextRelease(ctx);
    CGColorSpaceRelease(rgb);
}

int main(int argc, char **argv) {
    @autoreleasepool {
        CHECK(argc == 2 || (argc == 3 && !strcmp(argv[2], "--save")));
        NSString *mode = @(argv[1]);
        BOOL save = argc == 3;
        if ([mode isEqual:@"photo"]) photo(save);
        else if ([mode isEqual:@"thumbnail"]) thumbnail(save);
        else if ([mode isEqual:@"cpu"] || [mode isEqual:@"all"]) predict(save, [mode isEqual:@"all"]);
        else if ([mode isEqual:@"fast"] || [mode isEqual:@"accurate"]) recognize([mode isEqual:@"accurate"]);
        else return 2;
    }
    return 0;
}
