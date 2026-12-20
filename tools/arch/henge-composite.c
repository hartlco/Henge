/* Compiled into wlroots' Pixman backend for Henge only. The common path
   sends the visible part of each surface, in scene order, to Metal. Other
   render targets and unusual source transforms still use upstream Pixman. */
#include <stdatomic.h>
#include <string.h>
#include <wlr/util/log.h>
#include "metal-device.h"

static volatile uint32_t *hm_registers;
static struct hm_packet *hm_batch;
static uint32_t hm_used;
static uint32_t hm_width, hm_height;
static struct wlr_render_pass *hm_output;
static bool hm_capture;
static pixman_image_t *hm_scratch;
static uint64_t hm_clock;
static struct { uint64_t token, last; } hm_cache[HM_SLOTS];

void henge_begin_output(struct wlr_render_pass *pass, bool capture, uint32_t width, uint32_t height) {
    if (!hm_valid_size(width, height)) return;
    if (!hm_registers) {
        hm_registers = hm_open(&hm_batch);
        if (!hm_registers) {
            wlr_log(WLR_ERROR, "Henge Metal device unavailable");
            exit(EXIT_FAILURE);
        }
        hm_used = sizeof(*hm_batch);
        hm_batch->count = 0;
        hm_registers[HM_SURFACE_ENABLE / 4] = HM_MAGIC;
    }
    if (hm_width != width || hm_height != height) {
        uint32_t mode = hm_mode(width, height);
        hm_registers[HM_OUTPUT / 4] = mode;
        if (hm_registers[HM_OUTPUT / 4] != mode &&
                (width != HM_WIDTH || height != HM_HEIGHT)) {
            wlr_log(WLR_ERROR, "Henge Metal mode rejected: %ux%u", width, height);
            exit(EXIT_FAILURE);
        }
        hm_width = width;
        hm_height = height;
        if (hm_scratch) pixman_image_unref(hm_scratch);
        hm_scratch = NULL;
        wlr_log(WLR_INFO, "Henge Metal compositor, %ux%u", width, height);
    }
    hm_output = pass;
    hm_capture = capture;
}

static void hm_send(bool present) {
    atomic_thread_fence(memory_order_release);
    hm_registers[0] = hm_used | (present ? HM_PRESENT : 0);
    atomic_thread_fence(memory_order_seq_cst);
    if (hm_registers[0] != HM_MAGIC) exit(EXIT_FAILURE);
    hm_used = sizeof(*hm_batch);
    hm_batch->count = 0;
}

static void hm_finish(pixman_image_t *image) {
    hm_send(true);
    hm_output = NULL;
    if (!hm_capture) return;
    const uint32_t limit = hm_packet_rows(hm_width);
    for (uint32_t y = 0; y < hm_height;) {
        uint32_t rows = hm_height - y;
        if (hm_height <= limit) {
            if (!hm_registers[1]) return; /* Compatible with the original host. */
        } else {
            if (rows > limit) rows = limit;
            hm_registers[HM_CAPTURE_ROW / 4] = y;
            atomic_thread_fence(memory_order_seq_cst);
            if (hm_registers[HM_CAPTURE_ROW / 4] != rows) return;
        }
        atomic_thread_fence(memory_order_acquire);
        pixman_image_t *strip = pixman_image_create_bits_no_clear(PIXMAN_x8r8g8b8, hm_width, rows,
            (uint32_t *)hm_batch->pixels, hm_width * 4);
        if (!strip) return;
        pixman_image_composite32(PIXMAN_OP_SRC, strip, NULL, image, 0, 0, 0, 0, 0, y, hm_width, rows);
        pixman_image_unref(strip);
        y += rows;
    }
}

/* Only matching swapchain buffers have a tag in the first row's padding.
   Never assume padding exists after the last row of a client allocation. */
static struct hm_surface hm_surface_tag(pixman_image_t *image) {
    int w = pixman_image_get_width(image), h = pixman_image_get_height(image);
    if (hm_registers && w > 0 && w <= (int)HM_WIDTH && h >= 2 && h <= (int)HM_HEIGHT &&
        pixman_image_get_stride(image) == w * 4 + (int)sizeof(struct hm_surface) &&
        (pixman_image_get_format(image) == PIXMAN_x8r8g8b8 || pixman_image_get_format(image) == PIXMAN_a8r8g8b8)) {
        struct hm_surface tag;
        memcpy(&tag, pixman_image_get_data(image) + w, sizeof tag);
        if (tag.magic == HM_SURFACE_MAGIC && tag.token && !(tag.token >> 31)) return tag;
    }
    return (struct hm_surface){0};
}

/* Transformed surfaces and offscreen Pixman passes need actual pixels.
   Consume the temporary image before the next Metal upload. */
static pixman_image_t *hm_materialize(pixman_image_t *image) {
    struct hm_surface tag = hm_surface_tag(image);
    if (!tag.token) return image;
    if (hm_batch->count) hm_send(false);
    int w = pixman_image_get_width(image), h = pixman_image_get_height(image);
    hm_registers[HM_SURFACE_READ / 4] = tag.token;
    atomic_thread_fence(memory_order_seq_cst);
    if (hm_registers[HM_SURFACE_READ / 4] != (uint32_t)(w * h * 4)) return image;
    atomic_thread_fence(memory_order_acquire);
    pixman_image_t *copy = pixman_image_create_bits_no_clear(pixman_image_get_format(image), w, h,
        (uint32_t *)hm_batch->pixels, w * 4);
    return copy ? copy : image;
}

/* A fresh texture is often a new frame from a client. Only keep it after
   a second large draw, as when moving a window. The Pixman renderer locks
   the underlying buffer until texture destruction and has no in-place
   texture update method. Zero-initialized texture tokens prevent stale
   hits when the allocator reuses an address. */
static int hm_cache_slot(struct wlr_pixman_texture *texture, struct wlr_box dst,
        const pixman_region32_t *clip) {
    uint64_t now = ++hm_clock;
    pixman_image_t *image = texture->image;
    struct hm_surface tag = hm_surface_tag(image);
    if (!tag.token && !texture->henge_token) {
        texture->henge_token = now;
        return -1;
    }
    uint64_t key = tag.token ? (UINT64_C(1) << 63) | ((uint64_t)tag.token << 32) | tag.serial : texture->henge_token;
    unsigned slot = 0;
    for (unsigned i = 0; i < HM_SLOTS; i++) {
        if (hm_cache[i].token == key) {
            hm_cache[i].last = now;
            return (int)i;
        }
        if (hm_cache[i].last < hm_cache[slot].last) slot = i;
    }
    int w = pixman_image_get_width(image), h = pixman_image_get_height(image);
    if (tag.token) {
        if (hm_batch->count) hm_send(false);
        hm_registers[HM_SURFACE_REG / 4 + slot] = tag.token;
        atomic_thread_fence(memory_order_seq_cst);
        if (hm_registers[HM_SURFACE_REG / 4 + slot] != (uint32_t)(w * h * 4)) {
            hm_cache[slot].token = 0;
            return -1;
        }
        hm_cache[slot].token = key;
        hm_cache[slot].last = now;
        return (int)slot;
    }
    if (w <= 0 || h <= 0 || w > (int)HM_WIDTH || h > (int)HM_HEIGHT || w * h < 65536) return -1;
    /* A blink or a pointer update shouldn't upload an entire surface. */
    if (clip) {
        int n, area = 0;
        const pixman_box32_t *boxes = pixman_region32_rectangles(clip, &n);
        for (int i = 0; i < n; ++i) {
            struct wlr_box b = {boxes[i].x1, boxes[i].y1,
                boxes[i].x2 - boxes[i].x1, boxes[i].y2 - boxes[i].y1};
            if (wlr_box_intersection(&b, &b, &dst)) area += b.width * b.height;
        }
        if (area < w * h / 4) return -1;
    }
    if (hm_batch->count) hm_send(false);
    const uint8_t *src = (const uint8_t *)pixman_image_get_data(image);
    int stride = pixman_image_get_stride(image);
    if (stride == w * 4) memcpy(hm_batch->pixels, src, (size_t)stride * h);
    else for (int y = 0; y < h; ++y)
        memcpy(hm_batch->pixels + y * w * 4, src + (size_t)y * stride, w * 4);
    atomic_thread_fence(memory_order_release);
    hm_registers[HM_SLOT_REG / 4 + slot] = w * h * 4;
    atomic_thread_fence(memory_order_seq_cst);
    hm_cache[slot].token = texture->henge_token;
    hm_cache[slot].last = now;
    return (int)slot;
}

static uint32_t hm_channel(float value) {
    return (uint32_t)(fminf(1, fmaxf(0, value)) * 255 + 0.5f);
}

static void hm_draw_strip(int x, int y, int w, int h, uint32_t flags,
        uint32_t color, uint32_t alpha, pixman_image_t *src, int sx, int sy) {
    uint32_t bytes = src && !(flags & HM_CACHED) ? 4 * w * h : 0;
    if (hm_batch->count == HM_MAX_DRAWS || hm_used + bytes > HM_CAPACITY) hm_send(false);
    struct hm_draw *d = &hm_batch->draws[hm_batch->count++];
    *d = (struct hm_draw){x, y, w, h, hm_used, flags, color, alpha};
    if (!src) return;
    if (flags & HM_CACHED) {
        uint32_t stride = pixman_image_get_width(src);
        d->offset = color * HM_SLOT_BYTES + 4 * (sy * stride + sx);
        d->bgra = stride;
        return;
    }
    size_t pitch = pixman_image_get_stride(src);
    const uint8_t *pixels = (uint8_t *)pixman_image_get_data(src) +
        (size_t)sy * pitch + (size_t)sx * 4;
    uint8_t *target = (uint8_t *)hm_batch + hm_used;
    if (pitch == (size_t)w * 4) {
        memcpy(target, pixels, bytes);
    } else {
        for (int row = 0; row < h; row++)
            memcpy(target + row * w * 4, pixels + row * pitch, w * 4);
    }
    hm_used += bytes;
}

/* Clip before copying. Moving a pointer over a large window should cost
   only the old and new cursor rectangles. All coordinates here are pixels. */
static void hm_draw(struct wlr_box dst, const pixman_region32_t *clip, uint32_t flags,
        uint32_t color, uint32_t alpha, pixman_image_t *src, int sx, int sy) {
    pixman_region32_t region;
    pixman_region32_init_rect(&region, dst.x, dst.y, dst.width, dst.height);
    pixman_region32_intersect_rect(&region, &region, 0, 0, hm_width, hm_height);
    if (clip) pixman_region32_intersect(&region, &region, clip);
    int count;
    const pixman_box32_t *rects = pixman_region32_rectangles(&region, &count);
    for (int i = 0; i < count; ++i) {
        int x = rects[i].x1, y = rects[i].y1;
        int w = rects[i].x2 - x, h = rects[i].y2 - y;
        /* Only pixel data needs splitting. Preserve the order of the clipped
           rectangles and present once, after all strips have been sent. */
        int rows = src && !(flags & HM_CACHED) ? (int)hm_packet_rows(w) : h;
        if (rows <= 0) continue;
        for (int dy = 0; dy < h; dy += rows) {
            hm_draw_strip(x, y + dy, w, h - dy < rows ? h - dy : rows,
                flags, color, alpha, src, sx + x - dst.x, sy + y + dy - dst.y);
        }
    }
    pixman_region32_fini(&region);
}

static bool hm_texture(const struct wlr_render_texture_options *options,
        pixman_image_t *image, struct wlr_box dst, struct wlr_box src) {
    if (options->transform != WL_OUTPUT_TRANSFORM_NORMAL || src.width != dst.width ||
        src.height != dst.height || src.x < 0 || src.y < 0 ||
        src.x > pixman_image_get_width(image) - src.width ||
        src.y > pixman_image_get_height(image) - src.height || pixman_image_get_stride(image) <= 0)
        return false;
    uint32_t flags = options->blend_mode == WLR_RENDER_BLEND_MODE_NONE ? HM_COPY : 0;
    switch (pixman_image_get_format(image)) {
    case PIXMAN_a8r8g8b8: break;
    case PIXMAN_x8r8g8b8: flags |= HM_OPAQUE; break;
    case PIXMAN_a8b8g8r8: flags |= HM_SWAP_RB; break;
    case PIXMAN_x8b8g8r8: flags |= HM_OPAQUE | HM_SWAP_RB; break;
    default: return false;
    }
    struct wlr_pixman_texture *texture = wl_container_of(options->texture, texture, wlr_texture);
    int slot = hm_cache_slot(texture, dst, options->clip);
    if (slot >= 0) flags |= HM_CACHED;
    hm_draw(dst, options->clip, flags, slot < 0 ? 0 : (uint32_t)slot, hm_channel(wlr_render_texture_options_get_alpha(options)),
        image, src.x, src.y);
    return true;
}

static void hm_solid(const struct wlr_render_rect_options *options, struct wlr_box box) {
    const struct wlr_render_color *c = &options->color;
    uint32_t color = hm_channel(c->b) | hm_channel(c->g) << 8 |
        hm_channel(c->r) << 16 | hm_channel(c->a) << 24;
    uint32_t flags = HM_SOLID | (options->blend_mode == WLR_RENDER_BLEND_MODE_NONE ? HM_COPY : 0);
    hm_draw(box, options->clip, flags, color, 255, NULL, 0, 0);
}
