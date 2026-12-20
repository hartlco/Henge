/* Hardware codecs for the Omarchy VA-API driver. The caller submits one
   synchronous operation through the dedicated UIO mailbox. All object
   lifetimes, memory limits and hardware selection belong to the host. */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include "arch_video.h"
#include "vt_hardware.h"
#include "../tools/arch/video-wire.h"
#include <pthread.h>

#define MAX_FRAMES 64
#define MAX_FRAME_BYTES (192u << 20)

typedef struct {
    uint64_t id;
    uint32_t mode, width, height, flags, bitrate, quality;
    int32_t fps, scale;
    int64_t count;
    VTCompressionSessionRef encoder;
    VTDecompressionSessionRef decoder;
    CMVideoFormatDescriptionRef format;
    CVPixelBufferPoolRef pool;
} Session;

typedef struct {
    uint64_t id, owner;
    CVPixelBufferRef image;
    size_t bytes;
} Frame;

struct HvArchVideo {
    pthread_mutex_t lock;
    struct hvv_message *exchange;
    uint32_t caps;
    int queried;
    uint64_t next, encoded, decoded, uploads, downloads, scaled;
    Session sessions[HVV_MAX_SESSIONS];
    Frame frames[MAX_FRAMES];
    size_t frame_bytes;
    CFTypeRef transform;
};

static uint32_t capabilities(void) {
    uint32_t caps = 0;
    for (unsigned hevc = 0; hevc < 2; ++hevc) {
        CMVideoCodecType codec = hevc ? kCMVideoCodecType_HEVC : kCMVideoCodecType_H264;
        if (VTIsHardwareDecodeSupported(codec)) caps |= hevc ? HVV_DEC_HEVC : HVV_DEC_AVC;
        VTCompressionSessionRef enc = NULL;
        if (!vt_open_hardware_encoder(codec, 1280, 720, &enc)) {
            caps |= hevc ? HVV_ENC_HEVC : HVV_ENC_AVC;
            VTCompressionSessionInvalidate(enc);
            CFRelease(enc);
        }
    }
    if (caps && MTLCreateSystemDefaultDevice()) caps |= HVV_VPP;
    fprintf(stderr, "henge: Omarchy VA-API VideoToolbox hardware capabilities %#x\n", caps);
    return caps;
}

static Frame *find_frame(HvArchVideo *d, uint64_t id) {
    for (int i = 0; id && i < MAX_FRAMES; ++i)
        if (d->frames[i].id == id) return &d->frames[i];
    return NULL;
}

static void drop_frame(HvArchVideo *d, Frame *f) {
    d->frame_bytes -= f->bytes;
    CVPixelBufferRelease(f->image);
    *f = (Frame){0};
}

static int keep_frame(HvArchVideo *d, Session *s, CVPixelBufferRef image, struct hvv_message *r) {
    size_t bytes = CVPixelBufferGetDataSize(image);
    if (!bytes || bytes > MAX_FRAME_BYTES - d->frame_bytes) return -1;
    for (int i = 0; i < MAX_FRAMES; ++i) {
        if (d->frames[i].id) continue;
        r->surface = ++d->next;
        d->frames[i] = (Frame){r->surface, s->id, CVPixelBufferRetain(image), bytes};
        d->frame_bytes += bytes;
        return 0;
    }
    return -1;
}

static void close_session(HvArchVideo *d, Session *s) {
    if (!s->id) return;
    if (s->encoder) {
        VTCompressionSessionInvalidate(s->encoder);
        CFRelease(s->encoder);
    }
    if (s->decoder) {
        VTDecompressionSessionInvalidate(s->decoder);
        CFRelease(s->decoder);
    }
    if (s->pool) CVPixelBufferPoolRelease(s->pool);
    if (s->format) CFRelease(s->format);
    for (int i = 0; i < MAX_FRAMES; ++i)
        if (d->frames[i].owner == s->id) drop_frame(d, &d->frames[i]);
    if (s->count) fprintf(stderr, "henge: Omarchy video mode %u %ux%u, %lld frames\n", s->mode, s->width, s->height, s->count);
    *s = (Session){0};
}

static BOOL nv12(CVPixelBufferRef image, unsigned w, unsigned h) {
    OSType fmt = CVPixelBufferGetPixelFormatType(image);
    return (fmt == '420v' || fmt == '420f') && CVPixelBufferGetPlaneCount(image) == 2 &&
        CVPixelBufferGetWidth(image) == w && CVPixelBufferGetHeight(image) == h;
}

static int copy_planes(CVPixelBufferRef image, uint8_t *raw, unsigned w, unsigned h, BOOL upload) {
    CVPixelBufferLockFlags flags = upload ? 0 : kCVPixelBufferLock_ReadOnly;
    if (!nv12(image, w, h) || CVPixelBufferLockBaseAddress(image, flags)) return -1;
    int rc = 0;
    for (unsigned plane = 0; plane < 2; ++plane) {
        uint8_t *pixels = CVPixelBufferGetBaseAddressOfPlane(image, plane);
        size_t pitch = CVPixelBufferGetBytesPerRowOfPlane(image, plane);
        unsigned rows = plane ? h / 2 : h;
        if (!pixels || pitch < w || CVPixelBufferGetHeightOfPlane(image, plane) < rows) { rc = -1; break; }
        for (unsigned y = 0; y < rows; ++y) {
            if (upload) memcpy(pixels, raw, w);
            else memcpy(raw, pixels, w);
            pixels += pitch;
            raw += w;
        }
    }
    CVPixelBufferUnlockBaseAddress(image, flags);
    return rc;
}

static CVPixelBufferRef new_image(Session *s) {
    if (!s->pool) {
        NSDictionary *attrs = @{
            (__bridge id)kCVPixelBufferWidthKey: @(s->width),
            (__bridge id)kCVPixelBufferHeightKey: @(s->height),
            (__bridge id)kCVPixelBufferPixelFormatTypeKey: @((s->flags & HVV_FULL_RANGE) ? '420f' : '420v'),
            (__bridge id)kCVPixelBufferMetalCompatibilityKey: @YES,
            (__bridge id)kCVPixelBufferIOSurfacePropertiesKey: @{}
        };
        if (CVPixelBufferPoolCreate(NULL, NULL, (__bridge CFDictionaryRef)attrs, &s->pool)) return NULL;
    }
    CVPixelBufferRef result = NULL;
    CVPixelBufferPoolCreatePixelBuffer(NULL, s->pool, &result);
    return result;
}

/* Decode surfaces can include macroblock padding at the right/bottom.
   Crop on the host. A VA video processing request can also resample the
   two NV12 planes on Metal, without a guest readback or an RGB conversion. */
@interface HengeVideoTransform : NSObject {
    id<MTLDevice> device;
    id<MTLCommandQueue> queue;
    id<MTLComputePipelineState> scale;
}
- (BOOL)transfer:(CVPixelBufferRef)input to:(CVPixelBufferRef)output width:(unsigned)w height:(unsigned)h;
@end

@implementation HengeVideoTransform
- (instancetype)init {
    if (!(self = [super init])) return nil;
    device = MTLCreateSystemDefaultDevice();
    queue = [device newCommandQueue];
    return queue ? self : nil;
}

- (id<MTLTexture>)texture:(CVPixelBufferRef)buffer plane:(unsigned)p write:(BOOL)write {
    IOSurfaceRef surface = CVPixelBufferGetIOSurface(buffer);
    if (!surface) return nil;
    MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:
        p ? MTLPixelFormatRG8Unorm : MTLPixelFormatR8Unorm
        width:CVPixelBufferGetWidthOfPlane(buffer, p) height:CVPixelBufferGetHeightOfPlane(buffer, p) mipmapped:NO];
    desc.storageMode = MTLStorageModeShared;
    desc.usage = write ? MTLTextureUsageShaderWrite : MTLTextureUsageShaderRead;
    return [device newTextureWithDescriptor:desc iosurface:surface plane:p];
}

- (BOOL)transfer:(CVPixelBufferRef)input to:(CVPixelBufferRef)output width:(unsigned)w height:(unsigned)h {
    if (!hvv_dimensions(w,h) || w > CVPixelBufferGetWidth(input) || h > CVPixelBufferGetHeight(input)) return NO;
    BOOL resize = w != CVPixelBufferGetWidth(output) || h != CVPixelBufferGetHeight(output);
    if (resize && !scale) {
        NSString *code = @"#include <metal_stdlib>\nusing namespace metal;\n"
            "kernel void scale_nv12(texture2d<float, access::sample> src [[texture(0)]],"
            " texture2d<float, access::write> dst [[texture(1)]], constant float2 &size [[buffer(0)]],"
            " uint2 pos [[thread_position_in_grid]]) {"
            " constexpr sampler s(coord::pixel, filter::linear, address::clamp_to_edge);"
            " float2 uv = (float2(pos) + 0.5f) * size / float2(dst.get_width(), dst.get_height());"
            " dst.write(src.sample(s, clamp(uv, float2(0.5f), size - 0.5f)), pos); }";
        NSError *error = nil;
        id<MTLLibrary> lib = [device newLibraryWithSource:code options:nil error:&error];
        id<MTLFunction> fn = [lib newFunctionWithName:@"scale_nv12"];
        if (fn) scale = [device newComputePipelineStateWithFunction:fn error:&error];
        if (!scale) {
            fprintf(stderr, "henge: Omarchy video scale unavailable: %s\n", error.localizedDescription.UTF8String);
            return NO;
        }
    }
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    if (!cb) return NO;
    for (unsigned p = 0; p < 2; ++p) {
        id<MTLTexture> src = [self texture:input plane:p write:NO];
        id<MTLTexture> dst = [self texture:output plane:p write:YES];
        if (!src || !dst || src.width < (w >> p) || src.height < (h >> p)) return NO;
        if (!resize) {
            id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
            if (!blit) return NO;
            [blit copyFromTexture:src sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0)
                sourceSize:MTLSizeMake(w >> p, h >> p, 1) toTexture:dst destinationSlice:0
                destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
            [blit endEncoding];
        } else {
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            if (!enc) return NO;
            float size[2] = {w >> p, h >> p};
            [enc setComputePipelineState:scale];
            [enc setTexture:src atIndex:0];
            [enc setTexture:dst atIndex:1];
            [enc setBytes:size length:sizeof size atIndex:0];
            [enc dispatchThreads:MTLSizeMake(dst.width, dst.height, 1) threadsPerThreadgroup:MTLSizeMake(16, 8, 1)];
            [enc endEncoding];
        }
    }
    [cb commit];
    [cb waitUntilCompleted];
    return cb.status == MTLCommandBufferStatusCompleted;
}
@end

static BOOL transform(HvArchVideo *d, CVPixelBufferRef src, CVPixelBufferRef dst, unsigned w, unsigned h) {
    if (!d->transform) d->transform = CFBridgingRetain([HengeVideoTransform new]);
    return [(__bridge HengeVideoTransform *)d->transform transfer:src to:dst width:w height:h];
}

static int scale_picture(HvArchVideo *d, Session *s, struct hvv_message *r) {
    unsigned w = r->params[0], h = r->params[1];
    if (!hvv_dimensions(w,h) || !hvv_dimensions(r->width, r->height)) return -1;
    if (s->pool && (s->width != r->width || s->height != r->height)) {
        CVPixelBufferPoolRelease(s->pool);
        s->pool = NULL;
    }
    s->width = r->width;
    s->height = r->height;
    Frame *f = find_frame(d, r->surface);
    CVPixelBufferRef src = NULL;
    if (r->surface) {
        if (!f || r->bytes) return -1;
        src = CVPixelBufferRetain(f->image);
    } else {
        if (r->bytes != w * h * 3 / 2) return -1;
        Session raw = {.width = w, .height = h};
        src = new_image(&raw);
        if (raw.pool) CVPixelBufferPoolRelease(raw.pool);
        if (!src || copy_planes(src, d->exchange->data, w, h, YES)) {
            if (src) CVPixelBufferRelease(src);
            return -1;
        }
        ++d->uploads;
    }
    CVPixelBufferRef dst = new_image(s);
    int rc = -1;
    if (dst && transform(d, src, dst, w, h)) rc = keep_frame(d, s, dst, r);
    if (dst) CVPixelBufferRelease(dst);
    CVPixelBufferRelease(src);
    if (!rc) {
        if (!s->count) fprintf(stderr, "henge: Omarchy VA-API Metal scale %ux%u to %ux%u\n", w, h, r->width, r->height);
        ++s->count;
        ++d->scaled;
    }
    return rc;
}

static OSStatus new_encoder(Session *s, const struct hvv_message *r) {
    int hevc = s->mode == HVV_ENC_HEVC;
    OSStatus rc = vt_open_hardware_encoder(hevc ? 'hvc1' : 'avc1', r->width, r->height, &s->encoder);
    if (rc) return rc;
    s->width = r->width;
    s->height = r->height;
    s->flags = r->flags;
    s->bitrate = r->bitrate;
    s->quality = r->quality;
    s->fps = r->fps_num;
    s->scale = r->fps_den;
    CFStringRef profile = hevc ? kVTProfileLevel_HEVC_Main_AutoLevel :
        (r->flags & HVV_BASELINE) ? kVTProfileLevel_H264_Baseline_AutoLevel :
        (r->flags & HVV_MAIN) ? kVTProfileLevel_H264_Main_AutoLevel : kVTProfileLevel_H264_High_AutoLevel;
    NSDictionary *properties = @{
        (__bridge id)kVTCompressionPropertyKey_ProfileLevel: (__bridge id)profile,
        (__bridge id)kVTCompressionPropertyKey_AllowFrameReordering: @NO,
        (__bridge id)kVTCompressionPropertyKey_RealTime: @YES,
        (__bridge id)kVTCompressionPropertyKey_ExpectedFrameRate: @((double)s->fps / s->scale)
    };
    rc = VTSessionSetProperties(s->encoder, (__bridge CFDictionaryRef)properties);
    if (!rc && s->bitrate)
        rc = VTSessionSetProperty(s->encoder, kVTCompressionPropertyKey_AverageBitRate, (__bridge CFNumberRef)@(s->bitrate));
    if (!rc && !s->bitrate && s->quality)
        rc = VTSessionSetProperty(s->encoder, kVTCompressionPropertyKey_Quality, (__bridge CFNumberRef)@(s->quality / 100.0));
    if (!rc && (s->flags & HVV_BT709)) {
        VTSessionSetProperty(s->encoder, kVTCompressionPropertyKey_ColorPrimaries, kCVImageBufferColorPrimaries_ITU_R_709_2);
        VTSessionSetProperty(s->encoder, kVTCompressionPropertyKey_TransferFunction, kCVImageBufferTransferFunction_ITU_R_709_2);
        VTSessionSetProperty(s->encoder, kVTCompressionPropertyKey_YCbCrMatrix, kCVImageBufferYCbCrMatrix_ITU_R_709_2);
    }
    if (!rc) rc = VTCompressionSessionPrepareToEncodeFrames(s->encoder);
    if (rc) {
        VTCompressionSessionInvalidate(s->encoder);
        CFRelease(s->encoder);
        s->encoder = NULL;
    }
    return rc;
}

/* Return Annex B with the hardware encoder's actual parameter sets on
   each key frame. Never mix them with a client's suggested headers. */
static int annex_b(CMSampleBufferRef sample, int hevc, uint8_t *out, struct hvv_message *r) {
    CMFormatDescriptionRef format = CMSampleBufferGetFormatDescription(sample);
    CMBlockBufferRef data = CMSampleBufferGetDataBuffer(sample);
    if (!data || !format) return -1;
    CFArrayRef a = CMSampleBufferGetSampleAttachmentsArray(sample, false);
    BOOL key = !a || !CFArrayGetCount(a) || !CFDictionaryContainsKey(CFArrayGetValueAtIndex(a, 0), kCMSampleAttachmentKey_NotSync);
    const uint8_t start[] = {0, 0, 0, 1};
    size_t used = 0, count = 1;
    int length = 0;
    for (size_t i = 0; i < count; ++i) {
        const uint8_t *p;
        size_t n;
        OSStatus rc = hevc ? CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(format, i, &p, &n, &count, &length)
                           : CMVideoFormatDescriptionGetH264ParameterSetAtIndex(format, i, &p, &n, &count, &length);
        if (rc || length != 4 || count > 16) return -1;
        if (!key) break;
        if (n > HVV_MAX_CODED - 4 || used > HVV_MAX_CODED - 4 - n) return -1;
        memcpy(out + used, start, 4);
        memcpy(out + used + 4, p, n);
        used += 4 + n;
    }
    size_t total = CMBlockBufferGetDataLength(data);
    if (!total || total > HVV_MAX_CODED - used) return -1;
    for (size_t at = 0; at < total;) {
        uint32_t size;
        if (total - at < 4 || CMBlockBufferCopyDataBytes(data, at, 4, &size)) return -1;
        size = CFSwapInt32BigToHost(size);
        if (!size || total - at - 4 < size) return -1;
        memcpy(out + used, start, 4);
        if (CMBlockBufferCopyDataBytes(data, at + 4, size, out + used + 4)) return -1;
        used += size + 4;
        at += size + 4;
    }
    r->bytes = (uint32_t)used;
    r->flags = key ? HVV_KEY : 0;
    return 0;
}

static int encode(HvArchVideo *d, Session *s, struct hvv_message *r) {
    if (!hvv_dimensions(r->width, r->height) || !r->fps_num || !r->fps_den || r->fps_den > 1000000 ||
        r->fps_num > HVV_MAX_FPS * r->fps_den || r->bitrate > 500000000 || r->quality > 100) return -1;
    Frame *f = find_frame(d, r->surface);
    if (r->surface ? (!f || r->bytes || r->width > CVPixelBufferGetWidth(f->image) ||
                      r->height > CVPixelBufferGetHeight(f->image))
                   : r->bytes != r->width * r->height * 3 / 2) return -1;
    if (!s->encoder) {
        OSStatus rc = new_encoder(s, r);
        if (rc) return rc;
    }
    if (s->width != r->width || s->height != r->height) return -1;
    BOOL crop = f && !nv12(f->image, r->width, r->height);
    CVPixelBufferRef image = f && !crop ? CVPixelBufferRetain(f->image) : new_image(s);
    if (!image) return -1;
    if ((crop && !transform(d, f->image, image, s->width, s->height)) ||
        (!f && copy_planes(image, d->exchange->data, s->width, s->height, YES))) {
        CVPixelBufferRelease(image);
        return -1;
    }
    if (!f) ++d->uploads;
    NSDictionary *options = r->flags & HVV_KEY ? @{(__bridge id)kVTEncodeFrameOptionKey_ForceKeyFrame: @YES} : nil;
    __block CMSampleBufferRef result = NULL;
    __block OSStatus failure = 0;
    OSStatus rc = VTCompressionSessionEncodeFrameWithOutputHandler(s->encoder, image, CMTimeMake(s->count * s->scale, s->fps),
        CMTimeMake(s->scale, s->fps), (__bridge CFDictionaryRef)options, NULL,
        ^(OSStatus status, VTEncodeInfoFlags flags, CMSampleBufferRef sample) {
            if (status || !sample || (flags & kVTEncodeInfo_FrameDropped)) failure = status ?: -1;
            else result = (CMSampleBufferRef)CFRetain(sample);
        });
    if (!rc) rc = VTCompressionSessionCompleteFrames(s->encoder, kCMTimeInvalid);
    CVPixelBufferRelease(image);
    if (!rc) rc = failure ?: (result ? annex_b(result, s->mode == HVV_ENC_HEVC, d->exchange->data, r) : -1);
    if (result) CFRelease(result);
    if (!rc) {
        if (!s->count) fprintf(stderr, "henge: Omarchy VA-API hardware %s encode %ux%u\n",
                               s->mode == HVV_ENC_HEVC ? "HEVC" : "H.264", s->width, s->height);
        ++s->count;
        ++d->encoded;
    }
    return rc;
}

static OSStatus configure_decoder(Session *s, struct hvv_message *r, const uint8_t *input, size_t *at) {
    BOOL hevc = s->mode == HVV_DEC_HEVC;
    const uint8_t *sets[3];
    size_t sizes[3], n = hevc ? 3 : 2;
    for (size_t i = 0; i < n; ++i) {
        size_t size = r->params[i];
        if (!size || size > 65536 || size > r->bytes - *at) return -1;
        sets[i] = input + *at;
        sizes[i] = size;
        *at += size;
    }
    CMVideoFormatDescriptionRef fmt = NULL;
    OSStatus rc = hevc ? CMVideoFormatDescriptionCreateFromHEVCParameterSets(NULL, n, sets, sizes, 4, NULL, &fmt)
                       : CMVideoFormatDescriptionCreateFromH264ParameterSets(NULL, n, sets, sizes, 4, &fmt);
    if (rc) return rc;
    CMVideoDimensions dim = CMVideoFormatDescriptionGetDimensions(fmt);
    if (!hvv_dimensions(dim.width, dim.height) || dim.width < (int)r->width ||
        dim.height < (int)r->height || dim.width - r->width > 63 || dim.height - r->height > 63) {
        CFRelease(fmt);
        return -1;
    }
    if (s->format && CMFormatDescriptionEqual(s->format, fmt)) { CFRelease(fmt); return 0; }
    if (s->decoder) {
        VTDecompressionSessionInvalidate(s->decoder);
        CFRelease(s->decoder);
        s->decoder = NULL;
    }
    if (s->format) CFRelease(s->format);
    s->format = NULL;
    NSDictionary *spec = @{(__bridge id)kVTVideoDecoderSpecification_RequireHardwareAcceleratedVideoDecoder: @YES};
    NSDictionary *attrs = @{
        (__bridge id)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange),
        (__bridge id)kCVPixelBufferMetalCompatibilityKey: @YES,
        (__bridge id)kCVPixelBufferIOSurfacePropertiesKey: @{}
    };
    rc = VTDecompressionSessionCreate(NULL, fmt, (__bridge CFDictionaryRef)spec,
                                     (__bridge CFDictionaryRef)attrs, NULL, &s->decoder);
    if (rc) { CFRelease(fmt); return rc; }
    s->format = fmt;
    s->width = r->width;
    s->height = r->height;
    return 0;
}

static int decode(HvArchVideo *d, Session *s, struct hvv_message *r) {
    if (!hvv_dimensions(r->width, r->height) || !r->bytes || r->bytes > HVV_MAX_CODED) return -1;
    /* Copy all bytes before parsing, including the parameter sets. A
       second vCPU can change shared memory while this thread executes. */
    CMBlockBufferRef block = NULL;
    CMSampleBufferRef sample = NULL;
    OSStatus rc = CMBlockBufferCreateWithMemoryBlock(NULL, NULL, r->bytes, NULL, NULL, 0,
        r->bytes, kCMBlockBufferAssureMemoryNowFlag, &block);
    if (rc) return rc;
    char *bytes = NULL;
    rc = CMBlockBufferGetDataPointer(block, 0, NULL, NULL, &bytes);
    if (rc || !bytes) { CFRelease(block); return -1; }
    memcpy(bytes, d->exchange->data, r->bytes);
    size_t at = 0;
    if (r->params[0]) rc = configure_decoder(s, r, (const uint8_t *)bytes, &at);
    if (!rc && (!s->decoder || at >= r->bytes || s->width != r->width || s->height != r->height)) rc = -1;
    for (size_t pos = at; !rc && pos < r->bytes;) {
        uint32_t len;
        if (r->bytes - pos < 4) { rc = -1; break; }
        memcpy(&len, bytes + pos, 4);
        len = CFSwapInt32BigToHost(len);
        if (!len || len > r->bytes - pos - 4) { rc = -1; break; }
        pos += 4 + len;
    }
    if (!rc && at) {
        CMBlockBufferRef slice = NULL;
        rc = CMBlockBufferCreateWithBufferReference(NULL, block, at, r->bytes - at, 0, &slice);
        CFRelease(block);
        block = slice;
    }
    size_t size = r->bytes - at;
    if (!rc) rc = CMSampleBufferCreateReady(NULL, block, s->format, 1, 0, NULL, 1, &size, &sample);
    if (block) CFRelease(block);
    if (rc) return rc;
    __block CVPixelBufferRef image = NULL;
    __block OSStatus failure = 0;
    rc = VTDecompressionSessionDecodeFrameWithOutputHandler(s->decoder, sample, 0, NULL,
        ^(OSStatus status, VTDecodeInfoFlags flags, CVImageBufferRef frame, CMTime pts, CMTime duration) {
            (void)pts; (void)duration;
            if (status || !frame || (flags & kVTDecodeInfo_FrameDropped)) failure = status ?: -1;
            else image = CVPixelBufferRetain(frame);
        });
    CFRelease(sample);
    if (!rc) rc = failure;
    if (!rc && (!image || !nv12(image, r->width, r->height))) rc = -1;
    if (!rc) rc = keep_frame(d, s, image, r);
    if (image) CVPixelBufferRelease(image);
    if (!rc) {
        if (!s->count) fprintf(stderr, "henge: Omarchy VA-API hardware %s decode %ux%u\n",
                               s->mode == HVV_DEC_HEVC ? "HEVC" : "H.264", s->width, s->height);
        ++s->count;
        ++d->decoded;
    }
    return rc;
}

static int execute(HvArchVideo *d, struct hvv_message *r) {
    if (r->version != HVV_MAGIC || r->bytes > HVV_CAPACITY - sizeof(*r)) return -1;
    if (r->operation == HVV_OPEN) {
        if (!r->mode || (r->mode & (r->mode - 1)) || !(d->caps & r->mode)) return -1;
        /* Process death releases the guest's OFD lease even when a
           codec client was killed before it could call vaTerminate. */
        unsigned slot = r->params[0];
        if (slot > HVV_MAX_SESSIONS) return -1;
        for (unsigned i = 0; i < HVV_MAX_SESSIONS; ++i) {
            if (slot && slot != i + 1) continue;
            if (d->sessions[i].id && !slot) continue;
            close_session(d, &d->sessions[i]);
            r->session = ++d->next;
            d->sessions[i] = (Session){.id = r->session, .mode = r->mode};
            return 0;
        }
        return -1;
    }
    if (r->operation == HVV_RELEASE || r->operation == HVV_DOWNLOAD) {
        Frame *f = find_frame(d, r->surface);
        if (!f) return -1;
        if (r->operation == HVV_RELEASE) {
            drop_frame(d, f);
            return 0;
        }
        if (!hvv_dimensions(r->width, r->height) ||
            copy_planes(f->image, d->exchange->data, r->width, r->height, NO)) return -1;
        ++d->downloads;
        r->bytes = r->width * r->height * 3 / 2;
        return 0;
    }
    for (unsigned i = 0; r->session && i < HVV_MAX_SESSIONS; ++i) {
        Session *s = &d->sessions[i];
        if (s->id != r->session) continue;
        if (r->operation == HVV_CLOSE) { close_session(d, s); return 0; }
        if (r->operation == HVV_SCALE && s->mode == HVV_VPP) return scale_picture(d, s, r);
        if (r->operation == HVV_ENCODE && (s->mode == HVV_ENC_AVC || s->mode == HVV_ENC_HEVC)) return encode(d, s, r);
        if (r->operation == HVV_DECODE && (s->mode == HVV_DEC_AVC || s->mode == HVV_DEC_HEVC)) return decode(d, s, r);
    }
    return -1;
}

HvArchVideo *hv_arch_video_create(uint8_t *exchange) {
    if (!exchange || (getenv("HV_ARCH_VIDEO") && !atoi(getenv("HV_ARCH_VIDEO")))) return NULL;
    HvArchVideo *d = calloc(1, sizeof(*d));
    if (d) {
        pthread_mutex_init(&d->lock, NULL);
        d->exchange = (struct hvv_message *)exchange;
        arc4random_buf(&d->next, sizeof d->next);
    }
    return d;
}

uint64_t hv_arch_video_read(void *opaque, uint64_t off, unsigned size) {
    HvArchVideo *d = opaque;
    if (!d || size != 4) return 0;
    if (!off) return HVV_MAGIC;
    if (off != 4) return 0;
    pthread_mutex_lock(&d->lock);
    if (!d->queried) {
        @autoreleasepool { d->caps = capabilities(); }
        d->queried = 1;
    }
    uint32_t caps = d->caps;
    pthread_mutex_unlock(&d->lock);
    return caps;
}

void hv_arch_video_write(void *opaque, uint64_t off, uint64_t value, unsigned size) {
    HvArchVideo *d = opaque;
    if (!d || off || value != HVV_MAGIC || size != 4) return;
    pthread_mutex_lock(&d->lock);
    @autoreleasepool {
        struct hvv_message r;
        memcpy(&r, d->exchange, sizeof r);
        int rc = execute(d, &r);
        if (rc && rc != -1) fprintf(stderr, "henge: Omarchy video operation %u returned %d\n", r.operation, rc);
        r.status = (uint32_t)rc;
        memcpy(d->exchange, &r, sizeof r);
    }
    pthread_mutex_unlock(&d->lock);
}

void hv_arch_video_destroy(HvArchVideo *d) {
    if (!d) return;
    @autoreleasepool {
        for (unsigned i = 0; i < HVV_MAX_SESSIONS; ++i) close_session(d, &d->sessions[i]);
        if (d->transform) CFRelease(d->transform);
    }
    if (d->queried) fprintf(stderr, "henge: Omarchy video encoded=%llu decoded=%llu uploaded=%llu downloaded=%llu scaled=%llu\n",
                            d->encoded, d->decoded, d->uploads, d->downloads, d->scaled);
    pthread_mutex_destroy(&d->lock);
    free(d);
}
