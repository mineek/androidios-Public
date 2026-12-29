// vulkan.ios.so: the Vulkan driver of programs in here. The work is done by the
// driver in the app (runtime/gpu/gpu.c), which sees the same addresses, so a call
// is one system call with a pointer to its arguments. Only what belongs to
// Android is handled here: its buffers, and what its loader makes swapchains from.
#define VK_USE_PLATFORM_ANDROID_KHR
#include "handle.h"
#include <hardware/hwvulkan.h>
#include <vulkan/vulkan.h>
#include <vulkan/vk_android_native_buffer.h>
#include <vndk/hardware_buffer.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define GPU_SYSCALL 0x4c58                 // these: runtime/gpu/gpu.h
enum { GPU_OPEN = 0x10000, GPU_IMPORT = 0x10005 };
static inline uint64_t lx_vulkan(uint64_t command, const uint64_t *args) {
    register uint64_t x8 __asm__("x8") = GPU_SYSCALL, x0 __asm__("x0") = command, x1 __asm__("x1") = (uint64_t) args;
    __asm__ volatile("svc 0" : "+r"(x0) : "r"(x8), "r"(x1) : "memory", "cc");
    return x0;
}
static inline uint64_t as_bits(float f) { uint32_t w; memcpy(&w, &f, 4); return w; }
#include "vk_calls.inc"
#define COUNT(a) (sizeof (a) / sizeof *(a))
#define H(x) ((uint64_t) (uintptr_t) (x))
#define CALL static VKAPI_ATTR VkResult VKAPI_CALL

static uint8_t have[VK_CALLS];
static bool opened;
static void open_once(void) { opened = (int64_t) lx_vulkan(GPU_OPEN, (uint64_t *) have) == 0; }
static bool open_driver(void) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, open_once);
    return opened;
}

// The extension structure of a type in a chain.
static void *next(const void *info, VkStructureType type) {
    for (const VkBaseInStructure *s = info ? ((const VkBaseInStructure *) info)->pNext : NULL; s; s = s->pNext)
        if (s->sType == type) return (void *) s;
    return NULL;
}

// ---- extensions ----------------------------------------------------------------------

// Callbacks into the guest cannot work, and the rest is the loader's or Metal's business.
static const char *const hidden[] = {
    "VK_EXT_debug_report", "VK_EXT_debug_utils", "VK_EXT_metal_surface", "VK_EXT_headless_surface", "VK_KHR_surface",
    "VK_KHR_get_surface_capabilities2", "VK_KHR_surface_maintenance1", "VK_EXT_surface_maintenance1", "VK_KHR_surface_protected_capabilities",
    "VK_EXT_swapchain_colorspace", "VK_KHR_swapchain", "VK_KHR_swapchain_maintenance1", "VK_EXT_swapchain_maintenance1",
    "VK_KHR_swapchain_mutable_format", "VK_EXT_external_memory_metal", "VK_EXT_metal_objects", "VK_KHR_present_id", "VK_KHR_present_id2",
    "VK_KHR_present_wait", "VK_KHR_present_wait2", "VK_EXT_present_mode_fifo_latest_ready", "VK_KHR_present_mode_fifo_latest_ready",
    "VK_KHR_incremental_present", "VK_EXT_hdr_metadata", "VK_KHR_display", "VK_KHR_portability_subset", "VK_KHR_portability_enumeration",
    "VK_EXT_present_timing", "VK_EXT_device_memory_report", "VK_EXT_external_memory_host",
};
static const VkExtensionProperties own_device[] = {
    {"VK_ANDROID_native_buffer", 11}, {"VK_ANDROID_external_memory_android_hardware_buffer", 5}, {"VK_EXT_queue_family_foreign", 1},
};
static bool is_hidden(const char *name) {
    for (unsigned i = 0; i < COUNT(hidden); i++) if (!strcmp(name, hidden[i])) return true;
    return false;
}
static bool is_own(const char *name) {
    for (unsigned i = 0; i < COUNT(own_device); i++) if (!strcmp(name, own_device[i].extensionName)) return true;
    return false;
}

static VkResult list(VkPhysicalDevice device, const VkExtensionProperties *own, unsigned nown, uint32_t *count, VkExtensionProperties *out) {
    uint32_t n = 0, total = 0;
    VkResult r = device ? vk_EnumerateDeviceExtensionProperties(H(device), 0, H(&n), 0) : vk_EnumerateInstanceExtensionProperties(0, H(&n), 0);
    VkExtensionProperties *all = r < 0 ? NULL : malloc((n + 1) * sizeof *all);
    if (!all) return r < 0 ? r : VK_ERROR_OUT_OF_HOST_MEMORY;
    if (device) vk_EnumerateDeviceExtensionProperties(H(device), 0, H(&n), H(all)); else vk_EnumerateInstanceExtensionProperties(0, H(&n), H(all));
    r = VK_SUCCESS;
    for (uint32_t i = 0; i < n + nown; i++) {
        const VkExtensionProperties *e = i < n ? &all[i] : &own[i - n];
        if (i < n && is_hidden(e->extensionName)) continue;
        if (out && total == *count) { r = VK_INCOMPLETE; break; }
        if (out) out[total] = *e;
        total++;
    }
    *count = total;
    free(all);
    return r;
}
CALL EnumerateInstanceExtensionProperties(const char *layer, uint32_t *n, VkExtensionProperties *p) {
    if (layer) return VK_ERROR_LAYER_NOT_PRESENT;
    if (!open_driver()) { *n = 0; return VK_SUCCESS; }
    return list(NULL, NULL, 0, n, p);
}
CALL EnumerateDeviceExtensionProperties(VkPhysicalDevice d, const char *layer, uint32_t *n, VkExtensionProperties *p) {
    if (layer) return VK_ERROR_LAYER_NOT_PRESENT;
    return list(d, own_device, COUNT(own_device), n, p);
}
CALL EnumerateInstanceLayerProperties(uint32_t *n, VkLayerProperties *p) { *n = 0; return VK_SUCCESS; }
CALL EnumerateDeviceLayerProperties(VkPhysicalDevice d, uint32_t *n, VkLayerProperties *p) { *n = 0; return VK_SUCCESS; }

CALL CreateInstance(const VkInstanceCreateInfo *info, const VkAllocationCallbacks *a, VkInstance *instance) {
    if (!open_driver()) return VK_ERROR_INITIALIZATION_FAILED;
    const char *names[info->enabledExtensionCount + 1];
    VkInstanceCreateInfo i = *info;
    i.pNext = NULL; i.enabledLayerCount = 0; i.ppEnabledExtensionNames = names; i.enabledExtensionCount = 0; i.flags = 0;
    for (uint32_t k = 0; k < info->enabledExtensionCount; k++)
        if (!is_hidden(info->ppEnabledExtensionNames[k])) names[i.enabledExtensionCount++] = info->ppEnabledExtensionNames[k];
    return vk_CreateInstance(H(&i), 0, H(instance));
}
CALL CreateDevice(VkPhysicalDevice d, const VkDeviceCreateInfo *info, const VkAllocationCallbacks *a, VkDevice *device) {
    const char *names[info->enabledExtensionCount + 1];
    VkDeviceCreateInfo i = *info;
    i.ppEnabledExtensionNames = names; i.enabledExtensionCount = 0; i.enabledLayerCount = 0;
    for (uint32_t k = 0; k < info->enabledExtensionCount; k++) {
        const char *n = info->ppEnabledExtensionNames[k];
        if (!is_own(n) && !is_hidden(n)) names[i.enabledExtensionCount++] = n;
    }
    return vk_CreateDevice(H(d), H(&i), 0, H(device));
}

// ---- what is known about images and memory that have to do with buffers ----------------

struct note {
    struct note *next;
    uint64_t key;                          // VkImage or VkDeviceMemory
    VkDeviceMemory memory;                 // of an image: made for it here
    AHardwareBuffer *buffer;               // of memory
    VkFormat format;                       // of an image: instead of an external one
    AHardwareBuffer_Desc desc;             // of an image that may get exported memory
};
#define BUCKETS 256
static struct note *notes[BUCKETS];
static _Atomic unsigned nnotes;
static pthread_mutex_t notes_lock = PTHREAD_MUTEX_INITIALIZER;
static unsigned bucket(uint64_t key) { return (key * 0x9e3779b97f4a7c15ull) >> 56; }

static bool note(struct note n) {
    struct note *p = malloc(sizeof *p);
    if (!p) return false;
    *p = n;
    pthread_mutex_lock(&notes_lock);
    p->next = notes[bucket(n.key)]; notes[bucket(n.key)] = p; nnotes++;
    pthread_mutex_unlock(&notes_lock);
    return true;
}
static bool noted(uint64_t key, struct note *out, bool drop) {
    if (!nnotes || !key) return false;
    pthread_mutex_lock(&notes_lock);
    struct note **p = &notes[bucket(key)], *n;
    while (*p && (*p)->key != key) p = &(*p)->next;
    if ((n = *p)) { *out = *n; if (drop) { *p = n->next; free(n); nnotes--; } }
    pthread_mutex_unlock(&notes_lock);
    return n != NULL;
}

// ---- formats -----------------------------------------------------------------------------

static VkFormat format_of(uint32_t format) {
    switch (format) {
        case 1: case 2: case 0x22: return VK_FORMAT_R8G8B8A8_UNORM;
        case 4: return VK_FORMAT_R5G6B5_UNORM_PACK16;
        case 5: return VK_FORMAT_B8G8R8A8_UNORM;
        case 0x16: return VK_FORMAT_R16G16B16A16_SFLOAT;
        case 0x2b: return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
        case 0x30: return VK_FORMAT_D16_UNORM;
        case 0x31: return VK_FORMAT_X8_D24_UNORM_PACK32;
        case 0x32: return VK_FORMAT_D24_UNORM_S8_UINT;
        case 0x33: return VK_FORMAT_D32_SFLOAT;
        case 0x34: return VK_FORMAT_D32_SFLOAT_S8_UINT;
        case 0x35: return VK_FORMAT_S8_UINT;
        case 0x38: return VK_FORMAT_R8_UNORM;
    }
    return VK_FORMAT_UNDEFINED;
}
static VkFormat external_format(uint64_t format) {
    switch (format) {
        case 0x23: case 0x11: return VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
        case 0x36: return VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16;
        case 0x32315659: return VK_FORMAT_G8_B8_R8_3PLANE_420_UNORM;
    }
    return format_of(format);
}
static uint32_t buffer_format(VkFormat f) {
    switch (f) {
        case VK_FORMAT_R8G8B8A8_UNORM: case VK_FORMAT_R8G8B8A8_SRGB: return 1;
        case VK_FORMAT_R5G6B5_UNORM_PACK16: return 4;
        case VK_FORMAT_B8G8R8A8_UNORM: case VK_FORMAT_B8G8R8A8_SRGB: return 5;
        case VK_FORMAT_R16G16B16A16_SFLOAT: return 0x16;
        case VK_FORMAT_A2B10G10R10_UNORM_PACK32: return 0x2b;
        case VK_FORMAT_D16_UNORM: return 0x30;
        case VK_FORMAT_D24_UNORM_S8_UINT: return 0x32;
        case VK_FORMAT_D32_SFLOAT: return 0x33;
        case VK_FORMAT_D32_SFLOAT_S8_UINT: return 0x34;
        case VK_FORMAT_S8_UINT: return 0x35;
        case VK_FORMAT_R8_UNORM: return 0x38;
        default: return 0;
    }
}
static uint64_t buffer_usage(VkImageUsageFlags u, VkImageCreateFlags flags) {
    uint64_t r = 0;
    if (u & (VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT)) r |= AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE;
    if (u & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT)) r |= AHARDWAREBUFFER_USAGE_GPU_COLOR_OUTPUT;
    if (u & VK_IMAGE_USAGE_STORAGE_BIT) r |= GFX_USAGE_STORAGE;
    if (flags & VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT) r |= AHARDWAREBUFFER_USAGE_GPU_CUBE_MAP;
    return r ? r : AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE;
}

// ---- hardware buffers --------------------------------------------------------------------

#define AHB_BIT VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID

static VkResult import(VkDevice d, const VkMemoryAllocateInfo *info, const native_handle_t *handle, VkDeviceMemory *out) {
    const struct gfx_handle *g = gfx_handle_of(handle);
    if (!g) return VK_ERROR_INVALID_EXTERNAL_HANDLE;
    const uint64_t a[] = {H(d), H(info), (uint64_t) g->fd, H(out)};
    return (VkResult) lx_vulkan(GPU_IMPORT, a);
}

CALL GetAndroidHardwareBufferPropertiesANDROID(VkDevice d, const AHardwareBuffer *buffer, VkAndroidHardwareBufferPropertiesANDROID *p) {
    const struct gfx_handle *g = gfx_handle_of(AHardwareBuffer_getNativeHandle(buffer));
    if (!g) return VK_ERROR_INVALID_EXTERNAL_HANDLE;
    struct gfx_buffer b; memcpy(&b, g->ints, sizeof b);
    p->allocationSize = b.size;
    p->memoryTypeBits = 1;
    const VkFormat format = format_of(b.format);
    const bool depth = b.format >= 0x30 && b.format <= 0x35, yuv = !format && external_format(b.format);
    VkFormatFeatureFlags f = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_TRANSFER_SRC_BIT;
    if (yuv) f |= VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT | VK_FORMAT_FEATURE_MIDPOINT_CHROMA_SAMPLES_BIT | VK_FORMAT_FEATURE_COSITED_CHROMA_SAMPLES_BIT |
        VK_FORMAT_FEATURE_SAMPLED_IMAGE_YCBCR_CONVERSION_LINEAR_FILTER_BIT;
    else if (depth) f |= VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
    else f |= VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT | VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT |
        VK_FORMAT_FEATURE_TRANSFER_DST_BIT | VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT;
    if (!external_format(b.format)) f = 0;
    const uint64_t external = external_format(b.format) ? b.format : 0;
    VkAndroidHardwareBufferFormatPropertiesANDROID *p1 = next(p, VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_FORMAT_PROPERTIES_ANDROID);
    VkAndroidHardwareBufferFormatProperties2ANDROID *p2 = next(p, VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_FORMAT_PROPERTIES_2_ANDROID);
#define FILL(p) p->format = format; p->externalFormat = external; p->formatFeatures = f; \
    p->samplerYcbcrConversionComponents = (VkComponentMapping) {0}; p->suggestedYcbcrModel = VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709; \
    p->suggestedYcbcrRange = VK_SAMPLER_YCBCR_RANGE_ITU_NARROW; p->suggestedXChromaOffset = VK_CHROMA_LOCATION_COSITED_EVEN; p->suggestedYChromaOffset = VK_CHROMA_LOCATION_MIDPOINT
    if (p1) { FILL(p1); if (b.format == 0x11) { p1->samplerYcbcrConversionComponents.r = VK_COMPONENT_SWIZZLE_B; p1->samplerYcbcrConversionComponents.b = VK_COMPONENT_SWIZZLE_R; } }
    if (p2) { FILL(p2); if (b.format == 0x11) { p2->samplerYcbcrConversionComponents.r = VK_COMPONENT_SWIZZLE_B; p2->samplerYcbcrConversionComponents.b = VK_COMPONENT_SWIZZLE_R; } }
    VkAndroidHardwareBufferFormatResolvePropertiesANDROID *r = next(p, VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_FORMAT_RESOLVE_PROPERTIES_ANDROID);
    if (r) r->colorAttachmentFormat = VK_FORMAT_UNDEFINED;
    return VK_SUCCESS;
}

CALL AllocateMemory(VkDevice d, const VkMemoryAllocateInfo *info, const VkAllocationCallbacks *a, VkDeviceMemory *out) {
    const VkImportAndroidHardwareBufferInfoANDROID *in = next(info, VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID);
    const VkExportMemoryAllocateInfo *ex = next(info, VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO);
    AHardwareBuffer *buffer = in ? in->buffer : NULL;
    if (buffer) AHardwareBuffer_acquire(buffer);
    else if (ex && ex->handleTypes & AHB_BIT) {
        const VkMemoryDedicatedAllocateInfo *of = next(info, VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO);
        struct note n;
        AHardwareBuffer_Desc desc = {.width = info->allocationSize, .height = 1, .layers = 1, .format = AHARDWAREBUFFER_FORMAT_BLOB,
            .usage = AHARDWAREBUFFER_USAGE_GPU_DATA_BUFFER | AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN | AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN};
        if (of && of->image && noted(H(of->image), &n, false)) desc = n.desc;
        if (AHardwareBuffer_allocate(&desc, &buffer)) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    } else return vk_AllocateMemory(H(d), H(info), 0, H(out));
    VkResult r = import(d, info, AHardwareBuffer_getNativeHandle(buffer), out);
    if (r < 0 || !note((struct note) {.key = H(*out), .buffer = buffer})) AHardwareBuffer_release(buffer);
    return r;
}
static VKAPI_ATTR void VKAPI_CALL FreeMemory(VkDevice d, VkDeviceMemory m, const VkAllocationCallbacks *a) {
    struct note n;
    const bool known = noted(H(m), &n, true);
    vk_FreeMemory(H(d), H(m), 0);
    if (known && n.buffer) AHardwareBuffer_release(n.buffer);
}
CALL GetMemoryAndroidHardwareBufferANDROID(VkDevice d, const VkMemoryGetAndroidHardwareBufferInfoANDROID *info, AHardwareBuffer **out) {
    struct note n;
    if (!noted(H(info->memory), &n, false) || !n.buffer) return VK_ERROR_OUT_OF_HOST_MEMORY;
    AHardwareBuffer_acquire(*out = n.buffer);
    return VK_SUCCESS;
}

static VkResult bind_native(VkDevice d, VkImage image, const native_handle_t *handle, VkDeviceMemory *memory) {
    VkMemoryDedicatedAllocateInfo own = {.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, .image = image};
    VkMemoryAllocateInfo info = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &own, .allocationSize = 1};
    VkResult r = import(d, &info, handle, memory);
    if (r < 0) return r;
    r = vk_BindImageMemory(H(d), H(image), H(*memory), 0);
    if (r < 0) vk_FreeMemory(H(d), H(*memory), 0);
    return r;
}

CALL CreateImage(VkDevice d, const VkImageCreateInfo *info, const VkAllocationCallbacks *a, VkImage *out) {
    const VkNativeBufferANDROID *native = next(info, VK_STRUCTURE_TYPE_NATIVE_BUFFER_ANDROID);
    const VkExternalFormatANDROID *format = next(info, VK_STRUCTURE_TYPE_EXTERNAL_FORMAT_ANDROID);
    const VkExternalMemoryImageCreateInfo *external = next(info, VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO);
    const bool swapchain = next(info, VK_STRUCTURE_TYPE_IMAGE_SWAPCHAIN_CREATE_INFO_KHR) != NULL;
    const bool hardware = external && external->handleTypes & AHB_BIT;
    if (!native && !hardware && !swapchain && !(format && format->externalFormat)) return vk_CreateImage(H(d), H(info), 0, H(out));
    VkImageCreateInfo i = *info;
    VkImageFormatListCreateInfo formats;
    const VkImageFormatListCreateInfo *f = next(info, VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO);
    i.pNext = NULL;                        // the driver knows nothing of the others
    if (f) { formats = *f; formats.pNext = NULL; i.pNext = &formats; }
    if (format && format->externalFormat) i.format = external_format(format->externalFormat);
    i.tiling = VK_IMAGE_TILING_OPTIMAL;
    VkResult r = vk_CreateImage(H(d), H(&i), 0, H(out));
    if (r < 0) return r;
    struct note n = {.key = H(*out), .format = i.format, .desc = {.width = i.extent.width, .height = i.extent.height, .layers = i.arrayLayers,
        .format = buffer_format(i.format), .usage = buffer_usage(i.usage, i.flags)}};
    if (native) r = bind_native(d, *out, native->handle, &n.memory);
    if (r >= 0 && !note(n)) { if (n.memory) vk_FreeMemory(H(d), H(n.memory), 0); r = VK_ERROR_OUT_OF_HOST_MEMORY; }
    if (r < 0) { vk_DestroyImage(H(d), H(*out), 0); *out = VK_NULL_HANDLE; }
    return r;
}
static VKAPI_ATTR void VKAPI_CALL DestroyImage(VkDevice d, VkImage image, const VkAllocationCallbacks *a) {
    struct note n;
    const bool known = noted(H(image), &n, true);
    vk_DestroyImage(H(d), H(image), 0);
    if (known && n.memory) vk_FreeMemory(H(d), H(n.memory), 0);
}
CALL BindImageMemory2(VkDevice d, uint32_t count, const VkBindImageMemoryInfo *infos) {
    VkResult first = VK_SUCCESS;
    bool any = false;
    for (uint32_t i = 0; i < count; i++) any |= next(&infos[i], VK_STRUCTURE_TYPE_NATIVE_BUFFER_ANDROID) != NULL;
    if (!any) return vk_BindImageMemory2(H(d), count, H(infos));
    for (uint32_t i = 0; i < count; i++) {
        const VkNativeBufferANDROID *native = next(&infos[i], VK_STRUCTURE_TYPE_NATIVE_BUFFER_ANDROID);
        VkResult r;
        if (!native) r = vk_BindImageMemory2(H(d), 1, H(&infos[i]));
        else {
            struct note n;
            if (!noted(H(infos[i].image), &n, true)) n = (struct note) {.key = H(infos[i].image)};
            r = bind_native(d, infos[i].image, native->handle, &n.memory);
            if (r >= 0) note(n);
            const VkBindMemoryStatusKHR *s = next(&infos[i], VK_STRUCTURE_TYPE_BIND_MEMORY_STATUS_KHR);
            if (s) *s->pResult = r;
        }
        if (r < 0 && first >= 0) first = r;
    }
    return first;
}
CALL CreateImageView(VkDevice d, const VkImageViewCreateInfo *info, const VkAllocationCallbacks *a, VkImageView *out) {
    struct note n;
    if (info->format != VK_FORMAT_UNDEFINED || !noted(H(info->image), &n, false)) return vk_CreateImageView(H(d), H(info), 0, H(out));
    VkImageViewCreateInfo i = *info;
    i.format = n.format;
    return vk_CreateImageView(H(d), H(&i), 0, H(out));
}
CALL CreateSamplerYcbcrConversion(VkDevice d, const VkSamplerYcbcrConversionCreateInfo *info, const VkAllocationCallbacks *a, VkSamplerYcbcrConversion *out) {
    const VkExternalFormatANDROID *format = next(info, VK_STRUCTURE_TYPE_EXTERNAL_FORMAT_ANDROID);
    VkSamplerYcbcrConversionCreateInfo i = *info;
    if (format && format->externalFormat) i.format = external_format(format->externalFormat);
    return vk_CreateSamplerYcbcrConversion(H(d), H(&i), 0, H(out));
}

static const VkExternalMemoryProperties shareable = {VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT | VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT, AHB_BIT, AHB_BIT};
CALL GetPhysicalDeviceImageFormatProperties2(VkPhysicalDevice d, const VkPhysicalDeviceImageFormatInfo2 *info, VkImageFormatProperties2 *p) {
    VkPhysicalDeviceExternalImageFormatInfo *e = next(info, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO);
    if (!e || e->handleType != AHB_BIT) return vk_GetPhysicalDeviceImageFormatProperties2(H(d), H(info), H(p));
    VkPhysicalDeviceImageFormatInfo2 i = *info;
    VkPhysicalDeviceImageFormatInfo2 *head = &i;
    const VkImageFormatListCreateInfo *f = next(info, VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO);
    VkImageFormatListCreateInfo formats;
    i.pNext = NULL;
    if (f) { formats = *f; formats.pNext = NULL; i.pNext = &formats; }
    if (!buffer_format(i.format)) return VK_ERROR_FORMAT_NOT_SUPPORTED;
    VkResult r = vk_GetPhysicalDeviceImageFormatProperties2(H(d), H(head), H(p));
    if (r < 0) return r;
    p->imageFormatProperties.maxMipLevels = 1;
    p->imageFormatProperties.sampleCounts = VK_SAMPLE_COUNT_1_BIT;
    VkExternalImageFormatProperties *x = next(p, VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES);
    if (x) {
        x->externalMemoryProperties = shareable;
        x->externalMemoryProperties.externalMemoryFeatures |= VK_EXTERNAL_MEMORY_FEATURE_DEDICATED_ONLY_BIT;
    }
    VkAndroidHardwareBufferUsageANDROID *u = next(p, VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_USAGE_ANDROID);
    if (u) u->androidHardwareBufferUsage = buffer_usage(info->usage, info->flags);
    return r;
}
static VKAPI_ATTR void VKAPI_CALL GetPhysicalDeviceExternalBufferProperties(VkPhysicalDevice d, const VkPhysicalDeviceExternalBufferInfo *info, VkExternalBufferProperties *p) {
    if (info->handleType == AHB_BIT) p->externalMemoryProperties = shareable;
    else vk_GetPhysicalDeviceExternalBufferProperties(H(d), H(info), H(p));
}

// ---- what the loader makes swapchains from ---------------------------------------------------

CALL GetSwapchainGrallocUsage4ANDROID(VkDevice d, const VkGrallocUsageInfo2ANDROID *info, uint64_t *usage) {
    *usage = buffer_usage(info->imageUsage | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, 0);
    return VK_SUCCESS;
}
CALL GetSwapchainGrallocUsage3ANDROID(VkDevice d, const VkGrallocUsageInfoANDROID *info, uint64_t *usage) {
    *usage = buffer_usage(info->imageUsage | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, 0);
    return VK_SUCCESS;
}
CALL AcquireImageANDROID(VkDevice d, VkImage image, int fd, VkSemaphore semaphore, VkFence fence) {
    VkResult r = VK_SUCCESS;
    if (semaphore) {
        int own = fd >= 0 && fence ? fcntl(fd, F_DUPFD_CLOEXEC, 0) : fd;
        VkImportSemaphoreFdInfoKHR i = {.sType = VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_FD_INFO_KHR, .semaphore = semaphore,
            .flags = VK_SEMAPHORE_IMPORT_TEMPORARY_BIT, .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT, .fd = own};
        r = vk_ImportSemaphoreFdKHR(H(d), H(&i));
        if (r < 0 && own >= 0) close(own);
        if (own == fd) fd = -1;
    }
    if (fence && r >= 0) {
        VkImportFenceFdInfoKHR i = {.sType = VK_STRUCTURE_TYPE_IMPORT_FENCE_FD_INFO_KHR, .fence = fence,
            .flags = VK_FENCE_IMPORT_TEMPORARY_BIT, .handleType = VK_EXTERNAL_FENCE_HANDLE_TYPE_SYNC_FD_BIT, .fd = fd};
        r = vk_ImportFenceFdKHR(H(d), H(&i));
        if (r >= 0) fd = -1;
    }
    if (fd >= 0) close(fd);
    return r;
}

// Which device a queue belongs to is asked for with every frame.
static pthread_mutex_t queues_lock = PTHREAD_MUTEX_INITIALIZER;
static struct { VkQueue queue; VkDevice device; } queues[64];
static unsigned nqueues;
static void queue_of(VkDevice d, VkQueue q) {
    pthread_mutex_lock(&queues_lock);
    unsigned i = 0;
    while (i < nqueues && queues[i].queue != q) i++;
    if (i < COUNT(queues)) { queues[i].queue = q; queues[i].device = d; if (i == nqueues) nqueues++; }
    pthread_mutex_unlock(&queues_lock);
}
static VKAPI_ATTR void VKAPI_CALL GetDeviceQueue(VkDevice d, uint32_t family, uint32_t index, VkQueue *q) {
    vk_GetDeviceQueue(H(d), family, index, H(q)); queue_of(d, *q);
}
static VKAPI_ATTR void VKAPI_CALL GetDeviceQueue2(VkDevice d, const VkDeviceQueueInfo2 *info, VkQueue *q) {
    vk_GetDeviceQueue2(H(d), H(info), H(q)); queue_of(d, *q);
}
static VKAPI_ATTR void VKAPI_CALL DestroyDevice(VkDevice d, const VkAllocationCallbacks *a) {
    pthread_mutex_lock(&queues_lock);
    for (unsigned i = 0; i < nqueues; ) if (queues[i].device == d) queues[i] = queues[--nqueues]; else i++;
    pthread_mutex_unlock(&queues_lock);
    vk_DestroyDevice(H(d), 0);
}

CALL QueueSignalReleaseImageANDROID(VkQueue queue, uint32_t count, const VkSemaphore *waits, VkImage image, int *fd) {
    VkDevice d = VK_NULL_HANDLE;
    *fd = -1;
    pthread_mutex_lock(&queues_lock);
    for (unsigned i = 0; i < nqueues; i++) if (queues[i].queue == queue) d = queues[i].device;
    pthread_mutex_unlock(&queues_lock);
    if (!d) return VK_ERROR_DEVICE_LOST;
    VkExportSemaphoreCreateInfo ex = {.sType = VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO, .handleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT};
    VkSemaphoreCreateInfo info = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, .pNext = &ex};
    VkSemaphore done;
    VkResult r = vk_CreateSemaphore(H(d), H(&info), 0, H(&done));
    if (r < 0) return r;
    VkPipelineStageFlags stages[count + 1];
    for (uint32_t i = 0; i < count; i++) stages[i] = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    VkSubmitInfo s = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .waitSemaphoreCount = count, .pWaitSemaphores = waits, .pWaitDstStageMask = stages,
        .signalSemaphoreCount = 1, .pSignalSemaphores = &done};
    r = vk_QueueSubmit(H(queue), 1, H(&s), 0);
    if (r >= 0) {
        VkSemaphoreGetFdInfoKHR get = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR, .semaphore = done, .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT};
        r = vk_GetSemaphoreFdKHR(H(d), H(&get), H(fd));
    }
    vk_DestroySemaphore(H(d), H(done), 0);
    return r;
}

// ---- lookup ----------------------------------------------------------------------------

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL GetInstanceProcAddr(VkInstance instance, const char *name);
static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL GetDeviceProcAddr(VkDevice device, const char *name);
static const struct { const char *name; void *function; } own[] = {
#define F(x) {"vk" #x, x}
#define K(x) {"vk" #x "KHR", x}
    F(GetInstanceProcAddr), F(GetDeviceProcAddr), F(EnumerateInstanceExtensionProperties), F(EnumerateInstanceLayerProperties),
    F(CreateInstance), F(EnumerateDeviceExtensionProperties), F(EnumerateDeviceLayerProperties), F(CreateDevice), F(DestroyDevice),
    F(GetDeviceQueue), F(GetDeviceQueue2), F(AllocateMemory), F(FreeMemory), F(CreateImage), F(DestroyImage), F(BindImageMemory2), K(BindImageMemory2),
    F(CreateImageView), F(CreateSamplerYcbcrConversion), K(CreateSamplerYcbcrConversion),
    F(GetPhysicalDeviceImageFormatProperties2), K(GetPhysicalDeviceImageFormatProperties2),
    F(GetPhysicalDeviceExternalBufferProperties), K(GetPhysicalDeviceExternalBufferProperties),
    F(GetAndroidHardwareBufferPropertiesANDROID), F(GetMemoryAndroidHardwareBufferANDROID),
    F(GetSwapchainGrallocUsage3ANDROID), F(GetSwapchainGrallocUsage4ANDROID), F(AcquireImageANDROID), F(QueueSignalReleaseImageANDROID),
};
static PFN_vkVoidFunction find(const char *name) {
    for (unsigned i = 0; i < COUNT(own); i++) if (!strcmp(own[i].name, name)) return (PFN_vkVoidFunction) own[i].function;
    size_t lo = 0, hi = COUNT(vk_table);
    while (lo < hi) {
        const size_t mid = (lo + hi) / 2;
        const int c = strcmp(vk_table[mid].name, name);
        if (!c) return open_driver() && have[vk_table[mid].index] ? (PFN_vkVoidFunction) vk_table[mid].function : NULL;
        if (c < 0) lo = mid + 1; else hi = mid;
    }
    return NULL;
}
static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL GetInstanceProcAddr(VkInstance instance, const char *name) { return find(name); }
static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL GetDeviceProcAddr(VkDevice device, const char *name) { return find(name); }

// ---- the module ------------------------------------------------------------------------

static int close_device(struct hw_device_t *d) { return 0; }
static hwvulkan_device_t the_device;
static int open_device(const struct hw_module_t *module, const char *id, struct hw_device_t **out) {
    if (strcmp(id, HWVULKAN_DEVICE_0)) return -2;
    the_device = (hwvulkan_device_t) {.common = {.tag = HARDWARE_DEVICE_TAG, .version = HWVULKAN_DEVICE_API_VERSION_0_1, .module = (struct hw_module_t *) module,
        .close = close_device}, .EnumerateInstanceExtensionProperties = EnumerateInstanceExtensionProperties, .CreateInstance = CreateInstance,
        .GetInstanceProcAddr = GetInstanceProcAddr};
    *out = &the_device.common;
    return 0;
}
static struct hw_module_methods_t methods = {.open = open_device};
__attribute__((visibility("default"))) hwvulkan_module_t HAL_MODULE_INFO_SYM = {.common = {.tag = HARDWARE_MODULE_TAG,
    .module_api_version = HWVULKAN_MODULE_API_VERSION_0_1, .hal_api_version = HARDWARE_HAL_API_VERSION, .id = HWVULKAN_HARDWARE_MODULE_ID,
    .name = "Vulkan on Metal", .author = "androidios", .methods = &methods}};
