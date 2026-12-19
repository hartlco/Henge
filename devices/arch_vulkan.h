#ifndef HENGE_ARCH_VULKAN_H
#define HENGE_ARCH_VULKAN_H
#include <stdint.h>
#include "wayland_metal.h"
#include "../tools/arch/vulkan/protocol.h"

typedef struct HvArchVulkan HvArchVulkan;
HvArchVulkan *hv_arch_vulkan_create(HvWayland *display);
void *hv_arch_vulkan_shared(HvArchVulkan *gpu);
void hv_arch_vulkan_drain(HvArchVulkan *gpu);
void hv_arch_vulkan_destroy(HvArchVulkan *gpu);
uint64_t hv_arch_vulkan_read(void *opaque, uint64_t off, unsigned size);
void hv_arch_vulkan_write(void *opaque, uint64_t off, uint64_t value, unsigned size);
#endif
