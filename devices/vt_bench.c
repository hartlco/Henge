#include "vt_bench.h"

#include <CoreFoundation/CoreFoundation.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <mach/mach_time.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* VideoToolbox, CoreMedia and CoreVideo by name, as devices/virtio_vt.c takes them: nothing to link. */
typedef const void *Ref;
typedef struct { int64_t value; int32_t timescale; uint32_t flags; int64_t epoch; } Time; /* CMTime */
typedef void (^OutputHandler)(OSStatus status, uint32_t info, Ref image, Time pts, Time duration);

static struct {
    OSStatus (*describe)(CFAllocatorRef, const uint8_t *, size_t, CFStringEncoding, CFStringRef, Ref *);
    OSStatus (*block_create)(CFAllocatorRef, void *, size_t, CFAllocatorRef, const void *, size_t, size_t, uint32_t, Ref *);
    OSStatus (*sample_create)(CFAllocatorRef, Ref, Ref, long, long, const void *, long, const size_t *, Ref *);
    OSStatus (*session_create)(CFAllocatorRef, Ref, CFDictionaryRef, CFDictionaryRef, const void *, Ref *);
    OSStatus (*decode)(Ref, Ref, uint32_t, uint32_t *, OutputHandler);
    OSStatus (*wait)(Ref);
    void (*invalidate)(Ref);
    unsigned char (*hw_supported)(uint32_t);
    void (*supplemental)(uint32_t);
    uint32_t (*pixel_format)(Ref);
    int32_t (*lock)(Ref, uint64_t);
    int32_t (*unlock)(Ref, uint64_t);
    size_t (*planes)(Ref);
    void *(*plane_base)(Ref, size_t);
    size_t (*plane_row)(Ref, size_t);
    size_t (*plane_height)(Ref, size_t);
    void *(*base)(Ref);
    size_t (*row)(Ref);
    size_t (*height)(Ref);
    Ref (*iosurface)(Ref);
    CFStringRef iso;
} f;

static int load(void) {
    void *vt = dlopen("/System/Library/Frameworks/VideoToolbox.framework/VideoToolbox", RTLD_LAZY);
    void *cm = dlopen("/System/Library/Frameworks/CoreMedia.framework/CoreMedia", RTLD_LAZY);
    void *cv = dlopen("/System/Library/Frameworks/CoreVideo.framework/CoreVideo", RTLD_LAZY);
    if (!vt || !cm || !cv) return 0;
    f.describe = dlsym(cm, "CMVideoFormatDescriptionCreateFromBigEndianImageDescriptionData");
    f.block_create = dlsym(cm, "CMBlockBufferCreateWithMemoryBlock");
    f.sample_create = dlsym(cm, "CMSampleBufferCreateReady");
    CFStringRef *iso = dlsym(cm, "kCMImageDescriptionFlavor_ISOFamily");
    f.iso = iso ? *iso : NULL;
    f.session_create = dlsym(vt, "VTDecompressionSessionCreate");
    f.decode = dlsym(vt, "VTDecompressionSessionDecodeFrameWithOutputHandler");
    f.wait = dlsym(vt, "VTDecompressionSessionWaitForAsynchronousFrames");
    f.invalidate = dlsym(vt, "VTDecompressionSessionInvalidate");
    f.hw_supported = dlsym(vt, "VTIsHardwareDecodeSupported");
    f.supplemental = dlsym(vt, "VTRegisterSupplementalVideoDecoderIfAvailable");
    f.pixel_format = dlsym(cv, "CVPixelBufferGetPixelFormatType");
    f.lock = dlsym(cv, "CVPixelBufferLockBaseAddress");
    f.unlock = dlsym(cv, "CVPixelBufferUnlockBaseAddress");
    f.planes = dlsym(cv, "CVPixelBufferGetPlaneCount");
    f.plane_base = dlsym(cv, "CVPixelBufferGetBaseAddressOfPlane");
    f.plane_row = dlsym(cv, "CVPixelBufferGetBytesPerRowOfPlane");
    f.plane_height = dlsym(cv, "CVPixelBufferGetHeightOfPlane");
    f.base = dlsym(cv, "CVPixelBufferGetBaseAddress");
    f.row = dlsym(cv, "CVPixelBufferGetBytesPerRow");
    f.height = dlsym(cv, "CVPixelBufferGetHeight");
    f.iosurface = dlsym(cv, "CVPixelBufferGetIOSurface");
    return f.describe && f.block_create && f.sample_create && f.iso && f.session_create && f.decode && f.wait &&
           f.invalidate && f.pixel_format && f.lock && f.unlock && f.planes && f.plane_base && f.plane_row &&
           f.plane_height && f.base && f.row && f.height && f.iosurface;
}

static uint64_t now_ns(void) {
    static mach_timebase_info_data_t tb;
    if (!tb.denom) mach_timebase_info(&tb);
    return mach_absolute_time() * tb.numer / tb.denom;
}

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

static void fourcc_str(uint32_t c, char s[5]) {
    for (int i = 0; i < 4; i++) {
        char ch = (char)(c >> (24 - 8 * i));
        s[i] = ch >= 32 && ch < 127 ? ch : '?';
    }
    s[4] = 0;
}

#define COPY_CAP (64u << 20)

typedef struct {
    _Atomic uint32_t out, errors;
    _Atomic uint64_t copy_ns;
    _Atomic uint32_t format;
    _Atomic int surface;
    _Atomic int32_t first_error;
    uint8_t *copy;
} Counts;

/* Decodes every frame `loops` times; seconds taken (to the last picture out). */
static double run(Ref session, Ref *samples, uint32_t frames, int loops, Counts *c) {
    OutputHandler got = ^(OSStatus status, uint32_t info, Ref image, Time pts, Time duration) {
        (void)info, (void)pts, (void)duration;
        if (status || !image) {
            int32_t none = 0;
            atomic_compare_exchange_strong(&c->first_error, &none, status ? status : -1);
            c->errors++;
            return;
        }
        c->out++;
        if (!c->format) c->format = f.pixel_format(image), c->surface = f.iosurface(image) != NULL;
        /* Each picture copied out, as Henge would copy it into the Mac's surface. */
        uint64_t t = now_ns();
        if (!f.lock(image, 1)) {
            size_t n = f.planes(image), at = 0;
            for (size_t p = 0; p < (n ? n : 1); p++) {
                const void *src = n ? f.plane_base(image, p) : f.base(image);
                size_t len = n ? f.plane_row(image, p) * f.plane_height(image, p) : f.row(image) * f.height(image);
                if (src && at + len <= COPY_CAP) memcpy(c->copy + at, src, len);
                at += len;
            }
            f.unlock(image, 1);
        }
        c->copy_ns += now_ns() - t;
    };
    uint64_t t0 = now_ns();
    for (int l = 0; l < loops; l++)
        for (uint32_t i = 0; i < frames; i++) {
            uint32_t info = 0;
            OSStatus rc = f.decode(session, samples[i], 1 /* kVTDecodeFrame_EnableAsynchronousDecompression */, &info, got);
            if (rc) {
                int32_t none = 0;
                atomic_compare_exchange_strong(&c->first_error, &none, rc);
                c->errors++;
            }
        }
    f.wait(session);
    return (double)(now_ns() - t0) / 1e9;
}

static void bench_clip(const char *name, const uint8_t *fds, size_t fds_n, uint32_t frames, const uint32_t *sizes,
                       const uint8_t *data, uint8_t *copy) {
    char codec[5];
    fourcc_str(be32(fds + 4), codec);
    unsigned w = fds_n >= 36 ? (unsigned)(fds[32] << 8 | fds[33]) : 0, h = fds_n >= 36 ? (unsigned)(fds[34] << 8 | fds[35]) : 0;
    Ref fd = NULL;
    OSStatus rc = f.describe(NULL, fds, fds_n, kCFStringEncodingUTF8, f.iso, &fd);
    if (rc || !fd) {
        fprintf(stderr, "hengevm: video bench: %s (%s %ux%u): no format description (%d)\n", name, codec, w, h, (int)rc);
        return;
    }
    Ref *samples = calloc(frames, sizeof *samples);
    size_t at = 0;
    for (uint32_t i = 0; samples && i < frames; i++) {
        Ref block = NULL;
        size_t size = sizes[i];
        if (!f.block_create(NULL, (void *)(data + at), size, kCFAllocatorNull, NULL, 0, size, 0, &block) && block) {
            f.sample_create(NULL, block, fd, 1, 0, NULL, 1, &size, &samples[i]);
            CFRelease(block);
        }
        at += size;
    }
    const void *k[] = {CFSTR("RequireHardwareAcceleratedVideoDecoder")}, *v[] = {kCFBooleanTrue};
    CFDictionaryRef hw = CFDictionaryCreate(NULL, k, v, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    Ref session = NULL;
    OSStatus hw_rc = f.session_create(NULL, fd, hw, NULL, NULL, &session), any_rc = 0;
    if (!session) any_rc = f.session_create(NULL, fd, NULL, NULL, NULL, &session);
    int ok = samples != NULL;
    for (uint32_t i = 0; ok && i < frames; i++) ok = samples[i] != NULL;
    if (session && ok) {
        /* Once to start the decoder up, then timed: about 120 pictures at 1080p, 60 at 4K. */
        int loops = (int)(((uint64_t)w * h > 1920u * 1088u ? 60 : 120) / (frames ? frames : 1));
        if (loops < 1) loops = 1;
        Counts warm = {.copy = copy}, c = {.copy = copy};
        run(session, samples, frames, 1, &warm);
        double s = run(session, samples, frames, loops, &c);
        char fmt[5];
        fourcc_str(c.format, fmt);
        char errors[48] = "";
        if (c.errors) snprintf(errors, sizeof errors, ", %u errors (first %d)", (unsigned)c.errors, (int)c.first_error);
        fprintf(stderr,
                "hengevm: video bench: %s (%s %ux%u): %s decoder, %u pictures in %.3f s = %.0f/s%s, out '%s'%s, copy %.2f ms "
                "each\n",
                name, codec, w, h, hw_rc ? "software" : "hardware", (unsigned)c.out, s, s > 0 ? c.out / s : 0, errors, fmt,
                c.surface ? " IOSurface" : "", c.out ? (double)c.copy_ns / c.out / 1e6 : 0);
        if (hw_rc) fprintf(stderr, "hengevm: video bench: %s: hardware refused (%d)\n", name, (int)hw_rc);
    } else
        fprintf(stderr, "hengevm: video bench: %s (%s %ux%u): no decoder (hardware %d, any %d)%s\n", name, codec, w, h,
                (int)hw_rc, (int)any_rc, ok ? "" : ", samples not made");
    if (session) f.invalidate(session), CFRelease(session);
    for (uint32_t i = 0; samples && i < frames; i++)
        if (samples[i]) CFRelease(samples[i]);
    free(samples);
    CFRelease(hw), CFRelease(fd);
}

void hv_vt_bench(const char *path) {
    if (!load()) {
        fprintf(stderr, "hengevm: video bench: VideoToolbox not found\n");
        return;
    }
    FILE *file = fopen(path, "rb");
    uint8_t *b = NULL;
    long n = -1;
    if (file && !fseek(file, 0, SEEK_END) && (n = ftell(file)) > 8 && !fseek(file, 0, SEEK_SET) && (b = malloc((size_t)n)))
        if (fread(b, 1, (size_t)n, file) != (size_t)n) free(b), b = NULL;
    if (file) fclose(file);
    if (!b || memcmp(b, "HVB1", 4)) {
        fprintf(stderr, "hengevm: video bench: can't read %s\n", path);
        free(b);
        return;
    }
    if (f.supplemental) f.supplemental('vp09'), f.supplemental('av01');
    if (f.hw_supported)
        fprintf(stderr, "hengevm: video bench: hardware decode reported: avc1 %d, hvc1 %d, vp09 %d, av01 %d, apch %d\n",
                f.hw_supported('avc1'), f.hw_supported('hvc1'), f.hw_supported('vp09'), f.hw_supported('av01'),
                f.hw_supported('apch'));
    uint8_t *copy = malloc(COPY_CAP);
    uint32_t clips = be32(b + 4);
    size_t at = 8, end = (size_t)n;
    uint64_t t0 = now_ns();
    for (uint32_t i = 0; copy && i < clips; i++) {
        if (at + 1 > end) break;
        size_t name_n = b[at++];
        char name[256];
        if (at + name_n + 4 > end) break;
        memcpy(name, b + at, name_n), name[name_n] = 0;
        at += name_n;
        uint32_t fds_n = be32(b + at);
        at += 4;
        if (at + fds_n + 4 > end) break;
        const uint8_t *fds = b + at;
        at += fds_n;
        uint32_t frames = be32(b + at);
        at += 4;
        if (at + 4ull * frames > end) break;
        uint32_t *sizes = malloc(frames * sizeof *sizes);
        uint64_t total = 0;
        for (uint32_t j = 0; sizes && j < frames; j++) total += sizes[j] = be32(b + at + 4 * j);
        at += 4ull * frames;
        if (!sizes || at + total > end) {
            free(sizes);
            break;
        }
        bench_clip(name, fds, fds_n, frames, sizes, b + at, copy);
        at += total;
        free(sizes);
    }
    fprintf(stderr, "hengevm: video bench: done in %.2f s\n", (double)(now_ns() - t0) / 1e9);
    free(copy);
    free(b);
}

void hv_vt_bench_soon(const char *path) {
    static atomic_flag once = ATOMIC_FLAG_INIT;
    if (!path || !*path || atomic_flag_test_and_set(&once)) return;
    char *p = strdup(path);
    if (!p) return;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        hv_vt_bench(p);
        free(p);
    });
}
