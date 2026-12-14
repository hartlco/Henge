/* A normal Mac client. Run with a JPEG and compare guest output within
   the same boot. Hashing and output checks stay outside the timer. */
#import <Accelerate/Accelerate.h>
#import <Foundation/Foundation.h>
#import <ImageIO/ImageIO.h>
#include <CommonCrypto/CommonDigest.h>
#include <time.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "failed line %d: %s\n", __LINE__, #x); exit(1); } } while (0)
static double now(void) { return clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) * 1e-6; }

static void sample(const char *task, int run, double t, const void *bytes, size_t count) {
    if (run < 0) return;
    unsigned char hash[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256(bytes, (CC_LONG)count, hash);
    printf("%s %d %.4f ", task, run, t);
    for (size_t j = 0; j < sizeof hash; j++) printf("%02x", hash[j]);
    puts("");
}

static void decode(NSData *jpeg, int runs, BOOL thumb) {
    CGImageSourceRef probe = CGImageSourceCreateWithData((__bridge CFDataRef)jpeg, NULL);
    CHECK(probe && CFEqual(CGImageSourceGetType(probe), CFSTR("public.jpeg")));
    NSDictionary *options = @{(__bridge NSString *)kCGImageSourceCreateThumbnailFromImageAlways: @YES,
                              (__bridge NSString *)kCGImageSourceThumbnailMaxPixelSize: @1280};
    CGImageRef first = thumb ? CGImageSourceCreateThumbnailAtIndex(probe, 0, (__bridge CFDictionaryRef)options)
                             : CGImageSourceCreateImageAtIndex(probe, 0, NULL);
    CHECK(first);
    size_t w = CGImageGetWidth(first), h = CGImageGetHeight(first);
    CHECK(w && h && w <= 16000 && h <= 16000);
    CGImageRelease(first);
    CFRelease(probe);
    CGColorSpaceRef rgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef ctx = CGBitmapContextCreate(NULL, w, h, 8, 4*w, rgb,
                                             kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big);
    CHECK(ctx);
    for (int i = -1; i < runs; i++) @autoreleasepool {
        double start = now();
        CGImageSourceRef src = CGImageSourceCreateWithData((__bridge CFDataRef)jpeg, NULL);
        CHECK(src);
        CGImageRef pic = thumb ? CGImageSourceCreateThumbnailAtIndex(src, 0, (__bridge CFDictionaryRef)options)
                               : CGImageSourceCreateImageAtIndex(src, 0, NULL);
        CHECK(pic && CGImageGetWidth(pic) == w && CGImageGetHeight(pic) == h);
        CGContextDrawImage(ctx, CGRectMake(0, 0, w, h), pic);
        double elapsed = now() - start;
        sample(thumb ? "thumb" : "draw", i, elapsed, CGBitmapContextGetData(ctx), 4*w*h);
        CGImageRelease(pic);
        CFRelease(src);
    }
    CGContextRelease(ctx);
    CGColorSpaceRelease(rgb);
}

static void permute(int runs, size_t width, size_t height) {
    size_t stride = width*4+32, n = stride*height;
    uint8_t *in = malloc(n), *out = malloc(n), *expected = malloc(n);
    CHECK(in && out && expected);
    const uint8_t map[] = {2,1,0,3};
    memset(expected, 0x55, n);
    for (size_t j = 0; j < n; j++) in[j] = (uint8_t)(j*31 + j/127);
    for (size_t y = 0; y < height; y++) for (size_t x = 0; x < width; x++)
        for (size_t c = 0; c < 4; c++) expected[y*stride+x*4+c] = in[y*stride+x*4+map[c]];
    vImage_Buffer src = {in,height,width,stride}, dst = {out,height,width,stride};
    for (int i = -1; i < runs; i++) {
        memset(out, 0x55, n);
        double start = now();
        for (int k = 0; k < 64; k++)
            CHECK(!vImagePermuteChannels_ARGB8888(&src,&dst,map,kvImageDoNotTile));
        double elapsed = now()-start;
        CHECK(!memcmp(expected, out, n));
        sample(height == 1 ? "row" : height == 32 ? "tile" : "strip", i, elapsed, out, n);
    }
    free(in); free(out); free(expected);
}

int main(int argc, char **argv) {
    @autoreleasepool {
        CHECK(argc == 4);
        int runs = atoi(argv[3]);
        CHECK(runs >= 1 && runs <= 1000);
        NSString *mode = @(argv[1]);
        if ([mode isEqual:@"permute"]) {
            permute(runs, 8192, 1);
            permute(runs, 1023, 32);
            permute(runs, 1024, 256);
        } else {
            CHECK([mode isEqual:@"draw"] || [mode isEqual:@"thumb"]);
            NSData *jpeg = [NSData dataWithContentsOfFile:@(argv[2])];
            CHECK(jpeg.length);
            decode(jpeg, runs, [mode isEqual:@"thumb"]);
        }
    }
    return 0;
}
