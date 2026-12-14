#include "vt_host.h"
#include "vt_api.h"
#include "vt_wire.h"

#include <CoreFoundation/CoreFoundation.h>
#include <mach/mach_time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PROPERTY_NOT_SUPPORTED -12900 /* kVTPropertyNotSupportedErr */
#define PARAMETER -12902              /* kVTParameterErr */
#define INVALID_SESSION -12903        /* kVTInvalidSessionErr */
#define NO_DECODER -12906             /* kVTCouldNotFindVideoDecoderErr */
#define MALFUNCTION -12911            /* kVTVideoDecoderMalfunctionErr */
#define FINISH_ANSWER -12782          /* what Apple's host answers every 'dfin' with */

#define DECODE_ASYNC 1u               /* kVTDecodeFrame_EnableAsynchronousDecompression; also kVTDecodeInfo_Asynchronous */
#define DECODE_NO_OUTPUT 2u           /* kVTDecodeFrame_DoNotOutputFrame */
#define DECODE_TEMPORAL 8u            /* kVTDecodeFrame_EnableTemporalProcessing */
#define FRAMES 64                     /* pictures of one session between the Mac's dfrm and its Demt answer */

/* What a Mac host calls itself and its decoders: the guest's VideoToolbox sees a host like the ones it knows. */
#define HOST_BUILD "26B123"
#define PROTOCOL_VERSION 6

static uint32_t le32(const uint8_t *p) { return (uint32_t)p[3] << 24 | (uint32_t)p[2] << 16 | (uint32_t)p[1] << 8 | p[0]; }

static uint64_t now_ns(void) {
    static mach_timebase_info_data_t tb;
    if (!tb.denom) mach_timebase_info(&tb);
    return mach_absolute_time() * tb.numer / tb.denom;
}

static void fourcc_str(uint32_t c, char s[5]) {
    for (int i = 0; i < 4; i++) {
        char ch = (char)(c >> (24 - 8 * i));
        s[i] = ch >= 32 && ch < 127 ? ch : '?';
    }
    s[4] = 0;
}

/* A plist written out, for the fixed answers. */
static CFPropertyListRef xml(const char *text) {
    CFDataRef d = CFDataCreate(NULL, (const uint8_t *)text, (CFIndex)strlen(text));
    CFPropertyListRef pl = d ? CFPropertyListCreateWithData(NULL, d, 0, NULL, NULL) : NULL;
    if (d) CFRelease(d);
    return pl;
}

#define PLIST(body) "<?xml version=\"1.0\" encoding=\"UTF-8\"?><plist version=\"1.0\">" body "</plist>"

/* The decoders, as a Mac host lists its own (Apple's names, rated 400), for the codecs this host decodes in
   hardware. */
static const struct {
    uint32_t codec;
    const char *entry;
} known[] = {
    {'avc1', "<dict><key>VTCodecType</key><array><string>avc1</string></array>"
             "<key>CMClassImplementationName</key><string>Apple Video Decoder - AVC family</string>"
             "<key>CMClassImplementationID</key><string>com.apple.videotoolbox.videodecoder.avd.avc</string>"
             "<key>IsPreferredInternalPlugin</key><false/><key>VTRating</key><integer>400</integer>"
             "<key>VTDecoderCapabilities</key><dict><key>VTSupportedProfileArray</key><array><integer>66</integer>"
             "<integer>77</integer><integer>88</integer><integer>100</integer><integer>110</integer><integer>122</integer>"
             "<integer>244</integer><integer>44</integer></array><key>VTPerProfileDetails</key><dict>"
             "<key>66</key><dict><key>VTMaxDecodeLevel</key><integer>80</integer></dict>"
             "<key>77</key><dict><key>VTMaxDecodeLevel</key><integer>80</integer></dict>"
             "<key>88</key><dict><key>VTMaxDecodeLevel</key><integer>80</integer></dict>"
             "<key>100</key><dict><key>VTMaxDecodeLevel</key><integer>80</integer></dict>"
             "<key>110</key><dict><key>VTMaxDecodeLevel</key><integer>80</integer></dict>"
             "<key>122</key><dict><key>VTMaxDecodeLevel</key><integer>80</integer></dict>"
             "<key>244</key><dict><key>VTMaxDecodeLevel</key><integer>80</integer></dict>"
             "<key>44</key><dict><key>VTMaxDecodeLevel</key><integer>80</integer></dict>"
             "</dict></dict></dict>"},
    {'hvc1', "<dict><key>VTCodecType</key><array><string>hvc1</string></array>"
             "<key>CMClassImplementationName</key><string>Apple Video Decoder - HEVC family</string>"
             "<key>CMClassImplementationID</key><string>com.apple.videotoolbox.videodecoder.avd.hevc</string>"
             "<key>IsPreferredInternalPlugin</key><false/><key>VTRating</key><integer>400</integer>"
             "<key>VTDecoderCapabilities</key><dict><key>VTSupportedProfileArray</key><array><integer>1</integer>"
             "<integer>2</integer><integer>3</integer><integer>4</integer></array><key>VTPerProfileDetails</key><dict>"
             "<key>1</key><dict><key>VTMaxDecodeLevel</key><integer>186</integer></dict>"
             "<key>2</key><dict><key>VTMaxDecodeLevel</key><integer>186</integer></dict>"
             "<key>3</key><dict><key>VTMaxDecodeLevel</key><integer>186</integer></dict>"
             "<key>4</key><dict><key>VTMaxDecodeLevel</key><integer>186</integer></dict>"
             "</dict></dict></dict>"},
    {'vp09', "<dict><key>VTCodecType</key><array><string>vp09</string></array>"
             "<key>CMClassImplementationName</key><string>Apple Video Decoder - VP9 family</string>"
             "<key>CMClassImplementationID</key><string>com.apple.videotoolbox.videodecoder.avd.vp9</string>"
             "<key>IsPreferredInternalPlugin</key><false/><key>VTRating</key><integer>400</integer></dict>"},
    {'av01', "<dict><key>VTCodecType</key><array><string>av01</string></array>"
             "<key>CMClassImplementationName</key><string>Apple Video Decoder - AV1 family</string>"
             "<key>CMClassImplementationID</key><string>com.apple.videotoolbox.videodecoder.avd.av1</string>"
             "<key>IsPreferredInternalPlugin</key><false/><key>VTRating</key><integer>400</integer></dict>"},
};

/* Codecs answered: HV_VT_OWN_CODECS=avc1,hvc1,... (default all four), each only if decoded in hardware here. */
static int wanted(uint32_t codec) {
    const char *list = getenv("HV_VT_OWN_CODECS");
    if (!list) list = "avc1,hvc1,vp09,av01";
    char s[5];
    fourcc_str(codec, s);
    if (!strstr(list, s)) return 0;
    return !vtapi.hw_supported || vtapi.hw_supported(codec);
}

void vt_host_codecs(uint32_t out[8]) {
    int n = 0;
    for (size_t i = 0; i < sizeof known / sizeof known[0] && n < 7; i++)
        if (vtapi_load() && wanted(known[i].codec)) out[n++] = known[i].codec;
    out[n] = 0;
}

/* ---- the host ---- */

typedef struct {
    int used;
    int64_t frm;
    uint64_t ask_seq;          /* the Mac's dfrm, answered with dfrm */
    uint32_t dfl;
    VtRef sample;              /* until it is decoded */
    uint64_t dbuf_seq, demt_seq;
    int asked, out;            /* Dbuf answered (decoding), Demt sent */
    IOSurfaceRef surface;
    uint64_t surface_id;
    uint8_t uui[16];
    int has_uui;
    OSStatus status;
    uint32_t info;
} Frame;

typedef struct Dec {
    struct Dec *next;
    uint64_t serial;
    uint8_t uuid[16];
    uint32_t codec, format;
    int32_t width, height;
    VtRef fd, session;
    uint64_t seq;              /* the host's next request to the Mac */
    Frame f[FRAMES];
    uint64_t pictures, copy_ns, started_ns;
} Dec;

struct VtHost {
    VtHostSend send;
    void *ctx;
    dispatch_queue_t queue;
    int log;
    Dec *decs;
    uint64_t serial;
    unsigned warned;
};

static void send_out(VtHost *h, Out *o) {
    if (o->bad || !o->b) {
        free(o->b);
        if (h->warned++ < 10) fprintf(stderr, "hengevm: video: an answer for the Mac couldn't be made\n");
        return;
    }
    h->send(h->ctx, o->b, o->n);
}

/* A bare answer: err only. */
static void answer(VtHost *h, const Msg *m, OSStatus err) {
    Out o = start(m->type, ANSWERS, m->uuid, m->seq);
    para32(&o, "err", "s32", (uint32_t)err);
    send_out(h, &o);
}

static Dec *find_dec(VtHost *h, const uint8_t uuid[16]) {
    for (Dec *d = h->decs; d; d = d->next)
        if (!memcmp(d->uuid, uuid, 16)) return d;
    return NULL;
}

static Dec *dec_by_serial(VtHost *h, uint64_t serial) {
    for (Dec *d = h->decs; d; d = d->next)
        if (d->serial == serial) return d;
    return NULL;
}

static void drop_frame(Frame *f) {
    if (f->sample) CFRelease(f->sample);
    if (f->surface) CFRelease(f->surface);
    memset(f, 0, sizeof *f);
}

static void give_back(VtHost *h, Frame *f);

/* `h`: the surfaces still lent are given back to the Mac (not after a reset: the Mac's are gone). */
static void stop_session(VtHost *h, Dec *d) {
    if (d->session) {
        vtapi.invalidate(d->session);
        CFRelease(d->session);
        d->session = NULL;
    }
    d->serial = 0; /* pictures still on their way find no session */
    for (int i = 0; i < FRAMES; i++)
        if (d->f[i].used) {
            if (h) give_back(h, &d->f[i]);
            drop_frame(&d->f[i]);
        }
}

static void end_dec(VtHost *h, Dec *d, int give) {
    if (d->pictures) {
        char c[5];
        fourcc_str(d->codec, c);
        double secs = (double)(now_ns() - d->started_ns) / 1e9;
        fprintf(stderr, "hengevm: video: Henge decoded %llu %s pictures for the Mac in %.1f s, copy %.2f ms each\n",
                (unsigned long long)d->pictures, c, secs, (double)d->copy_ns / (double)d->pictures / 1e6);
    }
    stop_session(give ? h : NULL, d);
    if (d->fd) CFRelease(d->fd);
    for (Dec **p = &h->decs; *p; p = &(*p)->next)
        if (*p == d) {
            *p = d->next;
            break;
        }
    free(d);
}

static void on_decs(VtHost *h, const Msg *m) {
    CFMutableArrayRef list = CFArrayCreateMutable(NULL, 0, &kCFTypeArrayCallBacks);
    for (size_t i = 0; list && i < sizeof known / sizeof known[0]; i++) {
        if (!wanted(known[i].codec)) continue;
        static const char head[] = PLIST("");
        size_t room = strlen(known[i].entry) + sizeof head;
        char *text = malloc(room);
        if (!text) continue;
        /* {head without its closing tag} + the entry + "</plist>" */
        snprintf(text, room, "%.*s%s</plist>", (int)(sizeof head - 1 - strlen("</plist>")), head, known[i].entry);
        CFPropertyListRef e = xml(text);
        free(text);
        if (e) CFArrayAppendValue(list, e), CFRelease(e);
        else if (h->warned++ < 10) fprintf(stderr, "hengevm: video: decoder entry %zu doesn't parse\n", i);
    }
    Out o = start("decs", ANSWERS, m->uuid, m->seq);
    para_plist(&o, "dec", list);
    para32(&o, "ver", "u32", PROTOCOL_VERSION);
    send_out(h, &o);
    if (list) CFRelease(list);
}

static void on_new_decoder(VtHost *h, const Msg *m) {
    uint32_t codec = 0;
    Out o = start("+dec", ANSWERS, m->uuid, m->seq);
    if (!has32(m, "cod", "s32", &codec) || !wanted(codec)) {
        para32(&o, "err", "s32", (uint32_t)NO_DECODER);
        send_out(h, &o);
        return;
    }
    Dec *d = find_dec(h, m->uuid);
    if (!d && (d = calloc(1, sizeof *d))) {
        memcpy(d->uuid, m->uuid, 16);
        d->next = h->decs;
        h->decs = d;
    }
    if (d) {
        d->codec = codec;
        d->serial = ++h->serial;
        d->seq = 0x64;
    }
    para32(&o, "err", "s32", d ? 0 : (uint32_t)MALFUNCTION);
    para32(&o, "ver", "u32", PROTOCOL_VERSION);
    CFPropertyListRef hin = xml(PLIST("<dict><key>VTHostBuildVersion</key><string>" HOST_BUILD "</string></dict>"));
    para_plist(&o, "hin", hin);
    if (hin) CFRelease(hin);
    send_out(h, &o);
}

static int key_is(CFPropertyListRef key, const char *name) {
    if (!key || CFGetTypeID(key) != CFStringGetTypeID()) return 0;
    char s[128];
    return CFStringGetCString(key, s, sizeof s, kCFStringEncodingUTF8) && !strcmp(s, name);
}

static void on_set(VtHost *h, const Msg *m) {
    CFPropertyListRef key = plist_of(m, "key");
    /* As Apple's host: the client's session options aren't a decoder property. Others are taken and not used. */
    answer(h, m, key_is(key, "DecompressionSessionOptions") ? PROPERTY_NOT_SUPPORTED : 0);
    if (key) CFRelease(key);
}

static void on_copy(VtHost *h, const Msg *m) {
    CFPropertyListRef key = plist_of(m, "key"), val = NULL;
    if (key_is(key, "UsingHardwareAcceleratedVideoDecoder") || key_is(key, "EnableVideoToolboxQoS"))
        val = CFRetain(kCFBooleanTrue);
    else if (key_is(key, "SuggestedQualityOfServiceTiers"))
        val = xml(PLIST("<array><dict><key>OnlyTheseFrames</key><string>AllFrames</string></dict>"
                        "<dict><key>OnlyTheseFrames</key><string>NonDroppableFrames</string></dict>"
                        "<dict><key>OnlyTheseFrames</key><string>IFrames</string></dict>"
                        "<dict><key>OnlyTheseFrames</key><string>KeyFrames</string></dict></array>"));
    Out o = start("dcop", ANSWERS, m->uuid, m->seq);
    para32(&o, "err", "s32", val ? 0 : (uint32_t)PROPERTY_NOT_SUPPORTED);
    if (val) para_plist(&o, "val", val), CFRelease(val);
    send_out(h, &o);
    if (key) CFRelease(key);
}

static void on_supported(VtHost *h, const Msg *m) {
    CFPropertyListRef sup = xml(PLIST(
        "<dict><key>OnlyTheseFrames</key><dict><key>ReadWriteStatus</key><string>ReadWrite</string>"
        "<key>PropertyType</key><string>Enumeration</string><key>SupportedValueList</key><array>"
        "<dict><key>OnlyTheseFrames</key><string>AllFrames</string></dict>"
        "<dict><key>OnlyTheseFrames</key><string>NonDroppableFrames</string></dict>"
        "<dict><key>OnlyTheseFrames</key><string>IFrames</string></dict>"
        "<dict><key>OnlyTheseFrames</key><string>KeyFrames</string></dict></array></dict>"
        "<key>RealTime</key><dict/><key>SuggestedQualityOfServiceTiers</key><dict/>"
        "<key>UsingHardwareAcceleratedVideoDecoder</key><dict/><key>MaximizePowerEfficiency</key><dict/>"
        "<key>DecoderUsage</key><dict/><key>NegotiationDetails</key><dict/></dict>"));
    Out o = start("dsup", ANSWERS, m->uuid, m->seq);
    para32(&o, "err", "s32", 0);
    para_plist(&o, "sup", sup);
    send_out(h, &o);
    if (sup) CFRelease(sup);
}

static CFNumberRef num(int64_t v) { return CFNumberCreate(NULL, kCFNumberSInt64Type, &v); }

/* 10-bit HEVC, VP9 and AV1 come out as 'x420', everything else as '420v' (as Apple's host chooses). The stream's
   configuration box, after the 86-byte visual sample entry: hvcC bitDepthLumaMinus8 (byte 17), vpcC bitDepth (the
   high 4 bits of byte 6, after version and flags), av1C high_bitdepth (bit 6 of byte 2). */
static uint32_t format_for(const uint8_t *fds, size_t n) {
    for (size_t at = 86; at + 8 <= n;) {
        uint32_t size = be32(fds + at);
        if (size < 8 || at + size > n) break;
        const uint8_t *body = fds + at + 8, *type = fds + at + 4;
        size_t len = size - 8;
        if (!memcmp(type, "hvcC", 4) && len > 17) return (body[17] & 7) ? 'x420' : '420v';
        if (!memcmp(type, "vpcC", 4) && len > 6) return (body[6] >> 4) > 8 ? 'x420' : '420v';
        if (!memcmp(type, "av1C", 4) && len > 2) return (body[2] & 0x40) ? 'x420' : '420v';
        at += size;
    }
    return '420v';
}

/* Henge's decoder for the Mac's stream: in hardware, pictures in the format the Mac's surfaces have. */
static OSStatus make_session(Dec *d) {
    const void *sk[] = {CFSTR("RequireHardwareAcceleratedVideoDecoder")}, *sv[] = {kCFBooleanTrue};
    CFDictionaryRef spec = CFDictionaryCreate(NULL, sk, sv, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFDictionaryRef surf = CFDictionaryCreate(NULL, NULL, NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFNumberRef fmt = num(d->format);
    const void *ak[] = {CFSTR("PixelFormatType"), CFSTR("IOSurfaceProperties")}, *av[] = {fmt, surf};
    CFDictionaryRef attrs = CFDictionaryCreate(NULL, ak, av, 2, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    OSStatus rc = vtapi.session_create(NULL, d->fd, spec, attrs, NULL, &d->session);
    CFRelease(attrs), CFRelease(fmt), CFRelease(surf), CFRelease(spec);
    return rc;
}

static void on_start(VtHost *h, const Msg *m) {
    Dec *d = find_dec(h, m->uuid);
    size_t n = 0;
    const uint8_t *fds = entry(m, "fds", "fds", &n);
    if (!d || !fds || n < 36) return answer(h, m, d ? PARAMETER : INVALID_SESSION);
    stop_session(h, d);
    d->serial = ++h->serial;
    if (d->fd) CFRelease(d->fd), d->fd = NULL;
    OSStatus rc = vtapi.describe(NULL, fds, n, kCFStringEncodingUTF8, vtapi.iso, &d->fd);
    d->width = fds[32] << 8 | fds[33];
    d->height = fds[34] << 8 | fds[35];
    d->format = format_for(fds, n);
    if (!rc && d->fd) rc = make_session(d);
    else if (!rc)
        rc = PARAMETER;
    char c[5], f[5];
    fourcc_str(d->codec, c), fourcc_str(d->format, f);
    if (rc) {
        fprintf(stderr, "hengevm: video: Henge can't decode the Mac's %s %dx%d itself (%d)\n", c, d->width, d->height, (int)rc);
        return answer(h, m, rc);
    }
    if (h->log) fprintf(stderr, "hengevm: video: Henge decodes the Mac's %s %dx%d itself, as '%s'\n", c, d->width, d->height, f);
    if (!d->started_ns) d->started_ns = now_ns();
    /* The pixel buffers the Mac makes for the pictures, before the answer (as Apple's host sends them). */
    CFNumberRef w = num(d->width), ht = num(d->height), fmt = num(d->format), plane = num(256), row = num(64);
    CFArrayRef fmts = CFArrayCreate(NULL, (const void **)&fmt, 1, &kCFTypeArrayCallBacks);
    CFDictionaryRef surf = CFDictionaryCreate(NULL, NULL, NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    const void *k[] = {CFSTR("Width"), CFSTR("Height"), CFSTR("PixelFormatType"), CFSTR("PlaneAlignment"),
                       CFSTR("BytesPerRowAlignment"), CFSTR("IOSurfaceProperties"), CFSTR("PreferRealTimeCacheModeIfEveryoneDoes")};
    const void *v[] = {w, ht, fmts, plane, row, surf, kCFBooleanTrue};
    CFDictionaryRef pba = CFDictionaryCreate(NULL, k, v, 7, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    Out o = start("Dpba", ONE_WAY, m->uuid, 0);
    para_plist(&o, "pba", pba);
    send_out(h, &o);
    CFRelease(pba), CFRelease(surf), CFRelease(fmts), CFRelease(row), CFRelease(plane), CFRelease(fmt), CFRelease(ht), CFRelease(w);
    answer(h, m, 0);
}

/* The compressed picture in a serialized sample buffer: 'sbuf' {opts, stia (timing, as CMSampleTimingInfo), sdat
   (the data), nsmp, ssiz, fdsc, satt, sary}. */
static VtRef sample_of(Dec *d, const uint8_t *sbf, size_t n) {
    if (n < 8 || memcmp(sbf + 4, "sbuf", 4) || be32(sbf) > n) return NULL;
    size_t end = be32(sbf);
    const uint8_t *data = NULL, *timing = NULL, *sizes = NULL;
    size_t data_n = 0, timing_n = 0, sizes_n = 0;
    uint32_t count = 1;
    for (size_t at = 8; at + 8 <= end;) {
        uint32_t size = be32(sbf + at);
        if (size < 8 || at + size > end) break;
        const uint8_t *body = sbf + at + 8;
        if (!memcmp(sbf + at + 4, "sdat", 4)) data = body, data_n = size - 8;
        else if (!memcmp(sbf + at + 4, "stia", 4)) timing = body, timing_n = size - 8;
        else if (!memcmp(sbf + at + 4, "ssiz", 4)) sizes = body, sizes_n = size - 8;
        else if (!memcmp(sbf + at + 4, "nsmp", 4) && size >= 12) count = le32(body);
        at += size;
    }
    if (!data || !data_n || !count || count > 64) return NULL;
    size_t sz[64];
    long nsz = 0;
    if (sizes && sizes_n == 4ull * count)
        for (uint32_t i = 0; i < count; i++) sz[nsz++] = le32(sizes + 4 * i);
    else if (sizes && sizes_n == 8ull * count)
        for (uint32_t i = 0; i < count; i++) sz[nsz++] = le32(sizes + 8 * i);
    else
        sz[nsz++] = data_n;
    VtTiming t[64];
    long nt = (long)(timing_n / sizeof(VtTiming));
    if (nt > 64) nt = 64;
    if (nt) memcpy(t, timing, (size_t)nt * sizeof(VtTiming)); /* little-endian, as here */
    void *copy = malloc(data_n);
    VtRef block = NULL, sample = NULL;
    if (!copy) return NULL;
    memcpy(copy, data, data_n);
    if (vtapi.block_create(NULL, copy, data_n, kCFAllocatorMalloc, NULL, 0, data_n, 0, &block) || !block) {
        free(copy);
        return NULL;
    }
    vtapi.sample_create(NULL, block, d->fd, count, nt, nt ? t : NULL, nsz, sz, &sample);
    CFRelease(block);
    return sample;
}

static Frame *frame_free(Dec *d) {
    for (int i = 0; i < FRAMES; i++)
        if (!d->f[i].used) return &d->f[i];
    return NULL;
}

static void on_frame(VtHost *h, const Msg *m) {
    Dec *d = find_dec(h, m->uuid);
    uint64_t frm = 0;
    uint32_t dfl = 0;
    size_t n = 0;
    const uint8_t *sbf = entry(m, "sbf", "sbf", &n);
    if (!d || !d->session) return answer(h, m, INVALID_SESSION);
    if (!has64(m, "frm", &frm) || !sbf) return answer(h, m, PARAMETER);
    has32(m, "dfl", "u32", &dfl);
    Frame *f = frame_free(d);
    VtRef sample = f ? sample_of(d, sbf, n) : NULL;
    if (!sample) {
        if (h->warned++ < 10) fprintf(stderr, "hengevm: video: picture %lld not taken (%s)\n", (long long)frm, f ? "sample" : "full");
        return answer(h, m, f ? PARAMETER : MALFUNCTION);
    }
    *f = (Frame){.used = 1, .frm = (int64_t)frm, .ask_seq = m->seq, .dfl = dfl, .sample = sample, .dbuf_seq = d->seq++};
    /* A surface of the Mac's for the picture first, as Apple's host asks. */
    Out o = start("Dbuf", HOST_ASKS, d->uuid, f->dbuf_seq);
    para64(&o, "frm", frm);
    send_out(h, &o);
}

static void answer_frame(VtHost *h, Dec *d, Frame *f) {
    Out o = start("dfrm", ANSWERS, d->uuid, f->ask_seq);
    para32(&o, "err", "s32", (uint32_t)f->status);
    para32(&o, "inf", "u32", f->info);
    send_out(h, &o);
}

/* One decoded picture into the Mac's surface. Every plane is checked before any is copied, so a picture that
   doesn't fit leaves the Mac's surface as it was instead of mixing two pictures. 0 when the picture is in. */
static int copy_picture(VtRef image, IOSurfaceRef s, uint64_t *took) {
    uint64_t t = now_ns();
    if (vtapi.lock(image, 1 /* read only */)) return 1;
    if (IOSurfaceLock(s, 0, NULL)) {
        vtapi.unlock(image, 1);
        return 1;
    }
    size_t sp = vtapi.planes(image), dp = IOSurfaceGetPlaneCount(s);
    uint32_t sf = vtapi.pixel_format(image), df = IOSurfaceGetPixelFormat(s);
    int bad = (sp <= 1 && dp <= 1) ? 0 : sp != dp;
    if (sf && df && sf != df) bad = 1;
    size_t planes = sp > 1 ? sp : 1;
    if (!bad)
        for (size_t p = 0; p < planes; p++) {
            const uint8_t *src = sp ? vtapi.plane_base(image, p) : vtapi.base(image);
            size_t srow = sp ? vtapi.plane_row(image, p) : vtapi.row(image);
            size_t sh = sp ? vtapi.plane_height(image, p) : vtapi.height(image);
            uint8_t *dst = dp ? IOSurfaceGetBaseAddressOfPlane(s, p) : IOSurfaceGetBaseAddress(s);
            size_t drow = dp ? IOSurfaceGetBytesPerRowOfPlane(s, p) : IOSurfaceGetBytesPerRow(s);
            size_t dh = dp ? IOSurfaceGetHeightOfPlane(s, p) : IOSurfaceGetHeight(s);
            if (!src || !dst || sh != dh || drow < srow) {
                bad = 1;
                break;
            }
        }
    if (!bad)
        for (size_t p = 0; p < planes; p++) {
            const uint8_t *src = sp ? vtapi.plane_base(image, p) : vtapi.base(image);
            size_t srow = sp ? vtapi.plane_row(image, p) : vtapi.row(image);
            uint8_t *dst = dp ? IOSurfaceGetBaseAddressOfPlane(s, p) : IOSurfaceGetBaseAddress(s);
            size_t drow = dp ? IOSurfaceGetBytesPerRowOfPlane(s, p) : IOSurfaceGetBytesPerRow(s);
            size_t sh = sp ? vtapi.plane_height(image, p) : vtapi.height(image);
            if (srow == drow) memcpy(dst, src, sh * srow);
            else
                for (size_t r = 0; r < sh; r++) memcpy(dst + r * drow, src + r * srow, srow);
        }
    IOSurfaceUnlock(s, 0, NULL);
    vtapi.unlock(image, 1);
    if (bad) return 1;
    *took = now_ns() - t;
    return 0;
}

/* On the queue: a picture is out of Henge's decoder. Into the Mac's surface, and the Mac is told. */
static void picture_out(VtHost *h, uint64_t serial, int64_t frm, OSStatus status, uint32_t info, VtRef image) {
    Dec *d = dec_by_serial(h, serial);
    Frame *f = NULL;
    for (int i = 0; d && i < FRAMES && !f; i++)
        if (d->f[i].used && d->f[i].frm == frm && d->f[i].asked && !d->f[i].out) f = &d->f[i];
    if (!f) {
        if (image) CFRelease(image);
        return;
    }
    int got = image != NULL;
    if (image && f->surface) {
        uint64_t took = 0;
        if (copy_picture(image, f->surface, &took)) {
            if (h->warned++ < 10)
                fprintf(stderr, "hengevm: video: picture %lld did not fit the Mac's surface; not shown\n",
                        (long long)frm);
            got = 0, status = MALFUNCTION, info = 0;
        } else {
            d->copy_ns += took;
            d->pictures++;
        }
    }
    if (image) CFRelease(image);
    if (!(f->dfl & DECODE_ASYNC)) info &= ~DECODE_ASYNC; /* a synchronous decode, for the Mac */
    f->status = status, f->info = info, f->out = 1, f->demt_seq = d->seq++;
    Out o = start("Demt", HOST_ASKS, d->uuid, f->demt_seq);
    para64(&o, "frm", (uint64_t)frm);
    para32(&o, "err", "s32", (uint32_t)status);
    para32(&o, "inf", "u32", info);
    if (f->has_uui && got) para(&o, "uui", "uui", f->uui, 16);
    send_out(h, &o);
}

/* The Mac's surface back to it: 'rels', a bare {u32 16, 'rels', u64 surface id}. */
static void give_back(VtHost *h, Frame *f) {
    uint8_t *rels = f->surface_id ? malloc(16) : NULL;
    if (!rels) return;
    static const uint8_t head[8] = {0, 0, 0, 0x10, 'r', 'e', 'l', 's'};
    memcpy(rels, head, 8);
    for (int i = 0; i < 8; i++) rels[8 + i] = (uint8_t)(f->surface_id >> (56 - 8 * i));
    h->send(h->ctx, rels, 16);
}

/* The Mac's answer to a Dbuf: the surface for the picture. Then it is decoded. */
static void on_surface(VtHost *h, Dec *d, Frame *f, const Msg *m, IOSurfaceRef const *surfaces, const uint64_t *ids, int count) {
    uint32_t err = 0;
    size_t n = 0;
    has32(m, "err", "s32", &err);
    const uint8_t *uui = entry(m, "uui", "uui", &n);
    if (count > 0 && surfaces[0]) f->surface = (IOSurfaceRef)CFRetain(surfaces[0]), f->surface_id = ids[0];
    if (uui && n >= 16) memcpy(f->uui, uui, 16), f->has_uui = 1;
    f->asked = 1;
    uint64_t serial = d->serial;
    int64_t frm = f->frm;
    VtHost *host = h;
    dispatch_queue_t q = h->queue;
    VtOutput got = ^(OSStatus status, uint32_t info, VtRef image, VtTime pts, VtTime duration) {
        (void)pts, (void)duration;
        if (image) CFRetain(image);
        dispatch_async(q, ^{ picture_out(host, serial, frm, status, info, image); });
    };
    uint32_t info = 0;
    /* Always asynchronous here (the queue mustn't wait), and a picture always comes out: Apple's host also gives the
       Mac one for frames it asked not to have shown, and the Mac's VideoToolbox drops them itself. In decode order
       too, as Apple's host gives them: the Mac's VideoToolbox puts them in display order (temporal processing here
       would hold pictures back and the Mac would wait for them). */
    uint32_t flags = (f->dfl & ~(DECODE_NO_OUTPUT | DECODE_TEMPORAL)) | DECODE_ASYNC;
    OSStatus rc = d->session ? vtapi.decode(d->session, f->sample, flags, &info, got) : INVALID_SESSION;
    if (rc == INVALID_SESSION && d->fd) {
        /* iPadOS ends an app's hardware decoders while it is in the background: a new one for the same stream (the
           pictures up to the next key frame may come out damaged or not at all). */
        if (d->session) vtapi.invalidate(d->session), CFRelease(d->session), d->session = NULL;
        OSStatus again = make_session(d);
        if (h->warned++ < 10) fprintf(stderr, "hengevm: video: Henge's decoder for the Mac was ended; a new one: %d\n", (int)again);
        rc = again ? again : vtapi.decode(d->session, f->sample, flags, &info, got);
    }
    CFRelease(f->sample);
    f->sample = NULL;
    if (rc) {
        f->status = rc, f->info = 0;
        if (h->warned++ < 10) fprintf(stderr, "hengevm: video: Henge's decoder refused picture %lld (%d)\n", (long long)frm, (int)rc);
        answer_frame(h, d, f);
        give_back(h, f);
        drop_frame(f);
        return;
    }
    (void)err;
    if (f->dfl & DECODE_ASYNC) { /* answered now; the picture follows */
        f->status = 0, f->info = DECODE_ASYNC;
        answer_frame(h, d, f);
    }
}

/* The Mac's answer to a Demt: the surface goes back to it, and a synchronous decode is answered. */
static void on_shown(VtHost *h, Dec *d, Frame *f) {
    give_back(h, f);
    if (!(f->dfl & DECODE_ASYNC)) answer_frame(h, d, f);
    drop_frame(f);
}

int vt_host_deliver(VtHost *h, const uint8_t *msg, size_t n, IOSurfaceRef const *surfaces, const uint64_t *ids, int count) {
    Msg m;
    if (parse(msg, n, &m)) {
        if (h->warned++ < 10) fprintf(stderr, "hengevm: video: a message from the Mac that doesn't parse (%zu bytes)\n", n);
        return PARAMETER;
    }
    if (h->log) fprintf(stderr, "hengevm: video: own host: %s f%u #%llx\n", m.type, m.flags, (unsigned long long)m.seq);
    if (m.flags == MAC_ANSWERS) { /* to one of the host's requests */
        Dec *d = find_dec(h, m.uuid);
        for (int i = 0; d && i < FRAMES; i++) {
            Frame *f = &d->f[i];
            if (!f->used) continue;
            if (!strcmp(m.type, "Dbuf") && !f->asked && f->dbuf_seq == m.seq) return on_surface(h, d, f, &m, surfaces, ids, count), 0;
            if (!strcmp(m.type, "Demt") && f->out && f->demt_seq == m.seq) return on_shown(h, d, f), 0;
        }
        if (h->warned++ < 10) fprintf(stderr, "hengevm: video: the Mac answered %s #%llx, not asked\n", m.type, (unsigned long long)m.seq);
        return 0;
    }
    if (!strcmp(m.type, "decs")) on_decs(h, &m);
    else if (!strcmp(m.type, "encs") && m.flags == ASKS) answer(h, &m, PROPERTY_NOT_SUPPORTED); /* no probed encoder */
    else if (!strcmp(m.type, "+dec")) on_new_decoder(h, &m);
    else if (!strcmp(m.type, "dset")) on_set(h, &m);
    else if (!strcmp(m.type, "dcop")) on_copy(h, &m);
    else if (!strcmp(m.type, "dsup")) on_supported(h, &m);
    else if (!strcmp(m.type, "dsta")) on_start(h, &m);
    else if (!strcmp(m.type, "dfrm")) on_frame(h, &m);
    else if (!strcmp(m.type, "dinv")) {
        Dec *d = find_dec(h, m.uuid);
        if (d) stop_session(h, d);
        answer(h, &m, 0);
    } else if (!strcmp(m.type, "dfin")) answer(h, &m, FINISH_ANSWER);
    else if (!strcmp(m.type, "-dec") || !strcmp(m.type, "-uui")) {
        Dec *d = find_dec(h, m.uuid);
        if (d) end_dec(h, d, 1);
    } else if (m.flags == ASKS) {
        if (h->warned++ < 20) fprintf(stderr, "hengevm: video: the Mac asked '%s', which Henge's own host doesn't know\n", m.type);
        answer(h, &m, PROPERTY_NOT_SUPPORTED);
    }
    return 0;
}

VtHost *vt_host_create(VtHostSend send, void *ctx, dispatch_queue_t queue, int log) {
    if (!vtapi_load()) return NULL;
    VtHost *h = calloc(1, sizeof *h);
    if (!h) return NULL;
    h->send = send, h->ctx = ctx, h->queue = queue, h->log = log;
    uint32_t codecs[8];
    vt_host_codecs(codecs);
    char list[64] = "";
    for (int i = 0; codecs[i]; i++) {
        char c[5];
        fourcc_str(codecs[i], c);
        strlcat(list, i ? ", " : "", sizeof list);
        strlcat(list, c, sizeof list);
    }
    if (!list[0]) { /* nothing to decode for the Mac: it decodes in software, as without the device */
        fprintf(stderr, "hengevm: video: Henge has no hardware decoder to give the Mac\n");
        free(h);
        return NULL;
    }
    fprintf(stderr, "hengevm: video: Henge answers the Mac's video decoding itself (%s in hardware)\n", list);
    return h;
}

void vt_host_reset(VtHost *h) {
    while (h && h->decs) end_dec(h, h->decs, 0);
}

void vt_host_destroy(VtHost *h) {
    if (!h) return;
    vt_host_reset(h);
    free(h);
}
