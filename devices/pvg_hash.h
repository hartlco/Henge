#ifndef HENGEVM_PVG_HASH_H
#define HENGEVM_PVG_HASH_H

#include <stdint.h>

/* Content hash of a surface the guest shares through an IOSurface, so a copy that
   would change nothing can be skipped. Reads every byte of [from, from + len):
   a change this misses is a frame the display never sees. */
uint64_t hv_pvg_hash_bytes(const uint8_t *from, uint64_t len);

#endif
