/* Henge's Linux display. wlroots submits premultiplied surface rectangles
   in painter's order. A persistent Metal render target keeps undamaged
   pixels between frames. No timer or framebuffer polling while idle. */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#include <stdatomic.h>
#include "wayland_metal.h"
#include "../tools/arch/metal-wire.h"

/* One draw with one instance per clipped region. The host fixes the entire
   shader and pipeline. The guest supplies only checked pixels and rectangles. */
static NSString *const source =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "struct Rect { uint4 bounds; uint4 paint; };\n"
     "struct V { float4 position [[position]]; uint index [[flat]]; };\n"
     "vertex V place(uint v [[vertex_id]], uint i [[instance_id]],"
     "               const device Rect *rects [[buffer(0)]], constant float2 &size [[buffer(1)]]) {\n"
     "    uint4 b = rects[i].bounds;\n"
     "    float2 p = float2(b.xy) + float2(b.zw) * float2(v & 1, v >> 1);\n"
     "    return V{float4(p / size * float2(2,-2) + float2(-1,1), 0, 1), i};\n"
     "}\n"
     "fragment float4 paint(V v [[stage_in]], const device Rect *rects [[buffer(0)]],"
     "                      const device uint *pixels [[buffer(1)]], const device uint *cache [[buffer(2)]]) {\n"
     "    Rect r = rects[v.index];\n"
     "    uint4 a = r.paint;\n"
     "    uint2 xy = min(uint2(v.position.xy) - r.bounds.xy, r.bounds.zw - 1);\n"
     "    uint p = a.z;\n"
     "    if (a.y & 16u) p = cache[(a.x >> 2) + xy.y * a.z + xy.x];\n"
     "    else if (!(a.y & 1u)) p = pixels[(a.x >> 2) + xy.y * r.bounds.z + xy.x];\n"
     "    float4 c = float4((p >> 16) & 255u, (p >> 8) & 255u, p & 255u, p >> 24) / 255.0f;\n"
     "    if (a.y & 8u) c = c.bgra;\n"
     "    if (a.y & 2u) c.a = 1.0f;\n"
     "    c *= float(a.w) / 255.0f;\n"
     "    if (a.y & 4u) c.a = 1.0f;\n"
     "    return c;\n"
     "}\n";

enum { MAX_SURFACES = 48 };

@interface HengeWaylandDisplay : NSObject {
@public
    uint8_t *upload;
    id<MTLDevice> device;
    id<MTLCommandQueue> queue;
    id<MTLRenderPipelineState> pipeline;
    id<MTLTexture> desktop;
    id<MTLBuffer> cache;
    uint32_t cached[HM_SLOTS]; /* lengths of the most recently queued uploads */
    dispatch_queue_t work;
    dispatch_semaphore_t slots;
    _Atomic bool active, failed, closing, acceptsSurfaces;
    id<MTLTexture> images[MAX_SURFACES];
    uint32_t tokens[MAX_SURFACES], sequence, readback;
    uint32_t viewport, mode, capturedRows;
    void (*resizeIRQ)(void *, int);
    void *irqContext;
    BOOL listening;
    BOOL initialized;
    uint64_t frames, rectangles, bytes, imports, importedBytes;
}
@property(atomic, strong) CAMetalLayer *layer;
@end

@implementation HengeWaylandDisplay
- (BOOL)allocateDesktop:(uint32_t)size {
    MTLTextureDescriptor *texture = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                width:size >> 16 height:size & 0xffff mipmapped:NO];
    texture.storageMode = MTLStorageModeShared;
    texture.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> replacement = [device newTextureWithDescriptor:texture];
    if (!replacement) return NO;
    desktop = replacement;
    initialized = NO;
    return YES;
}

- (instancetype)init {
    if (!(self = [super init])) return nil;
    device = MTLCreateSystemDefaultDevice();
    queue = [device newCommandQueue];
    if (!queue) return nil;
    NSError *error = nil;
    id<MTLLibrary> lib = [device newLibraryWithSource:source options:nil error:&error];
    MTLRenderPipelineDescriptor *desc = [MTLRenderPipelineDescriptor new];
    desc.vertexFunction = [lib newFunctionWithName:@"place"];
    desc.fragmentFunction = [lib newFunctionWithName:@"paint"];
    MTLRenderPipelineColorAttachmentDescriptor *color = desc.colorAttachments[0];
    color.pixelFormat = MTLPixelFormatBGRA8Unorm;
    color.blendingEnabled = YES;
    color.sourceRGBBlendFactor = color.sourceAlphaBlendFactor = MTLBlendFactorOne;
    color.destinationRGBBlendFactor = color.destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
    if (desc.vertexFunction && desc.fragmentFunction)
        pipeline = [device newRenderPipelineStateWithDescriptor:desc error:&error];
    if (!pipeline) {
        fprintf(stderr, "henge: Wayland pipeline unavailable: %s\n", error.localizedDescription.UTF8String);
        return nil;
    }
    viewport = mode = hm_mode(HM_WIDTH, HM_HEIGHT);
    cache = [device newBufferWithLength:HM_SLOT_BYTES * HM_SLOTS options:MTLResourceStorageModePrivate];
    if (!cache || ![self allocateDesktop:mode]) return nil;
    slots = dispatch_semaphore_create(3);
    work = dispatch_queue_create("co.hartl.henge.wayland", DISPATCH_QUEUE_SERIAL);
    return self;
}

- (void)present:(id<MTLCommandBuffer>)cb {
    CAMetalLayer *target = self.layer;
    if (!target || closing) return;
    CGSize size = CGSizeMake(desktop.width, desktop.height);
    if (!CGSizeEqualToSize(target.drawableSize, size)) target.drawableSize = size;
    id<CAMetalDrawable> drawable = [target nextDrawable];
    if (!drawable || target != self.layer || drawable.texture.width != desktop.width ||
        drawable.texture.height != desktop.height) return;
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    [blit copyFromTexture:desktop toTexture:drawable.texture];
    [blit endEncoding];
    [cb presentDrawable:drawable];
}

- (void)render:(id<MTLBuffer>)packet count:(uint32_t)count present:(BOOL)present slot:(int)slot {
    if (closing || failed) { dispatch_semaphore_signal(slots); return; }
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    if (!cb) { failed = true; dispatch_semaphore_signal(slots); return; }
    if (slot >= 0) {
        /* Serial command buffers order a replacement after any draws
           still sampling the old slot, without a CPU/GPU wait. */
        id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
        [blit copyFromBuffer:packet sourceOffset:0 toBuffer:cache destinationOffset:slot * HM_SLOT_BYTES size:packet.length];
        [blit endEncoding];
        bytes += packet.length;
    } else if (count) {
        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = desktop;
        pass.colorAttachments[0].loadAction = initialized ? MTLLoadActionLoad : MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
        id<MTLRenderCommandEncoder> encoder = [cb renderCommandEncoderWithDescriptor:pass];
        float size[2] = {(float)desktop.width, (float)desktop.height};
        [encoder setRenderPipelineState:pipeline];
        [encoder setVertexBuffer:packet offset:offsetof(struct hm_packet, draws) atIndex:0];
        [encoder setVertexBytes:size length:sizeof size atIndex:1];
        [encoder setFragmentBuffer:packet offset:offsetof(struct hm_packet, draws) atIndex:0];
        [encoder setFragmentBuffer:packet offset:0 atIndex:1];
        [encoder setFragmentBuffer:cache offset:0 atIndex:2];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4 instanceCount:count];
        [encoder endEncoding];
        initialized = YES;
        bytes += packet.length;
        rectangles += count;
    }
    if (present && initialized) {
        if (!frames++) fprintf(stderr, "henge: Wayland composed on Metal (%zux%zu)\n",
                               (size_t)desktop.width, (size_t)desktop.height);
        active = true;
        [self present:cb];
    }
    [cb addCompletedHandler:^(id<MTLCommandBuffer> buffer) {
        if (buffer.status == MTLCommandBufferStatusError) {
            fprintf(stderr, "henge: Wayland Metal error: %s\n", buffer.error.localizedDescription.UTF8String);
            self->failed = true;
        }
        dispatch_semaphore_signal(self->slots);
    }];
    [cb commit];
}
@end

HvWayland *hv_wayland_create(uint8_t *upload) {
    if (getenv("HV_ARCH_METAL") && !atoi(getenv("HV_ARCH_METAL"))) return NULL;
    @autoreleasepool {
        HengeWaylandDisplay *d = [HengeWaylandDisplay new];
        if (!d) return NULL;
        d->upload = upload;
        return (__bridge_retained HvWayland *)d;
    }
}

/* Vulkan and wlroots run on independent vCPUs. Retain the texture across
   each import, even if the client concurrently destroys its swapchain. */
uint32_t hv_wayland_share_texture(HvWayland *display, void *texture) {
    HengeWaylandDisplay *d = (__bridge HengeWaylandDisplay *)display;
    id<MTLTexture> t = (__bridge id<MTLTexture>)texture;
    if (!d || !d->acceptsSurfaces || d->failed || d->closing || !t ||
        t.device != d->device || t.textureType != MTLTextureType2D || t.sampleCount != 1 ||
        t.width > HM_WIDTH || t.height > HM_HEIGHT || t.framebufferOnly ||
        (t.pixelFormat != MTLPixelFormatBGRA8Unorm && t.pixelFormat != MTLPixelFormatBGRA8Unorm_sRGB))
        return 0;
    @synchronized (d) {
        for (unsigned i = 0; i < MAX_SURFACES; ++i) {
            if (d->images[i]) continue;
            d->images[i] = t;
            d->tokens[i] = ((++d->sequence & 0x1ffffffu) << 6) | (i + 1);
            return d->tokens[i];
        }
    }
    return 0;
}

void hv_wayland_unshare_texture(HvWayland *display, uint32_t token) {
    HengeWaylandDisplay *d = (__bridge HengeWaylandDisplay *)display;
    unsigned i = (token & 63) - 1;
    if (!d || i >= MAX_SURFACES) return;
    @synchronized (d) {
        if (d->tokens[i] != token) return;
        d->images[i] = nil;
        d->tokens[i] = 0;
    }
}

static uint32_t import_texture(HengeWaylandDisplay *d, uint32_t token, unsigned slot) {
    unsigned i = (token & 63) - 1;
    if (i >= MAX_SURFACES || !d->acceptsSurfaces) return 0;
    id<MTLTexture> t;
    @synchronized (d) {
        if (d->tokens[i] != token) return 0;
        t = d->images[i];
    }
    if (!t) return 0;
    __block uint32_t result = 0;
    dispatch_sync(d->work, ^{
        @autoreleasepool {
            if (d->closing || d->failed) return;
            NSUInteger row = 4 * t.width, len = row * t.height;
            bool readback = slot == HM_SLOTS;
            id<MTLBuffer> target = readback ?
                [d->device newBufferWithLength:len options:MTLResourceStorageModeShared] : d->cache;
            if (!target) return;
            id<MTLCommandBuffer> cb = [d->queue commandBuffer];
            id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
            if (!blit) return;
            [blit copyFromTexture:t sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0)
                  sourceSize:MTLSizeMake(t.width,t.height,1) toBuffer:target
                  destinationOffset:readback ? 0 : slot * HM_SLOT_BYTES
                  destinationBytesPerRow:row destinationBytesPerImage:len];
            [blit endEncoding];
            [cb commit];
            /* wl_buffer.release permits immediate reuse by the client. */
            [cb waitUntilCompleted];
            if (cb.status != MTLCommandBufferStatusCompleted) return;
            if (readback) memcpy(d->upload + sizeof(struct hm_packet), target.contents, len);
            else {
                if (!d->imports++) fprintf(stderr, "henge: Wayland importing Metal textures directly\n");
                d->importedBytes += len;
            }
            result = (uint32_t)len;
        }
    });
    return result;
}

void hv_wayland_set_resize_irq(HvWayland *display, void (*irq)(void *, int), void *context) {
    HengeWaylandDisplay *d = (__bridge HengeWaylandDisplay *)display;
    if (!d) return;
    d->resizeIRQ = irq;
    d->irqContext = context;
}

void hv_wayland_resize(HvWayland *display, uint32_t width, uint32_t height, uint32_t scale) {
    HengeWaylandDisplay *d = (__bridge HengeWaylandDisplay *)display;
    if (!d || !hm_valid_viewport(width, height) || (scale != 1 && scale != 2)) return;
    uint32_t viewport = hm_mode(width, height) | (scale == 2 ? HM_RETINA : 0);
    if (d->viewport == viewport) return;
    d->viewport = viewport;
    if (d->listening && d->resizeIRQ) d->resizeIRQ(d->irqContext, 1);
}

static uint32_t snapshot_rows(HengeWaylandDisplay *d, uint8_t *bgra, size_t bytes, uint32_t y,
                              bool partial, uint32_t *width, uint32_t *height);

uint64_t hv_wayland_read(void *opaque, uint64_t off, unsigned size) {
    HengeWaylandDisplay *d = (__bridge HengeWaylandDisplay *)opaque;
    if (!d || d->failed || size != 4) return 0;
    if (off == 4) {
        /* Synchronous only when a Linux client explicitly captures the
           output. The guest cannot supply a readback address or length. */
        return hv_wayland_snapshot(opaque, d->upload + sizeof(struct hm_packet),
                                   HM_CAPACITY - sizeof(struct hm_packet), NULL, NULL) == 0;
    }
    if (off == HM_VIEWPORT) return d->viewport & ~HM_RETINA;
    if (off == HM_SCALED_VIEWPORT) return d->viewport;
    if (off == HM_CAPTURE_ROW) return d->capturedRows;
    if (off == HM_OUTPUT) return d->mode;
    if (off == HM_SURFACE_READ) return d->readback;
    if (off >= HM_SURFACE_REG && off < HM_SURFACE_READ && !(off & 3))
        return d->cached[(off - HM_SURFACE_REG) / 4];
    return off == 0 ? HM_MAGIC : 0;
}

/* Validate the immutable Metal allocation, never the live shared mapping.
   Each accepted command is bounded by the submitted pixel payload as well
   as the host render target. */
static bool valid_packet(const struct hm_packet *packet, size_t length, const uint32_t cached[HM_SLOTS], uint32_t mode) {
    if (packet->count > HM_MAX_DRAWS) return false;
    const uint32_t width = mode >> 16, height = mode & 0xffff;
    for (uint32_t i = 0; i < packet->count; i++) {
        const struct hm_draw *r = &packet->draws[i];
        if (!r->width || r->width > width || r->x > width - r->width ||
            !r->height || r->height > height || r->y > height - r->height ||
            r->alpha > 255 || (r->flags & ~(HM_SOLID | HM_OPAQUE | HM_COPY | HM_SWAP_RB | HM_CACHED))) return false;
        if (r->flags & HM_CACHED) {
            uint32_t slot = r->offset / HM_SLOT_BYTES, start = r->offset % HM_SLOT_BYTES;
            uint32_t stride = r->bgra;
            if (slot >= HM_SLOTS || (r->offset & 3) || (r->flags & HM_SOLID) ||
                stride < r->width || stride > HM_WIDTH ||
                start + 4 * (stride * (r->height - 1) + r->width) > cached[slot]) return false;
            continue;
        }
        if (!(r->flags & HM_SOLID) && ((r->offset & 3) || r->offset < sizeof(*packet) ||
            r->offset > length || 4 * r->width * r->height > length - r->offset)) return false;
    }
    return true;
}

void hv_wayland_write(void *opaque, uint64_t off, uint64_t value, unsigned size) {
    HengeWaylandDisplay *d = (__bridge HengeWaylandDisplay *)opaque;
    if (!d || d->closing || size != 4) return;
    if (off == 4) {
        d->acceptsSurfaces = false;
        d->listening = NO;
        d->capturedRows = 0;
        if (d->resizeIRQ) d->resizeIRQ(d->irqContext, 0);
        memset(d->cached, 0, sizeof d->cached);
        dispatch_async(d->work, ^{ d->active = false; d->initialized = NO; });
        return;
    }
    if (d->failed || (off & 3)) return;
    if (off == HM_VIEWPORT || off == HM_SCALED_VIEWPORT) {
        d->listening = value != 0;
        uint32_t expected = off == HM_VIEWPORT ? d->viewport & ~HM_RETINA : d->viewport;
        if (d->resizeIRQ) d->resizeIRQ(d->irqContext, d->listening && value != expected);
        return;
    }
    if (off == HM_CAPTURE_ROW) {
        d->capturedRows = snapshot_rows(d, d->upload + sizeof(struct hm_packet),
            HM_CAPACITY - sizeof(struct hm_packet), (uint32_t)value, true, NULL, NULL);
        return;
    }
    if (off == HM_OUTPUT) {
        uint32_t mode = (uint32_t)value;
        if (mode == d->mode || !hm_valid_size(mode >> 16, mode & 0xffff)) return;
        /* Finish encoding old-size packets before replacing the target.
           In-flight Metal command buffers retain their own textures. */
        dispatch_sync(d->work, ^{
            @autoreleasepool {
                if ([d allocateDesktop:mode]) {
                    d->mode = mode;
                    d->capturedRows = 0;
                    fprintf(stderr, "henge: Wayland output %ux%u\n", mode >> 16, mode & 0xffff);
                }
            }
        });
        return;
    }
    if (off == HM_SURFACE_ENABLE) {
        d->acceptsSurfaces = value == HM_MAGIC;
        return;
    }
    if (off >= HM_SURFACE_REG && off <= HM_SURFACE_READ) {
        unsigned slot = (unsigned)(off - HM_SURFACE_REG) / 4;
        uint32_t bytes = import_texture(d, (uint32_t)value, slot);
        if (slot == HM_SLOTS) d->readback = bytes;
        else d->cached[slot] = bytes;
        return;
    }
    if (off >= HM_SLOT_REG + 4 * HM_SLOTS) return;
    int slot = off ? (int)((off - HM_SLOT_REG) / 4) : -1;
    size_t length = (uint32_t)value & ~HM_PRESENT;
    if (slot >= 0) {
        if (!length || (length & 3) || length > HM_SLOT_BYTES || (value & HM_PRESENT)) return;
    } else if (length < sizeof(struct hm_packet) || length > HM_CAPACITY) return;
    @autoreleasepool {
        /* No Metal work ever keeps a guest pointer. Bound the outstanding
           copies even if the display is blocked or offscreen. */
        if (dispatch_semaphore_wait(d->slots, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC))) {
            d->failed = true;
            return;
        }
        const uint8_t *start = d->upload + (slot >= 0 ? sizeof(struct hm_packet) : 0);
        id<MTLBuffer> data = [d->device newBufferWithBytes:start length:length options:MTLResourceStorageModeShared];
        if (!data || (slot < 0 && !valid_packet(data.contents, length, d->cached, d->mode))) {
            if (!data) d->failed = true;
            dispatch_semaphore_signal(d->slots);
            return;
        }
        if (slot >= 0) d->cached[slot] = (uint32_t)length;
        uint32_t count = slot >= 0 ? 0 : ((const struct hm_packet *)data.contents)->count;
        dispatch_async(d->work, ^{
            @autoreleasepool { [d render:data count:count present:(value & HM_PRESENT) != 0 slot:slot]; }
        });
    }
}

int hv_wayland_active(HvWayland *display) {
    HengeWaylandDisplay *d = (__bridge HengeWaylandDisplay *)display;
    return d && d->active && !d->failed;
}

void hv_wayland_set_layer(HvWayland *display, void *layer) {
    HengeWaylandDisplay *d = (__bridge HengeWaylandDisplay *)display;
    if (!d) return;
    CAMetalLayer *target = (__bridge CAMetalLayer *)layer;
    if (target == d.layer) return;
    d.layer = target;
    if (target) dispatch_async(d->work, ^{
        @autoreleasepool {
            if (!d->active || !d->initialized || d.layer != target) return;
            id<MTLCommandBuffer> cb = [d->queue commandBuffer];
            [d present:cb];
            [cb commit];
        }
    });
}

void hv_wayland_drain(HvWayland *display) {
    HengeWaylandDisplay *d = (__bridge HengeWaylandDisplay *)display;
    if (!d) return;
    dispatch_sync(d->work, ^{
        @autoreleasepool {
            id<MTLCommandBuffer> cb = [d->queue commandBuffer];
            [cb commit];
            [cb waitUntilCompleted];
        }
    });
}

/* Explicit captures only. A host snapshot is all-or-nothing. The Wayland
   screencopy path can read a larger desktop one bounded strip at a time. */
static uint32_t snapshot_rows(HengeWaylandDisplay *d, uint8_t *bgra, size_t bytes, uint32_t y,
                              bool partial, uint32_t *width, uint32_t *height) {
    if (!d || !bgra) return 0;
    __block uint32_t result = 0;
    dispatch_sync(d->work, ^{
        @autoreleasepool {
            if (!d->active || d->failed || !d->initialized) return;
            NSUInteger w = d->desktop.width, h = d->desktop.height;
            if (y >= h) return;
            size_t rows = MIN(h - y, bytes / (4 * w));
            if (!rows || (!partial && rows != h)) return;
            id<MTLCommandBuffer> cb = [d->queue commandBuffer];
            [cb commit];
            [cb waitUntilCompleted];
            if (cb.status != MTLCommandBufferStatusCompleted) return;
            [d->desktop getBytes:bgra bytesPerRow:4 * w fromRegion:MTLRegionMake2D(0, y, w, rows)
                    mipmapLevel:0];
            if (width) *width = (uint32_t)w;
            if (height) *height = (uint32_t)h;
            result = (uint32_t)rows;
        }
    });
    return result;
}

int hv_wayland_snapshot(HvWayland *display, uint8_t *bgra, size_t bytes, uint32_t *width, uint32_t *height) {
    HengeWaylandDisplay *d = (__bridge HengeWaylandDisplay *)display;
    return snapshot_rows(d, bgra, bytes, 0, false, width, height) ? 0 : -1;
}

void hv_wayland_destroy(HvWayland *display) {
    if (!display) return;
    HengeWaylandDisplay *d = (__bridge_transfer HengeWaylandDisplay *)display;
    d->closing = true;
    d.layer = nil;
    hv_wayland_drain(display);
    fprintf(stderr, "henge: Wayland Metal %llu frames, %llu rectangles, %llu bytes uploaded\n",
            d->frames, d->rectangles, d->bytes);
    if (d->imports) fprintf(stderr, "henge: %llu direct Wayland texture imports (%llu bytes on GPU)\n",
                            d->imports, d->importedBytes);
}
