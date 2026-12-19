/* Both halves process an identical, sequential, fixed-layout packet. The
   host first snapshots it. The generator never follows a guest pointer.
   Handles pass through a typed per-instance map. Only annotated outputs
   are copied back. This keeps native pointers out of replies, even for
   extension chains, dispatchable objects and mapped device memory. */
#ifndef HENGE_VULKAN_CODEC_H
#define HENGE_VULKAN_CODEC_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan.h>
#include "protocol.h"
#include "vk-protocol.inc"

_Static_assert(sizeof(void *) == 8 && sizeof(VkDeviceSize) == 8, "Requires 64-bit Vulkan");
_Static_assert(offsetof(struct hvk_exchange, data) % 8 == 0, "Invalid command alignment");
enum { MAX_REPLIES = 1024, MAX_STRING = 4096 };
typedef struct {
    void *target;
    uint32_t offset, count, stride, skip;
    enum vk_kind kind;
} Reply;

typedef struct {
    void *owner;
    uint8_t *data;
    uint32_t op, pos, size, nodes, replies, failed;
    uint32_t descriptor_type;
    uintptr_t device, pool;
    Reply output[MAX_REPLIES];
} Wire;

/* Makes the first rejected operation easy to identify in development. */
#define invalid(p) do { if (!(p)->failed) (p)->failed = __LINE__; } while (0)
static uintptr_t wire_handle(Wire *p, enum vk_kind kind, uintptr_t value);

static inline void *wire_root(Wire *p, const void *input, size_t bytes) {
    if (p->failed || p->pos > p->size || bytes > p->size - p->pos) {
        invalid(p);
        return NULL;
    }
    void *value = p->data + p->pos;
    p->pos += (uint32_t)((bytes + 7) & ~(size_t)7);
    if (p->pos > p->size) { invalid(p); return NULL; }
#ifdef HVK_HOST
    (void)input;
#else
    memcpy(value, input, bytes);
#endif
    return value;
}

static inline void *wire_array(Wire *p, const void *ptr, uint64_t count, size_t stride, bool required) {
    if (!count) return NULL;
    if (!ptr) {
        if (required) invalid(p);
        return NULL;
    }
    if (!stride || count > HVK_PAYLOAD / stride) { invalid(p); return NULL; }
    return wire_root(p, ptr, count * stride);
}

static inline void *wire_pointer(Wire *p, void *local) {
#ifdef HVK_HOST
    (void)p;
    return local;
#else
    /* Offset zero belongs to the argument record. Every pointee comes later. */
    return local ? (void *)(uintptr_t)((uint8_t *)local - p->data) : NULL;
#endif
}

/* Only used for a previously visited count or allocation record. */
static inline const void *wire_ref(Wire *p, const void *value) {
#ifdef HVK_HOST
    (void)p;
    return value;
#else
    return p->data + (uintptr_t)value;
#endif
}

static inline void wire_reply(Wire *p, const void *ptr, void *v, uint32_t count,
                              uint32_t stride, enum vk_kind kind, uint32_t skip) {
    if (p->replies >= MAX_REPLIES || skip > stride) { invalid(p); return; }
#ifdef HVK_HOST
    (void)ptr;
    ptr = NULL;
    if (kind) memset(v, 0, count * (size_t)stride);
#endif
    p->output[p->replies++] = (Reply){(void *)ptr, (uint32_t)((uint8_t *)v - p->data), count, stride, skip, kind};
}

/* The address and header of each caller-owned output chain are retained.
   Neither side ever copies a rewritten pNext back into the other process. */
static inline void copy_reply(Reply *r, void *dst, const void *src) {
    if (!r->skip) {
        memcpy(dst, src, (size_t)r->count * r->stride);
        return;
    }
    for (size_t i = 0; i < r->count; i++) {
        size_t off = i * r->stride + r->skip;
        memcpy((uint8_t *)dst + off, (const uint8_t *)src + off, r->stride - r->skip);
    }
}

static inline bool wire_next(Wire *p, const void **ptr, VkStructureType *type) {
    if (!*ptr || p->failed) return false;
    if (++p->nodes > 512) { invalid(p); return false; }
#ifdef HVK_HOST
    if (p->pos > p->size || sizeof(*type) > p->size - p->pos) { invalid(p); return false; }
    memcpy(type, p->data + p->pos, sizeof(*type));
#else
    *type = ((const VkBaseInStructure *)*ptr)->sType;
#endif
    return true;
}
static inline const void *wire_skip(Wire *p, const void *ptr) {
#ifdef HVK_HOST
    (void)ptr;
    invalid(p);
    return NULL;
#else
    (void)p;
    return ((const VkBaseInStructure *)ptr)->pNext;
#endif
}
static inline char *wire_string(Wire *p, const char *ptr, bool required) {
    if (!ptr) { if (required) invalid(p); return NULL; }
    uint32_t n = MAX_STRING;
#ifdef HVK_HOST
    if (p->pos >= p->size) { invalid(p); return NULL; }
    if (n > p->size - p->pos) n = p->size - p->pos;
    ptr = (const char *)p->data + p->pos;
#endif
    size_t bytes = strnlen(ptr, n);
    if (bytes == n) { invalid(p); return NULL; }
    return wire_pointer(p, wire_root(p, ptr, bytes + 1));
}
static inline void *wire_names(Wire *p, const char *const *names, uint32_t count) {
    if (count > 256) { invalid(p); return NULL; }
    const char **v = wire_array(p, names, count, sizeof(*v), true);
    for (unsigned i = 0; v && i < count && !p->failed; i++) v[i] = wire_string(p, v[i], true);
    return wire_pointer(p, v);
}
static inline bool uses_sampler(uint32_t type) {
    return type == VK_DESCRIPTOR_TYPE_SAMPLER || type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
}
static inline bool uses_image(uint32_t type) {
    return type <= VK_DESCRIPTOR_TYPE_STORAGE_IMAGE || type == VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT;
}
static inline bool uses_buffer(uint32_t type) {
    return type >= VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER && type <= VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC;
}
static inline bool uses_view(uint32_t type) {
    return type == VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER || type == VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER;
}
#include "vk-codec.inc"
#endif
