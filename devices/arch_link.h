#ifndef HENGE_ARCH_LINK_H
#define HENGE_ARCH_LINK_H
#include "gicv3.h"

typedef struct HvArchLink HvArchLink;
HvArchLink *hv_arch_link_create(HvGic *gic, int irq, uint8_t *exchange);
void hv_arch_link_destroy(HvArchLink *d);
uint64_t hv_arch_link_read(void *opaque, uint64_t offset, unsigned size);
void hv_arch_link_write(void *opaque, uint64_t offset, uint64_t value, unsigned size);

/* Called under the same device lock as the MMIO operations. */
void hv_arch_link_status(HvArchLink *d, const char *zone, int percent, int plugged, int thermal, int cpu);
int hv_arch_link_controls(HvArchLink *d, int hidden);
uint8_t hv_arch_link_hid(HvArchLink *d, uint8_t usage, int down);
uint32_t hv_arch_link_begin(HvArchLink *d, const char *text);
int hv_arch_link_result(HvArchLink *d, uint32_t sequence, char **text);
void hv_arch_link_cancel(HvArchLink *d, uint32_t sequence);
#endif
