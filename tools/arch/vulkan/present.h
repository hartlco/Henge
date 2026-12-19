/* Window system integration stays in the guest. The app supplies an
   ordinary wl_surface or XID. No display server address crosses the VM. */
#include <X11/Xlib-xcb.h>
#include <xcb/shm.h>
#include <wayland-client.h>
#include "../metal-wire.h"

typedef struct {
    struct wl_display *display;
    struct wl_surface *surface;
    xcb_connection_t *xcb;
    xcb_window_t window;
} WindowSurface;

static VkResult surface_new(WindowSurface s, VkSurfaceKHR *output) {
    if (getenv("HENGE_VK_TRACE")) fprintf(stderr, "Henge: %s surface\n", s.display ? "Wayland" : "X11");
    if (!(s.display && s.surface) && !(s.xcb && s.window)) return VK_ERROR_SURFACE_LOST_KHR;
    WindowSurface *w = malloc(sizeof *w);
    if (!w) return VK_ERROR_OUT_OF_HOST_MEMORY;
    *w = s;
    *output = (VkSurfaceKHR)w;
    return VK_SUCCESS;
}
static VkResult gCreateWaylandSurfaceKHR(VkInstance instance, const VkWaylandSurfaceCreateInfoKHR *info,
                                        const VkAllocationCallbacks *allocator, VkSurfaceKHR *out) {
    return surface_new((WindowSurface){.display=info->display, .surface=info->surface}, out);
}
static VkResult gCreateXcbSurfaceKHR(VkInstance instance, const VkXcbSurfaceCreateInfoKHR *info,
                                    const VkAllocationCallbacks *allocator, VkSurfaceKHR *out) {
    return surface_new((WindowSurface){.xcb=info->connection, .window=info->window}, out);
}
static VkResult gCreateXlibSurfaceKHR(VkInstance instance, const VkXlibSurfaceCreateInfoKHR *info,
                                     const VkAllocationCallbacks *allocator, VkSurfaceKHR *out) {
    return surface_new((WindowSurface){.xcb=XGetXCBConnection(info->dpy), .window=info->window}, out);
}
static void gDestroySurfaceKHR(VkInstance instance, VkSurfaceKHR surface, const VkAllocationCallbacks *allocator) {
    free((void *)surface);
}
static VkBool32 gGetPhysicalDeviceWaylandPresentationSupportKHR(VkPhysicalDevice gpu, uint32_t family,
                                                               struct wl_display *display) { return !family; }
static VkBool32 gGetPhysicalDeviceXcbPresentationSupportKHR(VkPhysicalDevice gpu, uint32_t family,
                                                           xcb_connection_t *xcb, xcb_visualid_t visual) { return !family; }
static VkBool32 gGetPhysicalDeviceXlibPresentationSupportKHR(VkPhysicalDevice gpu, uint32_t family,
                                                            Display *dpy, VisualID visual) { return !family; }
static VkResult gGetPhysicalDeviceSurfaceSupportKHR(VkPhysicalDevice gpu, uint32_t family,
                                                   VkSurfaceKHR surface, VkBool32 *supported) {
    *supported = surface && !family;
    return VK_SUCCESS;
}
static VkResult gGetPhysicalDeviceSurfaceFormatsKHR(VkPhysicalDevice gpu, VkSurfaceKHR surface,
                                                   uint32_t *n, VkSurfaceFormatKHR *formats) {
    static const VkSurfaceFormatKHR options[] = {
        {VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR},
        {VK_FORMAT_B8G8R8A8_SRGB, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR}
    };
    return enumerate(n, formats, options, sizeof *formats, 2);
}
static VkResult gGetPhysicalDeviceSurfaceFormats2KHR(VkPhysicalDevice gpu, const VkPhysicalDeviceSurfaceInfo2KHR *info,
                                                    uint32_t *n, VkSurfaceFormat2KHR *formats) {
    VkSurfaceFormatKHR v[2];
    VkResult r = gGetPhysicalDeviceSurfaceFormatsKHR(gpu, info->surface, n, formats ? v : NULL);
    if (formats) for (uint32_t i = 0; i < *n; i++) formats[i].surfaceFormat = v[i];
    return r;
}
static VkResult gGetPhysicalDeviceSurfacePresentModesKHR(VkPhysicalDevice gpu, VkSurfaceKHR surface,
                                                        uint32_t *n, VkPresentModeKHR *modes) {
    static const VkPresentModeKHR options[] = {VK_PRESENT_MODE_FIFO_KHR, VK_PRESENT_MODE_IMMEDIATE_KHR};
    return enumerate(n, modes, options, sizeof *modes, 2);
}

enum { MAX_IMAGES = 8, MAX_AXIS = 4096 };
static bool window_geometry(WindowSurface *s, VkExtent2D *extent, uint8_t *depth) {
    if (!s->xcb) return false;
    xcb_get_geometry_reply_t *r = xcb_get_geometry_reply(s->xcb, xcb_get_geometry(s->xcb, s->window), NULL);
    if (!r) return false;
    *extent = (VkExtent2D){r->width, r->height};
    if (depth) *depth = r->depth;
    free(r);
    return true;
}
static VkResult gGetPhysicalDeviceSurfaceCapabilitiesKHR(VkPhysicalDevice gpu, VkSurfaceKHR surface,
                                                        VkSurfaceCapabilitiesKHR *caps) {
    WindowSurface *s = (void *)surface;
    if (!s) return VK_ERROR_SURFACE_LOST_KHR;
    *caps = (VkSurfaceCapabilitiesKHR){
        .minImageCount=2, .maxImageCount=MAX_IMAGES, .maxImageArrayLayers=1,
        .currentExtent={UINT32_MAX,UINT32_MAX}, .minImageExtent={1,1}, .maxImageExtent={MAX_AXIS,MAX_AXIS},
        .supportedTransforms=VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR, .currentTransform=VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR,
        .supportedCompositeAlpha=VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR|VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR,
        .supportedUsageFlags=VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT|VK_IMAGE_USAGE_TRANSFER_SRC_BIT|
            VK_IMAGE_USAGE_TRANSFER_DST_BIT|VK_IMAGE_USAGE_SAMPLED_BIT|VK_IMAGE_USAGE_STORAGE_BIT|VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT,
    };
    if (s->xcb) {
        if (!window_geometry(s, &caps->currentExtent, NULL)) return VK_ERROR_SURFACE_LOST_KHR;
        caps->minImageExtent = caps->maxImageExtent = caps->currentExtent;
    }
    return VK_SUCCESS;
}
static VkResult gGetPhysicalDeviceSurfaceCapabilities2KHR(VkPhysicalDevice gpu, const VkPhysicalDeviceSurfaceInfo2KHR *info,
                                                         VkSurfaceCapabilities2KHR *caps) {
    return gGetPhysicalDeviceSurfaceCapabilitiesKHR(gpu, info->surface, &caps->surfaceCapabilities);
}
static VkResult gGetPhysicalDevicePresentRectanglesKHR(VkPhysicalDevice gpu, VkSurfaceKHR surface, uint32_t *n,
                                                      VkRect2D *rects) {
    VkSurfaceCapabilitiesKHR caps;
    VkResult r = gGetPhysicalDeviceSurfaceCapabilitiesKHR(gpu, surface, &caps);
    if (r != VK_SUCCESS) return r;
    VkRect2D rect = {.extent=caps.maxImageExtent};
    return enumerate(n, rects, &rect, sizeof rect, 1);
}
static VkResult gGetDeviceGroupPresentCapabilitiesKHR(VkDevice device, VkDeviceGroupPresentCapabilitiesKHR *out) {
    memset(out->presentMask, 0, sizeof out->presentMask);
    out->presentMask[0] = 1;
    out->modes = VK_DEVICE_GROUP_PRESENT_MODE_LOCAL_BIT_KHR;
    return VK_SUCCESS;
}
static VkResult gGetDeviceGroupSurfacePresentModesKHR(VkDevice device, VkSurfaceKHR surface,
                                                     VkDeviceGroupPresentModeFlagsKHR *out) {
    *out = VK_DEVICE_GROUP_PRESENT_MODE_LOCAL_BIT_KHR;
    return VK_SUCCESS;
}

typedef struct {
    VkImage image;
    VkDeviceMemory storage;
    struct wl_buffer *wl;
    uint32_t token;
    bool acquired, busy;
} Frame;
typedef struct {
    WindowSurface window;
    VkExtent2D size;
    VkDevice device;
    VkQueue queue;
    VkCommandPool pool;
    VkCommandBuffer command;
    VkBuffer staging;
    VkDeviceMemory memory;
    VkFence fence;
    VkPhysicalDeviceMemoryProperties types;
    void *mapped;
    uint8_t *pixels;
    uint32_t count, next, length, stride, serial;
    Frame frames[MAX_IMAGES];
    struct wl_event_queue *events;
    struct wl_shm *shm;
    xcb_gcontext_t gc;
    xcb_shm_seg_t segment;
    uint8_t depth;
    uint64_t last;
    bool fifo, alpha, direct;
} Swapchain;

static uint32_t share_image(VkDevice device, VkImage image) {
    Context *ctx = ((Handle *)device)->ctx;
    uint32_t token = 0;
    pthread_mutex_lock(&ctx->lock);
    if (!ctx->lost && (!ctx->queued || transfer(ctx) == VK_SUCCESS)) {
        struct hvk_command *cmd = (void *)ctx->mail->data;
        struct hvk_shared_image *request = (void *)cmd->data;
        cmd->op = OP_Share;
        cmd->bytes = sizeof *request;
        *request = (struct hvk_shared_image){.image=(uintptr_t)image};
        ctx->queued = sizeof *cmd + sizeof *request;
        if (transfer(ctx) == VK_SUCCESS) token = request->token;
    }
    pthread_mutex_unlock(&ctx->lock);
    return token;
}

static void bind_shm(void *data, struct wl_registry *registry, uint32_t name, const char *interface, uint32_t version) {
    Swapchain *sc = data;
    if (!sc->shm && !strcmp(interface, wl_shm_interface.name))
        sc->shm = wl_registry_bind(registry, name, &wl_shm_interface, 1);
}
static void remove_global(void *data, struct wl_registry *registry, uint32_t name) {}
static void buffer_released(void *data, struct wl_buffer *buffer) { ((Frame *)data)->busy = false; }

static bool wayland_buffers(Swapchain *sc, int fd) {
    static const struct wl_registry_listener registry_listener = {bind_shm, remove_global};
    static const struct wl_buffer_listener release_listener = {buffer_released};
    struct wl_display *display = sc->window.display;
    sc->events = wl_display_create_queue(display);
    if (!sc->events) return false;
    struct wl_display *wrapper = wl_proxy_create_wrapper(display);
    if (!wrapper) return false;
    wl_proxy_set_queue((struct wl_proxy *)wrapper, sc->events);
    struct wl_registry *reg = wl_display_get_registry(wrapper);
    wl_proxy_wrapper_destroy(wrapper);
    if (!reg) return false;
    wl_registry_add_listener(reg, &registry_listener, sc);
    int rc = wl_display_roundtrip_queue(display, sc->events);
    wl_registry_destroy(reg);
    if (rc < 0 || !sc->shm) return false;
    struct wl_shm_pool *pool = wl_shm_create_pool(sc->shm, fd, sc->length * sc->count);
    if (!pool) return false;
    for (uint32_t i = 0; i < sc->count; i++) {
        struct wl_buffer *b = wl_shm_pool_create_buffer(pool, i*sc->length, sc->size.width, sc->size.height,
            sc->stride, sc->alpha ? WL_SHM_FORMAT_ARGB8888 : WL_SHM_FORMAT_XRGB8888);
        if (!b) { wl_shm_pool_destroy(pool); return false; }
        wl_buffer_add_listener(b, &release_listener, &sc->frames[i]);
        sc->frames[i].wl = b;
    }
    wl_shm_pool_destroy(pool);
    return true;
}

static bool xcb_buffers(Swapchain *sc, int fd) {
    VkExtent2D extent;
    if (!window_geometry(&sc->window, &extent, &sc->depth) || (sc->depth != 24 && sc->depth != 32)) return false;
    xcb_connection_t *x = sc->window.xcb;
    sc->gc = xcb_generate_id(x);
    xcb_create_gc(x, sc->gc, sc->window.window, 0, NULL);
    const xcb_query_extension_reply_t *ext = xcb_get_extension_data(x, &xcb_shm_id);
    if (ext && ext->present) {
        int copy = fcntl(fd, F_DUPFD_CLOEXEC, 0);
        if (copy >= 0) {
            xcb_shm_seg_t id = xcb_generate_id(x);
            xcb_generic_error_t *err = xcb_request_check(x, xcb_shm_attach_fd_checked(x, id, copy, true));
            if (!err) sc->segment = id;
            free(err);
        }
    }
    return true;
}

static bool display_buffers(Swapchain *sc) {
    size_t len = (size_t)sc->length * sc->count;
    int fd = memfd_create("henge-present", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    if (fd < 0) return false;
    bool ok = false;
    if (!ftruncate(fd, len) && !fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK)) {
        sc->pixels = mmap(NULL, len, PROT_READ|PROT_WRITE, MAP_SHARED, fd, 0);
        ok = sc->pixels != MAP_FAILED && (sc->window.display ? wayland_buffers(sc, fd) : xcb_buffers(sc, fd));
    }
    close(fd);
    return ok;
}

static VkResult allocate(Swapchain *sc, const VkMemoryRequirements *req, bool mapped, VkDeviceMemory *out) {
    uint32_t flags = mapped ? VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT|VK_MEMORY_PROPERTY_HOST_COHERENT_BIT :
                              VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    for (uint32_t i = 0; i < sc->types.memoryTypeCount; ++i) {
        if (!(req->memoryTypeBits & (1u << i)) || (sc->types.memoryTypes[i].propertyFlags & flags) != flags) continue;
        VkMemoryAllocateInfo a = {.sType=VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
            .allocationSize=req->size, .memoryTypeIndex=i};
        return gAllocateMemory(sc->device, &a, NULL, out);
    }
    return VK_ERROR_OUT_OF_DEVICE_MEMORY;
}

static void gDestroySwapchainKHR(VkDevice device, VkSwapchainKHR swapchain, const VkAllocationCallbacks *allocator) {
    Swapchain *sc = (void *)swapchain;
    if (!sc) return;
    if (sc->pool) gDestroyCommandPool(device, sc->pool, NULL);
    if (sc->fence) gDestroyFence(device, sc->fence, NULL);
    if (sc->mapped) gUnmapMemory(device, sc->memory);
    if (sc->staging) gDestroyBuffer(device, sc->staging, NULL);
    if (sc->memory) gFreeMemory(device, sc->memory, NULL);
    for (uint32_t i = 0; i < sc->count; ++i) {
        Frame *f = &sc->frames[i];
        if (f->image) gDestroyImage(device, f->image, NULL);
        if (f->storage) gFreeMemory(device, f->storage, NULL);
        if (f->wl) wl_buffer_destroy(f->wl);
    }
    if (sc->shm) wl_shm_destroy(sc->shm);
    if (sc->events) wl_event_queue_destroy(sc->events);
    if (sc->segment) xcb_shm_detach(sc->window.xcb, sc->segment);
    if (sc->gc) xcb_free_gc(sc->window.xcb, sc->gc);
    if (sc->pixels && sc->pixels != MAP_FAILED) munmap(sc->pixels, (size_t)sc->length * sc->count);
    free(sc);
}

#define TRY(call) do { VkResult r_ = (call); if (r_ != VK_SUCCESS) return r_; } while (0)
static VkResult init_swapchain(Swapchain *sc, const VkSwapchainCreateInfoKHR *info) {
    VkDevice d = sc->device;
    gGetDeviceQueue(d, 0, 0, &sc->queue);
    gGetPhysicalDeviceMemoryProperties(((Handle *)d)->ctx->physical, &sc->types);
    if (!sc->queue) return VK_ERROR_SURFACE_LOST_KHR;
    const char *metal = getenv("HENGE_METAL");
    sc->direct = sc->window.display && metal && !strcmp(metal, "1") && !getenv("HENGE_VK_COPY") &&
        sc->size.width <= HM_WIDTH && sc->size.height >= 2 && sc->size.height <= HM_HEIGHT;
    VkMemoryRequirements req;
    VkImageCreateInfo image = {.sType=VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType=VK_IMAGE_TYPE_2D,
        .format=info->imageFormat,.extent={sc->size.width, sc->size.height, 1},.mipLevels=1,.arrayLayers=1,
        .samples=VK_SAMPLE_COUNT_1_BIT,.tiling=VK_IMAGE_TILING_OPTIMAL,
        .usage=info->imageUsage | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,.sharingMode=VK_SHARING_MODE_EXCLUSIVE};
    if (info->flags & VK_SWAPCHAIN_CREATE_MUTABLE_FORMAT_BIT_KHR) image.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
    for (uint32_t i = 0; i < sc->count; i++) {
        Frame *f = &sc->frames[i];
        TRY(gCreateImage(d, &image, NULL, &f->image));
        gGetImageMemoryRequirements(d, f->image, &req);
        TRY(allocate(sc, &req, false, &f->storage));
        TRY(gBindImageMemory(d, f->image, f->storage, 0));
        if (sc->direct && !(f->token = share_image(d, f->image))) sc->direct = false;
    }
    sc->stride = sc->size.width * 4 + (sc->direct ? sizeof(struct hm_surface) : 0);
    sc->length = sc->stride * sc->size.height;
    if (!display_buffers(sc)) return VK_ERROR_SURFACE_LOST_KHR;
    VkFenceCreateInfo fence = {.sType=VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    TRY(gCreateFence(d, &fence, NULL, &sc->fence));
    if (sc->direct) return VK_SUCCESS;
    VkBufferCreateInfo buffer = {.sType=VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size=sc->length,
        .usage=VK_BUFFER_USAGE_TRANSFER_DST_BIT, .sharingMode=VK_SHARING_MODE_EXCLUSIVE};
    TRY(gCreateBuffer(d, &buffer, NULL, &sc->staging));
    gGetBufferMemoryRequirements(d, sc->staging, &req);
    TRY(allocate(sc,&req,true,&sc->memory));
    TRY(gBindBufferMemory(d, sc->staging, sc->memory, 0));
    TRY(gMapMemory(d, sc->memory, 0, VK_WHOLE_SIZE, 0, &sc->mapped));
    VkCommandPoolCreateInfo pool = {.sType=VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags=VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT};
    TRY(gCreateCommandPool(d, &pool, NULL, &sc->pool));
    VkCommandBufferAllocateInfo cmd = {.sType=VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool=sc->pool, .level=VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount=1};
    TRY(gAllocateCommandBuffers(d, &cmd, &sc->command));
    return VK_SUCCESS;
}

static VkResult gCreateSwapchainKHR(VkDevice device, const VkSwapchainCreateInfoKHR *info,
                                   const VkAllocationCallbacks *allocator, VkSwapchainKHR *out) {
    VkExtent2D e = info->imageExtent;
    if (getenv("HENGE_VK_TRACE")) fprintf(stderr, "Henge: %ux%u swapchain, format %u, %u images\n",
        e.width, e.height, info->imageFormat, info->minImageCount);
    if (!e.width || !e.height || e.width > MAX_AXIS || e.height > MAX_AXIS || info->minImageCount > MAX_IMAGES ||
        !info->surface || info->imageArrayLayers != 1) return VK_ERROR_INITIALIZATION_FAILED;
    if (info->imageFormat != VK_FORMAT_B8G8R8A8_UNORM && info->imageFormat != VK_FORMAT_B8G8R8A8_SRGB)
        return VK_ERROR_FORMAT_NOT_SUPPORTED;
    Swapchain *sc = calloc(1,sizeof *sc);
    if (!sc) return VK_ERROR_OUT_OF_HOST_MEMORY;
    sc->window = *(WindowSurface *)info->surface;
    sc->size = e;
    sc->device = device;
    sc->count = info->minImageCount < 3 ? 3 : info->minImageCount;
    sc->fifo = info->presentMode == VK_PRESENT_MODE_FIFO_KHR;
    sc->alpha = info->compositeAlpha == VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR;
    VkResult r = init_swapchain(sc, info);
    if (r != VK_SUCCESS) gDestroySwapchainKHR(device, (VkSwapchainKHR)sc, NULL);
    else *out = (VkSwapchainKHR)sc;
    return r;
}
static VkResult gGetSwapchainImagesKHR(VkDevice device, VkSwapchainKHR swapchain, uint32_t *count, VkImage *images) {
    Swapchain *sc = (void *)swapchain;
    if (!images) { *count = sc->count; return VK_SUCCESS; }
    if (*count > sc->count) *count = sc->count;
    for (uint32_t i = 0; i < *count; i++) images[i] = sc->frames[i].image;
    return *count < sc->count ? VK_INCOMPLETE : VK_SUCCESS;
}

static VkResult gAcquireNextImageKHR(VkDevice device, VkSwapchainKHR swapchain, uint64_t timeout,
                                     VkSemaphore semaphore, VkFence fence, uint32_t *index) {
    Swapchain *sc = (void *)swapchain;
    uint64_t start = monotonic();
    for (;;) {
        if (sc->events && wl_display_dispatch_queue_pending(sc->window.display, sc->events) < 0)
            return VK_ERROR_SURFACE_LOST_KHR;
        for (uint32_t j = 0; j < sc->count; ++j) {
            uint32_t i = (sc->next + j) % sc->count;
            Frame *f = &sc->frames[i];
            if (f->acquired || f->busy) continue;
            if (semaphore || fence) {
                VkSubmitInfo signal = {.sType=VK_STRUCTURE_TYPE_SUBMIT_INFO,
                    .signalSemaphoreCount=semaphore ? 1u : 0u, .pSignalSemaphores=semaphore ? &semaphore : NULL};
                TRY(gQueueSubmit(sc->queue, 1, &signal, fence));
            }
            f->acquired = true;
            *index = i;
            sc->next = (i+1) % sc->count;
            return VK_SUCCESS;
        }
        if (!timeout) return VK_NOT_READY;
        if (monotonic() - start >= timeout) return VK_TIMEOUT;
        if (sc->events && wl_display_roundtrip_queue(sc->window.display, sc->events) < 0)
            return VK_ERROR_SURFACE_LOST_KHR;
        usleep(1000);
    }
}
static VkResult gAcquireNextImage2KHR(VkDevice device, const VkAcquireNextImageInfoKHR *info, uint32_t *index) {
    return gAcquireNextImageKHR(device, info->swapchain, info->timeout, info->semaphore, info->fence, index);
}

static VkResult xcb_present(Swapchain *sc, uint32_t index) {
    xcb_connection_t *xcb = sc->window.xcb;
    xcb_window_t window = sc->window.window;
    uint32_t w = sc->size.width, h = sc->size.height;
    if (sc->segment) {
        memcpy(sc->pixels + sc->length * index, sc->mapped, sc->length);
        xcb_shm_put_image(xcb, window, sc->gc, w, h, 0, 0, w, h, 0, 0, sc->depth,
                          XCB_IMAGE_FORMAT_Z_PIXMAP, false, sc->segment, sc->length * index);
    } else {
        /* Also works when the X server does not offer MIT-SHM. */
        uint32_t rows = (xcb_get_maximum_request_length(xcb) - 16) / w;
        if (!rows) return VK_ERROR_SURFACE_LOST_KHR;
        for (uint32_t y = 0; y < h; y += rows) {
            uint32_t n = rows > h-y ? h-y : rows;
            xcb_put_image(xcb, XCB_IMAGE_FORMAT_Z_PIXMAP, window, sc->gc, w, n, 0, y, 0, sc->depth,
                          n*w*4, (uint8_t *)sc->mapped + y*w*4);
        }
    }
    /* Reading geometry after the upload also serializes SHM reuse. */
    VkExtent2D extent;
    if (!window_geometry(&sc->window, &extent, NULL)) return VK_ERROR_SURFACE_LOST_KHR;
    return extent.width == w && extent.height == h ? VK_SUCCESS : VK_ERROR_OUT_OF_DATE_KHR;
}

static VkResult record_readback(Swapchain *sc, Frame *f) {
    VkCommandBuffer cmd = sc->command;
    VkCommandBufferBeginInfo begin = {.sType=VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags=VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    TRY(gBeginCommandBuffer(cmd, &begin));
    VkImageMemoryBarrier barrier = {.sType=VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask=VK_ACCESS_MEMORY_WRITE_BIT, .dstAccessMask=VK_ACCESS_TRANSFER_READ_BIT,
        .oldLayout=VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,.newLayout=VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        .srcQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED,
        .image=f->image,.subresourceRange={VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1}};
    gCmdPipelineBarrier(cmd,VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT,0,0,NULL,0,NULL,1,&barrier);
    VkBufferImageCopy copy = {.imageSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,1},
        .imageExtent={sc->size.width,sc->size.height,1}};
    gCmdCopyImageToBuffer(cmd,f->image,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,sc->staging,1,&copy);
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    barrier.dstAccessMask = 0;
    barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    barrier.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    VkBufferMemoryBarrier ready = {.sType=VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
        .srcAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask=VK_ACCESS_HOST_READ_BIT,
        .srcQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED,.dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED,
        .buffer=sc->staging,.size=VK_WHOLE_SIZE};
    gCmdPipelineBarrier(cmd,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_HOST_BIT,0,0,NULL,1,&ready,1,&barrier);
    return gEndCommandBuffer(cmd);
}

static VkResult present_one(VkQueue queue, Swapchain *sc, uint32_t index, uint32_t n, const VkSemaphore *wait) {
    if (index >= sc->count || !sc->frames[index].acquired || n > 128) return VK_ERROR_INITIALIZATION_FAILED;
    Frame *f = &sc->frames[index];
    VkDevice d = sc->device;
    TRY(gResetFences(d, 1, &sc->fence));
    if (!sc->direct) TRY(record_readback(sc, f));
    VkPipelineStageFlags stages[128];
    for (uint32_t i = 0; i < n; ++i) stages[i] = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    VkSubmitInfo submit = {.sType=VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount=sc->direct ? 0u : 1u, .pCommandBuffers=sc->direct ? NULL : &sc->command,
        .waitSemaphoreCount=n, .pWaitSemaphores=wait, .pWaitDstStageMask=stages};
    TRY(gQueueSubmit(queue, 1, &submit, sc->fence));
    TRY(gWaitForFences(d, 1, &sc->fence, VK_TRUE, UINT64_MAX));
    f->acquired = false;
    /* Bound the default FIFO path when the desktop has no physical vblank. */
    if (sc->fifo) {
        uint64_t now = monotonic();
        if (now - sc->last < 16666667) {
            struct timespec delay = {.tv_nsec=(long)(16666667 - (now-sc->last))};
            nanosleep(&delay, NULL);
        }
        sc->last = monotonic();
    }
    if (sc->window.xcb) return xcb_present(sc, index);
    uint8_t *pixels = sc->pixels + sc->length * index;
    if (sc->direct) {
        /* The compositor locks this wl_buffer until it no longer needs
           the texture. Only the tag page is touched in the shared file. */
        struct hm_surface tag = {HM_SURFACE_MAGIC, f->token, ++sc->serial};
        memcpy(pixels + sc->size.width * 4, &tag, sizeof tag);
    } else memcpy(pixels, sc->mapped, sc->length);
    f->busy = true;
    wl_surface_attach(sc->window.surface, f->wl, 0, 0);
    wl_surface_damage(sc->window.surface, 0, 0, INT_MAX, INT_MAX);
    wl_surface_commit(sc->window.surface);
    if (wl_display_flush(sc->window.display) < 0 && errno != EAGAIN) return VK_ERROR_SURFACE_LOST_KHR;
    return VK_SUCCESS;
}
static VkResult gQueuePresentKHR(VkQueue queue, const VkPresentInfoKHR *info) {
    VkResult result = VK_SUCCESS;
    for (uint32_t i = 0; i < info->swapchainCount; ++i) {
        VkResult r = present_one(queue, (Swapchain *)info->pSwapchains[i], info->pImageIndices[i],
                                 i ? 0 : info->waitSemaphoreCount, i ? NULL : info->pWaitSemaphores);
        if (info->pResults) info->pResults[i] = r;
        if (r != VK_SUCCESS) result = r;
    }
    return result;
}
#undef TRY
