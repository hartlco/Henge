/* Vulkan for the Omarchy guest. A guest ICD owns Linux presentation and
   descriptor templates. Only decoded, typed Vulkan calls reach MoltenVK.
   No device is opened until a guest application actually uses the ICD. */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <TargetConditionals.h>
#include <pthread.h>
#include <stdatomic.h>
#include <sys/mman.h>
#include "arch_vulkan.h"
#include "../tools/arch/metal-wire.h"

#define HVK_HOST 1
#define VK_USE_PLATFORM_METAL_EXT 1
#define VK_ENABLE_BETA_EXTENSIONS 1
#include "../tools/arch/vulkan/codec.h"

enum { OBJECTS = 32768, MAX_LOGICAL = 4, PAGES = HVK_MEMORY_SIZE / HVK_PAGE };
#define HEAP_BYTES (768u << 20)
typedef struct {
    uint32_t first, pages;
    uint64_t bytes;
} Allocation;
typedef struct {
    uintptr_t native, device, pool;
    uint32_t generation, next, surface;
    enum vk_kind kind;
    Allocation allocation;
} Object;

typedef struct {
    HvArchVulkan *gpu;
    pthread_mutex_t lock;
    uint32_t serial, generation, unused, retire, devices, live;
    bool broken, zink, trace, metal_objects;
    VkInstance instance;
    VkPhysicalDevice physical;
    VkPhysicalDeviceMemoryProperties memory;
    VkPhysicalDeviceProperties properties;
    VkExtensionProperties extensions[160];
    uint32_t extension_count;
    uint64_t calls, submissions, draws, dispatches;
    uint8_t *snapshot;
    Wire *wire;
    Object *objects, *last_memory;
    Allocation pending;
    struct { VkDevice device; VkDescriptorSetLayout layout; } *retired_layouts;
    uint32_t retired_layout_count, retired_layout_capacity;
} Client;
struct HvArchVulkan {
    HvWayland *display;
    bool dynamic_stride;
    uint8_t *shared;
    pthread_mutex_t heap;
    uint64_t allocated;
    uint8_t pages[PAGES];
    _Atomic uint32_t active;
    Client clients[HVK_CLIENTS];
};

/* Device-local resources and imported pages share a total budget. An
   anonymous, page-aligned aperture is separate from main guest memory.
   It consumes no physical memory at boot and is never part of Mac saves. */
static void *aperture(HvArchVulkan *gpu, uint32_t first) {
    return gpu->shared + HVK_CONTROL_SIZE + ((size_t)first * HVK_PAGE);
}

static bool reserve_memory(HvArchVulkan *gpu, Allocation *a, uint64_t bytes, bool shared) {
    if (!bytes || bytes > HEAP_BYTES || (shared && bytes > HVK_MEMORY_SIZE)) return false;
    bool ok = false;
    uint32_t pages = shared ? (uint32_t)((bytes + HVK_PAGE - 1) / HVK_PAGE) : 0;
    pthread_mutex_lock(&gpu->heap);
    if (gpu->allocated <= HEAP_BYTES - bytes) {
        uint32_t start = 0;
        while (start + pages <= PAGES) {
            uint32_t n = 0;
            while (n < pages && !gpu->pages[start+n]) n++;
            if (n == pages) {
                memset(gpu->pages + start, 1, pages);
                *a = (Allocation){start, pages, bytes};
                gpu->allocated += bytes;
                ok = true;
                break;
            }
            start += n + 1;
        }
    }
    pthread_mutex_unlock(&gpu->heap);
    if (ok && pages) madvise(aperture(gpu, a->first), (size_t)pages * HVK_PAGE, MADV_FREE_REUSE);
    return ok;
}

static void release_memory(HvArchVulkan *gpu, Allocation *a) {
    if (!a->bytes) return;
    if (a->pages) madvise(aperture(gpu, a->first), (size_t)a->pages * HVK_PAGE, MADV_FREE_REUSABLE);
    pthread_mutex_lock(&gpu->heap);
    memset(gpu->pages + a->first, 0, a->pages);
    gpu->allocated -= a->bytes;
    pthread_mutex_unlock(&gpu->heap);
    *a = (Allocation){0};
}

static uint64_t publish(Client *c, enum vk_kind kind, uintptr_t native, uintptr_t device, uintptr_t pool) {
    if (!native) return 0;
    if (kind == K_Queue) {
        for (unsigned i = 1; i < OBJECTS; ++i) {
            Object *o = &c->objects[i];
            if (o->kind == kind && o->native == native) return (uint64_t)o->generation << 32 | i;
        }
    }
    uint32_t i = c->unused;
    if (!i) { c->broken = true; return 0; }
    Object *o = &c->objects[i];
    c->unused = o->next;
    if (!++c->generation) ++c->generation;
    *o = (Object){.kind = kind, .native = native, .device = kind == K_Device ? native : device,
                  .pool = (kind == K_CommandBuffer || kind == K_DescriptorSet) ? pool : 0,
                  .generation = c->generation};
    if (kind == K_DeviceMemory) {
        o->allocation = c->pending;
        c->pending = (Allocation){0};
    }
    if (kind == K_Device) c->devices++;
    c->live++;
    return (uint64_t)o->generation << 32 | i;
}

static void forget(Client *c, uint32_t i) {
    Object *o = &c->objects[i];
    if (o->surface) hv_wayland_unshare_texture(c->gpu->display, o->surface);
    if (o->kind == K_DeviceMemory) release_memory(c->gpu, &o->allocation);
    if (o->kind == K_Device) c->devices--;
    *o = (Object){.next = c->unused};
    c->unused = i;
    c->live--;
}

static bool destroying(unsigned op, enum vk_kind k) {
#define RETIRE(name) case OP_Destroy##name: return k == K_##name
    switch (op) {
        RETIRE(Buffer); RETIRE(BufferView); RETIRE(CommandPool); RETIRE(DescriptorPool);
        RETIRE(DescriptorSetLayout); RETIRE(Device); RETIRE(Event); RETIRE(Fence);
        RETIRE(Framebuffer); RETIRE(Image); RETIRE(ImageView); RETIRE(Pipeline);
        RETIRE(PipelineCache); RETIRE(PipelineLayout); RETIRE(QueryPool); RETIRE(RenderPass);
        RETIRE(Sampler); RETIRE(SamplerYcbcrConversion); RETIRE(Semaphore); RETIRE(ShaderModule);
        case OP_FreeMemory: return k == K_DeviceMemory;
        case OP_FreeCommandBuffers: return k == K_CommandBuffer;
        case OP_FreeDescriptorSets: return k == K_DescriptorSet;
        default: return false;
    }
#undef RETIRE
}

static uintptr_t wire_handle(Wire *p, enum vk_kind kind, uintptr_t value) {
    if (!value || p->failed) return 0;
    Client *c = p->owner;
    unsigned i = (uint32_t)value;
    if (!i || i >= OBJECTS) { invalid(p); return 0; }
    Object *o = &c->objects[i];
    if (o->generation != (value >> 32) || o->kind != kind ||
        (o->device && p->device && o->device != p->device)) {
        invalid(p);
        return 0;
    }
    if (o->device) p->device = o->device;
    if (kind == K_CommandPool || kind == K_DescriptorPool) p->pool = o->native;
    if (kind == K_DeviceMemory) c->last_memory = o;
    if (destroying(p->op, kind)) {
        if (o->next || i == c->retire || (o->pool && p->pool != o->pool)) {
            invalid(p);
            return 0;
        }
        o->next = c->retire;
        c->retire = i;
    }
    return o->native;
}

static void retire(Wire *p, bool success) {
    Client *c = p->owner;
    while (c->retire) {
        uint32_t i = c->retire;
        c->retire = c->objects[i].next;
        c->objects[i].next = 0;
        if (success) forget(c, i);
    }
    if (success && (p->op == OP_DestroyDescriptorPool || p->op == OP_ResetDescriptorPool ||
                    p->op == OP_DestroyCommandPool) && p->pool) {
        for (unsigned i = 1; i < OBJECTS; ++i) {
            Object *o = &c->objects[i];
            if (o->pool == p->pool && o->device == p->device) forget(c, i);
        }
    }
}

/* A process can exit without destroying its objects. Destroy pools before
   the objects their buffers reference, then storage last. Each native
   object has exactly one owner even if the guest asks for a queue twice. */
static void destroy_children(Client *c, VkDevice device) {
    vkDeviceWaitIdle(device);
    const enum vk_kind order[] = {
        K_CommandPool, K_CommandBuffer, K_DescriptorPool, K_DescriptorSet,
        K_Framebuffer, K_Pipeline, K_PipelineLayout, K_DescriptorSetLayout, K_PipelineCache,
        K_RenderPass, K_ShaderModule, K_QueryPool, K_Event, K_Semaphore, K_Fence,
        K_ImageView, K_BufferView, K_Sampler, K_SamplerYcbcrConversion, K_Image, K_Buffer,
        K_DeviceMemory, K_Queue
    };
    for (size_t n = 0; n < sizeof order / sizeof order[0]; n++) {
        for (uint32_t i = 1; i < OBJECTS; ++i) {
            Object *o = &c->objects[i];
            if (o->kind != order[n] || o->device != (uintptr_t)device) continue;
#define DROP(name) case K_##name: vkDestroy##name(device, (Vk##name)o->native, NULL); break
            switch (o->kind) {
                DROP(CommandPool); DROP(DescriptorPool); DROP(Framebuffer); DROP(Pipeline);
                DROP(PipelineLayout); DROP(DescriptorSetLayout); DROP(PipelineCache);
                DROP(RenderPass); DROP(ShaderModule); DROP(QueryPool); DROP(Event); DROP(Semaphore);
                DROP(Fence); DROP(ImageView); DROP(BufferView); DROP(Sampler); DROP(SamplerYcbcrConversion);
                DROP(Image); DROP(Buffer);
                case K_DeviceMemory: vkFreeMemory(device, (VkDeviceMemory)o->native, NULL); break;
                default: break;   /* queues and objects freed by their pools */
            }
#undef DROP
            forget(c, i);
        }
    }
    for (uint32_t i = 0; i < c->retired_layout_count;) {
        if (c->retired_layouts[i].device == device) {
            vkDestroyDescriptorSetLayout(device, c->retired_layouts[i].layout, NULL);
            c->retired_layouts[i] = c->retired_layouts[--c->retired_layout_count];
        } else {
            i++;
        }
    }
    vkDestroyDevice(device, NULL);
}

static void close_client(Client *c) {
    if (c->objects) {
        for (uint32_t i = 1; i < OBJECTS; ++i) {
            Object *o = &c->objects[i];
            if (o->kind == K_Device) destroy_children(c, (VkDevice)o->native);
        }
    }
    if (c->instance) vkDestroyInstance(c->instance, NULL);
    if (c->calls) fprintf(stderr, "henge: Omarchy Vulkan%s calls=%llu submits=%llu draws=%llu dispatches=%llu\n",
                          c->zink ? " (OpenGL/Zink)" : "", c->calls, c->submissions, c->draws, c->dispatches);
    free(c->objects);
    free(c->snapshot);
    free(c->wire);
    free(c->retired_layouts);
    c->objects = NULL;
    c->snapshot = NULL;
    c->wire = NULL;
    c->retired_layouts = NULL;
    c->retired_layout_count = c->retired_layout_capacity = 0;
    c->instance = VK_NULL_HANDLE;
    c->physical = VK_NULL_HANDLE;
    c->calls = c->submissions = c->draws = c->dispatches = 0;
    c->broken = false;
    c->devices = c->live = c->retire = 0;
    release_memory(c->gpu, &c->pending);
    atomic_fetch_and(&c->gpu->active, ~(1u << (unsigned)(c - c->gpu->clients)));
}

static bool supported(const char *name) {
    static const char *names[] = {
#include "vk-extensions.inc"
    };
    for (unsigned i = 0; i < sizeof names / sizeof(*names); ++i)
        if (!strcmp(names[i], name)) return true;
    return false;
}

static VkResult open_client(Client *c, struct hvk_exchange *mail, bool zink) {
    close_client(c);
    c->trace = getenv("HENGE_VK_TRACE") != NULL;
    c->zink = zink;
    c->objects = calloc(OBJECTS, sizeof(*c->objects));
    c->snapshot = malloc(HVK_PAYLOAD);
    c->wire = calloc(1, sizeof(*c->wire));
    if (!c->objects || !c->snapshot || !c->wire) return VK_ERROR_OUT_OF_HOST_MEMORY;
    for (unsigned i = 1; i < OBJECTS-1; ++i) c->objects[i].next = i+1;
    c->unused = 1;
    static dispatch_once_t configure;
    dispatch_once(&configure, ^{ setenv("MVK_CONFIG_LOG_LEVEL", "1", 0); });
    VkApplicationInfo app = {.sType=VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName="Henge", .pEngineName="Henge", .apiVersion=VK_API_VERSION_1_3};
    VkInstanceCreateInfo info = {.sType=VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,.pApplicationInfo=&app};
    VkResult r = vkCreateInstance(&info, NULL, &c->instance);
    if (r != VK_SUCCESS) return r;
    uint32_t count = 1;
    r = vkEnumeratePhysicalDevices(c->instance, &count, &c->physical);
    if (r < 0 || !count) return VK_ERROR_INCOMPATIBLE_DRIVER;
    vkGetPhysicalDeviceMemoryProperties(c->physical, &c->memory);
    vkGetPhysicalDeviceProperties(c->physical, &c->properties);
    VkExtensionProperties all[384];
    count = sizeof all / sizeof all[0];
    r = vkEnumerateDeviceExtensionProperties(c->physical, NULL, &count, all);
    if (r < 0) return r;
    c->extension_count = 0;
    c->metal_objects = false;
    bool host = false;
    for (uint32_t i = 0; i < count; ++i) {
        if (!strcmp(all[i].extensionName, VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME)) host = true;
        if (!strcmp(all[i].extensionName, VK_EXT_METAL_OBJECTS_EXTENSION_NAME)) c->metal_objects = true;
        if (!c->gpu->dynamic_stride &&
            !strcmp(all[i].extensionName, VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME)) continue;
        if (supported(all[i].extensionName) && c->extension_count < sizeof c->extensions / sizeof c->extensions[0])
            c->extensions[c->extension_count++] = all[i];
    }
    if (!host) return VK_ERROR_INCOMPATIBLE_DRIVER;
    mail->instance = publish(c, K_Instance, (uintptr_t)c->instance, 0, 0);
    mail->physical = publish(c, K_PhysicalDevice, (uintptr_t)c->physical, 0, 0);
    if (!++c->serial) ++c->serial;
    mail->serial = c->serial;
    atomic_fetch_or(&c->gpu->active, 1u << (unsigned)(c - c->gpu->clients));
    fprintf(stderr, "henge: Omarchy %s on Metal (%s), Vulkan %u.%u\n", c->zink ? "OpenGL via Zink" : "Vulkan",
            c->properties.deviceName, VK_VERSION_MAJOR(c->properties.apiVersion), VK_VERSION_MINOR(c->properties.apiVersion));
    return VK_SUCCESS;
}

#include "vk-adapters.inc"

static VkResult host_CreateDevice(Wire *p, VkPhysicalDevice gpu, const VkDeviceCreateInfo *input,
                                  const VkAllocationCallbacks *allocator, VkDevice *out) {
    (void)allocator;
    Client *c = p->owner;
    if (c->devices >= MAX_LOGICAL || input->queueCreateInfoCount != 1 ||
        input->pQueueCreateInfos[0].queueFamilyIndex || input->pQueueCreateInfos[0].queueCount != 1)
        return VK_ERROR_INITIALIZATION_FAILED;
    const char *names[259];
    uint32_t n = 0;
    for (uint32_t i = 0; i < input->enabledExtensionCount; ++i) {
        const char *name = input->ppEnabledExtensionNames[i];
        if (!strcmp(name, VK_KHR_SWAPCHAIN_EXTENSION_NAME) ||
            !strcmp(name, VK_KHR_PORTABILITY_SUBSET_EXTENSION_NAME)) continue;
        if (!supported(name)) return VK_ERROR_EXTENSION_NOT_PRESENT;
        names[n++] = name;
    }
    names[n++] = VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME;
    names[n++] = VK_KHR_PORTABILITY_SUBSET_EXTENSION_NAME;
    if (c->metal_objects) names[n++] = VK_EXT_METAL_OBJECTS_EXTENSION_NAME;
    VkDeviceCreateInfo info = *input;
    info.enabledExtensionCount = n;
    info.ppEnabledExtensionNames = names;
    return vkCreateDevice(gpu, &info, NULL, out);
}

static VkResult host_CreateImage(Wire *p, VkDevice device, const VkImageCreateInfo *input,
                                 const VkAllocationCallbacks *allocator, VkImage *out) {
    (void)allocator;
#if TARGET_OS_SIMULATOR
    if (input->tiling == VK_IMAGE_TILING_LINEAR) return VK_ERROR_FORMAT_NOT_SUPPORTED;
#endif
    Client *c = p->owner;
    VkImageCreateInfo info = *input;
    VkExportMetalObjectCreateInfoEXT request = {.sType=VK_STRUCTURE_TYPE_EXPORT_METAL_OBJECT_CREATE_INFO_EXT,
        .pNext=input->pNext, .exportObjectType=VK_EXPORT_METAL_OBJECT_TYPE_METAL_TEXTURE_BIT_EXT};
    if (c->metal_objects && c->gpu->display && input->imageType == VK_IMAGE_TYPE_2D &&
        (input->format == VK_FORMAT_B8G8R8A8_UNORM || input->format == VK_FORMAT_B8G8R8A8_SRGB) &&
        input->extent.width <= HM_WIDTH && input->extent.height <= HM_HEIGHT &&
        input->samples == VK_SAMPLE_COUNT_1_BIT && (input->usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT))
        info.pNext = &request;
    return vkCreateImage(device, &info, NULL, out);
}

/* The ICD receives a display token only. The native Metal object stays
   here and is released on image destruction and on process exit. */
static uint32_t share_image(Client *c, uint64_t image) {
    uint32_t index = (uint32_t)image;
    if (!c->metal_objects || !c->gpu->display || !index || index >= OBJECTS) return 0;
    Object *o = &c->objects[index];
    if (o->kind != K_Image || o->generation != (image >> 32) || !o->device) return 0;
    if (!o->surface) {
        VkExportMetalTextureInfoEXT texture = {.sType=VK_STRUCTURE_TYPE_EXPORT_METAL_TEXTURE_INFO_EXT,
            .image=(VkImage)o->native, .plane=VK_IMAGE_ASPECT_COLOR_BIT};
        VkExportMetalObjectsInfoEXT info = {.sType=VK_STRUCTURE_TYPE_EXPORT_METAL_OBJECTS_INFO_EXT,
            .pNext=&texture};
        vkExportMetalObjectsEXT((VkDevice)o->device, &info);
        o->surface = hv_wayland_share_texture(c->gpu->display, (__bridge void *)texture.mtlTexture);
    }
    return o->surface;
}

static void host_DestroyDescriptorSetLayout(Wire *p, VkDevice device, VkDescriptorSetLayout layout,
                                            const VkAllocationCallbacks *allocator) {
    Client *c = p->owner;
    if (!layout) return;
    /* MVKDescriptorSet stores a raw layout pointer. Zink can destroy a push
       layout while descriptor sets allocated from it are still updated after
       a GL context is recreated. Keep the layout until the device goes away. */
    if (c->retired_layout_count == c->retired_layout_capacity) {
        uint32_t capacity = c->retired_layout_capacity ? c->retired_layout_capacity * 2 : 16;
        void *grown = realloc(c->retired_layouts, (size_t)capacity * sizeof *c->retired_layouts);
        if (!grown) {
            vkDestroyDescriptorSetLayout(device, layout, allocator);
            return;
        }
        c->retired_layouts = grown;
        c->retired_layout_capacity = capacity;
    }
    c->retired_layouts[c->retired_layout_count].device = device;
    c->retired_layouts[c->retired_layout_count].layout = layout;
    c->retired_layout_count++;
}

static void host_DestroyDevice(Wire *p, VkDevice device, const VkAllocationCallbacks *allocator) {
    (void)allocator;
    destroy_children(p->owner, device);
}

static VkResult host_EnumerateDeviceExtensionProperties(Wire *p, VkPhysicalDevice gpu, const char *layer,
                                                         uint32_t *count, VkExtensionProperties *out) {
    (void)gpu;
    if (layer) return VK_ERROR_LAYER_NOT_PRESENT;
    Client *c = p->owner;
    uint32_t available = c->extension_count + 1;
    if (!out) { *count = available; return VK_SUCCESS; }
    if (*count > available) *count = available;
    if (*count) {
        out[0] = (VkExtensionProperties){VK_KHR_SWAPCHAIN_EXTENSION_NAME, VK_KHR_SWAPCHAIN_SPEC_VERSION};
        memcpy(out+1, c->extensions, (*count-1) * sizeof(*out));
    }
    return *count < available ? VK_INCOMPLETE : VK_SUCCESS;
}

static void limits(VkPhysicalDeviceProperties *out) {
    char name[sizeof out->deviceName];
    memcpy(name, out->deviceName, sizeof name);
    snprintf(out->deviceName, sizeof out->deviceName, "Henge Metal (%.*s)", (int)sizeof(name)-16, name);
    if (out->apiVersion > VK_API_VERSION_1_3) out->apiVersion = VK_API_VERSION_1_3;
    if (out->limits.maxMemoryAllocationCount > 4096) out->limits.maxMemoryAllocationCount = 4096;
}

static void host_GetPhysicalDeviceProperties(Wire *p, VkPhysicalDevice gpu, VkPhysicalDeviceProperties *out) {
    (void)p;
    vkGetPhysicalDeviceProperties(gpu, out);
    limits(out);
}

static void host_GetPhysicalDeviceProperties2(Wire *p, VkPhysicalDevice gpu, VkPhysicalDeviceProperties2 *out) {
    (void)p;
    vkGetPhysicalDeviceProperties2(gpu, out);
    limits(&out->properties);
    for (VkBaseOutStructure *b = out->pNext; b; b = b->pNext) {
        /* This virtual device has its own feature set and hasn't run the
           Vulkan conformance suite. Don't inherit the host's certification. */
        if (b->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES)
            ((VkPhysicalDeviceDriverProperties *)b)->conformanceVersion = (VkConformanceVersion){0};
        if (b->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES)
            ((VkPhysicalDeviceVulkan12Properties *)b)->conformanceVersion = (VkConformanceVersion){0};
        if (b->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_PROPERTIES)
            ((VkPhysicalDeviceVulkan11Properties *)b)->maxMemoryAllocationSize = HVK_MEMORY_SIZE;
        if (b->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_3_PROPERTIES)
            ((VkPhysicalDeviceMaintenance3Properties *)b)->maxMemoryAllocationSize = HVK_MEMORY_SIZE;
        if (b->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_4_PROPERTIES)
            ((VkPhysicalDeviceMaintenance4Properties *)b)->maxBufferSize = HVK_MEMORY_SIZE;
        if (b->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_PROPERTIES)
            ((VkPhysicalDeviceVulkan13Properties *)b)->maxBufferSize = HVK_MEMORY_SIZE;
    }
}

static void host_GetPhysicalDeviceFeatures(Wire *p, VkPhysicalDevice gpu, VkPhysicalDeviceFeatures *out) {
    (void)p;
    vkGetPhysicalDeviceFeatures(gpu, out);
}

static void host_GetPhysicalDeviceFeatures2(Wire *p, VkPhysicalDevice gpu, VkPhysicalDeviceFeatures2 *out) {
    Client *c = p->owner;
    vkGetPhysicalDeviceFeatures2(gpu, out);
    for (VkBaseOutStructure *b = out->pNext; b; b = b->pNext) {
        if (b->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_FEATURES_EXT &&
            !c->gpu->dynamic_stride)
            ((VkPhysicalDeviceExtendedDynamicStateFeaturesEXT *)b)->extendedDynamicState = VK_FALSE;
        if (b->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES) {
            VkPhysicalDeviceVulkan12Features *f = (void *)b;
            f->bufferDeviceAddress = f->bufferDeviceAddressCaptureReplay = f->bufferDeviceAddressMultiDevice = false;
        }
        if (b->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES) {
            VkPhysicalDeviceBufferDeviceAddressFeatures *f = (void *)b;
            f->bufferDeviceAddress = f->bufferDeviceAddressCaptureReplay = f->bufferDeviceAddressMultiDevice = false;
        }
    }
}

static void memory_limits(VkPhysicalDeviceMemoryProperties *out) {
    for (uint32_t i = 0; i < out->memoryHeapCount; i++)
        if (out->memoryHeaps[i].size > HEAP_BYTES) out->memoryHeaps[i].size = HEAP_BYTES;
}

static void host_GetPhysicalDeviceMemoryProperties(Wire *p, VkPhysicalDevice gpu, VkPhysicalDeviceMemoryProperties *out) {
    (void)p;
    vkGetPhysicalDeviceMemoryProperties(gpu, out);
    memory_limits(out);
}

static void host_GetPhysicalDeviceMemoryProperties2(Wire *p, VkPhysicalDevice gpu, VkPhysicalDeviceMemoryProperties2 *out) {
    Client *c = p->owner;
    vkGetPhysicalDeviceMemoryProperties2(gpu, out);
    memory_limits(&out->memoryProperties);
    for (VkBaseOutStructure *b = out->pNext; b; b = b->pNext) {
        if (b->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT) {
            VkPhysicalDeviceMemoryBudgetPropertiesEXT *budget = (void *)b;
            pthread_mutex_lock(&c->gpu->heap);
            budget->heapBudget[0] = HEAP_BYTES;
            budget->heapUsage[0] = c->gpu->allocated;
            pthread_mutex_unlock(&c->gpu->heap);
        }
    }
}

/* Present, graphics, compute, and transfers share one queue family. */
static void host_GetPhysicalDeviceQueueFamilyProperties(Wire *p, VkPhysicalDevice gpu, uint32_t *n,
                                                        VkQueueFamilyProperties *out) {
    (void)p;
    if (!out) { *n = 1; return; }
    if (*n > 1) *n = 1;
    if (*n) vkGetPhysicalDeviceQueueFamilyProperties(gpu, n, out);
}

static void host_GetPhysicalDeviceQueueFamilyProperties2(Wire *p, VkPhysicalDevice gpu, uint32_t *n,
                                                         VkQueueFamilyProperties2 *out) {
    (void)p;
    if (!out) { *n = 1; return; }
    if (*n > 1) *n = 1;
    if (*n) vkGetPhysicalDeviceQueueFamilyProperties2(gpu, n, out);
}

/* No fd or Metal export from the emulated system. */
static void host_GetPhysicalDeviceExternalBufferProperties(Wire *p, VkPhysicalDevice gpu,
        const VkPhysicalDeviceExternalBufferInfo *info, VkExternalBufferProperties *out) {
    (void)p; (void)gpu; (void)info;
    out->externalMemoryProperties = (VkExternalMemoryProperties){0};
}

static void host_GetPhysicalDeviceExternalSemaphoreProperties(Wire *p, VkPhysicalDevice gpu,
        const VkPhysicalDeviceExternalSemaphoreInfo *info, VkExternalSemaphoreProperties *out) {
    (void)p; (void)gpu; (void)info;
    out->compatibleHandleTypes = out->exportFromImportedHandleTypes = out->externalSemaphoreFeatures = 0;
}
static void host_GetPhysicalDeviceExternalFenceProperties(Wire *p, VkPhysicalDevice gpu,
        const VkPhysicalDeviceExternalFenceInfo *info, VkExternalFenceProperties *out) {
    (void)p; (void)gpu; (void)info;
    out->compatibleHandleTypes = out->exportFromImportedHandleTypes = out->externalFenceFeatures = 0;
}
/* Simulator Metal rejects a linear texture backed by host-visible memory.
   Ask clients to stage uploads into optimal images on that backend only. */
static void host_GetPhysicalDeviceFormatProperties(Wire *p, VkPhysicalDevice gpu, VkFormat format,
        VkFormatProperties *out) {
    (void)p;
    vkGetPhysicalDeviceFormatProperties(gpu, format, out);
#if TARGET_OS_SIMULATOR
    out->linearTilingFeatures = 0;
#endif
}

static void host_GetPhysicalDeviceFormatProperties2(Wire *p, VkPhysicalDevice gpu, VkFormat format,
        VkFormatProperties2 *out) {
    (void)p;
    vkGetPhysicalDeviceFormatProperties2(gpu, format, out);
#if TARGET_OS_SIMULATOR
    out->formatProperties.linearTilingFeatures = 0;
    for (VkBaseOutStructure *b = out->pNext; b; b = b->pNext)
        if (b->sType == VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_3)
            ((VkFormatProperties3 *)b)->linearTilingFeatures = 0;
#endif
}

static VkResult host_GetPhysicalDeviceImageFormatProperties(Wire *p, VkPhysicalDevice gpu,
        VkFormat format, VkImageType type, VkImageTiling tiling, VkImageUsageFlags usage,
        VkImageCreateFlags flags, VkImageFormatProperties *out) {
    (void)p;
#if TARGET_OS_SIMULATOR
    if (tiling == VK_IMAGE_TILING_LINEAR) return VK_ERROR_FORMAT_NOT_SUPPORTED;
#endif
    return vkGetPhysicalDeviceImageFormatProperties(gpu, format, type, tiling, usage, flags, out);
}

static VkResult host_GetPhysicalDeviceImageFormatProperties2(Wire *p, VkPhysicalDevice gpu,
        const VkPhysicalDeviceImageFormatInfo2 *info, VkImageFormatProperties2 *out) {
    (void)p;
#if TARGET_OS_SIMULATOR
    if (info->tiling == VK_IMAGE_TILING_LINEAR) return VK_ERROR_FORMAT_NOT_SUPPORTED;
#endif
    for (const VkBaseInStructure *b = info->pNext; b; b = b->pNext) {
        if (b->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO &&
            ((const VkPhysicalDeviceExternalImageFormatInfo *)b)->handleType) return VK_ERROR_FORMAT_NOT_SUPPORTED;
    }
    return vkGetPhysicalDeviceImageFormatProperties2(gpu, info, out);
}

static VkResult host_AllocateMemory(Wire *p, VkDevice device, const VkMemoryAllocateInfo *input,
                                    const VkAllocationCallbacks *allocator, VkDeviceMemory *out) {
    (void)allocator;
    Client *c = p->owner;
    if (input->memoryTypeIndex >= c->memory.memoryTypeCount) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    bool shared = (c->memory.memoryTypes[input->memoryTypeIndex].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) != 0;
    if (!reserve_memory(c->gpu, &c->pending, input->allocationSize, shared)) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    VkMemoryAllocateInfo info = *input;
    VkImportMemoryHostPointerInfoEXT host = {.sType=VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT,
        .pNext=info.pNext,.handleType=VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
        .pHostPointer=aperture(c->gpu, c->pending.first)};
    if (shared) {
        info.allocationSize = (uint64_t)c->pending.pages * HVK_PAGE;
        info.pNext = &host;
    }
    VkResult r = vkAllocateMemory(device, &info, NULL, out);
    if (r != VK_SUCCESS) release_memory(c->gpu, &c->pending);
    return r;
}

static VkResult host_MapMemory(Wire *p, VkDevice device, VkDeviceMemory memory,
                               VkDeviceSize offset, VkDeviceSize size, VkMemoryMapFlags flags, void **out) {
    Client *c = p->owner;
    if (!c->last_memory) return VK_ERROR_MEMORY_MAP_FAILED;
    Allocation a = c->last_memory->allocation;
    if (!a.pages || offset >= a.bytes || (size != VK_WHOLE_SIZE && size > a.bytes-offset))
        return VK_ERROR_MEMORY_MAP_FAILED;
    void *ptr = NULL;
    VkResult r = vkMapMemory(device, memory, offset, size, flags, &ptr);
    if (r != VK_SUCCESS) return r;
    uintptr_t relative = (uintptr_t)ptr - (uintptr_t)aperture(c->gpu, 0);
    if (relative != (uintptr_t)a.first * HVK_PAGE + offset) {
        vkUnmapMemory(device, memory);
        return VK_ERROR_MEMORY_MAP_FAILED;
    }
    *out = (void *)relative;
    return VK_SUCCESS;
}

/* Caches accelerate compilation during a process lifetime. Do not pass
   serialized driver-private cache data between Linux and iPadOS. */
static VkResult host_CreatePipelineCache(Wire *p, VkDevice device, const VkPipelineCacheCreateInfo *input,
                                         const VkAllocationCallbacks *allocator, VkPipelineCache *out) {
    (void)p; (void)allocator;
    return vkCreatePipelineCache(device, input, NULL, out);
}
static VkResult host_GetPipelineCacheData(Wire *p, VkDevice device, VkPipelineCache cache, size_t *size, void *data) {
    (void)device; (void)cache;
    Client *c = p->owner;
    VkPipelineCacheHeaderVersionOne h = {.headerSize = sizeof h, .headerVersion = VK_PIPELINE_CACHE_HEADER_VERSION_ONE,
                                        .vendorID = c->properties.vendorID, .deviceID = c->properties.deviceID};
    memcpy(h.pipelineCacheUUID, c->properties.pipelineCacheUUID, sizeof(h.pipelineCacheUUID));
    if (data && *size < sizeof h) { *size = 0; return VK_INCOMPLETE; }
    if (data) memcpy(data, &h, sizeof h);
    *size = sizeof h;
    return VK_SUCCESS;
}

/* Never sleep indefinitely in an MMIO instruction. Other threads in the
   same client must remain able to signal the object or submit its work. */
static VkResult host_WaitForFences(Wire *p, VkDevice device, uint32_t n, const VkFence *fences,
                                   VkBool32 all, uint64_t timeout) {
    (void)p;
    return vkWaitForFences(device, n, fences, all, timeout > 2000000 ? 2000000 : timeout);
}
static VkResult host_WaitSemaphores(Wire *p, VkDevice device, const VkSemaphoreWaitInfo *info, uint64_t timeout) {
    (void)p;
    return vkWaitSemaphores(device, info, timeout > 2000000 ? 2000000 : timeout);
}

static bool preflight(Wire *p) {
    Client *c = p->owner;
    unsigned required = 0;
    for (uint32_t i = 0; i < p->replies; ++i) {
        if (p->output[i].kind) {
            if (p->output[i].count >= OBJECTS - c->live - required) return false;
            required += p->output[i].count;
        }
    }
    switch (p->op) {
        case OP_CreateShaderModule:
            return ((struct req_CreateShaderModule *)p->data)->pCreateInfo->pCode[0] == 0x07230203;
        case OP_CreateBuffer:
            return ((struct req_CreateBuffer *)p->data)->pCreateInfo->size <= HVK_MEMORY_SIZE;
        case OP_GetDeviceQueue: {
            struct req_GetDeviceQueue *q = (void *)p->data;
            return !q->queueFamilyIndex && !q->queueIndex;
        }
        case OP_GetDeviceQueue2: {
            const VkDeviceQueueInfo2 *q = ((struct req_GetDeviceQueue2 *)p->data)->pQueueInfo;
            return !q->queueFamilyIndex && !q->queueIndex;
        }
        case OP_QueueSubmit: case OP_QueueSubmit2: c->submissions++; break;
        case OP_CmdDraw: case OP_CmdDrawIndexed: case OP_CmdDrawIndirect: case OP_CmdDrawIndexedIndirect:
        case OP_CmdDrawIndirectCount: case OP_CmdDrawIndexedIndirectCount: c->draws++; break;
        case OP_CmdDispatch: case OP_CmdDispatchIndirect: case OP_CmdDispatchBase: c->dispatches++; break;
    }
    return true;
}
#include "vk-host.inc"

static VkResult execute(Client *c, struct hvk_exchange *mail) {
    struct hvk_exchange h;
    memcpy(&h, mail, sizeof h);
    if (h.version != HVK_MAGIC || h.revision != HVK_REVISION || h.bytes < sizeof(struct hvk_command) ||
        h.bytes > HVK_PAYLOAD || (h.bytes & 7)) return VK_ERROR_INCOMPATIBLE_DRIVER;
    struct hvk_command first;
    memcpy(&first, mail->data, sizeof first);
    if (h.bytes == sizeof first && first.op == OP_Open) {
        VkResult r = open_client(c, mail, h.zink != 0);
        if (r != VK_SUCCESS) close_client(c);
        return r;
    }
    if (!c->instance || c->serial != h.serial) return VK_ERROR_DEVICE_LOST;
    if (h.bytes == sizeof first && first.op == OP_Close) { close_client(c); return VK_SUCCESS; }
    if (c->broken) return VK_ERROR_DEVICE_LOST;

    memcpy(c->snapshot, mail->data, h.bytes);
    const struct hvk_command *control = (void *)c->snapshot;
    if (control->op == OP_Share) {
        if (control->bytes != sizeof(struct hvk_shared_image) ||
            h.bytes != sizeof *control + sizeof(struct hvk_shared_image)) return VK_ERROR_DEVICE_LOST;
        const struct hvk_shared_image *request = (void *)control->data;
        struct hvk_shared_image *reply = (void *)(mail->data + sizeof *control);
        reply->token = share_image(c, request->image);
        return VK_SUCCESS;
    }
    uint32_t offset = 0;
    while (offset < h.bytes) {
        struct hvk_command *cmd = (void *)(c->snapshot + offset);
        if (cmd->bytes > h.bytes - offset - sizeof(*cmd) || (cmd->bytes & 7)) return VK_ERROR_DEVICE_LOST;
        offset += sizeof(*cmd);
        if (offset + cmd->bytes != h.bytes && !cmd_async(cmd->op)) return VK_ERROR_DEVICE_LOST;
        Wire *p = c->wire;
        memset(p, 0, offsetof(Wire, output));
        p->owner = c;
        p->op = cmd->op;
        p->data = cmd->data;
        p->size = cmd->bytes;
        c->last_memory = NULL;
        c->calls++;
        if (c->trace) fprintf(stderr, "vk %u %s %u\n", c->serial, op_name(p->op), p->size);
        VkResult r = invoke(p);
        retire(p, r == VK_SUCCESS);
        if (p->failed || r == VK_ERROR_DEVICE_LOST) {
            fprintf(stderr, "henge: rejected %s, codec %u, %u/%u bytes\n", op_name(p->op), p->failed, p->pos, p->size);
            return VK_ERROR_DEVICE_LOST;
        }
        for (uint32_t i = 0; i < p->replies; ++i) {
            Reply *reply = &p->output[i];
            uint8_t *src = p->data + reply->offset;
            if (reply->kind != K_None) {
                uintptr_t *values = (void *)src;
                for (uint32_t j = 0; j < reply->count; ++j) {
                    if (r != VK_SUCCESS && reply->kind != K_Pipeline) values[j] = 0;
                    values[j] = publish(c, reply->kind, values[j], p->device, p->pool);
                }
            }
            copy_reply(reply, mail->data + offset + reply->offset, src);
        }
        if (r != VK_SUCCESS) return r;
        offset += cmd->bytes;
    }
    return VK_SUCCESS;
}

HvArchVulkan *hv_arch_vulkan_create(HvWayland *display) {
    if (getenv("HV_NO_ARCH_VULKAN")) return NULL;
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    if (!device) return NULL;
    HvArchVulkan *gpu = calloc(1, sizeof(*gpu));
    if (!gpu) return NULL;
    gpu->display = display;
    /* MoltenVK exposes the extension on some devices where changing the
       vertex binding stride still fails during pipeline creation. */
    if (@available(macOS 14.0, iOS 17.0, *))
        gpu->dynamic_stride = [device supportsFamily:MTLGPUFamilyApple4];
    gpu->shared = mmap(NULL, HVK_CONTROL_SIZE + HVK_MEMORY_SIZE, PROT_READ|PROT_WRITE,
                       MAP_PRIVATE | MAP_ANON, -1, 0);
    if (gpu->shared == MAP_FAILED) { free(gpu); return NULL; }
    pthread_mutex_init(&gpu->heap, NULL);
    for (unsigned i = 0; i < HVK_CLIENTS; ++i) {
        gpu->clients[i].gpu = gpu;
        pthread_mutex_init(&gpu->clients[i].lock, NULL);
    }
    return gpu;
}

void *hv_arch_vulkan_shared(HvArchVulkan *gpu) { return gpu ? gpu->shared : NULL; }

void hv_arch_vulkan_drain(HvArchVulkan *gpu) {
    if (!gpu || !atomic_load(&gpu->active)) return;
    @autoreleasepool {
        for (unsigned i = 0; i < HVK_CLIENTS; ++i) {
            Client *c = &gpu->clients[i];
            pthread_mutex_lock(&c->lock);
            if (c->objects && c->devices)
                for (unsigned n = 1; n < OBJECTS; n++)
                    if (c->objects[n].kind == K_Device) vkDeviceWaitIdle((VkDevice)c->objects[n].native);
            pthread_mutex_unlock(&c->lock);
        }
    }
}

void hv_arch_vulkan_destroy(HvArchVulkan *gpu) {
    if (!gpu) return;
    @autoreleasepool {
        for (unsigned i = 0; i < HVK_CLIENTS; ++i) {
            close_client(&gpu->clients[i]);
            pthread_mutex_destroy(&gpu->clients[i].lock);
        }
    }
    pthread_mutex_destroy(&gpu->heap);
    munmap(gpu->shared, HVK_CONTROL_SIZE + HVK_MEMORY_SIZE);
    free(gpu);
}

uint64_t hv_arch_vulkan_read(void *opaque, uint64_t off, unsigned size) {
    HvArchVulkan *gpu = opaque;
    if (!gpu || size != 4) return 0;
    if (off == 0) return HVK_MAGIC;
    if (off == 4) return HVK_REVISION;
    if (off == 8) return atomic_load(&gpu->active);
    return 0;
}

void hv_arch_vulkan_write(void *opaque, uint64_t off, uint64_t value, unsigned size) {
    HvArchVulkan *gpu = opaque;
    bool reap = off >= HVK_REAP;
    if (reap) off -= HVK_REAP;
    if (!gpu || size != 4 || off % 4 || off >= HVK_CLIENTS * 4 || value != HVK_MAGIC) return;
    unsigned slot = (unsigned)off/4;
    Client *c = &gpu->clients[slot];
    struct hvk_exchange *mail = (void *)(gpu->shared + slot * HVK_SLAB);
    pthread_mutex_lock(&c->lock);
    @autoreleasepool {
        @try {
            if (reap) close_client(c);
            else mail->result = execute(c, mail);
        } @catch (NSException *exception) {
            fprintf(stderr, "henge: Omarchy Vulkan device error: %s\n", exception.name.UTF8String);
            c->broken = true;
            mail->result = VK_ERROR_DEVICE_LOST;
        }
    }
    pthread_mutex_unlock(&c->lock);
}
