/* A caller with all rows available can choose a strip height before calling
   Accelerate. Run the same code in macOS and natively in an iOS test app.
   No guest object, buffer or private API crosses the VM boundary. */
#include <Accelerate/Accelerate.h>
#include <CommonCrypto/CommonDigest.h>
#include <CoreGraphics/CoreGraphics.h>
#include <TargetConditionals.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

enum { RGB, BGRA, PACK };
static const char *names[] = {"rgb_p3", "bgra_p3", "pack_srgb"};
enum { ROW, STRIP, STAGED, FRAME, MODES };
static const char *modes[] = {"row", "strip16", "copy16", "frame"};

/* Match observed pixel layouts. The profiles are explicit test inputs.
   A guest factory's descriptors alone cannot identify its color transform. */
static vImageConverterRef converter(int kind) {
    CGColorSpaceRef srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGColorSpaceRef p3 = CGColorSpaceCreateWithName(kCGColorSpaceDisplayP3);
    if (!srgb || !p3) {
        if (srgb) CGColorSpaceRelease(srgb);
        if (p3) CGColorSpaceRelease(p3);
        return NULL;
    }
    const uint32_t bgra = kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little;
    vImage_CGImageFormat a = {8, 32, p3, bgra, 0, NULL, kCGRenderingIntentPerceptual};
    vImage_CGImageFormat b = a;
    b.colorSpace = srgb;
    if (kind == RGB) {
        a.bitsPerPixel = 24;
        a.bitmapInfo = kCGImageAlphaNone;
    }
    vImage_Error error = 0;
    vImageConverterRef cv;
    if (kind == PACK) {
        a.colorSpace = srgb;
        a.bitmapInfo = kCGImageAlphaNoneSkipLast;
        b.bitmapInfo = kCGImageAlphaNoneSkipFirst;
        a.renderingIntent = b.renderingIntent = kCGRenderingIntentDefault;
        cv = vImageConverter_CreateWithCGImageFormat(&a, &b, NULL, 0, &error);
    } else {
        CGColorConversionInfoRef info = CGColorConversionInfoCreateFromList(NULL,
            p3, kCGColorConversionTransformFromSpace, a.renderingIntent,
            srgb, kCGColorConversionTransformToSpace, b.renderingIntent, NULL);
        cv = info ? vImageConverter_CreateWithCGColorConversionInfo(info, &a, &b, NULL, 0, &error) : NULL;
        if (info) CFRelease(info);
    }
    CGColorSpaceRelease(p3);
    CGColorSpaceRelease(srgb);
    if (!cv || error) {
        fprintf(stderr, "rows converter %s error %ld\n", names[kind], error);
        if (cv) vImageConverter_Release(cv);
        return NULL;
    }
    return cv;
}

static int trial(FILE *out, int kind, size_t width, size_t height, size_t pad, int rounds) {
    vImageConverterRef cv = converter(kind);
    if (!cv) return 1;
    size_t channels = kind == RGB ? 3 : 4;
    size_t in = channels * width + pad, stride = 4 * width + pad;
    size_t bytes = height * stride;
    uint8_t *src = malloc(in * height), *strip = malloc(in * 16);
    uint8_t *dst = malloc(bytes), *ref = malloc(bytes);
    void *temp = NULL;
    int failed = 1;
#define REQUIRE(x) do { if (!(x)) { fprintf(out, "rows error %s line %d: %s\n", names[kind], __LINE__, #x); goto done; } } while (0)
    REQUIRE(src && strip && dst && ref);
    memset(src, 0x5a, in * height);
    for (size_t y = 0; y < height; y++) for (size_t x = 0; x < width; x++) {
        uint8_t *p = src + y * in + x * channels;
        unsigned alpha = kind == BGRA ? (x + 13 * y) % 256 : 255;
        p[0] = ((x * 7 + y) % 256) * alpha / 255;
        p[1] = ((y * 17 + x) % 256) * alpha / 255;
        p[2] = ((x ^ y) % 256) * alpha / 255;
        if (channels == 4) p[3] = alpha;
    }
    /* Include every distinct height, including the final partial strip, in
       the scratch query. Allocations and comparisons stay outside timing. */
    const size_t steps[MODES] = {1, 16, 16, height};
    vImage_Error scratch = 0;
    for (int mode = 0; mode < MODES; mode++) {
        size_t tail = height % steps[mode];
        for (int part = 0; part < (tail ? 2 : 1); part++) {
            size_t h = part ? tail : steps[mode];
            vImage_Buffer a = {mode == STAGED ? strip : src, h, width, in}, b = {dst, h, width, stride};
            vImage_Error n = vImageConvert_AnyToAny(cv, &a, &b, NULL, kvImageGetTempBufferSize | kvImageDoNotTile);
            REQUIRE(n >= 0);
            if (n > scratch) scratch = n;
        }
    }
    temp = malloc(scratch ? scratch : 1);
    REQUIRE(temp);
    /* Warm all four paths. Balance position and predecessor across trials. */
    static const int order[][MODES] = {
        {ROW, STRIP, FRAME, STAGED}, {STRIP, STAGED, ROW, FRAME},
        {STAGED, FRAME, STRIP, ROW}, {FRAME, ROW, STAGED, STRIP}
    };
    for (int r = -1; r < rounds; r++) for (int i = 0; i < MODES; i++) {
        int mode = r < 0 ? i : order[r % MODES][i];
        size_t step = steps[mode];
        memset(dst, 0xa5, bytes);
        uint64_t start = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
        for (size_t y = 0; y < height; y += step) {
            size_t n = height - y < step ? height - y : step;
            vImage_Buffer a = {src + y * in, n, width, in}, b = {dst + y * stride, n, width, stride};
            if (mode == STAGED) {
                for (size_t j = 0; j < n; j++)
                    memcpy(strip + j * in, src + (y + j) * in, width * channels);
                a.data = strip;
            }
            REQUIRE(vImageConvert_AnyToAny(cv, &a, &b, temp, kvImageDoNotTile) == kvImageNoError);
        }
        uint64_t elapsed = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) - start;
        if (r < 0 && mode == ROW) {
            for (size_t y = 0; y < height; y++) for (size_t j = width * 4; j < stride; j++)
                REQUIRE(dst[y * stride + j] == 0xa5);
            memcpy(ref, dst, bytes);
            unsigned char hash[CC_SHA256_DIGEST_LENGTH];
            CC_SHA256(ref, (CC_LONG)bytes, hash);
            char hex[2 * sizeof hash + 1];
            for (size_t j = 0; j < sizeof hash; j++) snprintf(hex + j * 2, 3, "%02x", hash[j]);
            fprintf(out, "rows reference %s %zu %zu %s\n", names[kind], width, height, hex);
        }
        REQUIRE(!memcmp(ref, dst, bytes));
        if (r >= 0) fprintf(out, "rows time %s %d %s %llu\n", names[kind], r, modes[mode], elapsed);
    }
    failed = 0;
done:
    free(src);
    free(strip);
    free(dst);
    free(ref);
    free(temp);
    vImageConverter_Release(cv);
    return failed;
#undef REQUIRE
}

int bench_vimage_rows(FILE *out) {
    for (int kind = RGB; kind <= PACK; kind++) {
        if (trial(out, kind, 517, 67, 32, 0) || trial(out, kind, 1536, 1024, 0, 8)) return 1;
    }
    fprintf(out, "rows complete\n");
    return 0;
}

#if !TARGET_OS_IPHONE
int main(void) {
    return bench_vimage_rows(stdout);
}
#endif
