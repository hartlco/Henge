#include "vt_encoder.h"
#include "vt_wire.h"

#include <uuid/uuid.h>

/* Keep the two implementations independent. In particular a working Henge decoder
   says nothing about whether the OS lets its paravirtual host use the encoder. */
#define MAX_ENCODERS 16
struct VtEncoders {
    uint32_t version;
    CFMutableArrayRef list;
    CFStringRef host_id[2];
    uuid_t sessions[MAX_ENCODERS];
    unsigned count;
};

static const uint32_t codecs[] = {'avc1', 'hvc1'};

static CFStringRef guest_id(int i) {
    return i ? CFSTR("com.apple.videotoolbox.videoencoder.ave.hevc") : CFSTR("com.apple.videotoolbox.videoencoder.ave.avc");
}

static Out create_message(const uint8_t *uuid, uint64_t seq, uint32_t codec, uint32_t ver, CFStringRef id) {
    Out o = start("+enc", ASKS, uuid, seq);
    para32(&o, "cod", "s32", codec);
    para32(&o, "ver", "u32", ver);
    para_plist(&o, "cid", id);
    return o;
}

/* Apple's host may ask the guest to agree to the source pixel buffer attributes
   before answering esta. Answer on the probe connection, never on a guest ring. */
static int ask(VtExchange exchange, Out o, CFPropertyListRef *value, uint32_t *version) {
    Msg q;
    if (o.bad || parse(o.b, o.n, &q)) return free(o.b), -12902;
    uuid_t uuid;
    uuid_copy(uuid, q.uuid);
    for (int step = 0; step < 3; step++) {
        uint8_t *b = NULL;
        size_t n = 0;
        int rc = o.bad ? -12904 : exchange(o.b, o.n, &b, &n);
        free(o.b);
        Msg m;
        if (rc || !b || parse(b, n, &m) || uuid_compare(m.uuid, uuid)) return free(b), rc ? rc : -12902;
        if (m.flags == HOST_ASKS && !strcmp(m.type, "Epba")) {
            o = start("Epba", MAC_ANSWERS, uuid, m.seq);
            para32(&o, "err", "s32", 0);
            free(b);
            continue;
        }
        uint32_t err = 0;
        int list = !strcmp(q.type, "encs");
        if (m.flags != ANSWERS || m.seq != q.seq || strcmp(m.type, q.type) ||
            (!has32(&m, "err", "s32", &err) && !list)) rc = -12902;
        else if (err) rc = (int32_t)err;
        else {
            if (version) has32(&m, "ver", "u32", version);
            if (value) *value = plist_of(&m, list ? "enc" : "val");
        }
        free(b);
        return rc;
    }
    free(o.b);
    return -12902;
}

static int try_encoder(VtExchange exchange, uint32_t codec, CFStringRef id) {
    uuid_t uuid;
    uuid_generate(uuid);
    int rc = ask(exchange, create_message(uuid, 100, codec, 4, id), NULL, NULL);
    if (rc) return rc;
    Out o = start("esta", ASKS, uuid, 101);
    static const uint8_t dimensions[] = {0, 0, 5, 0, 0, 0, 2, 0xd0}; /* 1280 x 720 */
    para(&o, "vdi", "wxh", dimensions, sizeof dimensions);
    rc = ask(exchange, o, NULL, NULL);
    if (!rc) rc = ask(exchange, start("epfr", ASKS, uuid, 102), NULL, NULL);
    if (!rc) {
        o = start("ecop", ASKS, uuid, 103);
        para_plist(&o, "key", CFSTR("UsingHardwareAcceleratedVideoEncoder"));
        CFPropertyListRef hw = NULL;
        rc = ask(exchange, o, &hw, NULL);
        if (!rc && (!hw || !CFEqual(hw, kCFBooleanTrue))) rc = -12908;
        if (hw) CFRelease(hw);
    }
    return rc;
}

static VtEncoders *from_list(CFArrayRef list, uint32_t ver, VtExchange exchange) {
    VtEncoders *e = calloc(1, sizeof *e);
    if (!e) goto done;
    e->version = ver;
    e->list = CFArrayCreateMutable(NULL, 2, &kCFTypeArrayCallBacks);
    if (!e->list) goto done;
    for (CFIndex j = 0; j < CFArrayGetCount(list); j++) {
        CFDictionaryRef item = CFArrayGetValueAtIndex(list, j);
        if (CFGetTypeID(item) != CFDictionaryGetTypeID()) continue;
        CFNumberRef type = CFDictionaryGetValue(item, CFSTR("VTCodecType"));
        CFStringRef id = CFDictionaryGetValue(item, CFSTR("CMClassImplementationID"));
        uint32_t codec = 0;
        if (!type || CFGetTypeID(type) != CFNumberGetTypeID() || !CFNumberGetValue(type, kCFNumberSInt32Type, &codec) ||
            !id || CFGetTypeID(id) != CFStringGetTypeID()) continue;
        int i = codec == codecs[0] ? 0 : codec == codecs[1] ? 1 : -1;
        if (i < 0 || e->host_id[i]) continue;
        if (exchange) {
            int rc = try_encoder(exchange, codec, id);
            fprintf(stderr, "hengevm: video: VM %s encoder probe: %d (%s)\n", i ? "HEVC" : "H.264", rc, rc ? "unavailable" : "hardware");
            if (rc) continue;
        }
        /* The iPad can give the host anonymous IDs. Show the identifiers the Mac
           uses for these codecs and restore the probed ID only on +enc. */
        CFMutableDictionaryRef copy = CFDictionaryCreateMutableCopy(NULL, 0, item);
        if (!copy) continue;
        CFDictionarySetValue(copy, CFSTR("CMClassImplementationID"), guest_id(i));
        CFArrayAppendValue(e->list, copy);
        CFRelease(copy);
        e->host_id[i] = CFRetain(id);
    }
done:
    if (e && (!e->list || !CFArrayGetCount(e->list))) vt_encoders_destroy(e), e = NULL;
    return e;
}

VtEncoders *vt_encoders_local(CFArrayRef list) {
    return from_list(list, 6, NULL);
}

VtEncoders *vt_encoders_probe(VtExchange exchange) {
    uuid_t uuid;
    uuid_generate(uuid);
    Out o = start("encs", ASKS, uuid, 100);
    para32(&o, "ver", "u32", 4);
    CFPropertyListRef list = NULL;
    uint32_t ver = 0;
    int rc = ask(exchange, o, &list, &ver);
    VtEncoders *e = NULL;
    if (rc || !list || CFGetTypeID(list) != CFArrayGetTypeID() || ver < 4) {
        fprintf(stderr, "hengevm: video: no host encoder list (status %d, version %u)\n", rc, ver);
    } else e = from_list(list, ver, exchange);
    if (list) CFRelease(list);
    return e;
}

void vt_encoders_reset(VtEncoders *e) {
    if (e) e->count = 0;
}

void vt_encoders_destroy(VtEncoders *e) {
    if (!e) return;
    if (e->list) CFRelease(e->list);
    for (int i = 0; i < 2; i++) if (e->host_id[i]) CFRelease(e->host_id[i]);
    free(e);
}

enum VtRoute vt_encoders_route(VtEncoders *e, uint8_t **buf, size_t *len) {
    Msg m;
    if (!e || parse(*buf, *len, &m)) return VT_OWN;
    /* Only efrm supplies input surfaces. Never route a frame without a mapping. */
    int surface = m.uuid != *buf + 16;
    if (surface != (strcmp(m.type, "efrm") == 0) || (surface && !be64(*buf + 8))) return VT_OWN;
    if (m.flags == ASKS && (!strcmp(m.type, "encs") || !strcmp(m.type, "+enc"))) {
        uint32_t ver = 0;
        if (!has32(&m, "ver", "u32", &ver) || ver < 4 || ver > 6) return VT_OWN;
        int list = !strcmp(m.type, "encs");
        Out o;
        if (list) {
            o = start("encs", ANSWERS, m.uuid, m.seq);
            para_plist(&o, "enc", e->list);
            para32(&o, "ver", "u32", e->version);
        } else {
            uint32_t codec;
            if (e->count == MAX_ENCODERS || !has32(&m, "cod", "s32", &codec)) return VT_OWN;
            for (unsigned j = 0; j < e->count; j++) if (!uuid_compare(e->sessions[j], m.uuid)) return VT_OWN;
            CFPropertyListRef id = plist_of(&m, "cid");
            int i = codec == codecs[0] ? 0 : codec == codecs[1] ? 1 : -1;
            int allowed = i >= 0 && e->host_id[i] && id && CFEqual(id, guest_id(i));
            if (id) CFRelease(id);
            if (!allowed) return VT_OWN;
            o = create_message(m.uuid, m.seq, codec, ver, e->host_id[i]);
            CFPropertyListRef info = plist_of(&m, "gin");
            if (info) para_plist(&o, "gin", info), CFRelease(info);
            if (!o.bad) uuid_copy(e->sessions[e->count++], m.uuid);
        }
        if (o.bad) return free(o.b), VT_OWN;
        free(*buf);
        *buf = o.b;
        *len = o.n;
        return list ? VT_REPLY : VT_NATIVE;
    }
    /* A decoder, an unrecognised operation or a late answer cannot open an encoder. */
    for (unsigned j = 0; j < e->count; j++) {
        if (uuid_compare(e->sessions[j], m.uuid)) continue;
        if (m.flags == ONE_WAY && (!strcmp(m.type, "-enc") || !strcmp(m.type, "-uui"))) {
            --e->count;
            if (j != e->count) uuid_copy(e->sessions[j], e->sessions[e->count]);
            return VT_NATIVE;
        }
        if (m.flags == MAC_ANSWERS && (!strcmp(m.type, "Epba") || !strcmp(m.type, "Efds") || !strcmp(m.type, "Eemt")))
            return VT_NATIVE;
        static const char *const requests[] = {"eset", "emul", "esta", "esup", "ecop", "epfr", "efrm", "ecfr", "einv"};
        if (m.flags == ASKS)
            for (size_t k = 0; k < sizeof requests / sizeof *requests; k++)
                if (!strcmp(m.type, requests[k])) return VT_NATIVE;
        break;
    }
    return VT_OWN;
}
