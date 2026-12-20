#ifndef HENGE_WAYLAND_METAL_H
#define HENGE_WAYLAND_METAL_H

#include <stdint.h>
#include <stddef.h>

typedef struct HvWayland HvWayland;

/* Independent of the virtual Mac GPU. The shared transfer area belongs to
   the guest, and is only accessed synchronously by the MMIO callbacks. */
HvWayland *hv_wayland_create(uint8_t *upload);
void hv_wayland_destroy(HvWayland *display);
uint64_t hv_wayland_read(void *opaque, uint64_t off, unsigned size);
void hv_wayland_write(void *opaque, uint64_t off, uint64_t value, unsigned size);
int hv_wayland_active(HvWayland *display);
void hv_wayland_set_layer(HvWayland *display, void *layer);
/* Call under the same device lock as the MMIO callbacks. */
void hv_wayland_set_resize_irq(HvWayland *display, void (*irq)(void *, int), void *context);
void hv_wayland_resize(HvWayland *display, uint32_t width, uint32_t height, uint32_t scale);
int hv_wayland_snapshot(HvWayland *display, uint8_t *bgra, size_t bytes, uint32_t *width, uint32_t *height);
void hv_wayland_drain(HvWayland *display);
uint32_t hv_wayland_share_texture(HvWayland *display, void *texture);
void hv_wayland_unshare_texture(HvWayland *display, uint32_t token);

#endif
