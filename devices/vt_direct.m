#import <Foundation/Foundation.h>
#import <VideoToolbox/VideoToolbox.h>
#include "vt_direct.h"
#include "vt_wire.h"

/* In Henge's own host, never use a software encoder on the iPad. Even a successful
   prepare is insufficient: the first actual input can still be refused. */
static OSStatus open_encoder(uint32_t codec, int width, int height, VTCompressionSessionRef *out) {
    if (@available(iOS 17.4, *)) {
        NSDictionary *spec = @{(__bridge NSString *)kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder: @YES};
        return VTCompressionSessionCreate(NULL, width, height, codec, (__bridge CFDictionaryRef)spec,
                                          NULL, NULL, NULL, NULL, out);
    }
    return kVTCouldNotFindVideoEncoderErr;
}

static OSStatus try_frame(uint32_t codec) {
    VTCompressionSessionRef session = NULL;
    OSStatus rc = open_encoder(codec, 1280, 720, &session);
    if (rc) return rc;
    CVPixelBufferRef image = NULL;
    rc = VTCompressionSessionPrepareToEncodeFrames(session);
    NSDictionary *attrs = @{(__bridge NSString *)kCVPixelBufferIOSurfacePropertiesKey: @{}};
    if (!rc) rc = CVPixelBufferCreate(NULL, 1280, 720, '420v', (__bridge CFDictionaryRef)attrs, &image);
    if (!rc && !(rc = CVPixelBufferLockBaseAddress(image, 0))) {
        for (size_t i = 0; i < 2; i++)
            memset(CVPixelBufferGetBaseAddressOfPlane(image, i), i ? 128 : 16,
                   CVPixelBufferGetHeightOfPlane(image, i) * CVPixelBufferGetBytesPerRowOfPlane(image, i));
        CVPixelBufferUnlockBaseAddress(image, 0);
        __block OSStatus output = kVTVideoEncoderMalfunctionErr;
        rc = VTCompressionSessionEncodeFrameWithOutputHandler(session, image, kCMTimeZero, CMTimeMake(1, 30), NULL, NULL,
            ^(OSStatus status, VTEncodeInfoFlags flags, CMSampleBufferRef sample) {
                if (status) output = status;
                else if (!(flags & kVTEncodeInfo_FrameDropped) && sample && CMSampleBufferGetTotalSampleSize(sample)) {
                    CMFormatDescriptionRef fd = CMSampleBufferGetFormatDescription(sample);
                    if (fd && CMFormatDescriptionGetMediaSubType(fd) == codec) output = 0;
                }
            });
        if (!rc) rc = VTCompressionSessionCompleteFrames(session, kCMTimeInvalid);
        if (!rc) rc = output;
    }
    VTCompressionSessionInvalidate(session);
    CFRelease(session);
    if (image) CVPixelBufferRelease(image);
    return rc;
}

/* Eemt carries a serialized sample buffer. Box lengths and tags are big endian,
   the CMTime, dimensions, sizes and dictionary indices inside are native endian.
   The first sample of each format includes the Mac's image description from Efds. */
static size_t begin_box(Out *o, const char tag[4]) {
    size_t off = o->n;
    put32(o, 0);
    put(o, tag, 4);
    return off;
}

static void end_box(Out *o, size_t off) {
    if (o->bad) return;
    uint32_t size = CFSwapInt32HostToBig((uint32_t)(o->n - off));
    memcpy(o->b + off, &size, 4);
}

static void atom(Out *o, const char tag[4], const void *value, size_t len) {
    put32(o, (uint32_t)(8 + len));
    put(o, tag, 4);
    put(o, value, len);
}

static size_t key(Out *o, uint16_t index) {
    size_t off = begin_box(o, "keyv");
    atom(o, "idxk", &index, sizeof index);
    return off;
}

static void item(Out *o, uint16_t index, const char kind[4], id value) {
    if (!value) return;
    NSData *data = [NSPropertyListSerialization dataWithPropertyList:value format:NSPropertyListBinaryFormat_v1_0
                                                          options:0 error:NULL];
    if (!data) { o->bad = 1; return; }
    size_t pair = key(o, index);
    atom(o, kind, data.bytes, data.length);
    end_box(o, pair);
}

static void format_box(Out *o, CMVideoFormatDescriptionRef format, NSData *description) {
    uint32_t codec = CMFormatDescriptionGetMediaSubType(format), video = 'vide';
    CMVideoDimensions size = CMVideoFormatDescriptionGetDimensions(format);
    NSDictionary *ext = (__bridge NSDictionary *)CMFormatDescriptionGetExtensions(format);
    size_t fd = begin_box(o, "fdsc");
    atom(o, "mdia", &video, 4);
    atom(o, "vdim", &size, sizeof size);
    atom(o, "codc", &codec, 4);
    size_t extensions = begin_box(o, "extn"), dict = begin_box(o, "dict");
    size_t pair = key(o, 49), atoms = begin_box(o, "dict"); /* SampleDescriptionExtensionAtoms */
    NSString *name = codec == 'avc1' ? @"avcC" : @"hvcC";
    NSData *config = ext[@"SampleDescriptionExtensionAtoms"][name];
    if (!config.length) o->bad = 1;
    item(o, codec == 'avc1' ? 105 : 112, "datv", config);
    end_box(o, atoms);
    end_box(o, pair);
    item(o, 50, "datv", description);
    item(o, 52, "strk", ext[@"FormatName"]);
    item(o, 53, "nmbv", @24);
    item(o, 71, "strk", ext[@"ColorPrimaries"]);
    item(o, 75, "strk", ext[@"TransferFunction"]);
    item(o, 80, "strk", ext[@"YCbCrMatrix"]);
    end_box(o, dict);
    end_box(o, extensions);
    end_box(o, fd);
}

static Out sample_bytes(CMSampleBufferRef sample, NSData *description) {
    Out o = {0};
    CMBlockBufferRef data = CMSampleBufferGetDataBuffer(sample);
    size_t len = data ? CMBlockBufferGetDataLength(data) : 0;
    CMSampleTimingInfo timing;
    if (!len || len > 8 * 1024 * 1024 || CMSampleBufferGetNumSamples(sample) != 1 ||
        CMSampleBufferGetSampleTimingInfo(sample, 0, &timing)) return (Out){.bad = 1};
    size_t root = begin_box(&o, "sbuf");
    CMTime pts = CMSampleBufferGetOutputPresentationTimeStamp(sample);
    atom(&o, "opts", &pts, sizeof pts);
    atom(&o, "stia", &timing, sizeof timing);
    size_t block = begin_box(&o, "sdat");
    for (size_t offset = 0; offset < len && !o.bad;) {
        char *p = NULL;
        size_t span = 0;
        if (CMBlockBufferGetDataPointer(data, offset, &span, NULL, &p) || !span || span > len - offset) {
            o.bad = 1;
            break;
        }
        put(&o, p, span);
        offset += span;
    }
    end_box(&o, block);
    uint32_t count = 1, bytes = (uint32_t)len;
    atom(&o, "nsmp", &count, sizeof count);
    atom(&o, "ssiz", &bytes, sizeof bytes);
    if (description) format_box(&o, CMSampleBufferGetFormatDescription(sample), description);
    NSArray *attachments = (__bridge NSArray *)CMSampleBufferGetSampleAttachmentsArray(sample, false);
    NSDictionary *a = attachments.firstObject;
    if (a.count) {
        size_t outer = begin_box(&o, "sary"), array = begin_box(&o, "aray"), dict = begin_box(&o, "dict");
        item(&o, 0, "bulv", a[(__bridge NSString *)kCMSampleAttachmentKey_NotSync]);
        item(&o, 3, "bulv", a[(__bridge NSString *)kCMSampleAttachmentKey_IsDependedOnByOthers]);
        item(&o, 4, "bulv", a[(__bridge NSString *)kCMSampleAttachmentKey_DependsOnOthers]);
        end_box(&o, dict);
        end_box(&o, array);
        end_box(&o, outer);
    }
    end_box(&o, root);
    return o;
}

static CMTime read_time(const Msg *m, const char *name) {
    size_t n;
    const uint8_t *p = entry(m, name, "tim", &n);
    if (!p || n != 24) return kCMTimeInvalid;
    return (CMTime){(int64_t)be64(p), (int32_t)be32(p + 8), be32(p + 12), (int64_t)be64(p + 16)};
}

@interface HVCompressionFrame : NSObject {
@public
    uint64_t number, surface;
    uint8_t token[16];
    CMTime pts;
    CMSampleBufferRef sample;
    OSStatus status;
    VTEncodeInfoFlags flags;
}
@end
@implementation HVCompressionFrame
- (void)dealloc { if (sample) CFRelease(sample); }
@end

/* All state changes, including replies, are serialized on the video queue.
   The output handler holds a weak session. Invalidating a session on reset
   detaches its pending callbacks before the guest can reuse its UUID. */
@interface HVCompression : NSObject {
@public
    uint32_t codec;
    NSData *uuid;
    VtHostSend send;
    void *context;
    dispatch_queue_t queue;
    VTCompressionSessionRef session;
    NSMutableSet<HVCompressionFrame *> *pending;
    NSMutableArray<HVCompressionFrame *> *ready;
    uint64_t seq, startRequest, attrsSeq, formatSeq, emitSeq, drainRequest;
    CMTime drainTime;
    CMFormatDescriptionRef format;
    NSData *imageDescription;
    unsigned submitted, emitted, dropped, errors;
}
- (void)deliver:(const Msg *)m surface:(IOSurfaceRef)surface mapping:(uint64_t)mapping;
- (void)close:(BOOL)give;
@end

@implementation HVCompression
- (void)post:(Out)o {
    if (o.bad) free(o.b);
    else send(context, o.b, o.n);
}

- (void)answer:(const char *)type request:(uint64_t)request status:(OSStatus)status {
    Out o = start(type, ANSWERS, uuid.bytes, request);
    para32(&o, "err", "s32", status);
    [self post:o];
}

- (void)releaseInput:(uint64_t)mapping {
    if (!mapping) return;
    Out o = {0};
    put32(&o, 16);
    put(&o, "rels", 4);
    put64(&o, mapping);
    [self post:o];
}

- (void)close:(BOOL)give {
    if (session) {
        VTCompressionSessionInvalidate(session);
        CFRelease(session);
        session = NULL;
    }
    if (format) CFRelease(format), format = NULL;
    if (give) for (HVCompressionFrame *f in pending) [self releaseInput:f->surface];
    if (submitted || errors)
        fprintf(stderr, "hengevm: video: direct %s hardware encoder: %u submitted, %u emitted, %u dropped, %u errors\n",
                codec == 'avc1' ? "H.264" : "HEVC", submitted, emitted, dropped, errors);
    submitted = emitted = dropped = errors = 0;
    [pending removeAllObjects];
    [ready removeAllObjects];
    imageDescription = nil;
    attrsSeq = formatSeq = emitSeq = drainRequest = 0;
}

- (OSStatus)configure:(const Msg *)m {
    size_t n;
    const uint8_t *dim = entry(m, "vdi", "wxh", &n);
    if (session || !dim || n != 8) return kVTParameterErr;
    uint32_t width = be32(dim), height = be32(dim + 4);
    if (!width || !height || width > 4096 || height > 4096 || (uint64_t)width * height > 4096 * 2304)
        return kVTParameterErr;
    OSStatus rc = open_encoder(codec, width, height, &session);
    if (rc) return rc;
    NSDictionary *attrs = @{@"Width": @(width), @"Height": @(height), @"BytesPerRowAlignment": @64,
                            @"PlaneAlignment": @64, @"IOSurfaceProperties": @{},
                            @"PixelFormatType": @[@((uint32_t)'420v'), @((uint32_t)'420f'), @((uint32_t)'BGRA')]};
    startRequest = m->seq;
    attrsSeq = seq++;
    Out o = start("Epba", HOST_ASKS, uuid.bytes, attrsSeq);
    para_plist(&o, "pba", (__bridge CFDictionaryRef)attrs);
    [self post:o];
    return 0;
}

- (void)drained {
    if (!drainRequest) return;
    for (HVCompressionFrame *f in pending)
        if (!CMTIME_IS_NUMERIC(drainTime) || CMTimeCompare(f->pts, drainTime) <= 0) return;
    [self answer:"ecfr" request:drainRequest status:0];
    drainRequest = 0;
}

/* Eemt is a single request, possibly spread over several 16 KiB guest buffers.
   Intermediate messages carry flag 16 and sequence 0. Only the last is answered. */
- (void)emit:(HVCompressionFrame *)frame {
    Out sample = {0};
    if (frame->sample && !frame->status) {
        sample = sample_bytes(frame->sample, imageDescription);
        if (sample.bad) frame->status = kVTVideoEncoderMalfunctionErr;
        else imageDescription = nil;
    }
    if (frame->status && errors++ < 4)
        fprintf(stderr, "hengevm: video: direct hardware output failed (%d)\n", (int)frame->status);
    size_t off = 0, len = sample.bad ? 0 : sample.n;
    do {
        size_t room = 16384 - (off ? 64 : 160);
        size_t chunk = MIN(len - off, room);
        BOOL last = off + chunk == len;
        if (last) emitSeq = seq++;
        Out o = start("Eemt", last ? HOST_ASKS : 16, uuid.bytes, last ? emitSeq : 0);
        if (!off) {
            para64(&o, "frm", frame->number);
            para32(&o, "err", "s32", frame->status);
            para32(&o, "efl", "u32", frame->flags | kVTEncodeInfo_Asynchronous);
            para(&o, "uui", "uui", frame->token, 16);
        }
        if (chunk) para(&o, "sbf", "sbf", sample.b + off, chunk);
        [self post:o];
        off += chunk;
    } while (off < len);
    free(sample.b);
}

/* Keep callback order, including B frames. Negotiate the format on its first
   appearance, then attach the returned description to just that sample. */
- (void)pump {
    HVCompressionFrame *f = ready.firstObject;
    if (!f || formatSeq || emitSeq) return;
    if (f->sample && !f->status) {
        CMVideoFormatDescriptionRef fd = CMSampleBufferGetFormatDescription(f->sample);
        if (!fd) f->status = kVTVideoEncoderMalfunctionErr;
        else if (!format || !CMFormatDescriptionEqual(fd, format)) {
            if (format) CFRelease(format);
            format = CFRetain(fd);
            CMVideoDimensions dim = CMVideoFormatDescriptionGetDimensions(fd);
            formatSeq = seq++;
            Out o = start("Efds", HOST_ASKS, uuid.bytes, formatSeq);
            para32(&o, "cod", "s32", codec);
            para32(&o, "wdt", "s32", dim.width);
            para32(&o, "hgt", "s32", dim.height);
            para_plist(&o, "ext", CMFormatDescriptionGetExtensions(fd));
            if (!o.bad) { [self post:o]; return; }
            free(o.b);
            formatSeq = 0;
            f->status = kVTVideoEncoderMalfunctionErr;
        }
    }
    [self emit:f];
}

- (void)ack:(const Msg *)m {
    uint32_t err = kVTParameterErr;
    has32(m, "err", "s32", &err);
    if (!m->seq) return;
    if (!strcmp(m->type, "Epba") && m->seq == attrsSeq) {
        attrsSeq = 0;
        [self answer:"esta" request:startRequest status:err];
    } else if (!strcmp(m->type, "Efds") && m->seq == formatSeq) {
        formatSeq = 0;
        /* The guest spells this entry para=fds=fds on both v4 and v6. */
        size_t n = 0;
        const uint8_t *p = entry(m, "fds", "fds", &n);
        if (!p && m->n >= 36 && be32(m->p) == 20 && !memcmp(m->p + 24, "para=fds=fds", 12) &&
            be32(m->p + 20) >= 16 && be32(m->p + 20) <= m->n - 20) {
            p = m->p + 36;
            n = be32(m->p + 20) - 16;
        }
        if (!err && p && n >= 86 && n <= 65536 && be32(p) == n && be32(p + 4) == codec)
            imageDescription = [NSData dataWithBytes:p length:n];
        else {
            ready.firstObject->status = err ? (OSStatus)err : kVTParameterErr;
            CFRelease(format);
            format = NULL;
        }
        [self pump];
    } else if (!strcmp(m->type, "Eemt") && m->seq == emitSeq) {
        emitSeq = 0;
        if (err) {
            if (errors++ < 4) fprintf(stderr, "hengevm: video: guest rejected direct sample (%d)\n", (int32_t)err);
        } else if (ready.firstObject->flags & kVTEncodeInfo_FrameDropped) dropped++;
        else if (!ready.firstObject->status && ready.firstObject->sample) {
            if (++emitted == 1) fprintf(stderr, "hengevm: video: Mac accepted first direct %s hardware frame\n",
                                        codec == 'avc1' ? "H.264" : "HEVC");
        }
        [pending removeObject:ready.firstObject];
        [ready removeObjectAtIndex:0];
        [self drained];
        [self pump];
    }
}

- (void)output:(HVCompressionFrame *)f {
    if (![pending containsObject:f]) return;
    if (!f->sample && !f->status && !(f->flags & kVTEncodeInfo_FrameDropped)) f->status = kVTVideoEncoderMalfunctionErr;
    [self releaseInput:f->surface];
    f->surface = 0;
    [ready addObject:f];
    [self pump];
}

- (OSStatus)encode:(const Msg *)m surface:(IOSurfaceRef)surface mapping:(uint64_t)mapping {
    HVCompressionFrame *f = [HVCompressionFrame new];
    size_t n;
    const uint8_t *token = entry(m, "uui", "uui", &n);
    f->pts = read_time(m, "pts");
    if (!session || attrsSeq) return kVTInvalidSessionErr;
    if (!surface || !mapping || !token || n != 16 || !has64(m, "frm", &f->number) ||
        !CMTIME_IS_NUMERIC(f->pts) || f->pts.timescale <= 0 || pending.count >= 64) return kVTParameterErr;
    memcpy(f->token, token, 16);
    f->surface = mapping;
    CVPixelBufferRef image = NULL;
    OSStatus rc = CVPixelBufferCreateWithIOSurface(NULL, surface, NULL, &image);
    if (rc) return rc;
    NSDictionary *attachments = CFBridgingRelease(plist_of(m, "pat"));
    if ([attachments isKindOfClass:NSDictionary.class])
        CVBufferSetAttachments(image, (__bridge CFDictionaryRef)attachments, kCVAttachmentMode_ShouldPropagate);
    NSDictionary *options = CFBridgingRelease(plist_of(m, "fpr"));
    if (![options isKindOfClass:NSDictionary.class]) options = nil;
    __weak HVCompression *weak = self;
    dispatch_queue_t q = queue;
    [pending addObject:f];
    rc = VTCompressionSessionEncodeFrameWithOutputHandler(session, image, f->pts, read_time(m, "dur"),
        (__bridge CFDictionaryRef)options, NULL, ^(OSStatus status, VTEncodeInfoFlags flags, CMSampleBufferRef sample) {
            if (sample) CFRetain(sample);
            dispatch_async(q, ^{
                @autoreleasepool {
                    f->sample = sample;
                    f->status = status;
                    f->flags = flags;
                    [weak output:f];
                }
            });
        });
    CVPixelBufferRelease(image);
    if (rc) [pending removeObject:f];
    else submitted++;
    return rc;
}

- (void)deliver:(const Msg *)m surface:(IOSurfaceRef)surface mapping:(uint64_t)mapping {
    const char *type = m->type;
    if (m->flags == MAC_ANSWERS) { [self ack:m]; return; }
    OSStatus rc = kVTPropertyNotSupportedErr;
    if (!strcmp(type, "+enc")) {
        Out o = start(type, ANSWERS, uuid.bytes, m->seq);
        para32(&o, "err", "s32", 0);
        para32(&o, "ver", "u32", 6);
        [self post:o];
        return;
    } else if (!strcmp(type, "einv")) {
        [self close:YES];
        rc = 0;
    } else if (!strcmp(type, "esta")) {
        rc = [self configure:m];
        if (!rc) return;
    } else if (!strcmp(type, "eset")) {
        NSString *k = CFBridgingRelease(plist_of(m, "key"));
        id v = CFBridgingRelease(plist_of(m, "val"));
        if (![k isKindOfClass:NSString.class]) rc = kVTParameterErr;
        else if ([k isEqual:@"CompressionSessionOptions"] || [k isEqual:@"EncoderUsage"]) rc = 0;
        else if (session) rc = VTSessionSetProperty(session, (__bridge CFStringRef)k, (__bridge CFTypeRef)v);
    } else if (!strcmp(type, "efrm")) {
        rc = [self encode:m surface:surface mapping:mapping];
        if (rc) [self releaseInput:mapping];
        Out o = start(type, ANSWERS, uuid.bytes, m->seq);
        para32(&o, "err", "s32", rc);
        para32(&o, "inf", "u32", rc ? 0 : kVTEncodeInfo_Asynchronous);
        [self post:o];
        if (rc && errors++ < 4) fprintf(stderr, "hengevm: video: direct frame refused (%d)\n", (int)rc);
        return;
    } else if (!session) rc = kVTInvalidSessionErr;
    else if (!strcmp(type, "emul")) {
        NSDictionary *props = CFBridgingRelease(plist_of(m, "pro"));
        rc = [props isKindOfClass:NSDictionary.class] ? VTSessionSetProperties(session, (__bridge CFDictionaryRef)props) : kVTParameterErr;
    } else if (!strcmp(type, "ecop") || !strcmp(type, "esup")) {
        BOOL list = !strcmp(type, "esup");
        CFTypeRef value = NULL;
        if (list) {
            CFDictionaryRef props = NULL;
            rc = VTSessionCopySupportedPropertyDictionary(session, &props);
            value = props;
        } else {
            NSString *k = CFBridgingRelease(plist_of(m, "key"));
            if ([k isKindOfClass:NSString.class]) rc = VTSessionCopyProperty(session, (__bridge CFStringRef)k, NULL, &value);
        }
        Out o = start(type, ANSWERS, uuid.bytes, m->seq);
        para32(&o, "err", "s32", rc);
        if (!rc && value) para_plist(&o, list ? "sup" : "val", value);
        if (value) CFRelease(value);
        if (!o.bad) { [self post:o]; return; }
        free(o.b);
        rc = kVTPropertyNotSupportedErr;
    } else if (!strcmp(type, "epfr")) rc = VTCompressionSessionPrepareToEncodeFrames(session);
    else if (!strcmp(type, "ecfr")) {
        if (drainRequest) rc = kVTParameterErr;
        else {
            drainTime = read_time(m, "pts");
            rc = VTCompressionSessionCompleteFrames(session, drainTime);
            if (!rc) {
                drainRequest = m->seq;
                [self drained];
                return;
            }
        }
    }
    [self answer:type request:m->seq status:rc];
}
@end

@interface HVCompressionHost : NSObject {
@public
    NSMutableDictionary<NSData *, HVCompression *> *sessions;
    VtHostSend send;
    void *context;
    dispatch_queue_t queue;
}
@end
@implementation HVCompressionHost
@end

void *vt_direct_create(VtHostSend send, void *ctx, dispatch_queue_t queue, VtEncoders **routes) {
    @autoreleasepool {
        NSMutableArray *list = [NSMutableArray array];
        for (int i = 0; i < 2; i++) {
            uint32_t codec = i ? 'hvc1' : 'avc1';
            OSStatus rc = try_frame(codec);
            fprintf(stderr, "hengevm: video: direct %s hardware test frame: %d\n", i ? "HEVC" : "H.264", (int)rc);
            if (rc) continue;
            [list addObject:@{@"VTCodecType": @(codec), @"VTCodecName": i ? @"HEVC" : @"H.264",
                              @"CMClassImplementationName": i ? @"Apple Video Encoder - HEVC family" : @"Apple Video Encoder - AVC family",
                              @"CMClassImplementationID": i ? @"henge.hevc" : @"henge.avc", @"VTRating": @400}];
        }
        *routes = vt_encoders_local((__bridge CFArrayRef)list);
        if (!*routes) return NULL;
        HVCompressionHost *h = [HVCompressionHost new];
        h->sessions = [NSMutableDictionary dictionary];
        h->send = send;
        h->context = ctx;
        h->queue = queue;
        return (__bridge_retained void *)h;
    }
}

int vt_direct_deliver(void *host, const uint8_t *b, size_t n, IOSurfaceRef const *surfaces, const uint64_t *ids, int count) {
    @autoreleasepool {
        HVCompressionHost *h = (__bridge HVCompressionHost *)host;
        Msg m;
        if (parse(b, n, &m)) return kVTParameterErr;
        NSData *uuid = [NSData dataWithBytes:m.uuid length:16];
        HVCompression *e = h->sessions[uuid];
        if (!strcmp(m.type, "+enc")) {
            uint32_t codec;
            if (e || !has32(&m, "cod", "s32", &codec)) return kVTParameterErr;
            e = [HVCompression new];
            e->send = h->send;
            e->context = h->context;
            e->queue = h->queue;
            e->codec = codec;
            e->uuid = uuid;
            e->pending = [NSMutableSet set];
            e->ready = [NSMutableArray array];
            e->seq = 100;
            h->sessions[uuid] = e;
        }
        if (!e) return kVTInvalidSessionErr;
        if (m.flags == ONE_WAY) {
            [e close:YES];
            [h->sessions removeObjectForKey:uuid];
        } else if (count > 1) {
            /* The direct bridge only accepts single-image frames. */
            for (int i = 0; i < count; i++) [e releaseInput:ids[i]];
            [e answer:m.type request:m.seq status:kVTParameterErr];
        } else [e deliver:&m surface:count ? surfaces[0] : NULL mapping:count ? ids[0] : 0];
        return 0;
    }
}

void vt_direct_reset(void *host) {
    @autoreleasepool {
        HVCompressionHost *h = (__bridge HVCompressionHost *)host;
        for (HVCompression *e in h->sessions.allValues) [e close:NO];
        [h->sessions removeAllObjects];
    }
}

void vt_direct_destroy(void *host) {
    if (!host) return;
    vt_direct_reset(host);
    CFRelease(host);
}
