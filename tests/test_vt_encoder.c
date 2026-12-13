/* Exercise the mixed VideoToolbox host without a GPU, codec, or a running Mac. */
#include "vt_encoder.h"
#include "vt_wire.h"

#include <assert.h>

#define AVC CFSTR("com.apple.videotoolbox.videoencoder.ave.avc")
#define HEVC CFSTR("com.apple.videotoolbox.videoencoder.ave.hevc")
#define ANON CFSTR("com.apple.videotoolbox.videoencoder.anon-1")

static void add_encoder(CFMutableArrayRef list, uint32_t codec, CFStringRef id) {
    CFNumberRef type = CFNumberCreate(NULL, kCFNumberSInt32Type, &codec);
    const void *keys[] = {CFSTR("VTCodecType"), CFSTR("CMClassImplementationID")};
    const void *values[] = {type, id};
    CFDictionaryRef item = CFDictionaryCreate(NULL, keys, values, 2, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFArrayAppendValue(list, item);
    CFRelease(item);
    CFRelease(type);
}

enum Result { HARDWARE, REFUSED, SOFTWARE, TIMEOUT, STALE };

static VtEncoders *probe(enum Result avc, enum Result hevc) {
    __block enum Result result = HARDWARE;
    __block uint64_t start_seq = 0;
    return vt_encoders_probe(^int(const uint8_t *b, size_t n, uint8_t **reply, size_t *len) {
        Msg m;
        assert(!parse(b, n, &m));
        Out o;
        if (!strcmp(m.type, "encs")) {
            CFMutableArrayRef list = CFArrayCreateMutable(NULL, 0, &kCFTypeArrayCallBacks);
            add_encoder(list, 'apcn', CFSTR("prores"));
            add_encoder(list, 'avc1', ANON);
            add_encoder(list, 'hvc1', HEVC);
            o = start("encs", ANSWERS, m.uuid, m.seq);
            para_plist(&o, "enc", list);
            para32(&o, "ver", "u32", 6);
            CFRelease(list);
        } else if (!strcmp(m.type, "esta")) {
            start_seq = m.seq;
            o = start("Epba", HOST_ASKS, m.uuid, 700);
        } else if (!strcmp(m.type, "Epba")) {
            assert(m.flags == MAC_ANSWERS && m.seq == 700);
            o = start("esta", ANSWERS, m.uuid, start_seq);
            para32(&o, "err", "s32", result == REFUSED ? -12913 : 0);
        } else {
            if (!strcmp(m.type, "+enc")) {
                uint32_t codec;
                assert(has32(&m, "cod", "s32", &codec) && (codec == 'avc1' || codec == 'hvc1'));
                result = codec == 'avc1' ? avc : hevc;
                if (result == TIMEOUT) return -1;
            } else assert(!strcmp(m.type, "epfr") || !strcmp(m.type, "ecop"));
            o = start(m.type, ANSWERS, m.uuid, m.seq);
            if (result == STALE) o.b[16] ^= 1;
            para32(&o, "err", "s32", 0);
            if (!strcmp(m.type, "ecop"))
                para_plist(&o, "val", result == SOFTWARE ? kCFBooleanFalse : kCFBooleanTrue);
        }
        *reply = o.b;
        *len = o.n;
        return 0;
    });
}

static void expect(VtEncoders *e, Out o, enum VtRoute route) {
    assert(vt_encoders_route(e, &o.b, &o.n) == route);
    free(o.b);
}

static Out create(uint8_t uuid[16], uint32_t codec, CFStringRef id) {
    Out o = start("+enc", ASKS, uuid, 100);
    para32(&o, "cod", "s32", codec);
    para32(&o, "ver", "u32", 6);
    para_plist(&o, "cid", id);
    return o;
}

static Out frame(uint8_t uuid[16]) {
    uint8_t subs[48] = {0, 0, 0, 48, 's', 'u', 'b', 's', 0, 0, 0, 0, 0, 0, 0, 1};
    Out f = start("efrm", ASKS, uuid, 110), o = {0};
    put(&o, subs, sizeof subs);
    put(&o, f.b, f.n);
    free(f.b);
    return o;
}

int main(void) {
    assert(!probe(TIMEOUT, REFUSED));
    assert(!probe(SOFTWARE, STALE));
    VtEncoders *e = probe(HARDWARE, REFUSED);
    assert(e);
    uint8_t a[16] = {1}, b[16] = {2};
    Out o = start("encs", ASKS, a, 300);
    para32(&o, "ver", "u32", 4);
    assert(vt_encoders_route(e, &o.b, &o.n) == VT_REPLY);
    Msg m;
    assert(!parse(o.b, o.n, &m) && m.flags == ANSWERS && m.seq == 300 && !memcmp(m.uuid, a, 16));
    CFArrayRef list = plist_of(&m, "enc");
    assert(list && CFArrayGetCount(list) == 1);
    assert(CFEqual(CFDictionaryGetValue(CFArrayGetValueAtIndex(list, 0), CFSTR("CMClassImplementationID")), AVC));
    CFRelease(list);
    free(o.b);
    expect(e, create(a, 'hvc1', HEVC), VT_OWN);
    expect(e, create(a, 'avc1', HEVC), VT_OWN);
    expect(e, create(a, 'avc1', ANON), VT_OWN);
    expect(e, frame(a), VT_OWN);
    o = create(a, 'avc1', AVC);
    assert(vt_encoders_route(e, &o.b, &o.n) == VT_NATIVE);
    assert(!parse(o.b, o.n, &m));
    CFStringRef id = plist_of(&m, "cid");
    assert(id && CFEqual(id, ANON));
    CFRelease(id);
    free(o.b);
    expect(e, create(a, 'avc1', AVC), VT_OWN);
    expect(e, frame(b), VT_OWN);
    expect(e, start("efrm", ASKS, a, 100), VT_OWN);
    expect(e, start("dfrm", ASKS, a, 100), VT_OWN);
    expect(e, start("Dbuf", MAC_ANSWERS, a, 100), VT_OWN);
    expect(e, start("Eemt", ASKS, a, 100), VT_OWN);
    expect(e, start("Eemt", MAC_ANSWERS, a, 100), VT_NATIVE);
    expect(e, start("emul", ASKS, a, 100), VT_NATIVE);
    o = frame(a);
    for (size_t n = 0; n < o.n; n++) assert(vt_encoders_route(e, &o.b, &n) == VT_OWN);
    o.b[3] = 0;
    expect(e, o, VT_OWN);
    expect(e, frame(a), VT_NATIVE);
    expect(e, start("-enc", ONE_WAY, a, 0), VT_NATIVE);
    expect(e, frame(a), VT_OWN);
    vt_encoders_destroy(e);

    e = probe(HARDWARE, HARDWARE);
    assert(e);
    expect(e, create(a, 'hvc1', HEVC), VT_NATIVE);
    expect(e, create(b, 'avc1', AVC), VT_NATIVE);
    expect(e, start("-uui", ONE_WAY, a, 0), VT_NATIVE);
    expect(e, frame(a), VT_OWN);
    expect(e, frame(b), VT_NATIVE);
    vt_encoders_reset(e);
    expect(e, frame(b), VT_OWN);
    for (int i = 0; i < 32; i++) {
        expect(e, create(b, 'avc1', AVC), VT_NATIVE);
        expect(e, start("-enc", ONE_WAY, b, 0), VT_NATIVE);
    }
    vt_encoders_destroy(e);
    puts("VideoToolbox encoder probes, routing and reset passed");
    return 0;
}
