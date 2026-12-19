/* Shared between the Arch driver, desktop helper and Henge board. */
#ifndef HENGE_VULKAN_PROTOCOL_H
#define HENGE_VULKAN_PROTOCOL_H
#include <stdint.h>

#define HVK_MAGIC 0x484b3101u
#define HVK_CLIENTS 8u
#define HVK_SLAB (4u << 20)
#define HVK_CONTROL_SIZE (HVK_SLAB * HVK_CLIENTS)
#define HVK_MEMORY_SIZE (384u << 20)
#define HVK_PAGE 16384u
#define HVK_BASE UINT64_C(0x100000000)
#define HVK_MMIO 0x30230000u
#define HVK_NAME "/dev/henge-vulkan"
#define HVK_REAP 64u

/* Page 0 is MMIO. UIO maps 1 and 2 are the per-client command areas and
   the Metal-visible memory respectively. Clients hold independent OFD
   leases, automatically released by Linux when the last descriptor closes. */
struct hvk_exchange {
    uint32_t version, serial, bytes;
    int32_t result;
    uint64_t instance, physical;
    uint32_t zink, revision;
    uint8_t data[];
};
struct hvk_command {
    uint32_t op, bytes;
    uint8_t data[];
};
struct hvk_shared_image {
    uint64_t image;
    uint32_t token, reserved;
};
#define HVK_PAYLOAD (HVK_SLAB - sizeof(struct hvk_exchange))
#endif
