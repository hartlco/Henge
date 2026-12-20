/* Included in the private headless backend. The UIO file descriptor is
   readable only on a host window change, so a static desktop stays idle. */
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#include "metal-wire.h"

/* labwc creates a temporary fallback output during startup. Destroying
   that output must leave the real desktop's interrupt armed. */
static unsigned hm_listeners;

static void hm_detach(struct wlr_headless_output *output) {
    if (!output->viewport) return;
    if (--hm_listeners == 0) output->viewport[HM_VIEWPORT / 4] = 0;
    if (output->resize) wl_event_source_remove(output->resize);
    munmap((void *)output->viewport, sysconf(_SC_PAGESIZE));
    close(output->display_fd);
    output->viewport = NULL;
}

static uint32_t hm_requested(struct wlr_headless_output *output) {
    /* A host predating HiDPI returns zero for the new register. */
    uint32_t reg = HM_SCALED_VIEWPORT / 4;
    uint32_t mode = output->viewport[reg];
    if (!mode) {
        reg = HM_VIEWPORT / 4;
        mode = output->viewport[reg];
    }
    if (!hm_valid_viewport(hm_view_width(mode), hm_view_height(mode))) return 0;
    /* Ack exactly what we read. A newer size or scale keeps the IRQ high. */
    output->viewport[reg] = mode;
    const uint32_t enable = 1;
    if (write(output->display_fd, &enable, sizeof enable) != sizeof enable) return 0;
    return mode;
}

static int hm_resize(int fd, uint32_t mask, void *data) {
    struct wlr_headless_output *output = data;
    uint32_t events;
    if (!(mask & WL_EVENT_READABLE) || read(fd, &events, sizeof events) != sizeof events) {
        hm_detach(output);
        return 0;
    }
    const uint32_t mode = hm_requested(output);
    if (!mode) {
        hm_detach(output);
        return 0;
    }
    struct wlr_output *screen = &output->wlr_output;
    int scale = hm_scale(mode);
    int width = hm_view_width(mode) * scale, height = hm_view_height(mode) * scale;
    if (screen->width != width || screen->height != height || screen->scale != scale) {
        struct wlr_output_state state;
        wlr_output_state_init(&state);
        wlr_output_state_set_custom_mode(&state, width, height, 0);
        if (screen->scale != scale) wlr_output_state_set_scale(&state, scale);
        wlr_output_send_request_state(screen, &state);
        wlr_output_state_finish(&state);
    }
    return 0;
}

static void hm_attach(struct wlr_headless_output *output, struct wlr_output_state *state,
        unsigned *width, unsigned *height) {
    int fd = open("/dev/henge-metal", O_RDWR | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) return;
    long page = sysconf(_SC_PAGESIZE);
    void *reg = mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (reg == MAP_FAILED || *(volatile uint32_t *)reg != HM_MAGIC) {
        if (reg != MAP_FAILED) munmap(reg, page);
        close(fd);
        return;
    }
    output->display_fd = fd;
    output->viewport = reg;
    ++hm_listeners;
    output->resize = wl_event_loop_add_fd(output->backend->event_loop, fd, WL_EVENT_READABLE, hm_resize, output);
    uint32_t mode = output->resize ? hm_requested(output) : 0;
    if (!mode) {
        hm_detach(output);
        return;
    }
    *width = hm_view_width(mode) * hm_scale(mode);
    *height = hm_view_height(mode) * hm_scale(mode);
    wlr_output_state_set_scale(state, hm_scale(mode));
}
