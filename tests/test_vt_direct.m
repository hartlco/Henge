/* A tiny guest for the direct encoder. Requires a Mac with hardware H.264 and HEVC.
   Run separately from the hardware-independent routing tests. */
#import <Foundation/Foundation.h>
#import <CoreMedia/CMFormatDescriptionBridge.h>
#import <VideoToolbox/VideoToolbox.h>
#include "vt_direct.h"
#include "vt_wire.h"
#include <assert.h>

static dispatch_queue_t queue;
static dispatch_semaphore_t received;
static NSMutableArray<NSData *> *messages;
static void *host;
static VtEncoders *routes;
static uint8_t uuid[16] = {23};

static void receive(void *context, uint8_t *msg, size_t n) {
    (void)context;
    dispatch_assert_queue(queue);
    assert(n <= 16384);
    [messages addObject:[NSData dataWithBytesNoCopy:msg length:n freeWhenDone:YES]];
    dispatch_semaphore_signal(received);
}

static NSData *take(void) {
    assert(!dispatch_semaphore_wait(received, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)));
    __block NSData *data;
    dispatch_sync(queue, ^{
        data = messages.firstObject;
        [messages removeObjectAtIndex:0];
    });
    return data;
}

static void submit(Out o, IOSurfaceRef surface, BOOL reset) {
    assert(!o.bad);
    dispatch_sync(queue, ^{
        uint8_t *b = o.b;
        size_t n = o.n;
        assert(vt_encoders_route(routes, &b, &n) == VT_NATIVE);
        uint64_t mapping = 71;
        IOSurfaceRef s = surface;
        assert(!vt_direct_deliver(host, b, n, &s, &mapping, s ? 1 : 0));
        free(b);
        if (reset) {
            vt_direct_reset(host);
            vt_encoders_reset(routes);
        }
    });
}

static void send_message(Out o, IOSurfaceRef surface) { submit(o, surface, NO); }

static void check(const Msg *m, const char *type, uint32_t flags) {
    assert(!strcmp(m->type, type) && m->flags == flags && !memcmp(m->uuid, uuid, 16));
    uint32_t err;
    if (flags == ANSWERS || !strcmp(type, "Eemt")) {
        if (has32(m, "err", "s32", &err)) assert(!err);
        else assert(flags != ANSWERS);
    }
}

static Out ack(const Msg *m) {
    Out o = start(m->type, MAC_ANSWERS, uuid, m->seq);
    para32(&o, "err", "s32", 0);
    return o;
}

static void expect(const char *type, uint32_t flags) {
    NSData *data = take();
    Msg m;
    assert(!parse(data.bytes, data.length, &m));
    check(&m, type, flags);
    if (flags == HOST_ASKS) send_message(ack(&m), NULL);
}

static void send_format(const Msg *m, uint32_t codec) {
    check(m, "Efds", HOST_ASKS);
    CFDictionaryRef ext = plist_of(m, "ext");
    CMVideoFormatDescriptionRef fd = NULL;
    assert(ext && !CMVideoFormatDescriptionCreate(NULL, codec, 640, 360, ext, &fd));
    CFRelease(ext);
    CMBlockBufferRef description = NULL;
    assert(!CMVideoFormatDescriptionCopyAsBigEndianImageDescriptionBlockBuffer(NULL, fd, kCFStringEncodingUTF8,
                                                                           kCMImageDescriptionFlavor_ISOFamily, &description));
    CFRelease(fd);
    size_t n = CMBlockBufferGetDataLength(description);
    uint8_t *bytes = malloc(n);
    assert(bytes && !CMBlockBufferCopyDataBytes(description, 0, n, bytes));
    CFRelease(description);
    Out o = ack(m);
    para(&o, "fds", "fds", bytes, n);
    free(bytes);
    send_message(o, NULL);
}

static void round_trip(uint32_t codec, BOOL reset) {
    Out o = start("+enc", ASKS, uuid, 100);
    para32(&o, "cod", "s32", codec);
    para32(&o, "ver", "u32", 4);
    para_plist(&o, "cid", codec == 'avc1' ? CFSTR("com.apple.videotoolbox.videoencoder.ave.avc")
                                         : CFSTR("com.apple.videotoolbox.videoencoder.ave.hevc"));
    send_message(o, NULL);
    expect("+enc", ANSWERS);
    o = start("esta", ASKS, uuid, 101);
    uint8_t dim[] = {0, 0, 2, 128, 0, 0, 1, 104};
    para(&o, "vdi", "wxh", dim, 8);
    send_message(o, NULL);
    expect("Epba", HOST_ASKS);
    expect("esta", ANSWERS);
    send_message(start("epfr", ASKS, uuid, 102), NULL);
    expect("epfr", ANSWERS);

    CVPixelBufferRef image = NULL;
    assert(!CVPixelBufferCreate(NULL, 640, 360, '420v', (__bridge CFDictionaryRef)@{@"IOSurfaceProperties": @{}}, &image));
    assert(!CVPixelBufferLockBaseAddress(image, 0));
    for (size_t i = 0; i < 2; i++)
        arc4random_buf(CVPixelBufferGetBaseAddressOfPlane(image, i),
                       CVPixelBufferGetHeightOfPlane(image, i) * CVPixelBufferGetBytesPerRowOfPlane(image, i));
    CVPixelBufferUnlockBaseAddress(image, 0);
    uint8_t subs[48] = {0, 0, 0, 48, 's', 'u', 'b', 's', 0, 0, 0, 0, 0, 0, 0, 71};
    uint8_t time[24] = {[7] = 9, [11] = 30, [15] = 1};
    Out f = start("efrm", ASKS, uuid, 103);
    para64(&f, "frm", 27);
    para(&f, "pts", "tim", time, 24);
    time[7] = 1;
    para(&f, "dur", "tim", time, 24);
    para(&f, "uui", "uui", uuid, 16);
    o = (Out){0};
    put(&o, subs, 48);
    put(&o, f.b, f.n);
    free(f.b);
    submit(o, CVPixelBufferGetIOSurface(image), reset);
    CVPixelBufferRelease(image);
    expect("efrm", ANSWERS);
    if (reset) return; /* Later output must not leak into the next use of the same UUID. */
    send_message(start("ecfr", ASKS, uuid, 104), NULL);
    NSMutableData *sbf = [NSMutableData data];
    BOOL released = NO, format = NO, emitted = NO;
    for (;;) {
        NSData *data = take();
        const uint8_t *b = data.bytes;
        if (data.length == 16 && !memcmp(b + 4, "rels", 4)) {
            assert(!released && be64(b + 8) == 71);
            released = YES;
            continue;
        }
        Msg m;
        assert(!parse(b, data.length, &m));
        if (!strcmp(m.type, "ecfr")) {
            check(&m, "ecfr", ANSWERS);
            assert(released && format && emitted);
            break;
        }
        if (!strcmp(m.type, "Efds")) {
            assert(!format);
            send_format(&m, codec);
            format = YES;
            continue;
        }
        check(&m, "Eemt", m.flags == 16 ? 16 : HOST_ASKS);
        uint64_t frame;
        if (!sbf.length) assert(has64(&m, "frm", &frame) && frame == 27);
        size_t len;
        const uint8_t *part = entry(&m, "sbf", "sbf", &len);
        assert(part && len);
        [sbf appendBytes:part length:len];
        if (m.flags == HOST_ASKS) {
            assert(!emitted && sbf.length > 16384 && be32(sbf.bytes) == sbf.length);
            const uint8_t *p = sbf.bytes;
            assert(!memcmp(p + 4, "sbuf", 4) && !memcmp(p + 12, "opts", 4));
            CMTime pts;
            memcpy(&pts, p + 16, sizeof pts);
            assert(CMTimeCompare(pts, CMTimeMake(9, 30)) == 0);
            emitted = YES;
            send_message(ack(&m), NULL);
        }
    }
    send_message(start("einv", ASKS, uuid, 105), NULL);
    expect("einv", ANSWERS);
    send_message(start("-enc", ONE_WAY, uuid, 0), NULL);
}

int main(void) {
    @autoreleasepool {
        queue = dispatch_queue_create("test.compression", DISPATCH_QUEUE_SERIAL);
        received = dispatch_semaphore_create(0);
        messages = [NSMutableArray array];
        host = vt_direct_create(receive, NULL, queue, &routes);
        assert(host && routes);
        round_trip('avc1', YES);
        round_trip('avc1', NO);
        round_trip('hvc1', NO);
        dispatch_sync(queue, ^{
            vt_direct_destroy(host);
            vt_encoders_destroy(routes);
            assert(messages.count == 0);
        });
        puts("Direct hardware compression passed");
    }
}
