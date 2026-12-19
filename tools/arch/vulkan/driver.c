/* Linux arm64 Vulkan ICD for Henge. Loaded on demand by libvulkan. */
#define _GNU_SOURCE
#define VK_ENABLE_BETA_EXTENSIONS
#define VK_USE_PLATFORM_WAYLAND_KHR
#define VK_USE_PLATFORM_XCB_KHR
#define VK_USE_PLATFORM_XLIB_KHR
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <vulkan/vulkan.h>
#include <vulkan/vk_icd.h>
#include "codec.h"
#include "vk-local.inc"

typedef struct Context Context;
typedef struct Handle {
    VK_LOADER_DATA loader;
    Context *ctx;
    uint64_t id, device, pool;
    enum vk_kind kind;
    struct Handle *next;
    bool retiring;
} Handle;

struct Context {
    int fd;
    unsigned slot, serial, queued;
    pid_t pid;
    bool zink, trace, lost, retiring;
    long page;
    uint8_t *shared, *commands, *vram;
    volatile uint32_t *regs;
    struct hvk_exchange *mail;
    pthread_mutex_t lock;
    Handle *handles;
    VkPhysicalDevice physical;
    Wire wire;
};

static inline uint64_t monotonic(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

static Handle *dispatchable(Context *ctx, enum vk_kind kind, uint64_t id, uint64_t device, uint64_t pool) {
    if (!id) return NULL;
    if (kind == K_Queue)
        for (Handle *h = ctx->handles; h; h = h->next)
            if (h->kind == kind && h->id == id) return h;
    Handle *h = calloc(1, sizeof(*h));
    if (!h) return NULL;
    set_loader_magic_value(h);
    h->kind = kind;
    h->ctx = ctx;
    h->id = id;
    h->device = (kind == K_Device) ? id : device;
    h->pool = kind == K_CommandBuffer ? pool : 0;
    h->next = ctx->handles;
    ctx->handles = h;
    return h;
}

static uintptr_t wire_handle(Wire *p, enum vk_kind kind, uintptr_t value) {
    if (!value || p->failed) return 0;
    Context *ctx = p->owner;
    if (kind == K_CommandPool) p->pool = value;
    if (kind != K_PhysicalDevice && kind != K_Device && kind != K_Queue &&
        kind != K_CommandBuffer && kind != K_Instance) return value;
    Handle *h = (Handle *)value;
    if (h->ctx != ctx || h->kind != kind) { invalid(p); return 0; }
    if (h->device) p->device = h->device;
    if (kind == K_CommandBuffer && p->op == OP_FreeCommandBuffers)
        h->retiring = ctx->retiring = true;
    return h->id;
}

static void release_handles(Wire *p, bool success) {
    Context *ctx = p->owner;
    if (!ctx->retiring && p->op != OP_DestroyDevice && p->op != OP_DestroyCommandPool) return;
    for (Handle **it = &ctx->handles; *it;) {
        Handle *h = *it;
        if (success && (h->retiring || (p->device && p->device == h->device &&
                (p->op == OP_DestroyDevice || (p->op == OP_DestroyCommandPool && p->pool && h->pool == p->pool))))) {
            *it = h->next;
            free(h);
        } else {
            h->retiring = false;
            it = &h->next;
        }
    }
    ctx->retiring = false;
}

static VkResult transfer(Context *ctx) {
    struct hvk_exchange *m = ctx->mail;
    m->version = HVK_MAGIC;
    m->revision = HVK_REVISION;
    m->serial = ctx->serial;
    m->bytes = ctx->queued;
    m->zink = ctx->zink;
    m->result = VK_ERROR_DEVICE_LOST;
    atomic_thread_fence(memory_order_seq_cst);
    ctx->regs[ctx->slot] = HVK_MAGIC;
    atomic_thread_fence(memory_order_seq_cst);
    ctx->queued = 0;
    return (VkResult)m->result;
}

static VkResult control(Context *ctx, unsigned op) {
    struct hvk_command cmd = {.op = op};
    memcpy(ctx->mail->data, &cmd, sizeof cmd);
    ctx->queued = sizeof cmd;
    return transfer(ctx);
}

static Wire *begin_call(const void *dispatch, unsigned op) {
    if (!dispatch) return NULL;
    Context *ctx = ((const Handle *)dispatch)->ctx;
    if (ctx->pid != getpid()) return NULL;
    pthread_mutex_lock(&ctx->lock);
    if (ctx->lost) { pthread_mutex_unlock(&ctx->lock); return NULL; }
    Wire *w = &ctx->wire;
    memset(w, 0, offsetof(Wire, output));
    w->owner = ctx;
    w->data = ctx->commands;
    w->size = HVK_PAYLOAD - sizeof(struct hvk_command);
    w->op = op;
    return w;
}

static VkResult deliver(Context *ctx, uint32_t offset, VkResult result) {
    Wire *w = &ctx->wire;
    for (unsigned i = 0; i < w->replies; ++i) {
        Reply *r = w->output + i;
        void *src = ctx->mail->data + offset + r->offset;
        if (r->kind == K_Device || r->kind == K_CommandBuffer || r->kind == K_Queue) {
            uint64_t *ids = src;
            for (unsigned j = 0; j < r->count; ++j) {
                Handle *h = dispatchable(ctx, r->kind, ids[j], w->device, w->pool);
                if (ids[j] && !h) return VK_ERROR_OUT_OF_HOST_MEMORY;
                ((Handle **)r->target)[j] = h;
            }
        } else copy_reply(r, r->target, src);
    }
    return result;
}

/* Vulkan command buffers can contain thousands of tiny operations. Keep
   consecutive recording calls together until the next synchronous request.
   No syscall or emulated interrupt is needed per recorded draw. */
static VkResult end_call(Wire *w) {
    Context *ctx = w->owner;
    VkResult r = VK_SUCCESS;
    struct hvk_command cmd = {.op=w->op,.bytes=w->pos};
    if (w->failed) { r = VK_ERROR_DEVICE_LOST; goto finish; }
    if (ctx->queued + sizeof cmd + w->pos > HVK_PAYLOAD) {
        r = transfer(ctx);
        if (r != VK_SUCCESS) goto finish;
    }
    memcpy(ctx->mail->data + ctx->queued, &cmd, sizeof cmd);
    ctx->queued += sizeof cmd;
    uint32_t start = ctx->queued;
    memcpy(ctx->mail->data + start, w->data, w->pos);
    ctx->queued += w->pos;
    if (!cmd_async(w->op) || w->replies || ctx->queued >= 256*1024) {
        r = transfer(ctx);
        if (r >= 0 || w->op == OP_CreateComputePipelines || w->op == OP_CreateGraphicsPipelines)
            r = deliver(ctx, start, r);
    }
finish:
    if (r == VK_ERROR_DEVICE_LOST) ctx->lost = true;
    if (ctx->trace || r == VK_ERROR_DEVICE_LOST)
        fprintf(stderr, "Henge: %s (%u bytes) result %d, codec %u\n", op_name(w->op), w->pos, r, w->failed);
    release_handles(w, r == VK_SUCCESS);
    pthread_mutex_unlock(&ctx->lock);
    return r;
}

#include "vk-guest.inc"

static void gDestroyInstance(VkInstance instance, const VkAllocationCallbacks *allocator) {
    if (!instance) return;
    Context *ctx = ((Handle *)instance)->ctx;
    if (ctx->serial && ctx->pid == getpid()) control(ctx, OP_Close);
    while (ctx->handles) {
        Handle *h = ctx->handles;
        ctx->handles = h->next;
        free(h);
    }
    if (ctx->regs && ctx->regs != MAP_FAILED) munmap((void *)ctx->regs, ctx->page);
    if (ctx->shared && ctx->shared != MAP_FAILED) munmap(ctx->shared, HVK_CONTROL_SIZE);
    if (ctx->vram && ctx->vram != MAP_FAILED) munmap(ctx->vram, HVK_MEMORY_SIZE);
    if (ctx->fd != -1) close(ctx->fd);
    pthread_mutex_destroy(&ctx->lock);
    free(ctx->commands);
    free(ctx);
}

static VkResult gCreateInstance(const VkInstanceCreateInfo *input, const VkAllocationCallbacks *allocator,
                                VkInstance *instance) {
    if (!instance || !input || getenv("HENGE_VULKAN_DISABLE")) return VK_ERROR_INCOMPATIBLE_DRIVER;
    Context *ctx = calloc(1, sizeof *ctx);
    if (!ctx) return VK_ERROR_OUT_OF_HOST_MEMORY;
    const char *engine = input->pApplicationInfo ? input->pApplicationInfo->pEngineName : NULL;
    ctx->zink = engine && !strcmp(engine, "mesa zink");
    ctx->pid = getpid();
    ctx->trace = getenv("HENGE_VK_TRACE") != NULL;
    ctx->page = sysconf(_SC_PAGESIZE);
    pthread_mutex_init(&ctx->lock, NULL);
    ctx->fd = open(HVK_NAME, O_RDWR | O_CLOEXEC);
    VkResult result = VK_ERROR_INCOMPATIBLE_DRIVER;
    if (ctx->fd < 0 || ctx->page != HVK_PAGE) goto fail;
    ctx->regs = mmap(NULL, ctx->page, PROT_READ|PROT_WRITE, MAP_SHARED, ctx->fd, 0);
    if (ctx->regs == MAP_FAILED || ctx->regs[0] != HVK_MAGIC || ctx->regs[1] != HVK_REVISION) goto fail;
    for (ctx->slot = 0; ctx->slot < HVK_CLIENTS; ++ctx->slot) {
        struct flock l = {.l_type=F_WRLCK, .l_whence=SEEK_SET, .l_start=ctx->slot, .l_len=1};
        if (!fcntl(ctx->fd, F_OFD_SETLK, &l)) break;
    }
    if (ctx->slot == HVK_CLIENTS) { result = VK_ERROR_TOO_MANY_OBJECTS; goto fail; }
    ctx->shared = mmap(NULL, HVK_CONTROL_SIZE, PROT_READ|PROT_WRITE, MAP_SHARED, ctx->fd, ctx->page);
    ctx->vram = mmap(NULL, HVK_MEMORY_SIZE, PROT_READ|PROT_WRITE, MAP_SHARED, ctx->fd, 2*ctx->page);
    ctx->commands = malloc(HVK_PAYLOAD);
    if (ctx->shared == MAP_FAILED || ctx->vram == MAP_FAILED || !ctx->commands) {
        result = VK_ERROR_OUT_OF_HOST_MEMORY;
        goto fail;
    }
    ctx->mail = (void *)(ctx->shared + ctx->slot*HVK_SLAB);
    result = control(ctx, OP_Open);
    if (result != VK_SUCCESS) goto fail;
    ctx->serial = ctx->mail->serial;
    *instance = (VkInstance)dispatchable(ctx, K_Instance, ctx->mail->instance, 0, 0);
    ctx->physical = (VkPhysicalDevice)dispatchable(ctx, K_PhysicalDevice, ctx->mail->physical, 0, 0);
    if (*instance && ctx->physical) return VK_SUCCESS;
    result = VK_ERROR_OUT_OF_HOST_MEMORY;
fail:
    if (ctx->trace) fprintf(stderr, "Henge: cannot open Vulkan (%d, errno %d)\n", result, errno);
    gDestroyInstance((VkInstance)&(Handle){.ctx=ctx}, NULL);
    return result;
}

static VkResult enumerate(uint32_t *count, void *out, const void *data, size_t stride, uint32_t available) {
    if (!out) { *count = available; return VK_SUCCESS; }
    if (*count > available) *count = available;
    if (*count) memcpy(out, data, stride * *count);
    return *count == available ? VK_SUCCESS : VK_INCOMPLETE;
}

static VkResult gEnumerateInstanceVersion(uint32_t *out) { *out = VK_API_VERSION_1_3; return VK_SUCCESS; }
static VkResult gEnumerateInstanceLayerProperties(uint32_t *n, VkLayerProperties *out) { *n = 0; return VK_SUCCESS; }
static VkResult gEnumerateDeviceLayerProperties(VkPhysicalDevice gpu, uint32_t *n, VkLayerProperties *out) {
    return gEnumerateInstanceLayerProperties(n, out);
}
static VkResult gEnumerateDeviceExtensionProperties(VkPhysicalDevice gpu, const char *layer,
                                                    uint32_t *n, VkExtensionProperties *out) {
    return raw_EnumerateDeviceExtensionProperties(gpu, layer, n, out);
}

static VkResult gEnumerateInstanceExtensionProperties(const char *layer, uint32_t *n, VkExtensionProperties *out) {
    if (layer) return VK_ERROR_LAYER_NOT_PRESENT;
    static const VkExtensionProperties supported[] = {
        {VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_SURFACE_SPEC_VERSION},
        {VK_KHR_WAYLAND_SURFACE_EXTENSION_NAME, VK_KHR_WAYLAND_SURFACE_SPEC_VERSION},
        {VK_KHR_XLIB_SURFACE_EXTENSION_NAME, VK_KHR_XLIB_SURFACE_SPEC_VERSION},
        {VK_KHR_XCB_SURFACE_EXTENSION_NAME, VK_KHR_XCB_SURFACE_SPEC_VERSION},
        {VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME, VK_KHR_GET_SURFACE_CAPABILITIES_2_SPEC_VERSION},
        {VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME, VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_SPEC_VERSION},
        {VK_KHR_DEVICE_GROUP_CREATION_EXTENSION_NAME, VK_KHR_DEVICE_GROUP_CREATION_SPEC_VERSION},
        {VK_KHR_EXTERNAL_MEMORY_CAPABILITIES_EXTENSION_NAME, VK_KHR_EXTERNAL_MEMORY_CAPABILITIES_SPEC_VERSION},
        {VK_KHR_EXTERNAL_SEMAPHORE_CAPABILITIES_EXTENSION_NAME, VK_KHR_EXTERNAL_SEMAPHORE_CAPABILITIES_SPEC_VERSION},
        {VK_KHR_EXTERNAL_FENCE_CAPABILITIES_EXTENSION_NAME, VK_KHR_EXTERNAL_FENCE_CAPABILITIES_SPEC_VERSION},
    };
    return enumerate(n, out, supported, sizeof supported[0], sizeof supported / sizeof supported[0]);
}

static VkResult gEnumeratePhysicalDevices(VkInstance instance, uint32_t *n, VkPhysicalDevice *out) {
    return enumerate(n, out, &((Handle *)instance)->ctx->physical, sizeof *out, 1);
}
static VkResult gEnumeratePhysicalDeviceGroups(VkInstance instance, uint32_t *n, VkPhysicalDeviceGroupProperties *out) {
    if (out && !*n) return VK_INCOMPLETE;
    *n = 1;
    if (out) {
        out->physicalDeviceCount = 1;
        out->physicalDevices[0] = ((Handle *)instance)->ctx->physical;
        out->subsetAllocation = false;
    }
    return VK_SUCCESS;
}
static VkResult gGetPhysicalDeviceToolProperties(VkPhysicalDevice gpu, uint32_t *count, VkPhysicalDeviceToolProperties *out) {
    *count = 0;
    return VK_SUCCESS;
}
static void gGetDeviceGroupPeerMemoryFeatures(VkDevice device, uint32_t heap, uint32_t local,
                                              uint32_t remote, VkPeerMemoryFeatureFlags *flags) { *flags = 0; }

static VkResult gMapMemory(VkDevice device, VkDeviceMemory memory, VkDeviceSize offset, VkDeviceSize size,
                           VkMemoryMapFlags flags, void **out) {
    void *relative = NULL;
    VkResult r = raw_MapMemory(device, memory, offset, size, flags, &relative);
    if (r == VK_SUCCESS) {
        if ((uintptr_t)relative >= HVK_MEMORY_SIZE) return VK_ERROR_MEMORY_MAP_FAILED;
        *out = ((Handle *)device)->ctx->vram + (uintptr_t)relative;
    }
    return r;
}
static VkResult gMapMemory2(VkDevice device, const VkMemoryMapInfo *m, void **out) {
    return gMapMemory(device, m->memory, m->offset, m->size, m->flags, out);
}
static VkResult gUnmapMemory2(VkDevice device, const VkMemoryUnmapInfo *m) {
    gUnmapMemory(device, m->memory);
    return VK_SUCCESS;
}

static VkResult gWaitForFences(VkDevice device, uint32_t count, const VkFence *fences,
                               VkBool32 all, uint64_t timeout) {
    uint64_t start = monotonic();
    for (;;) {
        uint64_t elapsed = monotonic() - start;
        VkResult r = raw_WaitForFences(device, count, fences, all, timeout > elapsed ? timeout - elapsed : 0);
        if (r != VK_TIMEOUT || monotonic() - start >= timeout) return r;
        sched_yield();
    }
}

static VkResult gWaitSemaphores(VkDevice device, const VkSemaphoreWaitInfo *info, uint64_t timeout) {
    uint64_t start = monotonic();
    for (;;) {
        uint64_t elapsed = monotonic() - start;
        VkResult r = raw_WaitSemaphores(device, info, timeout > elapsed ? timeout - elapsed : 0);
        if (r != VK_TIMEOUT || monotonic() - start >= timeout) return r;
        sched_yield();
    }
}

/* No sparse or raw GPU-address features are advertised. */
static VkResult gQueueBindSparse(VkQueue queue, uint32_t n, const VkBindSparseInfo *binds, VkFence fence) {
    return VK_ERROR_FEATURE_NOT_PRESENT;
}
static VkDeviceAddress gGetBufferDeviceAddress(VkDevice device, const VkBufferDeviceAddressInfo *info) { return 0; }
static uint64_t gGetBufferOpaqueCaptureAddress(VkDevice device, const VkBufferDeviceAddressInfo *info) { return 0; }
static uint64_t gGetDeviceMemoryOpaqueCaptureAddress(VkDevice device, const VkDeviceMemoryOpaqueCaptureAddressInfo *info) { return 0; }

/* Descriptor templates contain arbitrary caller strides and are not an ABI
   between machines. Expand them in the guest so the usual typed validation
   applies to all of the referenced buffers, views and samplers. */
typedef struct {
    uint32_t count;
    VkDescriptorUpdateTemplateEntry entries[];
} UpdateTemplate;

static VkResult gCreateDescriptorUpdateTemplate(VkDevice device, const VkDescriptorUpdateTemplateCreateInfo *info,
                                               const VkAllocationCallbacks *allocator, VkDescriptorUpdateTemplate *out) {
    if (info->templateType != VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_DESCRIPTOR_SET ||
        info->descriptorUpdateEntryCount > 4096) return VK_ERROR_FEATURE_NOT_PRESENT;
    size_t size = info->descriptorUpdateEntryCount * sizeof(VkDescriptorUpdateTemplateEntry);
    UpdateTemplate *t = malloc(sizeof *t + size);
    if (!t) return VK_ERROR_OUT_OF_HOST_MEMORY;
    t->count = info->descriptorUpdateEntryCount;
    if (size) memcpy(t->entries, info->pDescriptorUpdateEntries, size);
    *out = (VkDescriptorUpdateTemplate)t;
    return VK_SUCCESS;
}

static void gDestroyDescriptorUpdateTemplate(VkDevice device, VkDescriptorUpdateTemplate object,
                                             const VkAllocationCallbacks *allocator) {
    free((void *)object);
}

static void gUpdateDescriptorSetWithTemplate(VkDevice device, VkDescriptorSet set,
                                             VkDescriptorUpdateTemplate object, const void *data) {
    UpdateTemplate *t = (void *)object;
    if (!t->count) return;
    VkWriteDescriptorSet writes[32];
    for (uint32_t start = 0; start < t->count; start += 32) {
        uint32_t n = t->count - start > 32 ? 32 : t->count - start;
        void *copy[32] = {0};
        VkWriteDescriptorSetInlineUniformBlock blocks[32];
        for (uint32_t i = 0; i < n; ++i) {
            VkDescriptorUpdateTemplateEntry e = t->entries[start+i];
            VkWriteDescriptorSet *w = &writes[i];
            *w = (VkWriteDescriptorSet){.sType=VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet=set,
                .dstBinding=e.dstBinding, .dstArrayElement=e.dstArrayElement, .descriptorCount=e.descriptorCount,
                .descriptorType=e.descriptorType};
            const uint8_t *src = (const uint8_t *)data + e.offset;
            size_t size = uses_image(e.descriptorType) ? sizeof(VkDescriptorImageInfo) :
                uses_buffer(e.descriptorType) ? sizeof(VkDescriptorBufferInfo) : sizeof(VkBufferView);
            if (e.descriptorType == VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK) {
                blocks[i] = (VkWriteDescriptorSetInlineUniformBlock){.sType=VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_INLINE_UNIFORM_BLOCK,
                    .dataSize=e.descriptorCount, .pData=src};
                w->pNext = &blocks[i];
                continue;
            }
            if (e.descriptorCount > 1 && e.stride != size) {
                uint8_t *tmp = calloc(e.descriptorCount, size);
                if (!tmp) { while (i) free(copy[--i]); return; }
                copy[i] = tmp;
                for (uint32_t j = 0; j < e.descriptorCount; ++j) memcpy(tmp + j*size, src + j*e.stride, size);
                src = tmp;
            }
            if (uses_image(e.descriptorType)) w->pImageInfo = (const void *)src;
            if (uses_buffer(e.descriptorType)) w->pBufferInfo = (const void *)src;
            if (uses_view(e.descriptorType)) w->pTexelBufferView = (const void *)src;
        }
        gUpdateDescriptorSets(device, n, writes, 0, NULL);
        for (uint32_t i = 0; i < n; ++i) free(copy[i]);
    }
}

/* Private data belongs to Linux applications. Keep it entirely local. */
struct PrivateValue {
    uint64_t object, value;
    VkObjectType type;
    struct PrivateValue *next;
};
typedef struct { pthread_mutex_t lock; struct PrivateValue *items; } PrivateSlot;

static VkResult gCreatePrivateDataSlot(VkDevice device, const VkPrivateDataSlotCreateInfo *info,
                                      const VkAllocationCallbacks *allocator, VkPrivateDataSlot *out) {
    PrivateSlot *slot = calloc(1,sizeof *slot);
    if (!slot) return VK_ERROR_OUT_OF_HOST_MEMORY;
    pthread_mutex_init(&slot->lock, NULL);
    *out = (VkPrivateDataSlot)slot;
    return VK_SUCCESS;
}
static void gDestroyPrivateDataSlot(VkDevice device, VkPrivateDataSlot object, const VkAllocationCallbacks *allocator) {
    PrivateSlot *slot = (void *)object;
    if (!slot) return;
    while (slot->items) {
        struct PrivateValue *v = slot->items;
        slot->items = v->next;
        free(v);
    }
    pthread_mutex_destroy(&slot->lock);
    free(slot);
}
static VkResult gSetPrivateData(VkDevice device, VkObjectType type, uint64_t handle,
                                VkPrivateDataSlot object, uint64_t value) {
    PrivateSlot *slot = (void *)object;
    pthread_mutex_lock(&slot->lock);
    struct PrivateValue *v = slot->items;
    while (v && (v->object != handle || v->type != type)) v = v->next;
    if (!v) {
        v = malloc(sizeof *v);
        if (v) { *v = (struct PrivateValue){handle, value, type, slot->items}; slot->items = v; }
    }
    if (v) v->value = value;
    pthread_mutex_unlock(&slot->lock);
    return v ? VK_SUCCESS : VK_ERROR_OUT_OF_HOST_MEMORY;
}
static void gGetPrivateData(VkDevice device, VkObjectType type, uint64_t handle,
                            VkPrivateDataSlot object, uint64_t *out) {
    PrivateSlot *slot = (void *)object;
    *out = 0;
    pthread_mutex_lock(&slot->lock);
    for (struct PrivateValue *v = slot->items; v; v = v->next)
        if (v->object == handle && v->type == type) { *out = v->value; break; }
    pthread_mutex_unlock(&slot->lock);
}

#include "present.h"

static PFN_vkVoidFunction lookup(const char *name, unsigned low, unsigned high) {
    static const struct { const char *name; PFN_vkVoidFunction f; unsigned scope; } table[] = {
#include "vk-table.inc"
    };
    if (!name) return NULL;
    size_t min = 0, max = sizeof table / sizeof table[0];
    while (min < max) {
        size_t mid = min + (max-min)/2;
        int order = strcmp(name, table[mid].name);
        if (!order) return table[mid].scope >= low && table[mid].scope <= high ? table[mid].f : NULL;
        if (order < 0) max = mid;
        else min = mid + 1;
    }
    return NULL;
}

static PFN_vkVoidFunction gGetDeviceProcAddr(VkDevice device, const char *name) { return lookup(name, 2, 2); }
static PFN_vkVoidFunction gGetInstanceProcAddr(VkInstance instance, const char *name) {
    return lookup(name, 0, instance ? 2 : 0);
}

#define EXPORT __attribute__((visibility("default")))
EXPORT PFN_vkVoidFunction vk_icdGetInstanceProcAddr(VkInstance instance, const char *name) {
    return gGetInstanceProcAddr(instance, name);
}
EXPORT PFN_vkVoidFunction vk_icdGetPhysicalDeviceProcAddr(VkInstance instance, const char *name) {
    return lookup(name, 1, 1);
}
EXPORT VkResult vk_icdNegotiateLoaderICDInterfaceVersion(uint32_t *version) {
    if (*version > 5) *version = 5;
    return *version >= 3 ? VK_SUCCESS : VK_ERROR_INCOMPATIBLE_DRIVER;
}
