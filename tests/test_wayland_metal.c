/* A real off-screen render. The VM owns only the upload area. */
#include "wayland_metal.h"
#include "../tools/arch/metal-wire.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void check(uint32_t actual, uint32_t expected) {
    if (actual != expected) {
        fprintf(stderr, "Wayland pixel got %08x, expected %08x\n", actual, expected);
        abort();
    }
}

static void resize_irq(void *context, int level) {
    *(int *)context = level;
}

static void test_modes(HvWayland *gpu, struct hm_packet *packet) {
    int interrupt = 0;
    hv_wayland_set_resize_irq(gpu, resize_irq, &interrupt);
    uint32_t original = hm_mode(HM_WIDTH, HM_HEIGHT);
    assert(hv_wayland_read(gpu, HM_VIEWPORT, 4) == original);
    assert(hv_wayland_read(gpu, HM_SCALED_VIEWPORT, 4) == original);
    hv_wayland_resize(gpu, 1376, 1032, 1);
    assert(!interrupt); /* The guest hasn't armed it yet. */
    hv_wayland_write(gpu, HM_VIEWPORT, original, 4);
    assert(interrupt); /* The requested size changed before its ack. */
    hv_wayland_write(gpu, HM_VIEWPORT, hm_mode(1376, 1032), 4);
    assert(!interrupt);
    hv_wayland_resize(gpu, 1376, 1032, 1);
    hv_wayland_resize(gpu, 0, 0, 1);
    hv_wayland_resize(gpu, 2048, 2048, 2);
    hv_wayland_resize(gpu, 1210, 834, 0);
    hv_wayland_resize(gpu, 1210, 834, 3);
    assert(!interrupt);
    hv_wayland_write(gpu, HM_OUTPUT, hm_mode(4096, 4096), 4);
    hv_wayland_write(gpu, HM_OUTPUT, hm_mode(4097, 320), 4);
    hv_wayland_write(gpu, HM_OUTPUT, 0, 4);
    assert(hv_wayland_read(gpu, HM_OUTPUT, 4) == original);

    uint32_t *frame = malloc(4 * HM_MAX_PIXELS);
    assert(frame);
    const uint32_t sizes[][3] = {
        {1032, 1376, 1}, {1376, 1032, 1}, {2048, 661, 1}, {864, 1253, 1}, {1920, 1080, 1},
        {1210, 834, 1}, {1210, 834, 2}, {1376, 1032, 2}, {1032, 1376, 2}, {704, 485, 2},
        {1408, 970, 2}, {1920, 1080, 2}, {2048, 640, 2}, {2048, 640, 1}
    };
    for (size_t i = 0; i < sizeof sizes / sizeof sizes[0]; ++i) {
        uint32_t lw = sizes[i][0], lh = sizes[i][1], scale = sizes[i][2];
        uint32_t viewport = hm_mode(lw, lh) | (scale == 2 ? HM_RETINA : 0);
        uint32_t w = lw * scale, h = lh * scale, mode = hm_mode(w, h);
        size_t bytes = 4 * w * h;
        hv_wayland_resize(gpu, lw, lh, scale);
        assert(interrupt && hv_wayland_read(gpu, HM_VIEWPORT, 4) == hm_mode(lw, lh));
        assert(hv_wayland_read(gpu, HM_SCALED_VIEWPORT, 4) == viewport);
        assert(hm_view_width(viewport) == lw && hm_view_height(viewport) == lh && hm_scale(viewport) == scale);
        hv_wayland_write(gpu, HM_SCALED_VIEWPORT, viewport ^ HM_RETINA, 4);
        assert(interrupt); /* A scale-only change must survive a stale ack. */
        hv_wayland_write(gpu, HM_SCALED_VIEWPORT, viewport, 4);
        assert(!interrupt);
        hv_wayland_write(gpu, HM_OUTPUT, mode, 4);
        assert(hv_wayland_read(gpu, HM_OUTPUT, 4) == mode);
        assert(hv_wayland_snapshot(gpu, (uint8_t *)frame, bytes, NULL, NULL));
        packet->count = 1;
        uint32_t limit = hm_packet_rows(w);
        assert(limit && sizeof(*packet) + 4 * w * limit <= HM_CAPACITY);
        for (uint32_t y = 0; y < h; y += limit) {
            uint32_t rows = h - y < limit ? h - y : limit;
            packet->draws[0] = (struct hm_draw){0, y, w, rows, sizeof(*packet), HM_OPAQUE, 0, 255};
            for (uint32_t row = 0; row < rows; ++row)
                memset(packet->pixels + 4 * w * row, 1 + (y + row) % 251, 4 * w);
            uint32_t present = y + rows == h ? HM_PRESENT : 0;
            hv_wayland_write(gpu, 0, present | (sizeof(*packet) + 4 * w * rows), 4);
        }
        packet->draws[0] = (struct hm_draw){w-1, h-1, 1, 1, 0, HM_SOLID, 0xff00aaff, 255};
        hv_wayland_write(gpu, 0, HM_PRESENT | sizeof(*packet), 4);
        packet->count = 2;
        packet->draws[0].bgra = 0xffffffff;
        packet->draws[1] = packet->draws[0];
        packet->draws[1].y = h;
        hv_wayland_write(gpu, 0, HM_PRESENT | sizeof(*packet), 4);
        uint32_t width = 0, height = 0;
        assert(hv_wayland_snapshot(gpu, (uint8_t *)frame, bytes - 1, NULL, NULL));
        assert(!hv_wayland_snapshot(gpu, (uint8_t *)frame, bytes, &width, &height));
        assert(width == w && height == h);
        for (uint32_t y = 0; y < h; ++y) {
            uint32_t color = 0xff000000 | 0x010101 * (1 + y % 251);
            check(frame[w * y], color);
            check(frame[w * (y + 1) - 2], color);
        }
        check(frame[w*h - 1], 0xff00aaff);
        assert(hv_wayland_read(gpu, 4, 4) == (h <= limit));
        if (h <= limit) assert(!memcmp(frame, packet->pixels, bytes));
        for (uint32_t y = 0; y < h; y += limit) {
            hv_wayland_write(gpu, HM_CAPTURE_ROW, y, 4);
            uint32_t rows = hv_wayland_read(gpu, HM_CAPTURE_ROW, 4);
            assert(rows == (h - y < limit ? h - y : limit));
            assert(!memcmp(frame + w * y, packet->pixels, 4 * w * rows));
        }
        hv_wayland_write(gpu, HM_CAPTURE_ROW, h, 4);
        assert(!hv_wayland_read(gpu, HM_CAPTURE_ROW, 4));
        hv_wayland_write(gpu, HM_CAPTURE_ROW, UINT32_MAX, 4);
        assert(!hv_wayland_read(gpu, HM_CAPTURE_ROW, 4));
    }
    free(frame);
    hv_wayland_resize(gpu, 2048, 640, 2);
    assert(interrupt);
    hv_wayland_write(gpu, HM_VIEWPORT, hm_mode(2048, 640), 4);
    assert(!interrupt); /* A pre-HiDPI guest may acknowledge just the logical dimensions. */
    hv_wayland_write(gpu, HM_VIEWPORT, 0, 4);
    hv_wayland_resize(gpu, HM_WIDTH, HM_HEIGHT, 1);
    assert(!interrupt);
    hv_wayland_set_resize_irq(gpu, NULL, NULL);
}

int main(void) {
    struct hm_packet *packet = calloc(1, HM_CAPACITY);
    size_t bytes = HM_WIDTH * HM_HEIGHT * 4;
    uint32_t *frame = calloc(1, bytes);
    assert(packet && frame);
    HvWayland *gpu = hv_wayland_create((uint8_t *)packet);
    assert(gpu && !hv_wayland_active(gpu));
    assert(hv_wayland_read(gpu, 0, 4) == HM_MAGIC);
    assert(!hv_wayland_read(NULL, 0, 4));
    assert(!hv_wayland_read(gpu, 4, 4));
    assert(!hv_wayland_read(gpu, 0, 8));

    packet->count = 3;
    packet->draws[0] = (struct hm_draw){0, 0, HM_WIDTH, HM_HEIGHT, 0, HM_SOLID, 0xff0000ff, 255};
    packet->draws[1] = (struct hm_draw){6, 8, 2, 1, sizeof(*packet), 0, 0, 255};
    packet->draws[2] = (struct hm_draw){0, 0, 2, 1, sizeof(*packet), HM_OPAQUE | HM_SWAP_RB, 0, 255};
    uint32_t colors[] = {0x80800000, 0xff00ff00};
    memcpy(packet->pixels, colors, sizeof colors);
    uint32_t submit = HM_PRESENT | (sizeof(*packet) + sizeof colors);
    hv_wayland_write(gpu, 0, submit, 4);
    memset(packet, 0, sizeof(*packet) + sizeof colors); /* immediately reusable */
    hv_wayland_drain(gpu);
    assert(hv_wayland_active(gpu));
    assert(!hv_wayland_snapshot(gpu, (uint8_t *)frame, bytes, NULL, NULL));
    check(frame[0], 0xff000080);
    check(frame[1], 0xff00ff00);
    check(frame[8 * HM_WIDTH + 6], 0xff80007f);
    check(frame[8 * HM_WIDTH + 7], 0xff00ff00);
    check(frame[HM_WIDTH * HM_HEIGHT - 1], 0xff0000ff);

    packet->count = 1;
    packet->draws[0] = (struct hm_draw){6, 8, 1, 1, 0, HM_SOLID, 0xffffffff, 255};
    hv_wayland_write(gpu, 0, submit, 4);
    hv_wayland_drain(gpu);
    assert(!hv_wayland_snapshot(gpu, (uint8_t *)frame, bytes, NULL, NULL));
    check(frame[8 * HM_WIDTH + 6], 0xffffffff);
    check(frame[8 * HM_WIDTH + 7], 0xff00ff00);

    /* A bad command rejects the entire batch and leaves the target intact. */
    packet->draws[0].bgra = 0xff000000;
    packet->count = 2;
    packet->draws[1] = (struct hm_draw){0, 0, 3, 1, sizeof(*packet), 0, 0, 255};
    hv_wayland_write(gpu, 0, submit, 4);
    packet->draws[1].offset = UINT32_MAX;
    hv_wayland_write(gpu, 0, submit, 4);
    packet->draws[1].flags = HM_SOLID;
    packet->draws[1].x = UINT32_MAX;
    hv_wayland_write(gpu, 0, submit, 4);
    packet->count = HM_MAX_DRAWS + 1;
    hv_wayland_write(gpu, 0, submit, 4);
    hv_wayland_write(gpu, 0, HM_CAPACITY + 1u, 4);
    assert(!hv_wayland_snapshot(gpu, (uint8_t *)frame, bytes, NULL, NULL));
    check(frame[8 * HM_WIDTH + 6], 0xffffffff);
    /* A window can be drawn repeatedly while only its position changes.
       Overwriting a slot cannot change a preceding draw still on the GPU. */
    packet->count = 1;
    memcpy(packet->pixels, colors, sizeof colors);
    hv_wayland_write(gpu, HM_SLOT_REG + 4, sizeof colors, 4);
    packet->draws[0] = (struct hm_draw){60, 80, 1, 1, HM_SLOT_BYTES + 4, HM_CACHED, 2, 255};
    hv_wayland_write(gpu, 0, HM_PRESENT | sizeof(*packet), 4);
    memset(packet->pixels, 255, sizeof colors);
    hv_wayland_write(gpu, HM_SLOT_REG + 4, sizeof colors, 4);
    packet->draws[0].x = 61;
    hv_wayland_write(gpu, 0, HM_PRESENT | sizeof(*packet), 4);
    packet->draws[0].offset += 4; /* end of slot contents */
    packet->draws[0].x = 60;
    hv_wayland_write(gpu, 0, HM_PRESENT | sizeof(*packet), 4);
    assert(!hv_wayland_snapshot(gpu, (uint8_t *)frame, bytes, NULL, NULL));
    check(frame[80 * HM_WIDTH + 60], 0xff00ff00);
    check(frame[80 * HM_WIDTH + 61], 0xffffffff);
    assert(hv_wayland_read(gpu, 4, 4) == 1 && !memcmp(frame, packet->pixels, bytes));
    test_modes(gpu, packet);
    hv_wayland_write(gpu, 4, 1, 4);
    hv_wayland_drain(gpu);
    assert(!hv_wayland_active(gpu));
    hv_wayland_destroy(gpu);
    free(packet);
    free(frame);
    puts("Wayland Metal composition, live resizing, damage, snapshots and invalid packets passed");
    return 0;
}
