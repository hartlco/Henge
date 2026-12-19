#ifndef HENGE_VIDEO_WIRE_H
#define HENGE_VIDEO_WIRE_H

#include <stdint.h>

/* A single bounded little-endian mailbox. libva serializes access with
   flock on the UIO device. The guest has no access to host pointers,
   IOSurfaces or session objects. An MMIO write completes one operation. */
#define HVV_MAGIC 0x48560001u
#define HVV_CAPACITY (16u << 20)
#define HVV_MAX_CODED (8u << 20)
#define HVV_MAX_WIDTH 4096u
#define HVV_MAX_HEIGHT 2304u
#define HVV_MAX_PIXELS (HVV_MAX_WIDTH * HVV_MAX_HEIGHT)
#define HVV_MAX_FPS 240u
#define HVV_MAX_SESSIONS 8u

enum hvv_op {
    HVV_OPEN = 1, HVV_CLOSE, HVV_ENCODE, HVV_DECODE,
    HVV_DOWNLOAD, HVV_RELEASE, HVV_SCALE
};
enum hvv_mode {
    HVV_ENC_AVC = 1, HVV_ENC_HEVC = 2,
    HVV_DEC_AVC = 4, HVV_DEC_HEVC = 8, HVV_VPP = 16
};
enum hvv_flag {
    HVV_KEY = 1, HVV_BASELINE = 2, HVV_MAIN = 4,
    HVV_FULL_RANGE = 8, HVV_BT709 = 16
};

struct hvv_message {
    uint32_t version, operation, status, mode;
    uint64_t session, surface;
    uint32_t width, height, flags, bytes;
    uint32_t fps_num, fps_den, bitrate, quality;
    /* Open uses a one-based slot lease. Decode uses SPS/PPS or
       VPS/SPS/PPS byte counts. Scale uses the source width and height. */
    uint32_t params[3], reserved;
    uint8_t data[]; /* NV12, or parameter sets followed by length-prefixed NALs */
};
_Static_assert(sizeof(struct hvv_message) == 80, "video message layout");
_Static_assert(HVV_MAX_PIXELS * 3 / 2 + sizeof(struct hvv_message) <= HVV_CAPACITY, "video aperture");

static inline int hvv_dimensions(uint32_t w, uint32_t h) {
    return w >= 16 && h >= 16 && w <= HVV_MAX_WIDTH && h <= HVV_MAX_HEIGHT && !((w | h) & 1);
}
#endif
