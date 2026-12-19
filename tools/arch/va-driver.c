/* Henge's VA-API bridge for Arch Linux ARM. Applications use ordinary
   libva surfaces. Decoded pictures stay on the host until a CPU client
   actually asks for the pixels. No guest daemon or polling thread. */
#define _GNU_SOURCE
#include <va/va_backend.h>
#include <va/va_backend_vpp.h>
#include <va/va_enc_h264.h>
#include <va/va_enc_hevc.h>
#include <va/va_dec_hevc.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <unistd.h>
#include "video-wire.h"

#define OK VA_STATUS_SUCCESS
#define INVALID VA_STATUS_ERROR_INVALID_PARAMETER
#define NOMEM VA_STATUS_ERROR_ALLOCATION_FAILED
#define UNSUPPORTED VA_STATUS_ERROR_UNIMPLEMENTED
#define LEN(a) (sizeof(a) / sizeof((a)[0]))
#define GET(a,id) ((id) && (id) <= LEN(a) ? &(a)[(id) - 1] : NULL)
#define FREE_SLOT(a,field,i) for (unsigned i = 0; i < LEN(a); ++i) if (!(a)[i].field)

typedef struct {
    unsigned mode;
    VAProfile profile;
    VAEntrypoint entry;
} Config;

typedef struct {
    unsigned users;
    uint8_t bytes[];
} Pixels;

typedef struct {
    unsigned width, height;
    Pixels *pixels;
    uint64_t host, owner;
} Surface;

typedef struct {
    VABufferType type;
    unsigned size, elements, capacity;
    uint8_t *data;
    VACodedBufferSegment coded;
    Pixels *pixels;
    VAImage image;
} Buffer;

typedef struct {
    Config config;
    uint64_t session;
    unsigned width, height, fps_num, fps_den, bitrate, quality;
    VASurfaceID target;
    VABufferID params[512];
    unsigned count;
    uint8_t *packet;
    int configured;
    unsigned outstanding;
    int closed;
} Context;

typedef struct {
    int fd;
    pthread_mutex_t lock;
    volatile uint32_t *regs;
    struct hvv_message *exchange;
    uint32_t caps;
    Config configs[32];
    Context contexts[HVV_MAX_SESSIONS];
    Surface surfaces[128];
    Buffer buffers[1024];
} Driver;

static void unlock(Driver **driver) { pthread_mutex_unlock(&(*driver)->lock); }
#define LOCK(ctx) Driver *d __attribute__((cleanup(unlock))) = (ctx)->pDriverData; pthread_mutex_lock(&d->lock)

/* The mutex covers threads within this display. An advisory device lock
   covers independent libva displays and processes across the entire copy. */
static int request(Driver *d, struct hvv_message *m, const void *input, void *output, size_t limit) {
    if (m->bytes > HVV_CAPACITY - sizeof *m || (m->bytes && !input)) return -1;
    while (flock(d->fd, LOCK_EX)) if (errno != EINTR) return -1;
    m->version = HVV_MAGIC;
    m->status = UINT32_MAX;
    memcpy(d->exchange, m, sizeof *m);
    if (m->bytes) memcpy(d->exchange->data, input, m->bytes);
    atomic_thread_fence(memory_order_seq_cst);
    d->regs[0] = HVV_MAGIC;
    atomic_thread_fence(memory_order_seq_cst);
    memcpy(m, d->exchange, sizeof *m);
    int status = (int32_t)m->status;
    if (!status && output) {
        if (!m->bytes || m->bytes > limit || m->bytes > HVV_CAPACITY - sizeof *m) status = -1;
        else memcpy(output, d->exchange->data, m->bytes);
    }
    flock(d->fd, LOCK_UN);
    if (status && getenv("HENGE_VA_DEBUG"))
        fprintf(stderr, "Henge VA-API operation %u failed (%d)\n", m->operation, status);
    return status;
}

static const VAProfile profiles[] = {
    VAProfileH264ConstrainedBaseline, VAProfileH264Main, VAProfileH264High, VAProfileHEVCMain, VAProfileNone
};

static unsigned mode_for(Driver *d, VAProfile p, VAEntrypoint e) {
    if (p == VAProfileNone && e == VAEntrypointVideoProc) return d->caps & HVV_VPP;
    if (p != VAProfileHEVCMain && p != VAProfileH264ConstrainedBaseline &&
        p != VAProfileH264Main && p != VAProfileH264High) return 0;
    int hevc = p == VAProfileHEVCMain;
    if (e == VAEntrypointEncSlice) return d->caps & (hevc ? HVV_ENC_HEVC : HVV_ENC_AVC);
    if (e == VAEntrypointVLD) return d->caps & (hevc ? HVV_DEC_HEVC : HVV_DEC_AVC);
    return 0;
}

static VAStatus query_profiles(VADriverContextP ctx, VAProfile *out, int *n) {
    Driver *d = ctx->pDriverData;
    *n = 0;
    for (unsigned i = 0; i < LEN(profiles); ++i)
        if (mode_for(d, profiles[i], VAEntrypointEncSlice) || mode_for(d, profiles[i], VAEntrypointVLD) ||
            mode_for(d, profiles[i], VAEntrypointVideoProc))
            out[(*n)++] = profiles[i];
    return OK;
}

static VAStatus query_entries(VADriverContextP ctx, VAProfile p, VAEntrypoint *out, int *n) {
    Driver *d = ctx->pDriverData;
    *n = 0;
    if (mode_for(d, p, VAEntrypointVLD)) out[(*n)++] = VAEntrypointVLD;
    if (mode_for(d, p, VAEntrypointEncSlice)) out[(*n)++] = VAEntrypointEncSlice;
    if (mode_for(d, p, VAEntrypointVideoProc)) out[(*n)++] = VAEntrypointVideoProc;
    return *n ? OK : VA_STATUS_ERROR_UNSUPPORTED_PROFILE;
}

static unsigned attribute(VAConfigAttribType type, VAEntrypoint entry) {
    switch (type) {
    case VAConfigAttribRTFormat: return VA_RT_FORMAT_YUV420;
    case VAConfigAttribMaxPictureWidth: return HVV_MAX_WIDTH;
    case VAConfigAttribMaxPictureHeight: return HVV_MAX_HEIGHT;
    default: break;
    }
    if (entry == VAEntrypointVLD) {
        return type == VAConfigAttribDecSliceMode ? VA_DEC_SLICE_MODE_NORMAL : VA_ATTRIB_NOT_SUPPORTED;
    }
    if (entry != VAEntrypointEncSlice) return VA_ATTRIB_NOT_SUPPORTED;
    switch (type) {
    case VAConfigAttribRateControl: return VA_RC_CQP | VA_RC_VBR;
    case VAConfigAttribEncPackedHeaders: return VA_ENC_PACKED_HEADER_NONE;
    case VAConfigAttribEncMaxRefFrames: return 1;
    case VAConfigAttribPredictionDirection: return VA_PREDICTION_DIRECTION_PREVIOUS;
    case VAConfigAttribEncMaxSlices: return 1;
    case VAConfigAttribEncSliceStructure: return VA_ENC_SLICE_STRUCTURE_EQUAL_ROWS;
    case VAConfigAttribEncHEVCBlockSizes:
        /* Minimum coding blocks of 8 pixels keep common source sizes
           such as 1920x1080 separate from their padded decode surface. */
        return (VAConfigAttribValEncHEVCBlockSizes){.bits = {
            .log2_max_coding_tree_block_size_minus3 = 3,
            .log2_min_coding_tree_block_size_minus3 = 1,
            .log2_max_luma_transform_block_size_minus2 = 3,
            .max_max_transform_hierarchy_depth_inter = 3,
            .max_max_transform_hierarchy_depth_intra = 3
        }}.value;
    default: return VA_ATTRIB_NOT_SUPPORTED;
    }
}

static VAStatus get_attrs(VADriverContextP ctx, VAProfile p, VAEntrypoint e, VAConfigAttrib *list, int n) {
    if (!mode_for(ctx->pDriverData, p, e)) return VA_STATUS_ERROR_UNSUPPORTED_ENTRYPOINT;
    for (int i = 0; i < n; ++i) list[i].value = attribute(list[i].type, e);
    return OK;
}

static VAStatus create_config(VADriverContextP ctx, VAProfile p, VAEntrypoint e, VAConfigAttrib *list, int n, VAConfigID *id) {
    LOCK(ctx);
    unsigned mode = mode_for(d, p, e);
    if (!mode) return VA_STATUS_ERROR_UNSUPPORTED_ENTRYPOINT;
    for (int i = 0; i < n; ++i) {
        unsigned supported = attribute(list[i].type, e);
        if (supported == VA_ATTRIB_NOT_SUPPORTED || (list[i].value & ~supported)) return VA_STATUS_ERROR_ATTR_NOT_SUPPORTED;
    }
    FREE_SLOT(d->configs, mode, i) {
        d->configs[i] = (Config){mode, p, e};
        *id = i + 1;
        return OK;
    }
    return NOMEM;
}

static VAStatus destroy_config(VADriverContextP ctx, VAConfigID id) {
    LOCK(ctx);
    Config *c = GET(d->configs, id);
    if (!c || !c->mode) return VA_STATUS_ERROR_INVALID_CONFIG;
    *c = (Config){0};
    return OK;
}

static VAStatus query_config(VADriverContextP ctx, VAConfigID id, VAProfile *p, VAEntrypoint *e, VAConfigAttrib *out, int *n) {
    LOCK(ctx);
    Config *c = GET(d->configs, id);
    if (!c || !c->mode) return VA_STATUS_ERROR_INVALID_CONFIG;
    *p = c->profile;
    *e = c->entry;
    *n = 0;
    for (int i = 0; i < VAConfigAttribTypeMax; ++i) {
        unsigned value = attribute(i, *e);
        if (value != VA_ATTRIB_NOT_SUPPORTED) out[(*n)++] = (VAConfigAttrib){i, value};
    }
    return OK;
}

static VAStatus surface_attributes(VADriverContextP ctx, VAConfigID id, VASurfaceAttrib *out, unsigned *n) {
    LOCK(ctx);
    Config *c = GET(d->configs, id);
    if (!c || !c->mode) return VA_STATUS_ERROR_INVALID_CONFIG;
    static const struct { VASurfaceAttribType type; int value, can_set; } attrs[] = {
        {VASurfaceAttribPixelFormat, VA_FOURCC_NV12, 1},
        {VASurfaceAttribMemoryType, VA_SURFACE_ATTRIB_MEM_TYPE_VA, 1},
        {VASurfaceAttribMinWidth, 16, 0}, {VASurfaceAttribMinHeight, 16, 0},
        {VASurfaceAttribMaxWidth, HVV_MAX_WIDTH, 0}, {VASurfaceAttribMaxHeight, HVV_MAX_HEIGHT, 0}
    };
    unsigned capacity = *n;
    *n = LEN(attrs);
    if (!out) return OK;
    if (capacity < *n) return VA_STATUS_ERROR_MAX_NUM_EXCEEDED;
    for (unsigned i = 0; i < *n; ++i) {
        out[i] = (VASurfaceAttrib){.type = attrs[i].type,
            .flags = VA_SURFACE_ATTRIB_GETTABLE | (attrs[i].can_set ? VA_SURFACE_ATTRIB_SETTABLE : 0),
            .value = {.type = VAGenericValueTypeInteger, .value.i = attrs[i].value}};
    }
    return OK;
}

static VAStatus create_surfaces(VADriverContextP ctx, unsigned format, unsigned w, unsigned h, VASurfaceID *ids,
                                unsigned count, VASurfaceAttrib *attrs, unsigned n) {
    LOCK(ctx);
    if (format != VA_RT_FORMAT_YUV420) return VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT;
    if (!hvv_dimensions(w,h)) return VA_STATUS_ERROR_RESOLUTION_NOT_SUPPORTED;
    for (unsigned i = 0; i < n; ++i) {
        if (attrs[i].type == VASurfaceAttribPixelFormat && attrs[i].value.value.i != VA_FOURCC_NV12)
            return VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT;
        if (attrs[i].type == VASurfaceAttribMemoryType && attrs[i].value.value.i != VA_SURFACE_ATTRIB_MEM_TYPE_VA)
            return VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE;
    }
    unsigned made = 0;
    FREE_SLOT(d->surfaces, width, i) {
        if (made == count) break;
        d->surfaces[i] = (Surface){.width = w, .height = h};
        ids[made++] = i + 1;
    }
    if (made == count) return OK;
    while (made) d->surfaces[ids[--made] - 1].width = 0;
    return NOMEM;
}

static VAStatus create_basic(VADriverContextP ctx, int w, int h, int fmt, int n, VASurfaceID *ids) {
    return n > 0 ? create_surfaces(ctx, fmt, w, h, ids, n, NULL, 0) : INVALID;
}

static void close_context(Driver *d, Context *c);

static void release_host(Driver *d, Surface *s) {
    if (!s->host) return;
    struct hvv_message msg = {.operation = HVV_RELEASE, .surface = s->host};
    request(d, &msg, NULL, NULL, 0);
    for (unsigned i = 0; i < LEN(d->contexts); ++i) {
        Context *c = &d->contexts[i];
        if (c->session == s->owner && c->outstanding) {
            if (!--c->outstanding && c->closed) close_context(d, c);
            break;
        }
    }
    s->host = s->owner = 0;
}

static Pixels *alloc_pixels(unsigned w, unsigned h) {
    Pixels *p = calloc(1, sizeof *p + w * h * 3 / 2);
    if (p) p->users = 1;
    return p;
}

static void release_pixels(Pixels *p) {
    if (p && !--p->users) free(p);
}

static VAStatus pixels(Driver *d, Surface *s) {
    if (!s->pixels) s->pixels = alloc_pixels(s->width, s->height);
    if (!s->pixels) return NOMEM;
    if (s->host) {
        struct hvv_message msg = {.operation = HVV_DOWNLOAD, .surface = s->host, .width = s->width, .height = s->height};
        if (request(d, &msg, NULL, s->pixels->bytes, s->width * s->height * 3 / 2))
            return VA_STATUS_ERROR_OPERATION_FAILED;
        release_host(d, s);
    }
    return OK;
}

static VAStatus destroy_surfaces(VADriverContextP ctx, VASurfaceID *ids, int n) {
    LOCK(ctx);
    for (int i = 0; i < n; ++i) {
        Surface *s = GET(d->surfaces, ids[i]);
        if (!s || !s->width) return VA_STATUS_ERROR_INVALID_SURFACE;
        release_host(d, s);
        release_pixels(s->pixels);
        *s = (Surface){0};
    }
    return OK;
}

/* Distinct from the short command lock. Each live context holds a byte
   lock on the device until the last surface is released. Linux releases
   it automatically when a process exits, including a forced exit. */
static int lease(Driver *d, unsigned slot, short type) {
    struct flock range = {.l_type = type, .l_whence = SEEK_SET, .l_start = slot, .l_len = 1};
    return fcntl(d->fd, F_OFD_SETLK, &range);
}

static VAStatus create_context(VADriverContextP ctx, VAConfigID id, int w, int h, int flags,
                               VASurfaceID *targets, int count, VAContextID *out) {
    (void)flags; (void)targets; (void)count;
    LOCK(ctx);
    Config *cfg = GET(d->configs, id);
    if (!cfg || !cfg->mode) return VA_STATUS_ERROR_INVALID_CONFIG;
    if (!hvv_dimensions(w,h)) return VA_STATUS_ERROR_RESOLUTION_NOT_SUPPORTED;
    FREE_SLOT(d->contexts, session, i) {
        if (lease(d, i, F_WRLCK)) continue;
        struct hvv_message msg = {.operation = HVV_OPEN, .mode = cfg->mode, .params = {i + 1}};
        if (request(d, &msg, NULL, NULL, 0)) {
            lease(d, i, F_UNLCK);
            return VA_STATUS_ERROR_OPERATION_FAILED;
        }
        d->contexts[i] = (Context){.config = *cfg, .session = msg.session, .width = w, .height = h,
                                    .fps_num = 30, .fps_den = 1};
        *out = i + 1;
        return OK;
    }
    return NOMEM;
}

static void close_context(Driver *d, Context *c) {
    if (c->session) {
        struct hvv_message msg = {.operation = HVV_CLOSE, .session = c->session};
        request(d, &msg, NULL, NULL, 0);
        lease(d, c - d->contexts, F_UNLCK);
    }
    free(c->packet);
    *c = (Context){0};
}

static VAStatus destroy_context(VADriverContextP ctx, VAContextID id) {
    LOCK(ctx);
    Context *c = GET(d->contexts, id);
    if (!c || !c->session) return VA_STATUS_ERROR_INVALID_CONTEXT;
    /* A client can drain its final frames after destroying the decoder.
       Keep the VideoToolbox references until the surfaces are released. */
    if (c->outstanding) {
        c->closed = 1;
        free(c->packet);
        c->packet = NULL;
    } else close_context(d, c);
    return OK;
}

static void free_buffer(Buffer *b) {
    if (b->pixels) release_pixels(b->pixels);
    else free(b->data);
    *b = (Buffer){0};
}

static VAStatus create_buffer(VADriverContextP ctx, VAContextID id, VABufferType type, unsigned size,
                              unsigned count, void *data, VABufferID *out) {
    LOCK(ctx);
    Context *c = GET(d->contexts, id);
    if (!c || !c->session) return VA_STATUS_ERROR_INVALID_CONTEXT;
    if (!size || !count || count > (64u << 20) / size) return INVALID;
    FREE_SLOT(d->buffers, data, i) {
        Buffer *b = &d->buffers[i];
        unsigned capacity = size * count;
        if (type == VAEncCodedBufferType && capacity > HVV_MAX_CODED) capacity = HVV_MAX_CODED;
        uint8_t *p = calloc(1, capacity);
        if (!p) return NOMEM;
        if (data) memcpy(p, data, capacity);
        *b = (Buffer){.type = type, .size = size, .elements = count, .capacity = capacity, .data = p};
        *out = i + 1;
        return OK;
    }
    return NOMEM;
}

static VAStatus set_elements(VADriverContextP ctx, VABufferID id, unsigned count) {
    LOCK(ctx);
    Buffer *b = GET(d->buffers, id);
    if (!b || !b->data || !b->size) return VA_STATUS_ERROR_INVALID_BUFFER;
    if (count > b->capacity / b->size) return INVALID;
    b->elements = count;
    return OK;
}

static VAStatus map_buffer(VADriverContextP ctx, VABufferID id, void **out) {
    LOCK(ctx);
    Buffer *b = GET(d->buffers, id);
    if (!b || !b->data) return VA_STATUS_ERROR_INVALID_BUFFER;
    *out = b->type == VAEncCodedBufferType ? (void *)&b->coded : b->data;
    return OK;
}

static VAStatus unmap_buffer(VADriverContextP ctx, VABufferID id) {
    LOCK(ctx);
    Buffer *b = GET(d->buffers, id);
    return b && b->data ? OK : VA_STATUS_ERROR_INVALID_BUFFER;
}

static VAStatus destroy_buffer(VADriverContextP ctx, VABufferID id) {
    LOCK(ctx);
    Buffer *b = GET(d->buffers, id);
    if (!b || !b->data) return VA_STATUS_ERROR_INVALID_BUFFER;
    free_buffer(b);
    return OK;
}

static VAStatus sync_buffer(VADriverContextP ctx, VABufferID id, uint64_t timeout) {
    (void)timeout;
    return unmap_buffer(ctx, id);
}

static VAStatus sync_surface(VADriverContextP ctx, VASurfaceID id) {
    LOCK(ctx);
    Surface *s = GET(d->surfaces, id);
    return s && s->width ? OK : VA_STATUS_ERROR_INVALID_SURFACE;
}

static VAStatus surface_status(VADriverContextP ctx, VASurfaceID id, VASurfaceStatus *status) {
    *status = VASurfaceReady;
    return sync_surface(ctx, id);
}

static const VAImageFormat nv12 = {.fourcc = VA_FOURCC_NV12, .byte_order = VA_LSB_FIRST, .bits_per_pixel = 12};

static VAStatus image_formats(VADriverContextP ctx, VAImageFormat *formats, int *n) {
    (void)ctx;
    *n = 1;
    formats[0] = nv12;
    return OK;
}

static VAStatus new_image(Driver *d, unsigned w, unsigned h, Pixels *p, VAImage *out) {
    FREE_SLOT(d->buffers, data, i) {
        if (p) ++p->users;
        else p = alloc_pixels(w, h);
        if (!p) return NOMEM;
        unsigned n = w * h * 3 / 2;
        *out = (VAImage){.image_id = i + 1, .buf = i + 1, .width = w, .height = h, .format = nv12,
            .data_size = n, .num_planes = 2, .pitches = {w, w}, .offsets = {0, w * h}};
        d->buffers[i] = (Buffer){.type = VAImageBufferType, .size = n, .elements = 1, .capacity = n,
                                 .data = p->bytes, .pixels = p, .image = *out};
        return OK;
    }
    return NOMEM;
}

static VAStatus create_image(VADriverContextP ctx, VAImageFormat *fmt, int w, int h, VAImage *out) {
    LOCK(ctx);
    if (!hvv_dimensions(w,h) || fmt->fourcc != VA_FOURCC_NV12) return VA_STATUS_ERROR_INVALID_IMAGE_FORMAT;
    return new_image(d, w, h, NULL, out);
}

static VAStatus derive_image(VADriverContextP ctx, VASurfaceID id, VAImage *out) {
    LOCK(ctx);
    Surface *s = GET(d->surfaces, id);
    if (!s || !s->width) return VA_STATUS_ERROR_INVALID_SURFACE;
    VAStatus rc = pixels(d, s);
    return rc ? rc : new_image(d, s->width, s->height, s->pixels, out);
}

static VAStatus copy_image(Driver *d, VASurfaceID id, VAImageID image, int sx, int sy, int dx, int dy,
                           unsigned w, unsigned h, int upload) {
    Surface *s = GET(d->surfaces, id);
    Buffer *b = GET(d->buffers, image);
    if (!s || !s->width) return VA_STATUS_ERROR_INVALID_SURFACE;
    if (!b || !b->pixels) return VA_STATUS_ERROR_INVALID_IMAGE;
    if (sx < 0 || sy < 0 || dx < 0 || dy < 0 || ((sx | sy | dx | dy | w | h) & 1) ||
        w > s->width || h > s->height || w > b->image.width || h > b->image.height ||
        (unsigned)sx > s->width - w || (unsigned)sy > s->height - h ||
        (unsigned)dx > b->image.width - w || (unsigned)dy > b->image.height - h) return INVALID;
    if (upload && w == s->width && h == s->height) release_host(d, s);
    VAStatus rc = pixels(d, s);
    if (rc) return rc;
    for (unsigned p = 0; p < 2; ++p) {
        uint8_t *a = s->pixels->bytes + ((p ? s->height : 0) + (sy >> p)) * s->width + sx;
        uint8_t *t = b->data + b->image.offsets[p] + (dy >> p) * b->image.width + dx;
        for (unsigned y = 0; y < (h >> p); ++y, a += s->width, t += b->image.width)
            if (upload) memmove(a, t, w); else memmove(t, a, w);
    }
    return OK;
}

static VAStatus get_image(VADriverContextP ctx, VASurfaceID id, int x, int y, unsigned w, unsigned h, VAImageID image) {
    LOCK(ctx);
    return copy_image(d, id, image, x, y, 0, 0, w, h, 0);
}

static VAStatus put_image(VADriverContextP ctx, VASurfaceID id, VAImageID image, int sx, int sy, unsigned sw,
                          unsigned sh, int dx, int dy, unsigned dw, unsigned dh) {
    LOCK(ctx);
    if (sw != dw || sh != dh) return UNSUPPORTED;
    return copy_image(d, id, image, dx, dy, sx, sy, dw, dh, 1);
}

static VAStatus begin_picture(VADriverContextP ctx, VAContextID id, VASurfaceID target) {
    LOCK(ctx);
    Context *c = GET(d->contexts, id);
    if (!c || !c->session) return VA_STATUS_ERROR_INVALID_CONTEXT;
    Surface *s = GET(d->surfaces, target);
    if (!s || !s->width) return VA_STATUS_ERROR_INVALID_SURFACE;
    c->target = target;
    c->count = 0;
    return OK;
}

static VAStatus render_picture(VADriverContextP ctx, VAContextID id, VABufferID *ids, int n) {
    LOCK(ctx);
    Context *c = GET(d->contexts, id);
    if (!c || !c->session) return VA_STATUS_ERROR_INVALID_CONTEXT;
    if (n < 0 || (unsigned)n > LEN(c->params) - c->count) return INVALID;
    for (int i = 0; i < n; ++i) {
        Buffer *b = GET(d->buffers, ids[i]);
        if (!b || !b->data) return VA_STATUS_ERROR_INVALID_BUFFER;
        c->params[c->count++] = ids[i];
    }
    return OK;
}

static Buffer *parameter(Driver *d, Context *c, VABufferType type, unsigned minimum) {
    for (unsigned i = 0; i < c->count; ++i) {
        Buffer *b = &d->buffers[c->params[i] - 1];
        if (b->type == type && b->data && b->capacity >= minimum) return b;
    }
    return NULL;
}

static void set_rate(Context *c, unsigned num, unsigned den) {
    if (num && den && den <= 1000000 && num <= HVV_MAX_FPS * den) {
        c->fps_num = num;
        c->fps_den = den;
    }
}

static VAStatus encode_picture(Driver *d, Context *c, Surface *s) {
    int hevc = c->config.mode == HVV_ENC_HEVC;
    Buffer *pb = parameter(d, c, VAEncPictureParameterBufferType,
                           hevc ? sizeof(VAEncPictureParameterBufferHEVC) : sizeof(VAEncPictureParameterBufferH264));
    if (!pb) return INVALID;
    Buffer *seq = parameter(d, c, VAEncSequenceParameterBufferType,
                            hevc ? sizeof(VAEncSequenceParameterBufferHEVC) : sizeof(VAEncSequenceParameterBufferH264));
    unsigned flags = 0, qp, coded;
    if (hevc) {
        VAEncPictureParameterBufferHEVC *pic = (void *)pb->data;
        coded = pic->coded_buf;
        qp = pic->pic_init_qp;
        if (pic->pic_fields.bits.idr_pic_flag) flags |= HVV_KEY;
        if (seq) {
            VAEncSequenceParameterBufferHEVC *p = (void *)seq->data;
            c->width = p->pic_width_in_luma_samples;
            c->height = p->pic_height_in_luma_samples;
            c->bitrate = p->bits_per_second;
            set_rate(c, p->vui_time_scale, p->vui_num_units_in_tick);
        }
    } else {
        VAEncPictureParameterBufferH264 *pic = (void *)pb->data;
        coded = pic->coded_buf;
        qp = pic->pic_init_qp;
        if (pic->pic_fields.bits.idr_pic_flag) flags |= HVV_KEY;
        if (c->config.profile == VAProfileH264ConstrainedBaseline) flags |= HVV_BASELINE;
        if (c->config.profile == VAProfileH264Main) flags |= HVV_MAIN;
        if (seq) {
            VAEncSequenceParameterBufferH264 *p = (void *)seq->data;
            c->width = p->picture_width_in_mbs * 16;
            c->height = p->picture_height_in_mbs * 16;
            if (p->frame_cropping_flag) {
                if (p->frame_crop_left_offset || p->frame_crop_top_offset ||
                    p->frame_crop_right_offset >= c->width / 2 || p->frame_crop_bottom_offset >= c->height / 2) return INVALID;
                c->width -= 2 * p->frame_crop_right_offset;
                c->height -= 2 * p->frame_crop_bottom_offset;
            }
            c->bitrate = p->bits_per_second;
            set_rate(c, p->time_scale, 2 * p->num_units_in_tick);
        }
    }
    Buffer *out = GET(d->buffers, coded);
    if (!out || !out->data || out->type != VAEncCodedBufferType) return VA_STATUS_ERROR_INVALID_BUFFER;
    for (unsigned i = 0; i < c->count; ++i) {
        Buffer *b = &d->buffers[c->params[i] - 1];
        if (b->type != VAEncMiscParameterBufferType || b->capacity < sizeof(VAEncMiscParameterBuffer)) continue;
        VAEncMiscParameterBuffer *m = (void *)b->data;
        size_t bytes = b->capacity - sizeof *m;
        if (m->type == VAEncMiscParameterTypeFrameRate && bytes >= sizeof(VAEncMiscParameterFrameRate)) {
            unsigned rate = ((VAEncMiscParameterFrameRate *)m->data)->framerate;
            set_rate(c, rate & 65535, (rate >> 16) ? rate >> 16 : 1);
        } else if (m->type == VAEncMiscParameterTypeRateControl && bytes >= sizeof(VAEncMiscParameterRateControl)) {
            VAEncMiscParameterRateControl *rc = (void *)m->data;
            if (rc->bits_per_second) {
                unsigned pct = rc->target_percentage;
                c->bitrate = pct && pct < 100 ? (uint64_t)rc->bits_per_second * pct / 100 : rc->bits_per_second;
            }
        }
    }
    /* VA may round coded dimensions up to macroblocks, while the
       uploader's original NV12 surface retains the intended dimensions. */
    unsigned w = s->width < c->width ? s->width : c->width;
    unsigned h = s->height < c->height ? s->height : c->height;
    if (!hvv_dimensions(w,h) || !((s->pixels && s->pixels->users) || s->host)) return INVALID;
    if (w >= 1280 || h >= 720) flags |= HVV_BT709;
    struct hvv_message msg = {
        .operation = HVV_ENCODE, .session = c->session, .surface = s->host,
        .width = w, .height = h, .flags = flags, .fps_num = c->fps_num, .fps_den = c->fps_den,
        .bitrate = c->bitrate, .quality = qp && qp <= 51 ? 100 - qp * 85 / 51 : 65,
        .bytes = s->host ? 0 : w * h * 3 / 2
    };
    uint8_t *input = s->host ? NULL : s->pixels->bytes;
    uint8_t *crop = NULL;
    if (input && (s->width != w || s->height != h)) {
        crop = malloc(msg.bytes);
        if (!crop) return NOMEM;
        for (unsigned i = 0; i < h * 3 / 2; ++i)
            memcpy(crop + i * w, input + (i < h ? i : i + s->height - h) * s->width, w);
        input = crop;
    }
    int rc = request(d, &msg, input, out->data, out->capacity);
    free(crop);
    if (rc) return VA_STATUS_ERROR_ENCODING_ERROR;
    out->coded = (VACodedBufferSegment){.size = msg.bytes, .buf = out->data};
    return OK;
}

#include "va-decode.h"
#include "va-scale.h"

static VAStatus end_picture(VADriverContextP ctx, VAContextID id) {
    LOCK(ctx);
    Context *c = GET(d->contexts, id);
    if (!c || !c->session) return VA_STATUS_ERROR_INVALID_CONTEXT;
    Surface *s = GET(d->surfaces, c->target);
    if (!s || !s->width) return VA_STATUS_ERROR_INVALID_SURFACE;
    c->target = 0;
    VAStatus rc = c->config.entry == VAEntrypointEncSlice ? encode_picture(d, c, s) :
                  c->config.entry == VAEntrypointVideoProc ? scale_picture(d, c, s) : decode_picture(d, c, s);
    c->count = 0;
    return rc;
}

static VAStatus terminate(VADriverContextP ctx) {
    Driver *d = ctx->pDriverData;
    if (!d) return OK;
    for (unsigned i = 0; i < LEN(d->buffers); ++i) free_buffer(&d->buffers[i]);
    for (unsigned i = 0; i < LEN(d->surfaces); ++i) release_pixels(d->surfaces[i].pixels);
    for (unsigned i = 0; i < LEN(d->contexts); ++i) close_context(d, &d->contexts[i]);
    if (d->regs != MAP_FAILED) munmap((void *)d->regs, sysconf(_SC_PAGESIZE));
    if (d->exchange != MAP_FAILED) munmap(d->exchange, HVV_CAPACITY);
    if (d->fd >= 0) close(d->fd);
    pthread_mutex_destroy(&d->lock);
    free(d);
    ctx->pDriverData = NULL;
    return OK;
}

static VAStatus subpicture_formats(VADriverContextP ctx, VAImageFormat *formats, unsigned *flags, unsigned *n) {
    (void)ctx; (void)formats; (void)flags;
    *n = 0;
    return OK;
}

static VAStatus display_attrs(VADriverContextP ctx, VADisplayAttribute *attrs, int *n) {
    (void)ctx; (void)attrs;
    *n = 0;
    return OK;
}

/* Required libva entry points for optional features we don't advertise. */
#define REFUSE(name, ...) static VAStatus name(VADriverContextP, __VA_ARGS__) { return UNSUPPORTED; }
REFUSE(palette, VAImageID, unsigned char *)
REFUSE(subpicture, VAImageID, VASubpictureID *)
REFUSE(destroy_subpicture, VASubpictureID)
REFUSE(subpicture_image, VASubpictureID, VAImageID)
REFUSE(chromakey, VASubpictureID, unsigned, unsigned, unsigned)
REFUSE(global_alpha, VASubpictureID, float)
REFUSE(associate, VASubpictureID, VASurfaceID *, int, short, short, unsigned short, unsigned short,
       short, short, unsigned short, unsigned short, unsigned)
REFUSE(deassociate, VASubpictureID, VASurfaceID *, int)
REFUSE(unsupported_attrs, VADisplayAttribute *, int)

#define INIT_NAME_(major, minor) __vaDriverInit_##major##_##minor
#define INIT_NAME(major, minor) INIT_NAME_(major, minor)
VAStatus INIT_NAME(VA_MAJOR_VERSION, VA_MINOR_VERSION)(VADriverContextP ctx) {
    Driver *d = calloc(1, sizeof *d);
    if (!d) return NOMEM;
    ctx->pDriverData = d;
    pthread_mutex_init(&d->lock, NULL);
    d->regs = MAP_FAILED;
    d->exchange = MAP_FAILED;
    d->fd = open("/dev/henge-video", O_RDWR | O_CLOEXEC);
    if (d->fd < 0) goto fail;
    long page = sysconf(_SC_PAGESIZE);
    d->regs = mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_SHARED, d->fd, 0);
    if (d->regs == MAP_FAILED || d->regs[0] != HVV_MAGIC) goto fail;
    d->caps = d->regs[1] & (HVV_ENC_AVC | HVV_ENC_HEVC | HVV_DEC_AVC | HVV_DEC_HEVC | HVV_VPP);
    if (!ctx->vtable_vpp) d->caps &= ~HVV_VPP;
    if (!d->caps) goto fail;
    d->exchange = mmap(NULL, HVV_CAPACITY, PROT_READ | PROT_WRITE, MAP_SHARED, d->fd, page);
    if (d->exchange == MAP_FAILED) goto fail;
    ctx->version_major = VA_MAJOR_VERSION;
    ctx->version_minor = VA_MINOR_VERSION;
    ctx->max_profiles = LEN(profiles);
    ctx->max_entrypoints = 2;
    ctx->max_attributes = VAConfigAttribTypeMax;
    ctx->max_image_formats = 1;
    ctx->max_subpic_formats = 1;
    ctx->max_display_attributes = 1;
    ctx->str_vendor = "Henge VideoToolbox";
    if (ctx->vtable_vpp) *ctx->vtable_vpp = (struct VADriverVTableVPP){
        .version = VA_DRIVER_VTABLE_VPP_VERSION,
        .vaQueryVideoProcFilters = query_filters, .vaQueryVideoProcFilterCaps = filter_caps,
        .vaQueryVideoProcPipelineCaps = pipeline_caps
    };
    *ctx->vtable = (struct VADriverVTable){
        .vaTerminate = terminate, .vaQueryConfigProfiles = query_profiles,
        .vaQueryConfigEntrypoints = query_entries, .vaGetConfigAttributes = get_attrs,
        .vaCreateConfig = create_config, .vaDestroyConfig = destroy_config,
        .vaQueryConfigAttributes = query_config, .vaQuerySurfaceAttributes = surface_attributes,
        .vaCreateSurfaces = create_basic, .vaCreateSurfaces2 = create_surfaces, .vaDestroySurfaces = destroy_surfaces,
        .vaCreateContext = create_context, .vaDestroyContext = destroy_context,
        .vaCreateBuffer = create_buffer, .vaBufferSetNumElements = set_elements,
        .vaMapBuffer = map_buffer, .vaUnmapBuffer = unmap_buffer, .vaDestroyBuffer = destroy_buffer,
        .vaBeginPicture = begin_picture, .vaRenderPicture = render_picture, .vaEndPicture = end_picture,
        .vaSyncSurface = sync_surface, .vaSyncBuffer = sync_buffer, .vaQuerySurfaceStatus = surface_status,
        .vaQueryImageFormats = image_formats, .vaCreateImage = create_image, .vaDeriveImage = derive_image,
        .vaDestroyImage = destroy_buffer, .vaSetImagePalette = palette, .vaGetImage = get_image, .vaPutImage = put_image,
        .vaQuerySubpictureFormats = subpicture_formats, .vaCreateSubpicture = subpicture,
        .vaDestroySubpicture = destroy_subpicture, .vaSetSubpictureImage = subpicture_image,
        .vaSetSubpictureChromakey = chromakey, .vaSetSubpictureGlobalAlpha = global_alpha,
        .vaAssociateSubpicture = associate, .vaDeassociateSubpicture = deassociate,
        .vaQueryDisplayAttributes = display_attrs, .vaGetDisplayAttributes = unsupported_attrs,
        .vaSetDisplayAttributes = unsupported_attrs
    };
    return OK;
fail:
    terminate(ctx);
    return VA_STATUS_ERROR_OPERATION_FAILED;
}
