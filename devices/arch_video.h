#ifndef HENGE_ARCH_VIDEO_H
#define HENGE_ARCH_VIDEO_H

#include <stdint.h>

typedef struct HvArchVideo HvArchVideo;
HvArchVideo *hv_arch_video_create(uint8_t *exchange);
void hv_arch_video_destroy(HvArchVideo *video);
uint64_t hv_arch_video_read(void *opaque, uint64_t off, unsigned size);
void hv_arch_video_write(void *opaque, uint64_t off, uint64_t value, unsigned size);
#endif
