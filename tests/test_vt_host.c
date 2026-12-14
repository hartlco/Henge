/* A decoded picture goes into the Mac's surface only when it fits: every plane is checked before any is copied,
   and a picture that doesn't fit is answered as a decoder failure instead of mixing two pictures. */
#include <CoreVideo/CoreVideo.h>

#include "vt_host.c"

#include <assert.h>

static VtApi original;
static int err, uui, delivered;

static int32_t deny(VtRef buffer, uint64_t access) {
    (void)buffer, (void)access;
    return -1;
}

static void *no_chroma(VtRef buffer, size_t plane) {
    return plane == 1 ? NULL : original.plane_base(buffer, plane);
}

static void response(void *ctx, uint8_t *msg, size_t n) {
    (void)ctx;
    Msg m;
    assert(!parse(msg, n, &m) && !strcmp(m.type, "Demt"));
    uint32_t status;
    size_t nr;
    assert(has32(&m, "err", "s32", &status));
    err = (int32_t)status;
    uui = entry(&m, "uui", "uui", &nr) != NULL;
    delivered++;
    free(msg);
}

static CVPixelBufferRef makepixel(int width, int height, uint32_t format, int seed) {
    CVPixelBufferRef v = NULL;
    const void *k[] = {kCVPixelBufferIOSurfacePropertiesKey};
    CFDictionaryRef empty = CFDictionaryCreate(NULL, NULL, NULL, 0, &kCFTypeDictionaryKeyCallBacks,
                                               &kCFTypeDictionaryValueCallBacks);
    const void *vals[] = {empty};
    CFDictionaryRef attrs = CFDictionaryCreate(NULL, k, vals, 1, &kCFTypeDictionaryKeyCallBacks,
                                               &kCFTypeDictionaryValueCallBacks);
    assert(!CVPixelBufferCreate(NULL, width, height, format, attrs, &v));
    CFRelease(attrs), CFRelease(empty);
    assert(!CVPixelBufferLockBaseAddress(v, 0));
    size_t planes = CVPixelBufferGetPlaneCount(v);
    if (!planes)
        memset(CVPixelBufferGetBaseAddress(v), seed,
               CVPixelBufferGetHeight(v) * CVPixelBufferGetBytesPerRow(v));
    for (size_t p = 0; p < planes; p++)
        memset(CVPixelBufferGetBaseAddressOfPlane(v, p), seed + (int)p,
               CVPixelBufferGetHeightOfPlane(v, p) * CVPixelBufferGetBytesPerRowOfPlane(v, p));
    CVPixelBufferUnlockBaseAddress(v, 0);
    return v;
}

static void one(int ten_bit, int test) {
    uint32_t format = ten_bit ? 'x420' : '420v';
    CVPixelBufferRef src = makepixel(640, 360, format, 11);
    CVPixelBufferRef dst = makepixel(test == 4 ? 320 : 640, 360,
                                     test == 6 ? 'BGRA' : test == 5 ? (ten_bit ? '420v' : 'x420') : format, 61);
    Dec d = {.serial = 1, .codec = 'hvc1', .format = format, .width = 640, .height = 360};
    VtHost h = {.send = response, .decs = &d};
    d.f[0] = (Frame){.used = 1,
                     .frm = 3,
                     .has_uui = 1,
                     .asked = 1,
                     .surface = test == 1 ? NULL : CVPixelBufferGetIOSurface(dst)};
    vtapi = original;
    if (test == 2) vtapi.lock = deny;
    if (test == 3) vtapi.plane_base = no_chroma;
    err = 1, uui = 0, delivered = 0;
    /* The decoder's callback hands picture_out a reference it owns, as the real one does. */
    picture_out(&h, 1, 3, 0, 0, (VtRef)CFRetain(src));
    assert(delivered == 1);
    int fit = test <= 1;
    assert(err == (fit ? 0 : MALFUNCTION));
    assert(uui == fit);
    assert(d.pictures == (uint64_t)(test == 0));
    assert(!CVPixelBufferLockBaseAddress(dst, 1));
    uint8_t luma = test == 6 ? *(uint8_t *)CVPixelBufferGetBaseAddress(dst)
                             : *(uint8_t *)CVPixelBufferGetBaseAddressOfPlane(dst, 0);
    uint8_t chroma = test == 6 ? 0 : *(uint8_t *)CVPixelBufferGetBaseAddressOfPlane(dst, 1);
    assert(luma == (test == 0 ? 11 : 61));
    if (test != 6) assert(chroma == (test == 0 ? 12 : 62));
    CVPixelBufferUnlockBaseAddress(dst, 1);
    CVPixelBufferRelease(dst);
    CVPixelBufferRelease(src);
}

int main(void) {
    assert(vtapi_load());
    original = vtapi;
    for (int ten_bit = 0; ten_bit < 2; ten_bit++)
        for (int test = 0; test <= 6; test++) one(ten_bit, test);
    return 0;
}
