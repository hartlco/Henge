/* The change detector behind the IOSurface copy (see devices/pvg_hash.h). Kept
   out of pvg_metal.m so it needs no Metal to build or to test. */
#include "pvg_hash.h"

#include <string.h>

/* FNV-1a over every byte. Eight chains, one per word of a 64-byte block, so one
   chain's multiply latency does not stall the next: that is what makes this run
   at memory speed instead of at one multiply per 32 bytes. Covering the bytes
   rather than sampling them is the point -- a change the hash skips is a frame
   the display never shows. */
uint64_t hv_pvg_hash_bytes(const uint8_t *from, uint64_t len) {
    uint64_t h[8] = {0xcbf29ce484222325ull ^ len, 0x9e3779b97f4a7c15ull, 0xc2b2ae3d27d4eb4full, 0x165667b19e3779f9ull,
                     0x27d4eb2f165667c5ull, 0x85ebca77c2b2ae63ull, 0x9ae16a3b2f90404full, 0x2545f4914f6cdd1dull};
    uint64_t i = 0;
    for (; i + 64 <= len; i += 64) {
        uint64_t v[8];
        memcpy(v, from + i, sizeof v);
        for (int k = 0; k < 8; k++) h[k] = (h[k] ^ v[k]) * 0x100000001b3ull;
    }
    for (; i + 8 <= len; i += 8) {
        uint64_t v;
        memcpy(&v, from + i, sizeof v);
        h[0] = (h[0] ^ v) * 0x100000001b3ull;
    }
    if (i < len) { /* the last few bytes, zero-padded; len is folded in above so a shorter tail cannot match a longer one */
        uint64_t v = 0;
        memcpy(&v, from + i, (size_t)(len - i));
        h[0] = (h[0] ^ v) * 0x100000001b3ull;
    }
    uint64_t hash = 0;
    for (int k = 0; k < 8; k++) hash ^= (h[k] ^ (uint64_t)k) * 0xff51afd7ed558ccdull;
    return hash ^ (hash >> 31);
}
