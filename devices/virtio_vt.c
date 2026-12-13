#include "virtio_vt.h"

#include <Block.h>
#include <CoreFoundation/CoreFoundation.h>
#include <IOSurface/IOSurfaceRef.h>
#include <TargetConditionals.h>
#include <VideoToolbox/VTCompressionSession.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <stdatomic.h>
#include <mach/mach_time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pcie.h"
#include "pvg_lite.h"
#include "vt_bench.h"
#include "vt_host.h"
#include "vt_encoder.h"

#define TO_HOST 0
#define TO_GUEST 1

/* VideoToolbox's host side and the CoreMedia calls it needs, looked up when the device is made: private on both
   macOS and iPadOS (exported, in the SDKs' tbd files), so a system without them simply gets no device. */
typedef struct OpaqueCMBlockBuffer *BlockBuffer;
typedef OSStatus (^SendBlock)(BlockBuffer message);
static struct {
    OSStatus (*create)(SendBlock send, CFTypeRef *session);
    OSStatus (*deliver)(CFTypeRef session, BlockBuffer message, void *unused, IOSurfaceRef *surfaces, uint64_t *ids, long count);
    void (*invalidate)(CFTypeRef session);
    void (*complete_invalidate)(CFTypeRef session);
    OSStatus (*terminate_all)(BlockBuffer *message);
    OSStatus (*block_create)(CFAllocatorRef, void *, size_t, CFAllocatorRef, const void *, size_t, size_t, uint32_t, BlockBuffer *);
    size_t (*block_length)(BlockBuffer);
    OSStatus (*block_copy)(BlockBuffer, size_t, size_t, void *);
} vt;

static int load_vt(void) {
    static int loaded = -1;
    if (loaded >= 0) return loaded;
    void *h = dlopen("/System/Library/Frameworks/VideoToolbox.framework/VideoToolbox", RTLD_LAZY);
    void *cm = dlopen("/System/Library/Frameworks/CoreMedia.framework/CoreMedia", RTLD_LAZY);
    if (h) {
        vt.create = dlsym(h, "VTParavirtualizationHostSessionCreate");
        vt.deliver = dlsym(h, "VTParavirtualizationHostSessionDeliverMessageFromGuest");
        vt.invalidate = dlsym(h, "VTParavirtualizationHostSessionInvalidate");
        vt.complete_invalidate = dlsym(h, "VTParavirtualizationHostSessionCompleteInvalidate");
        vt.terminate_all = dlsym(h, "VTParavirtualizationHostSessionCreateTerminateAllSessionsMessage");
    }
    if (cm) {
        vt.block_create = dlsym(cm, "CMBlockBufferCreateWithMemoryBlock");
        vt.block_length = dlsym(cm, "CMBlockBufferGetDataLength");
        vt.block_copy = dlsym(cm, "CMBlockBufferCopyDataBytes");
    }
    loaded = vt.create && vt.deliver && vt.invalidate && vt.complete_invalidate && vt.terminate_all && vt.block_create &&
             vt.block_length && vt.block_copy;
    /* VP9 is a supplemental decoder: VideoToolbox lists it to the guest either way, but may make one only for a
       process that asked (macOS 11, iPadOS 26.2). A Mac host makes the guest's VP9 decoders unasked; asking costs
       nothing and covers a host that doesn't, as YouTube in the guest's Safari picks VP9 when it is in hardware. */
    void (*supplemental)(uint32_t codec) = h ? dlsym(h, "VTRegisterSupplementalVideoDecoderIfAvailable") : NULL;
    if (loaded && supplemental) supplemental('vp09');
    if (!loaded) fprintf(stderr, "hengevm: video: this system has no VideoToolbox host side; the Mac decodes video itself\n");
    return loaded;
}

static uint64_t now_ns(void) {
    static mach_timebase_info_data_t tb;
    if (!tb.denom) mach_timebase_info(&tb);
    return mach_absolute_time() * tb.numer / tb.denom;
}

/* ---- surfaces: guest IOSurfaces as host IOSurfaces over the same pages ---- */

static CFNumberRef num(int64_t v) { return CFNumberCreate(NULL, kCFNumberSInt64Type, &v); }

static void put(CFMutableDictionaryRef d, CFStringRef key, int64_t v) {
    CFNumberRef n = num(v);
    CFDictionarySetValue(d, key, n);
    CFRelease(n);
}

static uint32_t bytes_per_element(uint32_t fourcc, uint64_t width, uint64_t row) {
    switch (fourcc) {
    case 'L008': case 'L00h': return 1;
    case 'L016': case '2C08': return 2;
    case 'RGhA': return 8;
    case 'RGfA': return 16;
    default: break;
    }
    uint64_t b = width ? row / width : 4;
    return b >= 4 ? 4 : b ? (uint32_t)b : 1;
}

/* The guest surface the mapper names `mapping`, as an IOSurface whose memory is the guest's own pages (no copy
   either way): the descriptor pvg_metal.m reads ({page table, fourcc, ..., allocation +0x18, width +0x20, height
   +0x28, row +0x30, plane count +0x3e, first byte +0x60}; planes from +0x80, 0x80 apart) and its 16 KB pages
   (entries page << 2 | 1; a table page | 3 past 4096 pages), handed to IOSurface as address ranges, as
   ParavirtualizedGraphics does for Apple's own hosts. */
/* Why a surface could not be wrapped (the first few of each). */
static IOSurfaceRef refused(uint64_t mapping, const char *why, uint64_t a, uint64_t b) {
    static _Atomic int said;
    if (atomic_fetch_add(&said, 1) < 20)
        fprintf(stderr, "hengevm: video: surface %llu not wrapped: %s (%llx %llx)\n", (unsigned long long)mapping, why,
                (unsigned long long)a, (unsigned long long)b);
    return NULL;
}

static IOSurfaceRef wrap_surface(HvVirtioVt *d, uint64_t mapping) {
    if (!d->pvg || mapping >> 32) return refused(mapping, "no graphics device, or not a mapping id", mapping, 0);
    if (hv_pvg_lite_old_driver(d->pvg)) return refused(mapping, "macOS 14's graphics driver", 0, 0);
    const uint8_t *desc = hv_pvg_lite_surface(d->pvg, (uint32_t)mapping);
    if (!desc) return refused(mapping, "the graphics device has no such mapping", hv_pvg_lite_mapper_slot(d->pvg, (uint32_t)mapping), 0);
    uint8_t dc[0x400];
    memcpy(dc, desc, sizeof dc); /* the guest may change it meanwhile: one reading */
    uint32_t list, fourcc, first;
    uint64_t alloc, width, height, row;
    memcpy(&list, dc, 4), memcpy(&fourcc, dc + 4, 4), memcpy(&alloc, dc + 0x18, 8), memcpy(&width, dc + 0x20, 8);
    memcpy(&height, dc + 0x28, 8), memcpy(&row, dc + 0x30, 8), memcpy(&first, dc + 0x60, 4);
    uint32_t planes = dc[0x3e];
    enum { PAGE = 0x4000, PER_TABLE = PAGE / 4 };
    if (!(list & 1) || !alloc || alloc > (1ull << 31) || first >= PAGE || planes > 4)
        return refused(mapping, "description (list, alloc)", list, alloc);
    uint64_t npages = (first + alloc + PAGE - 1) / PAGE;
    if (npages > (uint64_t)PER_TABLE * PER_TABLE) return refused(mapping, "too many pages", npages, 0);
    const uint32_t *root = hv_pvg_lite_phys(d->pvg, (uint64_t)(list >> 2) << 14, PAGE);
    if (!root) return refused(mapping, "page list outside guest RAM", list, 0);
    uint64_t *ranges = malloc(npages * 16);
    if (!ranges) return NULL;
    uint64_t bad_at = 0, bad_entry = 0;
    size_t nr = 0;
    const uint32_t *table = NULL;
    uint64_t table_at = ~0ull;
    for (uint64_t i = 0; i < npages; i++) {
        uint32_t entry;
        if (npages <= PER_TABLE) entry = root[i];
        else {
            if (i / PER_TABLE != table_at) {
                uint32_t t = root[i / PER_TABLE];
                table = (t & 3) == 3 ? hv_pvg_lite_phys(d->pvg, (uint64_t)(t >> 2) << 14, PAGE) : NULL;
                table_at = i / PER_TABLE;
            }
            if (!table) { bad_at = i, bad_entry = root[i / PER_TABLE]; goto bad; }
            entry = table[i % PER_TABLE];
        }
        if ((entry & 3) != 1) { bad_at = i, bad_entry = entry; goto bad; }
        /* Whole pages: IOSurface takes client ranges only in whole pages (a 4K x420 frame of 24891904 bytes was
           refused until its last range was), and the guest's pages are the surface's alone. */
        uint64_t len = PAGE;
        uint8_t *host = hv_pvg_lite_phys(d->pvg, (uint64_t)(entry >> 2) << 14, len);
        if (!host) { bad_at = i, bad_entry = entry; goto bad; }
        if (nr && ranges[2 * (nr - 1)] + ranges[2 * (nr - 1) + 1] == (uint64_t)(uintptr_t)host) ranges[2 * (nr - 1) + 1] += len;
        else ranges[2 * nr] = (uint64_t)(uintptr_t)host, ranges[2 * nr + 1] = len, nr++;
    }
    CFMutableDictionaryRef props = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    put(props, kIOSurfaceWidth, (int64_t)width);
    put(props, kIOSurfaceHeight, (int64_t)height);
    put(props, kIOSurfacePixelFormat, fourcc);
    put(props, kIOSurfaceAllocSize, (int64_t)(npages * PAGE)); /* from the first page's start */
    if (planes >= 2) {
        CFMutableArrayRef info = CFArrayCreateMutable(NULL, planes, &kCFTypeArrayCallBacks);
        for (uint32_t i = 0; i < planes; i++) {
            const uint8_t *pl = dc + 0x80 + i * 0x80;
            uint64_t off, size, w, h, r;
            uint16_t bpe;
            memcpy(&off, pl + 8, 8), memcpy(&size, pl + 0x18, 8), memcpy(&w, pl + 0x20, 8), memcpy(&h, pl + 0x28, 8);
            memcpy(&r, pl + 0x30, 8), memcpy(&bpe, pl + 0x38, 2);
            CFMutableDictionaryRef p = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
            put(p, kIOSurfacePlaneWidth, (int64_t)w), put(p, kIOSurfacePlaneHeight, (int64_t)h);
            put(p, kIOSurfacePlaneBytesPerRow, (int64_t)r), put(p, kIOSurfacePlaneOffset, (int64_t)(first + off));
            put(p, kIOSurfacePlaneSize, (int64_t)size), put(p, kIOSurfacePlaneBytesPerElement, bpe ? bpe : 1);
            put(p, kIOSurfacePlaneElementWidth, 1), put(p, kIOSurfacePlaneElementHeight, 1);
            CFArrayAppendValue(info, p);
            CFRelease(p);
        }
        CFDictionarySetValue(props, kIOSurfacePlaneInfo, info);
        CFRelease(info);
    } else {
        if (first) { /* one plane has no offset to give: none seen so far */
            CFRelease(props), free(ranges);
            return refused(mapping, "one plane starting inside a page (first byte)", first, 0);
        }
        put(props, kIOSurfaceBytesPerRow, (int64_t)row);
        put(props, kIOSurfaceBytesPerElement, bytes_per_element(fourcc, width, row));
    }
    CFDataRef data = CFDataCreate(NULL, (const UInt8 *)ranges, (CFIndex)(nr * 16));
    CFDictionarySetValue(props, CFSTR("IOSurfaceAddressRanges"), data); /* kIOSurfaceClientAddressRanges */
    CFRelease(data);
    IOSurfaceRef s = IOSurfaceCreate(props);
    if (!s && getenv("HV_VT_DUMP")) {
        char path[1024];
        snprintf(path, sizeof path, "%s/desc-%llu.bin", getenv("HV_VT_DUMP"), (unsigned long long)mapping);
        FILE *f = fopen(path, "wb");
        if (f) fwrite(dc, 1, sizeof dc, f), fclose(f);
        snprintf(path, sizeof path, "%s/ranges-%llu.bin", getenv("HV_VT_DUMP"), (unsigned long long)mapping);
        if ((f = fopen(path, "wb"))) fwrite(ranges, 16, nr, f), fclose(f);
    }
    if (d->log || !s) {
        static int said;
        if (said++ < 40)
            fprintf(stderr, "hengevm: video: surface %llu %.4s %llux%llu row %llu planes %u, %llu bytes in %zu ranges: %s\n",
                    (unsigned long long)mapping, (const char *)&fourcc, (unsigned long long)width, (unsigned long long)height,
                    (unsigned long long)row, planes, (unsigned long long)alloc, nr, s ? "wrapped" : "IOSurface refused it");
    }
    CFRelease(props);
    free(ranges);
    return s;
bad:
    free(ranges);
    return refused(mapping, "page entry (page, entry)", bad_at, bad_entry);
}

/* Queue only. A retained IOSurface for the mapping, or NULL. */
static IOSurfaceRef surface_for(HvVirtioVt *d, uint64_t mapping) {
    CFNumberRef key = num((int64_t)mapping);
    IOSurfaceRef s = (IOSurfaceRef)CFDictionaryGetValue(d->surfaces, key);
    if (s) CFRetain(s);
    else if ((s = wrap_surface(d, mapping))) {
        CFDictionarySetValue(d->surfaces, key, s);
        atomic_fetch_add(&d->wraps, 1);
    } else atomic_fetch_add(&d->wrap_fails, 1);
    CFRelease(key);
    return s;
}

static void unmapped(void *opaque, uint32_t mapping) {
    HvVirtioVt *d = opaque;
    dispatch_async((dispatch_queue_t)d->queue, ^{
        CFNumberRef key = num(mapping);
        CFDictionaryRemoveValue(d->surfaces, key);
        CFRelease(key);
    });
}

/* ---- the host session ---- */

/* A message's 'para' value for a three-letter key (4 bytes, as sent), or 0 if it has none. Entries follow the 0x30-byte
   'vtpv' header (after a 'subs' box, if any): {u32 big-endian size, "para,KEY=TYP", value}. */
static size_t para_at(const uint8_t *b, size_t n, const char *key) {
    size_t at = n >= 0x30 && !memcmp(b + 4, "subs", 4) ? 0x30 : 0;
    if (n < at + 0x30 || memcmp(b + at + 4, "vtpv", 4)) return 0;
    for (size_t p = at + 0x30; p + 0x14 <= n;) {
        uint32_t size = (uint32_t)b[p] << 24 | (uint32_t)b[p + 1] << 16 | (uint32_t)b[p + 2] << 8 | b[p + 3];
        if (size < 8 || size > n - p) break;
        if (size >= 0x14 && !memcmp(b + p + 4, "para,", 5) && !memcmp(b + p + 9, key, 3) && b[p + 12] == '=') return p + 16;
        p += size;
    }
    return 0;
}

static int para_value(const uint8_t *b, size_t n, const char *key, uint8_t value[4]) {
    size_t p = para_at(b, n, key);
    if (p) memcpy(value, b + p, 4);
    return p != 0;
}

/* Codecs the Mac decodes itself although the host lists a decoder: one the host would not start ('dsta' answered
   with an error) is left out of the lists the Mac gets from then on, and the Mac's requests for it are refused, so
   that it falls back to its own decoder at once instead of trying the host's again for every frame (an iPad's AV1:
   about 47 tries a second, each refused). Any thread. */
static _Atomic uint32_t left_to_mac[8];

static int is_refused(uint32_t codec) {
    for (int i = 0; codec && i < 8; i++)
        if (atomic_load(&left_to_mac[i]) == codec) return 1;
    return 0;
}

static int refuse(uint32_t codec) { /* 1: newly refused */
    for (int i = 0; codec && i < 8; i++) {
        uint32_t was = 0;
        if (atomic_compare_exchange_strong(&left_to_mac[i], &was, codec)) return 1;
        if (was == codec) return 0;
    }
    return 0;
}

static uint32_t fourcc(const uint8_t c[4]) {
    return (uint32_t)c[0] << 24 | (uint32_t)c[1] << 16 | (uint32_t)c[2] << 8 | c[3];
}

/* Decoders the guest asks for ('+dec': its codec) and the host's answers (an error in the reply to '+dec' or to
   the decoder's start, 'dsta'): each refusal is logged with the codec, as nothing else would show why a video never
   starts, and a codec whose decoder the host won't start is left to the Mac (refuse). HV_VT_FAIL=CODEC[,CODEC]
   (lab only) answers the start of those codecs' decoders with -12913 (kVTVideoDecoderNotAvailableNowErr), as an
   iPad does its AV1 one. Queue and CPU threads: a small table under its own lock, by the session's UUID. */
static struct { uint8_t uuid[16]; char codec[5]; } asked[16];
static unsigned asked_next;
static pthread_mutex_t asked_mu = PTHREAD_MUTEX_INITIALIZER;

static int answering_itself; /* Henge's own host answers: HV_VT_FAIL fakes only Apple's host's refusals */

static void note_decoder(uint8_t *b, size_t n, int to_guest) {
    size_t at = n >= 0x30 && !memcmp(b + 4, "subs", 4) ? 0x30 : 0;
    if (n < at + 0x30) return;
    int dec = !memcmp(b + at + 8, "+dec", 4), start = to_guest && !memcmp(b + at + 8, "dsta", 4);
    if (!dec && !start) return;
    const uint8_t *uuid = b + at + 0x10;
    uint8_t v[4];
    pthread_mutex_lock(&asked_mu);
    if (!to_guest) {
        if (para_value(b, n, "cod", v)) {
            memcpy(asked[asked_next % 16].uuid, uuid, 16);
            memcpy(asked[asked_next % 16].codec, v, 4), asked[asked_next % 16].codec[4] = 0;
            asked_next++;
        }
        pthread_mutex_unlock(&asked_mu);
        return;
    }
    char codec[5] = "?";
    for (int i = 0; i < 16; i++)
        if (!memcmp(asked[i].uuid, uuid, 16)) memcpy(codec, asked[i].codec, 5);
    pthread_mutex_unlock(&asked_mu);
    size_t p = para_at(b, n, "err");
    if (!p) return;
    const char *fail = getenv("HV_VT_FAIL");
    if (start && fail && !answering_itself && codec[0] != '?' && strstr(fail, codec)) {
        static const uint8_t not_now[4] = {0xff, 0xff, 0xcd, 0x8f}; /* -12913 */
        memcpy(b + p, not_now, 4);
    }
    int32_t err = (int32_t)fourcc(b + p);
    uint32_t c = codec[0] != '?' ? fourcc((const uint8_t *)codec) : 0;
    if (!err || is_refused(c)) return; /* a refusal Henge asked for (refused_request) is not news */
    static _Atomic int said;
    if (atomic_fetch_add(&said, 1) < 20)
        fprintf(stderr, "hengevm: video: the host refused %s '%s' decoder (%d)\n", start ? "to start a" : "a", codec, (int)err);
    if (start && refuse(c))
        fprintf(stderr, "hengevm: video: '%s' is left to the Mac's own decoder from now on\n", codec);
}

/* A property list as short text: strings as they are, the host's decoder list as "codecs:implementation", anything
   else as CoreFoundation describes it with its runs of spaces squeezed, cut to fit. Returns the characters added. */
static int describe(CFPropertyListRef pl, char *to, size_t room) {
    if (!pl || room < 2) return 0;
    char t[1024] = "";
    size_t tn = 0;
    if (CFGetTypeID(pl) == CFArrayGetTypeID() && CFArrayGetCount(pl) &&
        CFGetTypeID(CFArrayGetValueAtIndex(pl, 0)) == CFDictionaryGetTypeID() &&
        CFDictionaryContainsKey(CFArrayGetValueAtIndex(pl, 0), CFSTR("CMClassImplementationID"))) {
        for (CFIndex i = 0; i < CFArrayGetCount(pl) && tn < sizeof t - 80; i++) {
            CFDictionaryRef e = CFArrayGetValueAtIndex(pl, i);
            CFTypeRef codecs = CFGetTypeID(e) == CFDictionaryGetTypeID() ? CFDictionaryGetValue(e, CFSTR("VTCodecType")) : NULL;
            CFStringRef impl = CFGetTypeID(e) == CFDictionaryGetTypeID() ? CFDictionaryGetValue(e, CFSTR("CMClassImplementationID")) : NULL;
            char c[64] = "", m[96] = "";
            /* A codec type is a string ("hvc1") or a number (its four characters), alone or in an array. */
            CFIndex count = codecs && CFGetTypeID(codecs) == CFArrayGetTypeID() ? CFArrayGetCount(codecs) : codecs ? 1 : 0;
            for (CFIndex k = 0; k < count && k < 8; k++) {
                CFTypeRef one = CFGetTypeID(codecs) == CFArrayGetTypeID() ? CFArrayGetValueAtIndex(codecs, k) : codecs;
                char f[12] = "?";
                int32_t x;
                if (CFGetTypeID(one) == CFStringGetTypeID()) CFStringGetCString(one, f, sizeof f, kCFStringEncodingUTF8);
                else if (CFGetTypeID(one) == CFNumberGetTypeID() && CFNumberGetValue(one, kCFNumberSInt32Type, &x))
                    snprintf(f, sizeof f, "%c%c%c%c#", (char)(x >> 24), (char)(x >> 16), (char)(x >> 8), (char)x);
                strlcat(c, k ? "," : "", sizeof c), strlcat(c, f, sizeof c);
            }
            if (impl && CFGetTypeID(impl) == CFStringGetTypeID()) CFStringGetCString(impl, m, sizeof m, kCFStringEncodingUTF8);
            const char *last = strrchr(m, '.') ? strrchr(m, '.') + 1 : m;
            /* The rating decides between the host's decoder and the guest's own software one for the same codec. */
            CFNumberRef rating = CFGetTypeID(e) == CFDictionaryGetTypeID() ? CFDictionaryGetValue(e, CFSTR("VTRating")) : NULL;
            int r = -1;
            if (rating && CFGetTypeID(rating) == CFNumberGetTypeID()) CFNumberGetValue(rating, kCFNumberIntType, &r);
            tn += (size_t)snprintf(t + tn, sizeof t - tn, "%s%s:%s@%d", i ? " " : "", c, last, r);
        }
    } else {
        CFStringRef text = CFGetTypeID(pl) == CFStringGetTypeID() ? CFRetain(pl) : CFCopyDescription(pl);
        if (text) {
            CFIndex got = 0, chars = CFStringGetLength(text);
            CFStringGetBytes(text, CFRangeMake(0, chars < 1000 ? chars : 1000), kCFStringEncodingUTF8, '?', false,
                             (UInt8 *)t, sizeof t - 1, &got);
            t[got] = 0, tn = (size_t)got;
            CFRelease(text);
            size_t w = 0;
            for (size_t r = 0; r < tn; r++) {
                char ch = t[r] == '\n' || t[r] == '\t' ? ' ' : t[r];
                if (ch == ' ' && w && t[w - 1] == ' ') continue;
                t[w++] = ch;
            }
            t[w] = 0;
        }
    }
    int n = snprintf(to, room, "%s", t);
    return n < (int)room ? n : (int)room - 1;
}

/* Messages by type each way (0 to the host, 1 to the Mac), for the stats line: which kinds a guest app sends long
   after the trace below is used up. Returns how many of this type went that way before. */
#define HV_VVT_TYPES 32
static struct {
    _Atomic uint32_t type;
    _Atomic uint64_t n;
} tally[2][HV_VVT_TYPES];

static uint64_t count_type(int way, const uint8_t *b, size_t n) {
    size_t at = n >= 0x30 && !memcmp(b + 4, "subs", 4) ? 0x30 : 0;
    if (n < at + 12) return 0;
    /* A surface given back is a bare {u32 16, 'rels', u64 id}. */
    const uint8_t *k = n == 16 && !memcmp(b + 4, "rels", 4) ? b + 4 : b + at + 8;
    uint32_t t = (uint32_t)k[0] << 24 | (uint32_t)k[1] << 16 | (uint32_t)k[2] << 8 | k[3];
    if (!t) t = 1;
    for (int i = 0; i < HV_VVT_TYPES; i++) {
        uint32_t cur = 0;
        if (atomic_compare_exchange_strong(&tally[way][i].type, &cur, t)) cur = t;
        if (cur == t) return atomic_fetch_add(&tally[way][i].n, 1);
    }
    return 0;
}

static int print_tally(int way, char *t, size_t room) {
    int len = 0;
    for (int i = 0; i < HV_VVT_TYPES && len < (int)room - 24; i++) {
        uint32_t ty = atomic_load(&tally[way][i].type);
        if (!ty) break;
        char c[5] = {(char)(ty >> 24), (char)(ty >> 16), (char)(ty >> 8), (char)ty, 0};
        for (int k = 0; k < 4; k++) if (c[k] < ' ' || c[k] > '~') c[k] = '?';
        len += snprintf(t + len, room - len, "%s%s %llu", len ? ", " : "", c, (unsigned long long)atomic_load(&tally[way][i].n));
    }
    return len < (int)room ? len : (int)room - 1;
}

/* The first messages each way, readably, in the log: type, size and each 'para' value (numbers, codecs, property
   lists as text), cut to a log line, except frame data, from each new host session (a boot of the Mac or a reset of
   the device), and the first three of each type whenever they come (`before`: how many of its type went before). What
   the host answers differs between hosts (an iPad's decoders are not a Mac's), and the guest's side shows nothing when
   it fails. HV_VT_TRACE=N for more or fewer. */
static _Atomic int traced; /* messages logged since the last new host session */

static void trace_message(const char *way, const uint8_t *b, size_t n, uint64_t before) {
    static int limit = -1;
    if (limit < 0) limit = getenv("HV_VT_TRACE") ? atoi(getenv("HV_VT_TRACE")) : 120;
    if (atomic_fetch_add(&traced, 1) >= limit && before >= 3) return;
    size_t at = n >= 0x30 && !memcmp(b + 4, "subs", 4) ? 0x30 : 0;
    if (n < at + 0x30) return;
    char line[1024];
    int len = snprintf(line, sizeof line, "hengevm: video: %s %.4s %zu bytes%s:", way, (const char *)b + at + 8, n, at ? " (surfaces)" : "");
    for (size_t p = at + 0x30; p + 16 <= n && len < (int)sizeof line - 40;) {
        uint32_t size = (uint32_t)b[p] << 24 | (uint32_t)b[p + 1] << 16 | (uint32_t)b[p + 2] << 8 | b[p + 3];
        if (size < 16 || size > n - p || memcmp(b + p + 4, "para,", 5)) break;
        const uint8_t *v = b + p + 16;
        size_t vn = size - 16;
        char key[4] = {0}, typ[4] = {0};
        memcpy(key, b + p + 9, 3), memcpy(typ, b + p + 13, 3);
        len += snprintf(line + len, sizeof line - len, " %s=", key);
        if ((!strcmp(typ, "s32") || !strcmp(typ, "u32")) && vn == 4) {
            if (!strcmp(key, "cod")) len += snprintf(line + len, sizeof line - len, "'%.4s'", (const char *)v);
            else {
                uint32_t x = (uint32_t)v[0] << 24 | (uint32_t)v[1] << 16 | (uint32_t)v[2] << 8 | v[3];
                len += snprintf(line + len, sizeof line - len, "%d", !strcmp(typ, "s32") ? (int)(int32_t)x : (int)x);
            }
        } else if (!strcmp(typ, "pls") && vn) {
            CFDataRef data = CFDataCreateWithBytesNoCopy(NULL, v, (CFIndex)vn, kCFAllocatorNull);
            CFPropertyListRef pl = data ? CFPropertyListCreateWithData(NULL, data, 0, NULL, NULL) : NULL;
            len += describe(pl, line + len, sizeof line - len);
            if (pl) CFRelease(pl);
            if (data) CFRelease(data);
        } else len += snprintf(line + len, sizeof line - len, "<%s %zu>", typ, vn);
        p += size;
    }
    if (len >= (int)sizeof line) len = (int)sizeof line - 1;
    fprintf(stderr, "%.*s\n", len, line);
}

/* The 'para' entry with this 12-byte tag ("para,cid=pls"): its offset in b and its size, or 0. */
static size_t find_para(const uint8_t *b, size_t n, const char *tag, size_t *size_out) {
    size_t at = n >= 0x30 && !memcmp(b + 4, "subs", 4) ? 0x30 : 0;
    if (n < at + 0x30 || memcmp(b + at + 4, "vtpv", 4)) return 0;
    for (size_t p = at + 0x30, size; p + 16 <= n; p += size) {
        size = (size_t)b[p] << 24 | (size_t)b[p + 1] << 16 | (size_t)b[p + 2] << 8 | b[p + 3];
        if (size < 16 || size > n - p) return 0;
        if (!memcmp(b + p + 4, tag, 12)) return *size_out = size, p;
    }
    return 0;
}

/* A copy of message b with its entry at p (size bytes, tag kept) holding pl as a binary property list instead, or
   NULL (malloc'd; its length in *out_n). */
static uint8_t *with_para(const uint8_t *b, size_t n, size_t p, size_t size, CFPropertyListRef pl, size_t *out_n) {
    CFDataRef data = pl ? CFPropertyListCreateData(NULL, pl, kCFPropertyListBinaryFormat_v1_0, 0, NULL) : NULL;
    if (!data) return NULL;
    size_t dn = (size_t)CFDataGetLength(data), e = 16 + dn;
    uint8_t *m = malloc(n - size + e);
    if (m) {
        memcpy(m, b, p + 16);
        m[p] = (uint8_t)(e >> 24), m[p + 1] = (uint8_t)(e >> 16), m[p + 2] = (uint8_t)(e >> 8), m[p + 3] = (uint8_t)e;
        memcpy(m + p + 16, CFDataGetBytePtr(data), dn);
        memcpy(m + p + e, b + p + size, n - p - size);
        *out_n = n - size + e;
    }
    CFRelease(data);
    return m;
}

/* An entry's codec ('hvc1'): the first of its VTCodecType, given as strings or as numbers, or 0. */
static uint32_t entry_codec(CFDictionaryRef e) {
    CFTypeRef t = CFGetTypeID(e) == CFDictionaryGetTypeID() ? CFDictionaryGetValue(e, CFSTR("VTCodecType")) : NULL;
    if (t && CFGetTypeID(t) == CFArrayGetTypeID()) t = CFArrayGetCount(t) ? CFArrayGetValueAtIndex(t, 0) : NULL;
    uint32_t c = 0;
    char text[8] = "";
    if (t && CFGetTypeID(t) == CFNumberGetTypeID()) CFNumberGetValue(t, kCFNumberSInt32Type, &c);
    else if (t && CFGetTypeID(t) == CFStringGetTypeID() && CFStringGetCString(t, text, sizeof text, kCFStringEncodingMacRoman) && strlen(text) == 4)
        c = (uint32_t)(uint8_t)text[0] << 24 | (uint32_t)(uint8_t)text[1] << 16 | (uint32_t)(uint8_t)text[2] << 8 | (uint8_t)text[3];
    return c;
}

/* An iPad lists its decoders as ...videodecoder.anon-N, and the Mac's VideoToolbox doesn't play through a host
   decoder by such an ID: Safari and QuickTime then decode in software (lab: a Mac host's list with only the IDs
   made anonymous). So the Mac is shown the IDs a Mac host gives the same decoders, and each request for one ('+dec')
   goes to the host by the host's ID. Queue and CPU threads: a small table under its own lock. */
static struct { char guest[96], host[96]; } shown[16];
static int shown_n;
static pthread_mutex_t shown_mu = PTHREAD_MUTEX_INITIALIZER;

static const char *mac_name(uint32_t codec) {
    switch (codec) {
    case 'hvc1': return "com.apple.videotoolbox.videodecoder.avd.hevc";
    case 'avc1': return "com.apple.videotoolbox.videodecoder.avd.avc";
    case 'vp09': return "com.apple.videotoolbox.videodecoder.avd.vp9";
    case 'av01': return "com.apple.videotoolbox.videodecoder.avd.av1";
    case 'jpeg': case 'dmb1': return "com.apple.videotoolbox.videodecoder.jpeg.ajpeg";
    default: return NULL;
    }
}

/* The host's 'decs' answer with its anonymous IDs replaced and the codecs left to the Mac taken out (NULL: no change). */
static uint8_t *guest_names(const uint8_t *b, size_t n, size_t *out_n) {
    size_t at = n >= 0x30 && !memcmp(b + 4, "subs", 4) ? 0x30 : 0, size = 0, p;
    if (n < at + 0x30 || memcmp(b + at + 8, "decs", 4) || !(p = find_para(b, n, "para,dec=pls", &size))) return NULL;
    CFDataRef data = CFDataCreateWithBytesNoCopy(NULL, b + p + 16, (CFIndex)(size - 16), kCFAllocatorNull);
    CFPropertyListRef list = data ? CFPropertyListCreateWithData(NULL, data, kCFPropertyListMutableContainers, NULL, NULL) : NULL;
    if (data) CFRelease(data);
    if (!list || CFGetTypeID(list) != CFArrayGetTypeID()) return list ? CFRelease(list), NULL : NULL;
    CFMutableArrayRef l = (CFMutableArrayRef)list;
    char line[1024] = "";
    int any = 0, len = 0;
    for (CFIndex i = CFArrayGetCount(l) - 1; i >= 0; i--) /* codecs left to the Mac */
        if (CFGetTypeID(CFArrayGetValueAtIndex(l, i)) == CFDictionaryGetTypeID() && is_refused(entry_codec(CFArrayGetValueAtIndex(l, i))))
            CFArrayRemoveValueAtIndex(l, i), any = 1;
    pthread_mutex_lock(&shown_mu);
    shown_n = 0;
    for (CFIndex i = 0; i < CFArrayGetCount(l); i++) {
        CFMutableDictionaryRef e = (CFMutableDictionaryRef)CFArrayGetValueAtIndex(l, i);
        if (CFGetTypeID(e) != CFDictionaryGetTypeID()) continue;
        CFTypeRef id = CFDictionaryGetValue(e, CFSTR("CMClassImplementationID"));
        char host[96] = "";
        if (!id || CFGetTypeID(id) != CFStringGetTypeID() || !CFStringGetCString(id, host, sizeof host, kCFStringEncodingUTF8)) continue;
        const char *last = strrchr(host, '.'), *name = mac_name(entry_codec(e));
        if (!name || !last || strncmp(last + 1, "anon-", 5) || shown_n == 16) continue;
        int taken = 0; /* one decoder per name, and none that the list already has */
        for (CFIndex k = 0; k < CFArrayGetCount(l); k++) {
            CFDictionaryRef o = CFArrayGetValueAtIndex(l, k);
            CFTypeRef oid = CFGetTypeID(o) == CFDictionaryGetTypeID() ? CFDictionaryGetValue(o, CFSTR("CMClassImplementationID")) : NULL;
            char t[96];
            if (oid && CFGetTypeID(oid) == CFStringGetTypeID() && CFStringGetCString(oid, t, sizeof t, kCFStringEncodingUTF8) && !strcmp(t, name)) taken = 1;
        }
        if (taken) continue;
        CFStringRef to = CFStringCreateWithCString(NULL, name, kCFStringEncodingUTF8);
        if (!to) continue;
        CFDictionarySetValue(e, CFSTR("CMClassImplementationID"), to);
        CFRelease(to);
        /* The iPad also rates every decoder 0, where a Mac host rates its avd ones 400. The Mac's VideoToolbox
           takes the highest rating, so at 0 its own software decoder wins whenever it has one (QuickTime, H.264,
           HEVC; lab: the iPad's list replayed). */
        CFNumberRef old = CFDictionaryGetValue(e, CFSTR("VTRating"));
        int r = 0, mac = strstr(name, ".avd.") ? 400 : 0;
        if (old && CFGetTypeID(old) == CFNumberGetTypeID()) CFNumberGetValue(old, kCFNumberIntType, &r);
        CFNumberRef rating = r < mac ? CFNumberCreate(NULL, kCFNumberIntType, &mac) : NULL;
        if (rating) CFDictionarySetValue(e, CFSTR("VTRating"), rating), CFRelease(rating);
        snprintf(shown[shown_n].guest, sizeof shown[0].guest, "%s", name);
        snprintf(shown[shown_n].host, sizeof shown[0].host, "%s", host);
        shown_n++, any = 1;
        len += snprintf(line + len, sizeof line - (size_t)len, " %s as %s%s", last + 1, name + strlen("com.apple.videotoolbox.videodecoder."),
                        rating ? " (rated 400)" : "");
        if (len >= (int)sizeof line) len = (int)sizeof line - 1;
    }
    pthread_mutex_unlock(&shown_mu);
    static _Atomic int said;
    if (line[0] && !atomic_exchange(&said, 1)) fprintf(stderr, "hengevm: video: the host's decoders shown to the Mac:%s\n", line);
    uint8_t *m = any ? with_para(b, n, p, size, l, out_n) : NULL;
    CFRelease(list);
    return m;
}

/* A '+dec' for a decoder shown by another name: by the host's name (NULL: not one). */
static uint8_t *host_names(const uint8_t *b, size_t n, size_t *out_n) {
    size_t size = 0, p;
    if (n < 0x30 || memcmp(b + 4, "vtpv", 4) || memcmp(b + 8, "+dec", 4) || !(p = find_para(b, n, "para,cid=pls", &size))) return NULL;
    CFDataRef data = CFDataCreateWithBytesNoCopy(NULL, b + p + 16, (CFIndex)(size - 16), kCFAllocatorNull);
    CFPropertyListRef id = data ? CFPropertyListCreateWithData(NULL, data, 0, NULL, NULL) : NULL;
    if (data) CFRelease(data);
    char want[96] = "";
    int got = id && CFGetTypeID(id) == CFStringGetTypeID() && CFStringGetCString(id, want, sizeof want, kCFStringEncodingUTF8);
    if (id) CFRelease(id);
    CFStringRef host = NULL;
    pthread_mutex_lock(&shown_mu);
    for (int i = 0; got && !host && i < shown_n; i++)
        if (!strcmp(shown[i].guest, want)) host = CFStringCreateWithCString(NULL, shown[i].host, kCFStringEncodingUTF8);
    pthread_mutex_unlock(&shown_mu);
    uint8_t *m = host ? with_para(b, n, p, size, host, out_n) : NULL;
    if (host) CFRelease(host);
    return m;
}

/* Lab replay (HV_VT_DECS): this host's own decoder list, kept so that the guest's '+dec' requests, made with the
   replayed list's IDs, which this host does not know, can be sent with the ID this host lists for the same codec. */
static CFArrayRef host_list;

static uint8_t *replay_request(const uint8_t *b, size_t n, size_t *out_n) {
    uint8_t cod[4];
    if (!host_list || n < 0x30 || memcmp(b + 4, "vtpv", 4) || memcmp(b + 8, "+dec", 4) || !para_value(b, n, "cod", cod))
        return NULL;
    char c[5] = {(char)cod[0], (char)cod[1], (char)cod[2], (char)cod[3], 0};
    CFStringRef want = CFStringCreateWithCString(NULL, c, kCFStringEncodingMacRoman), id = NULL;
    for (CFIndex i = 0; want && !id && i < CFArrayGetCount(host_list); i++) {
        CFDictionaryRef e = CFArrayGetValueAtIndex(host_list, i);
        if (CFGetTypeID(e) != CFDictionaryGetTypeID()) continue;
        CFTypeRef types = CFDictionaryGetValue(e, CFSTR("VTCodecType"));
        CFTypeRef impl = CFDictionaryGetValue(e, CFSTR("CMClassImplementationID"));
        int match = types && CFGetTypeID(types) == CFArrayGetTypeID()
                        ? CFArrayContainsValue(types, CFRangeMake(0, CFArrayGetCount(types)), want)
                        : types && CFEqual(types, want);
        if (match && impl && CFGetTypeID(impl) == CFStringGetTypeID()) id = impl;
    }
    if (want) CFRelease(want);
    size_t size = 0, p = id ? find_para(b, n, "para,cid=pls", &size) : 0;
    return p ? with_para(b, n, p, size, id, out_n) : NULL;
}

/* A '+dec' for a codec left to the Mac: for a decoder the host doesn't have, so that the host refuses it (-12906,
   kVTCouldNotFindVideoDecoderErr) and the Mac's VideoToolbox takes its own (NULL: not one). */
static uint8_t *refused_request(const uint8_t *b, size_t n, size_t *out_n) {
    uint8_t cod[4];
    size_t size = 0, p;
    if (n < 0x30 || memcmp(b + 4, "vtpv", 4) || memcmp(b + 8, "+dec", 4) || !para_value(b, n, "cod", cod) ||
        !is_refused(fourcc(cod)) || !(p = find_para(b, n, "para,cid=pls", &size)))
        return NULL;
    return with_para(b, n, p, size, CFSTR("com.apple.videotoolbox.videodecoder.henge.left-to-the-mac"), out_n);
}

/* The host's decoder list (the 'dec' value of its 'decs' answer) decides which codecs the guest decodes here, and an
   iPad's differs from a Mac's, so the first one goes to the log whole, as base64 of its binary property list.
   HV_VT_DECS=FILE (lab only) gives the guest that file's list instead, to replay another host's. Returns a new
   message to send in place of b (malloc'd), or NULL to send b. */
static uint8_t *decoder_list(const uint8_t *b, size_t n, size_t *out_n) {
    size_t at = n >= 0x30 && !memcmp(b + 4, "subs", 4) ? 0x30 : 0;
    if (n < at + 0x30 || memcmp(b + at + 8, "decs", 4)) return NULL;
    size_t p = at + 0x30, size = 0;
    for (; p + 16 <= n; p += size) {
        size = (size_t)b[p] << 24 | (size_t)b[p + 1] << 16 | (size_t)b[p + 2] << 8 | b[p + 3];
        if (size < 16 || size > n - p) return NULL;
        if (!memcmp(b + p + 4, "para,dec=pls", 12)) break;
    }
    if (p + 16 > n) return NULL;
    static _Atomic int logged;
    if (!atomic_exchange(&logged, 1)) {
        static const char digits[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        const uint8_t *v = b + p + 16;
        size_t vn = size - 16, w = 0;
        char *t = malloc(vn / 3 * 4 + 8);
        for (size_t i = 0; t && i < vn; i += 3) {
            uint32_t x = (uint32_t)v[i] << 16 | (i + 1 < vn ? (uint32_t)v[i + 1] << 8 : 0) | (i + 2 < vn ? v[i + 2] : 0);
            t[w++] = digits[x >> 18 & 63], t[w++] = digits[x >> 12 & 63];
            t[w++] = i + 1 < vn ? digits[x >> 6 & 63] : '=', t[w++] = i + 2 < vn ? digits[x & 63] : '=';
        }
        if (t) t[w] = 0, fprintf(stderr, "hengevm: video: the host's decoder list (%zu bytes, base64): %s\n", vn, t);
        free(t);
    }
    const char *path = getenv("HV_VT_DECS");
    FILE *f = path ? fopen(path, "rb") : NULL;
    if (!f) return NULL;
    if (!host_list) {
        CFDataRef data = CFDataCreate(NULL, b + p + 16, (CFIndex)(size - 16));
        CFPropertyListRef pl = data ? CFPropertyListCreateWithData(NULL, data, 0, NULL, NULL) : NULL;
        if (pl && CFGetTypeID(pl) == CFArrayGetTypeID()) host_list = pl;
        else if (pl) CFRelease(pl);
        if (data) CFRelease(data);
    }
    uint8_t list[65536];
    size_t ln = fread(list, 1, sizeof list, f);
    fclose(f);
    uint8_t *m = malloc(n - size + 16 + ln);
    if (!m || !ln) return free(m), NULL;
    size_t e = 16 + ln;
    memcpy(m, b, p);
    m[p] = (uint8_t)(e >> 24), m[p + 1] = (uint8_t)(e >> 16), m[p + 2] = (uint8_t)(e >> 8), m[p + 3] = (uint8_t)e;
    memcpy(m + p + 4, "para,dec=pls", 12), memcpy(m + p + 16, list, ln);
    memcpy(m + p + e, b + p + size, n - p - size);
    *out_n = n - size + e;
    return m;
}

/* HV_VT_DUMP=FOLDER: every message as a file, for studying the protocol (lab only). */
static void dump_message(const char *way, const uint8_t *b, size_t n) {
    static const char *dir;
    static int checked;
    static _Atomic unsigned seq;
    if (!checked) checked = 1, dir = getenv("HV_VT_DUMP");
    if (!dir || n > (64u << 20)) return;
    char type[5] = "none", path[1024];
    size_t at = n >= 0x30 && !memcmp(b + 4, "subs", 4) ? 0x30 : 0;
    if (n >= at + 12) memcpy(type, b + at + 8, 4);
    for (int i = 0; i < 4; i++) if (type[i] < '+' || type[i] > 'z') type[i] = '_';
    snprintf(path, sizeof path, "%s/%05u-%s-%s.bin", dir, atomic_fetch_add(&seq, 1), way, type);
    FILE *f = fopen(path, "wb");
    if (f) fwrite(b, 1, n, f), fclose(f);
}

static void log_bytes(const char *what, const uint8_t *b, size_t n) {
    fprintf(stderr, "hengevm: video: %s %zu bytes:", what, n);
    for (size_t i = 0; i < n && i < 64; i++) fprintf(stderr, "%s%02x", i % 4 ? "" : " ", b[i]);
    fprintf(stderr, "%s\n", n > 64 ? " ..." : "");
}

/* From the host session, any thread: a message for the guest, delivered by CPU 0's next poll. */
static void to_guest(HvVirtioVt *d, BlockBuffer message, uint32_t gen) {
    if (!message) return;
    CFRetain(message);
    pthread_mutex_lock(&d->mu);
    if (gen != atomic_load(&d->gen)) {
        pthread_mutex_unlock(&d->mu);
        CFRelease(message);
        return;
    }
    int full = d->pending_tail - d->pending_head >= HV_VVT_PENDING;
    if (!full) d->pending[d->pending_tail++ % HV_VVT_PENDING] = message;
    pthread_mutex_unlock(&d->mu);
    if (full) {
        CFRelease(message);
        if (atomic_fetch_add(&d->dropped, 1) < 10) fprintf(stderr, "hengevm: video: the guest takes no messages; one dropped\n");
    }
    hv_machine_wake(d->m);
}

/* Henge's own host's message for the guest (queue). */
static void own_send(void *ctx, uint8_t *msg, size_t n) {
    HvVirtioVt *d = ctx;
    BlockBuffer bb = NULL;
    if (vt.block_create(NULL, msg, n, kCFAllocatorMalloc, NULL, 0, n, 0, &bb) || !bb) {
        free(msg);
        return;
    }
    to_guest(d, bb, d->session_gen);
    CFRelease(bb);
}

/* A send block can outlive invalidation. The copied blocks share the live flag.
   Closing first waits out any sender and detaches its target, including stack probes. */
static OSStatus open_session(SendBlock send, CFTypeRef *session, dispatch_block_t *close) {
    static pthread_mutex_t gate = PTHREAD_MUTEX_INITIALIZER;
    __block int live = 1;
    OSStatus rc = vt.create(^OSStatus(BlockBuffer message) {
        pthread_mutex_lock(&gate);
        OSStatus status = live ? send(message) : 0;
        pthread_mutex_unlock(&gate);
        return status;
    }, session);
    CFTypeRef s = *session;
    *close = Block_copy(^{
        pthread_mutex_lock(&gate);
        live = 0;
        pthread_mutex_unlock(&gate);
        if (s) {
            vt.invalidate(s);
            vt.complete_invalidate(s);
            CFRelease(s);
        }
    });
    return rc;
}

static void close_session(dispatch_block_t close) {
    if (close) {
        close();
        Block_release(close);
    }
}

/* Queue only: a new session in place of the old one (made when the device is, again when the guest resets it). */
static int new_session(HvVirtioVt *d) {
    close_session(d->close_session);
    d->close_session = NULL;
    d->session = NULL;
    vt_encoders_reset(d->encoders);
    if (d->own) vt_host_reset(d->own);
    CFDictionaryRemoveAllValues(d->surfaces);
    atomic_store(&traced, 0);
    d->session_gen = atomic_load(&d->gen);
    if (d->own && !d->encoders) return 0;

    uint32_t gen = d->session_gen;
    CFTypeRef s = NULL;
    OSStatus rc = open_session(^OSStatus(BlockBuffer message) {
        to_guest(d, message, gen);
        return 0;
    }, &s, &d->close_session);
    if (rc || !s) {
        close_session(d->close_session);
        d->close_session = NULL;
        fprintf(stderr, "hengevm: video: the VideoToolbox host session was refused (%d)\n", (int)rc);
        return d->own ? 0 : -1; /* encoding unavailable, Henge still decodes */
    }
    d->session = (void *)s;
    return 0;
}

static void drop_pending(HvVirtioVt *d) {
    pthread_mutex_lock(&d->mu);
    while (d->pending_head != d->pending_tail) CFRelease(d->pending[d->pending_head++ % HV_VVT_PENDING]);
    pthread_mutex_unlock(&d->mu);
}

/* Queue: one guest message to the host session. `buf` is malloc'd and goes to CoreMedia. */
static void deliver(HvVirtioVt *d, HvVvtJob *j, uint8_t *buf, size_t len, uint32_t gen) {
    OSStatus rc = -12903; /* kVTInvalidSessionErr */
    if (gen == atomic_load(&d->gen) && (d->session || d->own) && len) {
        size_t rn = 0;
        uint8_t *replaced = host_names(buf, len, &rn);
        if (replaced) free(buf), buf = replaced, len = rn;
        replaced = replay_request(buf, len, &rn);
        if (replaced) free(buf), buf = replaced, len = rn;
        replaced = refused_request(buf, len, &rn);
        if (replaced) free(buf), buf = replaced, len = rn;
        if (d->log) log_bytes("to host", buf, len);
        dump_message("host", buf, len);
        note_decoder(buf, len, 0);
        uint64_t before = count_type(0, buf, len);
        if (!d->log) trace_message("to host", buf, len, before);
        IOSurfaceRef surfaces[5] = {0};
        uint64_t ids[5] = {0};
        long count = 0;
        int missing = 0; /* a surface that could not be made: the host session must not get a NULL in its place */
        /* A first box {u32 size, 'subs'} of 0x30 bytes: up to five surfaces, the first zero id ending them. */
        if (len >= 8 && !memcmp(buf + 4, "subs", 4)) {
            uint32_t size = (uint32_t)buf[0] << 24 | (uint32_t)buf[1] << 16 | (uint32_t)buf[2] << 8 | buf[3];
            if (size == 0x30 && len >= 0x30) {
                for (int i = 0; i < 5; i++) {
                    uint64_t id = 0;
                    for (int k = 0; k < 8; k++) id = id << 8 | buf[8 + 8 * i + k];
                    if (!id) break;
                    ids[i] = id;
                    surfaces[i] = surface_for(d, id);
                    count = i + 1;
                    if (!surfaces[i]) missing = 1;
                }
            } else if (atomic_fetch_add(&d->errors, 1) < 10)
                fprintf(stderr, "hengevm: video: surface box of %u bytes, not 0x30 (len %zu)\n", size, len);
        }
        size_t request_len = len;
        enum VtRoute route = d->own ? VT_OWN : VT_NATIVE;
        if (d->own && d->session && !missing) route = vt_encoders_route(d->encoders, &buf, &len);
        if (missing) rc = -12902;
        else if (route == VT_REPLY) {
            own_send(d, buf, len);
            buf = NULL;
            rc = 0;
        } else if (route == VT_OWN) rc = vt_host_deliver(d->own, buf, len, surfaces, ids, (int)count);
        else {
            BlockBuffer bb = NULL;
            rc = vt.block_create(NULL, buf, len, kCFAllocatorMalloc, NULL, 0, len, 0, &bb);
            if (!rc && bb) {
                buf = NULL; /* CoreMedia owns it now */
                rc = vt.deliver(d->session, bb, NULL, count ? surfaces : NULL, count ? ids : NULL, count);
                CFRelease(bb);
            } else if (!rc) rc = -12904;
        }
        for (int i = 0; i < 5; i++)
            if (surfaces[i]) CFRelease(surfaces[i]);
        atomic_fetch_add(&d->to_host, 1);
        atomic_fetch_add(&d->to_host_bytes, request_len);
        if (rc && atomic_fetch_add(&d->errors, 1) < 20) fprintf(stderr, "hengevm: video: the host session answered %d\n", (int)rc);
    }
    free(buf);
    j->status = rc;
    __atomic_store_n(&j->done, 1, __ATOMIC_RELEASE);
    hv_machine_wake(d->m);
}

/* ---- the virtio side (CPU threads, device lock held) ---- */

static void take_requests(HvVirtioVt *d) {
    HvVirtio *v = &d->vio;
    while (d->submitted - d->published < HV_VVT_JOBS) {
        HvVvtJob *j = &d->jobs[d->submitted % HV_VVT_JOBS];
        int got = hv_virtq_pop(v, TO_HOST, &j->e);
        if (got == 0) break;
        uint32_t len = 0;
        for (int s = 0; s < j->e.nseg; s++)
            if (!j->e.seg[s].write) len += j->e.seg[s].len;
        uint8_t *buf = got > 0 && len ? malloc(len) : NULL;
        if (buf && hv_virtq_read(v, &j->e, 0, buf, len) != len) free(buf), buf = NULL;
        j->gen = atomic_load(&d->gen);
        j->done = j->pushed = 0;
        d->submitted++;
        if (!buf) {
            j->status = -12902; /* kVTParameterErr: a chain this model cannot follow */
            j->done = 1;
            continue;
        }
        uint32_t gen = j->gen;
        dispatch_async((dispatch_queue_t)d->queue, ^{ deliver(d, j, buf, len, gen); });
    }
}

static int give_messages(HvVirtioVt *d) {
    HvVirtio *v = &d->vio;
    int any = 0;
    for (;;) {
        pthread_mutex_lock(&d->mu);
        BlockBuffer m = d->pending_head != d->pending_tail ? d->pending[d->pending_head % HV_VVT_PENDING] : NULL;
        pthread_mutex_unlock(&d->mu);
        if (!m || hv_virtq_pop(v, TO_GUEST, &d->rx) <= 0) break;
        pthread_mutex_lock(&d->mu);
        d->pending_head++;
        pthread_mutex_unlock(&d->mu);
        size_t n = vt.block_length(m);
        uint32_t room = hv_virtq_writable(&d->rx), written = 0;
        uint8_t *tmp = n ? malloc(n) : NULL;
        if (tmp && !vt.block_copy(m, 0, n, tmp)) {
            size_t rn = 0;
            uint8_t *replaced = decoder_list(tmp, n, &rn);
            if (replaced) free(tmp), tmp = replaced, n = rn;
            replaced = guest_names(tmp, n, &rn);
            if (replaced) free(tmp), tmp = replaced, n = rn;
            if (d->log) log_bytes("to guest", tmp, n);
            dump_message("guest", tmp, n);
            note_decoder(tmp, n, 1);
            uint64_t before = count_type(1, tmp, n);
            if (!d->log) trace_message("to the Mac", tmp, n, before);
            if (n > room && atomic_fetch_add(&d->errors, 1) < 10)
                fprintf(stderr, "hengevm: video: a %zu-byte message for a %u-byte guest buffer: cut\n", n, room);
            written = hv_virtq_write(v, &d->rx, 0, tmp, n > room ? room : (uint32_t)n);
        }
        free(tmp);
        CFRelease(m);
        hv_virtq_push(v, TO_GUEST, &d->rx, written);
        atomic_fetch_add(&d->to_guest, 1);
        atomic_fetch_add(&d->to_guest_bytes, n);
        any = 1;
    }
    return any;
}

static void stats_line(HvVirtioVt *d) {
    uint64_t t = now_ns();
    if (t - d->last_line_ns < 30000000000ull) return;
    uint64_t in = atomic_load(&d->to_host), out = atomic_load(&d->to_guest);
    if (d->last_line_ns && (in != d->last_to_host || out != d->last_to_guest))
        fprintf(stderr, "hengevm: video: %llu messages to the host (%.1f/s, %llu KB in all), %llu to the Mac; %llu surfaces wrapped, "
                        "%llu not; %llu errors\n",
                (unsigned long long)in, (double)(in - d->last_to_host) * 1e9 / (double)(t - d->last_line_ns),
                (unsigned long long)(atomic_load(&d->to_host_bytes) >> 10), (unsigned long long)out,
                (unsigned long long)atomic_load(&d->wraps), (unsigned long long)atomic_load(&d->wrap_fails),
                (unsigned long long)atomic_load(&d->errors));
    if (d->last_line_ns && (in != d->last_to_host || out != d->last_to_guest)) {
        char a[512], b[512];
        print_tally(0, a, sizeof a), print_tally(1, b, sizeof b);
        fprintf(stderr, "hengevm: video: by type, to the host: %s; to the Mac: %s\n", a, b);
    }
    d->last_line_ns = t, d->last_to_host = in, d->last_to_guest = out;
}

void hv_virtio_vt_poll(HvVirtioVt *d) {
    if (!d) return;
    HvVirtio *v = &d->vio;
    int any = 0;
    uint32_t gen = atomic_load(&d->gen);
    for (uint32_t i = d->published; i != d->submitted; i++) {
        HvVvtJob *j = &d->jobs[i % HV_VVT_JOBS];
        if (j->pushed || !__atomic_load_n(&j->done, __ATOMIC_ACQUIRE)) continue;
        j->pushed = 1;
        if (j->gen != gen) continue; /* for a ring the guest has set up again since */
        uint32_t written = 0;
        if (hv_virtq_writable(&j->e) >= 4) written = hv_virtq_write(v, &j->e, 0, &j->status, 4);
        hv_virtq_push(v, TO_HOST, &j->e, written);
        any = 1;
    }
    while (d->published != d->submitted && d->jobs[d->published % HV_VVT_JOBS].pushed) d->published++;
    if (v->status & 4) any |= give_messages(d);
    if (any) hv_virtio_interrupt(v);
    if (v->status & 4) take_requests(d); /* ones that waited for room */
    stats_line(d);
}

static void notify(HvVirtio *v, int q) {
    HvVirtioVt *d = v->dev;
    if (q == TO_HOST) take_requests(d);
    else if (give_messages(d)) hv_virtio_interrupt(v);
}

/* The guest reset the device (a restart, or its driver starting): its sessions are gone, and so is ours. */
static void on_reset(HvVirtio *v) {
    HvVirtioVt *d = v->dev;
    /* Answers still on their way belong to the old rings: dropped by gen when they come (their slots are reused
       only after that). */
    atomic_fetch_add(&d->gen, 1);
    drop_pending(d);
    dispatch_async((dispatch_queue_t)d->queue, ^{
        drop_pending(d);
        new_session(d);
    });
}

void hv_virtio_vt_quiesce(HvVirtioVt *d) {
    if (!d) return;
    dispatch_sync((dispatch_queue_t)d->queue, ^{});
    hv_dev_lock(d->m);
    hv_virtio_vt_poll(d);
    hv_dev_unlock(d->m);
}

void hv_virtio_vt_restored(HvVirtioVt *d) {
    if (!d) return;
    atomic_fetch_add(&d->gen, 1);
    dispatch_sync((dispatch_queue_t)d->queue, ^{
        drop_pending(d);
        if (new_session(d)) return;
        BlockBuffer bye = NULL;
        if (!vt.terminate_all(&bye) && bye) {
            to_guest(d, bye, d->session_gen);
            CFRelease(bye);
        }
    });
}

/* Whether this host makes an IOSurface over the guest's own RAM, as a decoded frame needs: a small two-plane one on
   guest RAM's last page, made and dropped (nothing is written). Without it the guest would choose hardware decoding
   and then wait for frames forever, so the device is left out and the Mac decodes in software as before. */
static int surfaces_over_guest_ram(HvMachine *m) {
    HvRam *ram = m->main_ram;
    if (!ram || ram->size < 0x8000) return 0;
    uint64_t r[2] = {(uint64_t)(uintptr_t)(ram->host + ram->size - 0x4000), 0x4000};
    CFMutableDictionaryRef props = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    put(props, kIOSurfaceWidth, 64), put(props, kIOSurfaceHeight, 32), put(props, kIOSurfacePixelFormat, '420v');
    put(props, kIOSurfaceAllocSize, 0x4000);
    CFMutableArrayRef info = CFArrayCreateMutable(NULL, 2, &kCFTypeArrayCallBacks);
    for (int i = 0; i < 2; i++) {
        CFMutableDictionaryRef p = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        put(p, kIOSurfacePlaneWidth, i ? 32 : 64), put(p, kIOSurfacePlaneHeight, i ? 16 : 32);
        put(p, kIOSurfacePlaneBytesPerRow, 64), put(p, kIOSurfacePlaneOffset, i ? 0x1000 : 0x200);
        put(p, kIOSurfacePlaneSize, i ? 64 * 16 : 64 * 32), put(p, kIOSurfacePlaneBytesPerElement, i ? 2 : 1);
        put(p, kIOSurfacePlaneElementWidth, 1), put(p, kIOSurfacePlaneElementHeight, 1);
        CFArrayAppendValue(info, p);
        CFRelease(p);
    }
    CFDictionarySetValue(props, kIOSurfacePlaneInfo, info);
    CFRelease(info);
    CFDataRef data = CFDataCreate(NULL, (const UInt8 *)r, sizeof r);
    CFDictionarySetValue(props, CFSTR("IOSurfaceAddressRanges"), data);
    CFRelease(data);
    IOSurfaceRef s = IOSurfaceCreate(props);
    CFRelease(props);
    if (!s) return 0;
    CFRelease(s);
    return 1;
}

/* The host's decoder list, asked once at start the way the guest asks ('decs', version 4) on a session of its own,
   so the log has it (decoder_list) whether or not the device is made. */
/* A Mac guest's Safari asking for an H.264 decoder ('+dec', its 'cid' replaced by this host's ID) and starting it
   ('dsta', a 1080p High profile stream's sample description), as captured in the lab from macOS 15 (24G90). */
static const uint8_t h264_request[281] = {
    0x00, 0x00, 0x00, 0x30, 0x76, 0x74, 0x70, 0x76, 0x2b, 0x64, 0x65, 0x63, 0x00, 0x00, 0x00, 0x01,
    0xfb, 0x0d, 0x88, 0xd1, 0x91, 0xc4, 0x45, 0x1b, 0x9d, 0xa5, 0xda, 0x19, 0xf5, 0xef, 0x44, 0x8b,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x64, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x14, 0x70, 0x61, 0x72, 0x61, 0x2c, 0x63, 0x6f, 0x64, 0x3d, 0x73, 0x33, 0x32,
    0x61, 0x76, 0x63, 0x31, 0x00, 0x00, 0x00, 0x14, 0x70, 0x61, 0x72, 0x61, 0x2c, 0x76, 0x65, 0x72,
    0x3d, 0x75, 0x33, 0x32, 0x00, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00, 0x67, 0x70, 0x61, 0x72, 0x61,
    0x2c, 0x63, 0x69, 0x64, 0x3d, 0x70, 0x6c, 0x73, 0x62, 0x70, 0x6c, 0x69, 0x73, 0x74, 0x30, 0x30,
    0x5f, 0x10, 0x2b, 0x63, 0x6f, 0x6d, 0x2e, 0x61, 0x70, 0x70, 0x6c, 0x65, 0x2e, 0x76, 0x69, 0x64,
    0x65, 0x6f, 0x74, 0x6f, 0x6f, 0x6c, 0x62, 0x6f, 0x78, 0x2e, 0x76, 0x69, 0x64, 0x65, 0x6f, 0x64,
    0x65, 0x63, 0x6f, 0x64, 0x65, 0x72, 0x2e, 0x61, 0x76, 0x64, 0x2e, 0x61, 0x76, 0x63, 0x08, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x36, 0x00,
    0x00, 0x00, 0x5a, 0x70, 0x61, 0x72, 0x61, 0x2c, 0x67, 0x69, 0x6e, 0x3d, 0x70, 0x6c, 0x73, 0x62,
    0x70, 0x6c, 0x69, 0x73, 0x74, 0x30, 0x30, 0xd1, 0x01, 0x02, 0x5f, 0x10, 0x13, 0x56, 0x54, 0x47,
    0x75, 0x65, 0x73, 0x74, 0x42, 0x75, 0x69, 0x6c, 0x64, 0x56, 0x65, 0x72, 0x73, 0x69, 0x6f, 0x6e,
    0x55, 0x32, 0x34, 0x47, 0x39, 0x30, 0x08, 0x0b, 0x21, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01,
    0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x27,
};

static const uint8_t h264_start[265] = {
    0x00, 0x00, 0x00, 0x30, 0x76, 0x74, 0x70, 0x76, 0x64, 0x73, 0x74, 0x61, 0x00, 0x00, 0x00, 0x01,
    0xfb, 0x0d, 0x88, 0xd1, 0x91, 0xc4, 0x45, 0x1b, 0x9d, 0xa5, 0xda, 0x19, 0xf5, 0xef, 0x44, 0x8b,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x65, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0xd9, 0x70, 0x61, 0x72, 0x61, 0x2c, 0x66, 0x64, 0x73, 0x3d, 0x66, 0x64, 0x73,
    0x00, 0x00, 0x00, 0xc9, 0x61, 0x76, 0x63, 0x31, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xff, 0xff,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x07, 0x80, 0x04, 0x38, 0x00, 0x48, 0x00, 0x00, 0x00, 0x48, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x01, 0x15, 0x4c, 0x61, 0x76, 0x63, 0x36, 0x32, 0x2e, 0x32, 0x38, 0x2e, 0x31, 0x30, 0x30,
    0x20, 0x6c, 0x69, 0x62, 0x78, 0x32, 0x36, 0x34, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x18, 0xff, 0xff, 0x00, 0x00, 0x00, 0x14, 0x62, 0x74, 0x72, 0x74, 0x00, 0x00,
    0x00, 0x00, 0x00, 0xb6, 0x22, 0xeb, 0x00, 0xb6, 0x22, 0xeb, 0x00, 0x00, 0x00, 0x37, 0x61, 0x76,
    0x63, 0x43, 0x01, 0x64, 0x00, 0x28, 0xff, 0xe1, 0x00, 0x1b, 0x67, 0x64, 0x00, 0x28, 0xac, 0xd9,
    0x40, 0x78, 0x02, 0x27, 0xe5, 0xc0, 0x44, 0x00, 0x00, 0x03, 0x00, 0x04, 0x00, 0x00, 0x03, 0x00,
    0xf0, 0x3c, 0x60, 0xc6, 0x58, 0x01, 0x00, 0x05, 0x68, 0xeb, 0xec, 0xb2, 0x2c, 0xfd, 0xf8, 0xf8,
    0x00, 0x00, 0x00, 0x00, 0x0a, 0x66, 0x69, 0x65, 0x6c, 0x01, 0x00, 0x00, 0x00, 0x00, 0x0a, 0x63,
    0x68, 0x72, 0x6d, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x70, 0x61, 0x73, 0x70, 0x00, 0x00, 0x00,
    0x01, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00,
};

/* The probe's host session: its answers, kept until taken. Any thread. */
typedef struct {
    pthread_mutex_t mu;
    dispatch_semaphore_t got;
    BlockBuffer m[16];
    int n;
} Probe;

static OSStatus open_probe(Probe *p, CFTypeRef *s, dispatch_block_t *close) {
    pthread_mutex_init(&p->mu, NULL);
    p->got = dispatch_semaphore_create(0);
    return open_session(^OSStatus(BlockBuffer message) {
        pthread_mutex_lock(&p->mu);
        if (message && p->n < 16) p->m[p->n++] = (BlockBuffer)CFRetain(message);
        pthread_mutex_unlock(&p->mu);
        dispatch_semaphore_signal(p->got);
        return 0;
    }, s, close);
}

static void close_probe(Probe *p, dispatch_block_t close) {
    close_session(close);
    while (p->n) CFRelease(p->m[--p->n]);
    dispatch_release(p->got);
    pthread_mutex_destroy(&p->mu);
}

/* The next answer of a type (malloc'd), or NULL after `ns` without one. */
static uint8_t *probe_take(Probe *p, const char *type, size_t *out_n, uint64_t ns) {
    uint64_t end = now_ns() + ns;
    for (;;) {
        pthread_mutex_lock(&p->mu);
        for (int i = 0; i < p->n; i++) {
            size_t n = vt.block_length(p->m[i]), at;
            uint8_t *b = n >= 0x30 ? malloc(n) : NULL;
            if (b && !vt.block_copy(p->m[i], 0, n, b)) {
                at = n >= 0x60 && !memcmp(b + 4, "subs", 4) ? 0x30 : 0;
                if (!type || !memcmp(b + at + 8, type, 4)) {
                    CFRelease(p->m[i]);
                    memmove(p->m + i, p->m + i + 1, (size_t)(p->n - i - 1) * sizeof p->m[0]);
                    p->n--;
                    pthread_mutex_unlock(&p->mu);
                    *out_n = n;
                    return b;
                }
            }
            free(b);
        }
        pthread_mutex_unlock(&p->mu);
        uint64_t t = now_ns();
        if (t >= end || dispatch_semaphore_wait(p->got, dispatch_time(DISPATCH_TIME_NOW, (int64_t)(end - t)))) return NULL;
    }
}

static OSStatus probe_send(CFTypeRef s, const uint8_t *b, size_t n) {
    uint8_t *buf = malloc(n);
    BlockBuffer bb = NULL;
    if (!buf) return -12904; /* kVTAllocationFailedErr */
    memcpy(buf, b, n);
    OSStatus rc = vt.block_create(NULL, buf, n, kCFAllocatorMalloc, NULL, 0, n, 0, &bb);
    if (rc || !bb) return free(buf), rc ? rc : -12904;
    rc = vt.deliver(s, bb, NULL, NULL, NULL, 0);
    CFRelease(bb);
    return rc;
}

/* If the OS refuses paravirtual encoding, distinguish that from an unavailable
   hardware encoder for the app itself. Diagnostic only: this never lists a codec. */
static void own_encoders(void) {
    void *h = dlopen("/System/Library/Frameworks/VideoToolbox.framework/VideoToolbox", RTLD_LAZY);
    if (!h) return;
    __typeof__(&VTCompressionSessionCreate) create = dlsym(h, "VTCompressionSessionCreate");
    __typeof__(&VTCompressionSessionPrepareToEncodeFrames) prepare = dlsym(h, "VTCompressionSessionPrepareToEncodeFrames");
    __typeof__(&VTCompressionSessionInvalidate) end = dlsym(h, "VTCompressionSessionInvalidate");
    CFStringRef *require = dlsym(h, "kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder");
    if (create && prepare && end && require && *require) {
        const void *keys[] = {*require}, *values[] = {kCFBooleanTrue};
        CFDictionaryRef spec = CFDictionaryCreate(NULL, keys, values, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        for (int i = 0; spec && i < 2; i++) {
            VTCompressionSessionRef session = NULL;
            OSStatus rc = create(NULL, 1280, 720, i ? 'hvc1' : 'avc1', spec, NULL, NULL, NULL, NULL, &session);
            if (!rc && session) rc = prepare(session);
            fprintf(stderr, "hengevm: video: Henge's own %s encoder (hardware required), prepare status %d\n",
                    i ? "HEVC" : "H.264", (int)rc);
            if (session) end(session), CFRelease(session);
        }
        if (spec) CFRelease(spec);
    }
    dlclose(h);
}

/* One wait budget for both codecs. No guest traffic or guest surfaces in the test. */
static VtEncoders *probe_encoders(void) {
    Probe probe = {0}, *p = &probe;
    CFTypeRef s = NULL;
    dispatch_block_t close = NULL;
    OSStatus status = open_probe(p, &s, &close);
    VtEncoders *e = NULL;
    if (!status && s) {
        uint64_t end = now_ns() + NSEC_PER_SEC;
        e = vt_encoders_probe(^int(const uint8_t *msg, size_t n, uint8_t **reply, size_t *len) {
            if (now_ns() >= end) return -1;
            OSStatus rc = probe_send(s, msg, n);
            uint64_t t = now_ns();
            if (rc || t >= end) return rc ? rc : -1;
            *reply = probe_take(p, NULL, len, end - t);
            return *reply ? 0 : -1;
        });
    }
    close_probe(p, close);
    if (!e) {
        fprintf(stderr, "hengevm: video: no hardware encoder for the Mac, keeping software encoding (host %d)\n", (int)status);
        own_encoders();
    }
    return e;
}

/* The ID a decs answer lists for a codec (retained), or NULL. */
static CF_RETURNS_RETAINED CFStringRef listed_id(const uint8_t *b, size_t n, uint32_t codec) {
    size_t size = 0, p = find_para(b, n, "para,dec=pls", &size);
    CFDataRef data = p ? CFDataCreate(NULL, b + p + 16, (CFIndex)(size - 16)) : NULL;
    CFPropertyListRef list = data ? CFPropertyListCreateWithData(NULL, data, 0, NULL, NULL) : NULL;
    if (data) CFRelease(data);
    CFStringRef id = NULL;
    for (CFIndex i = 0; list && CFGetTypeID(list) == CFArrayGetTypeID() && !id && i < CFArrayGetCount(list); i++) {
        CFDictionaryRef e = CFArrayGetValueAtIndex(list, i);
        CFTypeRef v = entry_codec(e) == codec ? CFDictionaryGetValue(e, CFSTR("CMClassImplementationID")) : NULL;
        if (v && CFGetTypeID(v) == CFStringGetTypeID()) id = CFRetain(v);
    }
    if (list) CFRelease(list);
    return id;
}

/* Whether Henge itself gets this host's hardware H.264 decoder for the same stream: tells a host that won't decode
   for the Mac from one that won't decode in hardware for this app at all. Log only. */
static void own_decoder(void) {
    void *h = dlopen("/System/Library/Frameworks/VideoToolbox.framework/VideoToolbox", RTLD_LAZY);
    void *cm = dlopen("/System/Library/Frameworks/CoreMedia.framework/CoreMedia", RTLD_LAZY);
    OSStatus (*describe_video)(CFAllocatorRef, uint32_t, int32_t, int32_t, CFDictionaryRef, CFTypeRef *) =
        cm ? dlsym(cm, "CMVideoFormatDescriptionCreate") : NULL;
    OSStatus (*make)(CFAllocatorRef, CFTypeRef, CFDictionaryRef, CFDictionaryRef, const void *, CFTypeRef *) =
        h ? dlsym(h, "VTDecompressionSessionCreate") : NULL;
    void (*end)(CFTypeRef) = h ? dlsym(h, "VTDecompressionSessionInvalidate") : NULL;
    if (!describe_video || !make || !end) return;
    const uint8_t *e = h264_start + 0x30 + 16; /* the sample description: {size, 'avc1', ..., width, height, ..., avcC} */
    size_t en = sizeof h264_start - 0x30 - 16, box = 0;
    for (size_t i = 4; i + 8 <= en && !box; i++)
        if (!memcmp(e + i, "avcC", 4)) box = i - 4;
    uint32_t box_n = box ? fourcc(e + box) : 0;
    if (!box || box_n < 8 || box + box_n > en) return;
    CFDataRef avcc = CFDataCreate(NULL, e + box + 8, box_n - 8);
    const void *ak[] = {CFSTR("avcC")}, *av[] = {avcc};
    CFDictionaryRef atoms = CFDictionaryCreate(NULL, ak, av, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    const void *xk[] = {CFSTR("SampleDescriptionExtensionAtoms")}, *xv[] = {atoms};
    CFDictionaryRef ext = CFDictionaryCreate(NULL, xk, xv, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFTypeRef fd = NULL;
    OSStatus rc = describe_video(NULL, 'avc1', (int32_t)(e[32] << 8 | e[33]), (int32_t)(e[34] << 8 | e[35]), ext, &fd);
    const void *sk[] = {CFSTR("RequireHardwareAcceleratedVideoDecoder")}, *sv[] = {kCFBooleanTrue};
    CFDictionaryRef spec = CFDictionaryCreate(NULL, sk, sv, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    OSStatus hw = rc, any = rc;
    for (int k = 0; !rc && k < 2; k++) {
        CFTypeRef session = NULL;
        OSStatus got = make(NULL, fd, k ? NULL : spec, NULL, NULL, &session);
        if (session) end(session), CFRelease(session);
        *(k ? &any : &hw) = got;
    }
    fprintf(stderr, "hengevm: video: Henge's own H.264 decoder for the same stream: hardware %d, any %d\n", (int)hw, (int)any);
    if (fd) CFRelease(fd);
    CFRelease(spec), CFRelease(ext), CFRelease(atoms), CFRelease(avcc);
}

/* At the start, in a session of its own: the host's decoder list (logged), and whether the host starts a decoder for
   the Mac at all, an H.264 one asked for and started as the Mac's Safari does. iPadOS 27 refused every start
   (-12913, kVTVideoDecoderNotAvailableNowErr: H.264, VP9 and AV1 in builds 189 and 190), and a refused start held up
   QuickTime's first video before it fell back to its own decoder. HV_VT_FAIL=avc1 fakes the refusal (lab).
   Returns the start's status: 0 started, 1 not tried (no H.264 decoder listed), else the host's error. */
static OSStatus probe_decoders(void) {
    static const uint8_t ask[68] = {
        0x00, 0x00, 0x00, 0x30, 'v', 't', 'p', 'v', 'd', 'e', 'c', 's', 0x00, 0x00, 0x00, 0x01,
        0x4d, 0x71, 0xcd, 0x32, 0xf4, 0xf1, 0x4d, 0xbf, 0xb4, 0x6a, 0x42, 0xae, 0xda, 0x8b, 0xe0, 0x04,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x64, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x14, 'p', 'a', 'r', 'a', ',', 'v', 'e', 'r', '=', 'u', '3', '2', 0x00, 0x00, 0x00, 0x04};
    Probe probe = {0}, *p = &probe;
    CFTypeRef s = NULL;
    dispatch_block_t close = NULL;
    OSStatus started = 1, rc = open_probe(p, &s, &close);
    size_t n = 0;
    uint8_t *b = !rc && s && !(rc = probe_send(s, ask, sizeof ask)) ? probe_take(p, "decs", &n, 3 * NSEC_PER_SEC) : NULL;
    CFStringRef id = NULL;
    if (!b) fprintf(stderr, "hengevm: video: the host didn't list its decoders (%d)\n", (int)rc);
    else {
        size_t rn = 0;
        free(decoder_list(b, n, &rn));
        trace_message("from the host at start", b, n, 0);
        id = listed_id(b, n, 'avc1');
        free(b);
    }
    if (id) {
        uint8_t v[4];
        size_t size = 0, at = find_para(h264_request, sizeof h264_request, "para,cid=pls", &size), qn = 0;
        uint8_t *q = at ? with_para(h264_request, sizeof h264_request, at, size, id, &qn) : NULL;
        started = q ? probe_send(s, q, qn) : -12902;
        free(q);
        b = started ? NULL : probe_take(p, "+dec", &n, 3 * NSEC_PER_SEC);
        if (!started) started = !b ? -1 : para_value(b, n, "err", v) ? (OSStatus)fourcc(v) : 0;
        free(b);
        b = !started && !(started = probe_send(s, h264_start, sizeof h264_start)) ? probe_take(p, "dsta", &n, 5 * NSEC_PER_SEC) : NULL;
        if (!started) started = !b ? -1 : para_value(b, n, "err", v) ? (OSStatus)fourcc(v) : 0;
        free(b);
        const char *fail = getenv("HV_VT_FAIL");
        if (!started && fail && strstr(fail, "avc1")) started = -12913;
        if (started == -1) fprintf(stderr, "hengevm: video: the host didn't answer an H.264 decoder's start for the Mac\n");
        else if (started) fprintf(stderr, "hengevm: video: the host refused to start an H.264 decoder for the Mac (%d)\n", (int)started);
        else fprintf(stderr, "hengevm: video: the host starts an H.264 decoder for the Mac\n");
        CFRelease(id);
    }
    close_probe(p, close);
    if (started && started != 1) own_decoder();
    return started;
}

HvVirtioVt *hv_virtio_vt_create(HvMachine *m, HvPcie *bus, HvPvgLite *pvg) {
    /* HV_VT_BENCH=FILE: how this host's own decoders do on the file's clips (log only, in the background). */
    hv_vt_bench_soon(getenv("HV_VT_BENCH"));
    if (!load_vt()) return NULL;
    if (!pvg || !surfaces_over_guest_ram(m)) {
        fprintf(stderr, "hengevm: video: no IOSurface over guest RAM on this host; the Mac decodes video in software\n");
        return NULL;
    }
    /* Where the host won't start its decoders for the Mac (iPadOS), Henge answers the Mac's VideoToolbox itself, with
       the decoders it gets for its own use (devices/vt_host.c). HV_VT_OWN=1 always (lab), 0 never. */
    const char *own_env = getenv("HV_VT_OWN");
    int own = own_env && atoi(own_env);
    OSStatus started = own ? 0 : probe_decoders();
    if (started && started != 1 && !own_env) {
        fprintf(stderr, "hengevm: video: the host won't start its decoders for the Mac (%d); Henge decodes for it itself\n", (int)started);
        own = 1, started = 0;
    }
    if (started && started != 1 && !(getenv("HV_VT") && atoi(getenv("HV_VT")))) {
        fprintf(stderr, "hengevm: video: the host won't start its decoders for the Mac; the Mac decodes video itself (HV_VT=1 keeps the device)\n");
        return NULL;
    }
    /* iPadOS 27 refused every start of its AV1 decoder (-12913 in builds 186 and 189, about 47 tries a second while
       YouTube played), so on an iPad the Mac decodes AV1 itself and YouTube sends it another codec. HV_VT_REFUSE=
       CODEC[,CODEC] or "none" sets the codecs left to the Mac (lab). */
    const char *left = getenv("HV_VT_REFUSE");
#if TARGET_OS_IPHONE
    if (!left && !own) left = "av01"; /* Henge's own host decodes AV1 itself */
#endif
    if (left && strcmp(left, "none")) {
        for (size_t i = 0; i + 4 <= strlen(left); i += 5) refuse(fourcc((const uint8_t *)left + i));
        fprintf(stderr, "hengevm: video: left to the Mac's own decoders: %s\n", left);
    }
    HvVirtioVt *d = calloc(1, sizeof *d);
    if (!d) return NULL;
    d->jobs = calloc(HV_VVT_JOBS, sizeof *d->jobs);
    if (!d->jobs) return free(d), NULL;
    d->m = m;
    d->pvg = pvg;
    d->log = getenv("HV_VT_LOG") != NULL;
    pthread_mutex_init(&d->mu, NULL);
    d->surfaces = (void *)CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    dispatch_queue_attr_t attr = dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0);
    d->queue = (void *)dispatch_queue_create("henge.video", attr);
    if (own && !(d->own = vt_host_create(own_send, d, (dispatch_queue_t)d->queue, d->log))) {
        hv_virtio_vt_destroy(d);
        return NULL;
    }
    const char *encode = getenv("HV_VT_ENCODE");
    if (own && (!encode || atoi(encode))) d->encoders = probe_encoders();
    answering_itself = own;
    __block int ok = 0;
    dispatch_sync((dispatch_queue_t)d->queue, ^{ ok = new_session(d) == 0; });
    if (!ok) {
        hv_virtio_vt_destroy(d);
        return NULL;
    }
    HvVirtio *v = &d->vio;
    /* Apple's IDs, as Virtualization.framework gives them (vendor, device and subsystem 0x106b:0x1a03, class 0x12:
       a processing accelerator); the guest's AppleVirtIOPCITransport matches on them. */
    hv_virtio_init(v, m, 0, 0x120000, 2, 0);
    v->pci.config[0] = 0x6b, v->pci.config[1] = 0x10;
    v->pci.config[2] = 0x03, v->pci.config[3] = 0x1a;
    v->pci.config[0x2c] = 0x6b, v->pci.config[0x2d] = 0x10;
    v->pci.config[0x2e] = 0x03, v->pci.config[0x2f] = 0x1a;
    v->dev = d;
    v->notify = notify;
    v->on_reset = on_reset;
    if (hv_pcie_attach(bus, &v->pci) < 0) {
        hv_virtio_vt_destroy(d);
        return NULL;
    }
    hv_pvg_lite_on_unmap(pvg, unmapped, d);
    fprintf(stderr, "hengevm: video: the Mac decodes video on this host's VideoToolbox (paravirtual device 106b:1a03)\n");
    return d;
}

void hv_virtio_vt_destroy(HvVirtioVt *d) {
    if (!d) return;
    hv_pvg_lite_on_unmap(d->pvg, NULL, NULL);
    if (d->queue) {
        dispatch_sync((dispatch_queue_t)d->queue, ^{
            close_session(d->close_session);
            vt_encoders_destroy(d->encoders);
            vt_host_destroy(d->own);
            d->own = NULL;
            CFDictionaryRemoveAllValues(d->surfaces);
        });
        dispatch_release((dispatch_queue_t)d->queue);
    }
    drop_pending(d);
    if (d->surfaces) CFRelease(d->surfaces);
    pthread_mutex_destroy(&d->mu);
    free(d->jobs);
    free(d);
}
