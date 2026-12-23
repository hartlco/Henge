#ifndef HENGEVM_PVG_LITE_H
#define HENGEVM_PVG_LITE_H

#include <stdint.h>

#include "gicv3.h"

/* HengeVM's own graphics device, for hosts without
   ParavirtualizedGraphics.framework (iOS). It speaks the protocol of Apple's
   guest driver (AppleParavirtGPU) so the driver starts and its commands
   complete; pvg_metal.m runs what they draw. */
typedef struct HvPvgLite HvPvgLite;

HvPvgLite *hv_pvg_lite_create(HvMachine *m, HvGic *gic, uint64_t gfx_pa, uint64_t iosfc_pa, int gfx_irq, int iosfc_irq);
void hv_pvg_lite_destroy(HvPvgLite *p);
/* Completes doorbells rung since the last call. Device lock held. */
void hv_pvg_lite_poll(HvPvgLite *p);
/* The newest frame, BGRA, width * 4 bytes per row, if drawing has produced one. Returns 0 if so. */
int hv_pvg_lite_frame(HvPvgLite *p, const uint8_t **pixels, uint32_t *width, uint32_t *height);

/* Between the device and its Metal side (pvg_metal.m). */
typedef struct HvPvgMetal HvPvgMetal;
HvPvgMetal *hv_pvg_metal_create(HvPvgLite *lite);
void hv_pvg_metal_destroy(HvPvgMetal *m);
void hv_pvg_metal_submit(HvPvgMetal *m, HvPvgLite *lite, uint32_t channel, uint32_t *command, uint32_t length);
int hv_pvg_metal_snapshot(HvPvgMetal *m, uint8_t *bgra, uint32_t width, uint32_t height);
int hv_pvg_lite_snapshot(HvPvgLite *p, uint8_t *bgra, uint32_t width, uint32_t height);
int hv_pvg_metal_frame(HvPvgMetal *m, const uint8_t **pixels, uint32_t *width, uint32_t *height);
int hv_pvg_lite_task_read(HvPvgLite *p, uint32_t task, uint64_t offset, void *to, uint32_t length);
uint32_t hv_pvg_lite_task_page(HvPvgLite *p, uint32_t task, uint64_t offset);
uint8_t *hv_pvg_lite_page(HvPvgLite *p, uint32_t guest_page);
void *hv_pvg_lite_phys(HvPvgLite *p, uint64_t pa, uint64_t length);
uint64_t hv_pvg_lite_task_objects(HvPvgLite *p, uint32_t task);
/* The guest's GPU driver is an older one (macOS 14 seen): no object list command, compact surface descriptions. */
int hv_pvg_lite_old_driver(HvPvgLite *p);
/* A surface's descriptor (1 KB), or NULL if the mapper has none for it. */
const uint8_t *hv_pvg_lite_surface(HvPvgLite *p, uint32_t mapping);
/* For logs: the mapper table's entry for the descriptor page holding this id (~0 if none). */
uint64_t hv_pvg_lite_mapper_slot(HvPvgLite *p, uint32_t mapping);
/* The Mac's framework mapper (pvg_mac.m) took a register write: pvg_lite keeps the registers for surface lookups. */
void hv_pvg_lite_mirror_mapper(HvPvgLite *p, uint64_t off, uint64_t v);
void hv_pvg_metal_unmap(HvPvgMetal *m, uint32_t mapping);
/* Told of each surface the guest unmaps (on the CPU thread, device lock held), besides Metal: virtio_vt keeps
   IOSurfaces over surfaces' pages. */
void hv_pvg_lite_on_unmap(HvPvgLite *p, void (*fn)(void *opaque, uint32_t mapping), void *opaque);
/* Once everything handed to Metal so far has run and the GPU has finished it: hv_pvg_lite_mapper_done(lite, index). */
void hv_pvg_metal_after_gpu(HvPvgMetal *m, HvPvgLite *lite, uint64_t index);
void hv_pvg_lite_mapper_done(HvPvgLite *p, uint64_t index);
void hv_pvg_metal_cursor_moved(HvPvgMetal *m);
/* Frames go to this CAMetalLayer from now on, drawn by the GPU. Any thread. */
void hv_pvg_metal_set_layer(HvPvgMetal *m, void *layer);
uint64_t hv_pvg_metal_gpu_frames(HvPvgMetal *m);
/* Shows the newest frame once more, though the guest drew nothing new. Any thread. */
void hv_pvg_metal_show_again(HvPvgMetal *m);
/* Milliseconds from the GPU finishing a frame to the panel showing it: the least, the middle and the most of those timed
   since the last call. Returns how many, up to 64; frames are timed only on a layer that fills the panel. */
uint32_t hv_pvg_metal_shown(HvPvgMetal *m, double ms[3]);
void hv_pvg_lite_task_pages(HvPvgLite *p, uint32_t task, uint64_t first, uint64_t n, uint32_t *out);
int hv_pvg_lite_task_pages_match(HvPvgLite *p, uint32_t task, uint64_t first, uint64_t n, const uint32_t *saved);
void hv_pvg_lite_set_layer(HvPvgLite *p, void *layer);
uint64_t hv_pvg_lite_gpu_frames(HvPvgLite *p);
void hv_pvg_lite_show_again(HvPvgLite *p);
uint32_t hv_pvg_lite_shown(HvPvgLite *p, double ms[3]);
void hv_pvg_lite_barrier_stats(HvPvgLite *p, uint64_t out[4]);
/* The display's shared state page, or NULL before the guest named it. */
uint8_t *hv_pvg_lite_display_page(HvPvgLite *p);
/* The actual guest mode, including a refresh rate restored from RAM. */
uint32_t hv_pvg_lite_display_hz(HvPvgLite *p);
/* Whether the Mac has turned its display off (it does after a few idle minutes on battery). Any thread. */
int hv_pvg_lite_display_off(HvPvgLite *p);
void hv_pvg_lite_command(HvPvgLite *p, const uint32_t *command, uint32_t length);
void hv_pvg_lite_complete(HvPvgLite *p, uint32_t channel, uint32_t stamp);

/* Whether the file HV_PVG_TRACE_FILE names exists (tracing asked for while the guest runs): looked at no more than
   every 100 ms, as it was asked for every command (thousands a second, ~0.5% of busy time on the phone). */
int hv_pvg_trace_on(void);

/* The size macOS is told its screen is. Set before the machine starts; default 1920 x 1080. */
void hv_pvg_lite_set_mode(uint32_t width, uint32_t height);
void hv_pvg_lite_mode(uint32_t *width, uint32_t *height);
void hv_pvg_lite_set_size_mm(uint32_t width_mm, uint32_t height_mm);

/* Instant resume (host/snapshot.c). State blobs: called with out NULL they return the size needed. */
size_t hv_pvg_lite_state(HvPvgLite *p, void *out, size_t cap);
int hv_pvg_lite_set_state(HvPvgLite *p, const void *in, size_t len);
/* -1 if GPU writeback failed. Only the live machine still owns those pixels. */
int hv_pvg_lite_quiesce(HvPvgLite *p);
size_t hv_pvg_lite_display_state(HvPvgLite *p, void *out, size_t cap);
void hv_pvg_lite_set_display_state(HvPvgLite *p, const void *in, size_t len);
#include <stdio.h>
void hv_pvg_lite_debug(HvPvgLite *p, FILE *f);
int hv_pvg_metal_quiesce(HvPvgMetal *m);
size_t hv_pvg_metal_display_state(HvPvgMetal *m, void *out, size_t cap);
void hv_pvg_metal_set_display_state(HvPvgMetal *m, const void *in, size_t len);

#endif
