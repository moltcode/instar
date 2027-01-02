#define _POSIX_C_SOURCE 200809L
#include "linux_render.h"
#include "vk_abi.h"
#include "vk_shaders.h"
#include "color.h"

#include <dlfcn.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define INSTANCE_FUNCTIONS(X) \
    X(DestroyInstance) X(EnumeratePhysicalDevices) X(GetPhysicalDeviceProperties) \
    X(GetPhysicalDeviceMemoryProperties) X(GetPhysicalDeviceQueueFamilyProperties) \
    X(GetPhysicalDeviceFormatProperties) X(EnumerateDeviceExtensionProperties) \
    X(CreateDevice) X(GetDeviceProcAddr)
#define SURFACE_FUNCTIONS(X) \
    X(CreateXlibSurfaceKHR) X(DestroySurfaceKHR) X(GetPhysicalDeviceSurfaceSupportKHR) \
    X(GetPhysicalDeviceSurfaceCapabilitiesKHR) X(GetPhysicalDeviceSurfaceFormatsKHR) \
    X(GetPhysicalDeviceSurfacePresentModesKHR)
#define DEVICE_FUNCTIONS(X) \
    X(DestroyDevice) X(DeviceWaitIdle) X(GetDeviceQueue) X(CreateImage) X(DestroyImage) \
    X(GetImageMemoryRequirements) X(AllocateMemory) X(FreeMemory) X(BindImageMemory) \
    X(CreateImageView) X(DestroyImageView) X(CreateBuffer) X(DestroyBuffer) \
    X(GetBufferMemoryRequirements) X(BindBufferMemory) X(MapMemory) X(UnmapMemory) \
    X(CreateSampler) X(DestroySampler) X(CreateDescriptorSetLayout) X(DestroyDescriptorSetLayout) \
    X(CreateDescriptorPool) X(DestroyDescriptorPool) X(AllocateDescriptorSets) X(FreeDescriptorSets) \
    X(UpdateDescriptorSets) X(CreatePipelineLayout) X(DestroyPipelineLayout) \
    X(CreateShaderModule) X(DestroyShaderModule) X(CreateRenderPass) X(DestroyRenderPass) \
    X(CreateGraphicsPipelines) X(DestroyPipeline) X(CreateFramebuffer) X(DestroyFramebuffer) \
    X(CreateCommandPool) X(DestroyCommandPool) X(AllocateCommandBuffers) X(ResetCommandBuffer) \
    X(BeginCommandBuffer) X(EndCommandBuffer) X(CreateFence) X(DestroyFence) X(WaitForFences) \
    X(ResetFences) X(QueueSubmit) X(CmdPipelineBarrier) X(CmdCopyBufferToImage) \
    X(CmdCopyImageToBuffer) X(CmdBeginRenderPass) X(CmdEndRenderPass) X(CmdBindPipeline) \
    X(CmdSetViewport) X(CmdSetScissor) X(CmdBindVertexBuffers) X(CmdPushConstants) \
    X(CmdBindDescriptorSets) X(CmdDraw)
#define SWAPCHAIN_FUNCTIONS(X) \
    X(CreateSwapchainKHR) X(DestroySwapchainKHR) X(GetSwapchainImagesKHR) \
    X(CreateSemaphore) X(DestroySemaphore) X(AcquireNextImageKHR) X(QueuePresentKHR)

enum {
    FRAME_COUNT = 3,
    ATLAS_SIZE = 2048,
    GLYPH_LIMIT = 8192,
    TEXT_CACHE_SIZE = 512,
    TEXT_KEY_LIMIT = 1024,
    ASSET_LIMIT = 512,
    ASSET_BYTES = 32 * 1024 * 1024,
};

typedef struct {
    VkBuffer buffer;
    VkDeviceMemory memory;
    size_t size;
    void *mapping;
} Buffer;

typedef struct {
    VkImage image;
    VkDeviceMemory memory;
    VkImageView view;
    VkMemoryRequirements requirements;
} Image;

typedef struct {
    UiRect box, clip;
    UiColor fill, stroke;
    UiRect uv;
    float flags[4], geometry[4];
} Instance;

_Static_assert(sizeof(Instance) == 7 * 16, "Vulkan instance stride");
_Static_assert(sizeof(UiRoundedClip) == 2 * 16, "Vulkan clip stride");

typedef struct {
    VkDescriptorSet set;
    uint32_t first, count;
} Batch;

typedef struct {
    VkImage image;
    VkBufferImageCopy region;
    bool initialized;
} Upload;

typedef struct {
    VkCommandBuffer commands;
    VkDescriptorSet clip_set;
    size_t clip_range;
    VkFence fence;
    VkSemaphore acquired;
    Buffer instances, staging;
    size_t staged;
    Upload uploads[ASSET_LIMIT + 1];
    size_t upload_count;
    uint64_t serial;
} Frame;

typedef struct {
    VkImage image;
    VkImageView view;
    VkFramebuffer framebuffer;
    VkSemaphore rendered;
} SwapImage;

typedef struct {
    VkSwapchainKHR swapchain;
    SwapImage *images;
    uint32_t count;
    VkExtent2D extent;
    int window_width, window_height;
} Swapchain;

typedef struct {
    Image image;
    VkDescriptorSet sets[2];
    uint64_t key, handle, used, touch;
    size_t length;
    char *source;
    int kind, width, height, scale;
    float w, h, x, y, border;
    uint32_t fill, stroke;
} Asset;

typedef struct {
    cairo_scaled_font_t *font;
    unsigned long index;
    int x, y, w, h, left, top;
} Glyph;

typedef struct {
    uint64_t key;
    size_t length, family;
    int weight, slant, scale;
    float size;
    char *source;
    cairo_scaled_font_t *font;
    cairo_glyph_t *glyphs;
    int count;
} TextRun;

typedef struct {
    Image image;
    VkDescriptorSet set;
    uint8_t *pixels;
    Glyph glyphs[GLYPH_LIMIT];
    int x, y, row, left, top, right, bottom;
    bool initialized, full;
} Atlas;

struct UiVulkan {
#define FIELD(name) PFN_vk##name name;
    INSTANCE_FUNCTIONS(FIELD)
    SURFACE_FUNCTIONS(FIELD)
    DEVICE_FUNCTIONS(FIELD)
    SWAPCHAIN_FUNCTIONS(FIELD)
#undef FIELD
    void *loader;
    VkInstance instance;
    VkSurfaceKHR surface;
    VkDevice device;
    VkPhysicalDevice physical;
    VkPhysicalDeviceProperties properties;
    VkPhysicalDeviceMemoryProperties memory;
    uint32_t graphics_family, present_family;
    VkQueue graphics, present;
    VkCommandPool command_pool;
    VkSampler linear, repeat;
    VkDescriptorSetLayout descriptors, clip_layout;
    VkDescriptorPool descriptor_pool;
    VkPipelineLayout layout;
    VkRenderPass pass;
    VkPipeline pipeline;
    VkFormat format;
    VkColorSpaceKHR color_space;
    VkPresentModeKHR present_mode;
    Swapchain swap;
    bool resize;
    Frame frames[FRAME_COUNT];
    uint64_t serial, completed, touch;
    Atlas atlas;
    Asset assets[ASSET_LIMIT];
    size_t asset_bytes;
    TextRun text[TEXT_CACHE_SIZE];
    Instance *instances;
    Batch *batches;
    size_t instance_count, instance_capacity, batch_count, batch_capacity;
};

UiLinuxBackend ui_linux_backend(void) {
    const char *name = getenv("INSTAR_UI_BACKEND");
    if (name && !strcmp(name, "software")) return UI_BACKEND_SOFTWARE;
    if (name && !strcmp(name, "vulkan")) return UI_BACKEND_VULKAN;
    return UI_BACKEND_AUTO;
}

static bool profiling(void) {
    const char *value = getenv("INSTAR_UI_PROFILE");
    return value && !strcmp(value, "1");
}

void ui_linux_profile(const char *message) {
    if (profiling()) fprintf(stderr, "INSTAR_UI %s\n", message);
}

static bool extension(const VkExtensionProperties *list, uint32_t count, const char *name) {
    for (uint32_t i = 0; i < count; i++) {
        if (!strcmp(list[i].extensionName, name)) return true;
    }
    return false;
}

static bool open_instance(UiVulkan *vk, Display *display, Window window) {
    vk->loader = dlopen("libvulkan.so.1", RTLD_LAZY | RTLD_LOCAL);
    if (!vk->loader) return false;
    PFN_vkGetInstanceProcAddr load = (PFN_vkGetInstanceProcAddr)dlsym(vk->loader, "vkGetInstanceProcAddr");
    if (!load) return false;
    PFN_vkCreateInstance create = (PFN_vkCreateInstance)load(NULL, "vkCreateInstance");
    if (!create) return false;
    static const char *extensions[] = {VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_XLIB_SURFACE_EXTENSION_NAME};
    VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "Instar UI", .apiVersion = VK_API_VERSION_1_0};
    VkInstanceCreateInfo info = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app,
        .enabledExtensionCount = display ? 2 : 0, .ppEnabledExtensionNames = display ? extensions : NULL};
    if (create(&info, NULL, &vk->instance) != VK_SUCCESS) return false;
#define LOAD(name) vk->name = (PFN_vk##name)load(vk->instance, "vk" #name); if (!vk->name) return false;
    INSTANCE_FUNCTIONS(LOAD)
    if (display) {
        SURFACE_FUNCTIONS(LOAD)
        VkXlibSurfaceCreateInfoKHR x = {.sType = VK_STRUCTURE_TYPE_XLIB_SURFACE_CREATE_INFO_KHR,
            .dpy = display, .window = window};
        if (vk->CreateXlibSurfaceKHR(vk->instance, &x, NULL, &vk->surface) != VK_SUCCESS) return false;
    }
#undef LOAD
    return true;
}

static bool swapchain_supported(UiVulkan *vk, VkPhysicalDevice device) {
    uint32_t count;
    if (vk->EnumerateDeviceExtensionProperties(device, NULL, &count, NULL) != VK_SUCCESS || !count) return false;
    VkExtensionProperties *list = calloc(count, sizeof(*list));
    if (!list) return false;
    bool ok = vk->EnumerateDeviceExtensionProperties(device, NULL, &count, list) == VK_SUCCESS &&
        extension(list, count, VK_KHR_SWAPCHAIN_EXTENSION_NAME);
    free(list);
    return ok;
}

static bool queue_families(UiVulkan *vk, VkPhysicalDevice device, uint32_t *graphics, uint32_t *present) {
    uint32_t count;
    vk->GetPhysicalDeviceQueueFamilyProperties(device, &count, NULL);
    VkQueueFamilyProperties *queues = calloc(count, sizeof(*queues));
    if (!queues) return false;
    vk->GetPhysicalDeviceQueueFamilyProperties(device, &count, queues);
    *graphics = *present = UINT32_MAX;
    for (uint32_t i = 0; i < count; i++) {
        if (!queues[i].queueCount) continue;
        bool draws = queues[i].queueFlags & VK_QUEUE_GRAPHICS_BIT;
        VkBool32 shows = !vk->surface;
        if (vk->surface && vk->GetPhysicalDeviceSurfaceSupportKHR(device, i, vk->surface, &shows) != VK_SUCCESS)
            continue;
        if (draws && shows) {
            *graphics = *present = i;
            break;
        }
        if (draws && *graphics == UINT32_MAX) *graphics = i;
        if (shows && *present == UINT32_MAX) *present = i;
    }
    free(queues);
    return *graphics != UINT32_MAX && *present != UINT32_MAX;
}

static int device_score(VkPhysicalDeviceType type) {
    switch (type) {
    case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU: return 5;
    case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU: return 4;
    case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU: return 3;
    case VK_PHYSICAL_DEVICE_TYPE_CPU: return 1;
    default: return 2;
    }
}

static bool sample_format(UiVulkan *vk, VkPhysicalDevice device, VkFormat format) {
    VkFormatProperties p;
    VkFormatFeatureFlags required = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
    vk->GetPhysicalDeviceFormatProperties(device, format, &p);
    return (p.optimalTilingFeatures & required) == required;
}

static bool surface_format(UiVulkan *vk, VkPhysicalDevice physical, VkSurfaceFormatKHR *chosen) {
    uint32_t count;
    if (vk->GetPhysicalDeviceSurfaceFormatsKHR(physical, vk->surface, &count, NULL) != VK_SUCCESS || !count)
        return false;
    VkSurfaceFormatKHR *formats = calloc(count, sizeof(*formats));
    if (!formats) return false;
    bool ok = vk->GetPhysicalDeviceSurfaceFormatsKHR(physical, vk->surface, &count, formats) == VK_SUCCESS;
    if (ok) {
        for (uint32_t i = 0; i < count; i++) {
            VkFormat format = formats[i].format;
            if (format == VK_FORMAT_UNDEFINED) format = VK_FORMAT_B8G8R8A8_SRGB;
            if (format != VK_FORMAT_R8G8B8A8_SRGB && format != VK_FORMAT_B8G8R8A8_SRGB) continue;
            *chosen = (VkSurfaceFormatKHR){format, formats[i].colorSpace};
            if (chosen->colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) break;
        }
    }
    free(formats);
    return ok && chosen->format != VK_FORMAT_UNDEFINED;
}

typedef struct {
    VkPhysicalDevice physical;
    VkPhysicalDeviceProperties properties;
    uint32_t graphics, present;
    VkSurfaceFormatKHR format;
} Candidate;

static int compare_device(const void *a, const void *b) {
    const Candidate *first = a, *second = b;
    return device_score(second->properties.deviceType) - device_score(first->properties.deviceType);
}

static bool open_device(UiVulkan *vk) {
    uint32_t count;
    if (vk->EnumeratePhysicalDevices(vk->instance, &count, NULL) != VK_SUCCESS || !count) return false;
    VkPhysicalDevice *devices = calloc(count, sizeof(*devices));
    Candidate *candidates = calloc(count, sizeof(*candidates));
    if (!devices || !candidates) { free(devices); free(candidates); return false; }
    size_t used = 0;
    if (vk->EnumeratePhysicalDevices(vk->instance, &count, devices) == VK_SUCCESS) {
        for (uint32_t i = 0; i < count; i++) {
            Candidate candidate = {.physical = devices[i]};
            vk->GetPhysicalDeviceProperties(candidate.physical, &candidate.properties);
            if (candidate.properties.limits.maxImageDimension2D < ATLAS_SIZE ||
                !sample_format(vk, candidate.physical, VK_FORMAT_R8_UNORM) ||
                !sample_format(vk, candidate.physical, VK_FORMAT_R8G8B8A8_SRGB) ||
                (vk->surface && (!swapchain_supported(vk, candidate.physical) ||
                    !surface_format(vk, candidate.physical, &candidate.format))) ||
                !queue_families(vk, candidate.physical, &candidate.graphics, &candidate.present)) continue;
            candidates[used++] = candidate;
        }
    }
    free(devices);
    qsort(candidates, used, sizeof(*candidates), compare_device);
    for (size_t i = 0; i < used; i++) {
        Candidate *candidate = &candidates[i];
        const float priority = 1;
        VkDeviceQueueCreateInfo queues[] = {
            {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = candidate->graphics,
             .queueCount = 1, .pQueuePriorities = &priority},
            {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = candidate->present,
             .queueCount = 1, .pQueuePriorities = &priority},
        };
        const char *swapchain = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
        VkDeviceCreateInfo info = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pQueueCreateInfos = queues,
            .queueCreateInfoCount = candidate->graphics == candidate->present ? 1 : 2,
            .enabledExtensionCount = vk->surface ? 1 : 0, .ppEnabledExtensionNames = vk->surface ? &swapchain : NULL};
        if (vk->CreateDevice(candidate->physical, &info, NULL, &vk->device) != VK_SUCCESS) continue;
        vk->physical = candidate->physical;
        vk->properties = candidate->properties;
        vk->graphics_family = candidate->graphics;
        vk->present_family = candidate->present;
        vk->format = candidate->format.format;
        vk->color_space = candidate->format.colorSpace;
        break;
    }
    free(candidates);
    if (!vk->physical) return false;
#define LOAD(name) vk->name = (PFN_vk##name)vk->GetDeviceProcAddr(vk->device, "vk" #name); if (!vk->name) return false;
    DEVICE_FUNCTIONS(LOAD)
    if (vk->surface) {
        SWAPCHAIN_FUNCTIONS(LOAD)
    }
#undef LOAD
    vk->GetDeviceQueue(vk->device, vk->graphics_family, 0, &vk->graphics);
    vk->GetDeviceQueue(vk->device, vk->present_family, 0, &vk->present);
    vk->GetPhysicalDeviceMemoryProperties(vk->physical, &vk->memory);
    return true;
}

static uint32_t memory_index(UiVulkan *vk, uint32_t types, VkMemoryPropertyFlags required,
                             VkMemoryPropertyFlags preferred) {
    uint32_t match = UINT32_MAX;
    for (uint32_t i = 0; i < vk->memory.memoryTypeCount; i++) {
        VkMemoryPropertyFlags flags = vk->memory.memoryTypes[i].propertyFlags;
        if (!(types & (UINT32_C(1) << i)) || (flags & required) != required) continue;
        if ((flags & preferred) == preferred) return i;
        match = i;
    }
    return match;
}

static bool allocate_memory(UiVulkan *vk, VkMemoryRequirements r, VkMemoryPropertyFlags required,
                            VkMemoryPropertyFlags preferred, VkDeviceMemory *memory) {
    uint32_t i = memory_index(vk, r.memoryTypeBits, required, preferred);
    if (i == UINT32_MAX) return false;
    VkMemoryAllocateInfo info = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = r.size, .memoryTypeIndex = i};
    return vk->AllocateMemory(vk->device, &info, NULL, memory) == VK_SUCCESS;
}

static void destroy_buffer(UiVulkan *vk, Buffer *buffer) {
    if (buffer->mapping) vk->UnmapMemory(vk->device, buffer->memory);
    if (buffer->buffer) vk->DestroyBuffer(vk->device, buffer->buffer, NULL);
    if (buffer->memory) vk->FreeMemory(vk->device, buffer->memory, NULL);
    *buffer = (Buffer){0};
}

static bool create_buffer(UiVulkan *vk, Buffer *b, size_t bytes, VkBufferUsageFlags usage) {
    VkBufferCreateInfo info = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = bytes, .usage = usage};
    if (vk->CreateBuffer(vk->device, &info, NULL, &b->buffer) != VK_SUCCESS) return false;
    VkMemoryRequirements requirements;
    vk->GetBufferMemoryRequirements(vk->device, b->buffer, &requirements);
    VkMemoryPropertyFlags preferred = usage == VK_BUFFER_USAGE_TRANSFER_DST_BIT ? VK_MEMORY_PROPERTY_HOST_CACHED_BIT : 0;
    if (!allocate_memory(vk, requirements, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                         preferred, &b->memory) ||
        vk->BindBufferMemory(vk->device, b->buffer, b->memory, 0) != VK_SUCCESS ||
        vk->MapMemory(vk->device, b->memory, 0, bytes, 0, &b->mapping) != VK_SUCCESS) return false;
    b->size = bytes;
    return true;
}

static bool reserve_buffer(UiVulkan *vk, Buffer *buffer, size_t bytes, size_t preserve, VkBufferUsageFlags usage) {
    if (bytes <= buffer->size) return true;
    size_t size = 65536;
    while (size < bytes) size *= 2;
    Buffer next = {0};
    if (!create_buffer(vk, &next, size, usage)) {
        destroy_buffer(vk, &next);
        return false;
    }
    if (preserve) memcpy(next.mapping, buffer->mapping, preserve);
    destroy_buffer(vk, buffer);
    *buffer = next;
    if (usage == VK_BUFFER_USAGE_VERTEX_BUFFER_BIT) ui_render_metrics.instance_allocations++;
    return true;
}

static bool image_view(UiVulkan *vk, VkImage image, VkFormat format, VkImageView *view) {
    VkImageViewCreateInfo info = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = image, .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = format,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    return vk->CreateImageView(vk->device, &info, NULL, view) == VK_SUCCESS;
}

static void destroy_image(UiVulkan *vk, Image *image) {
    if (image->view) vk->DestroyImageView(vk->device, image->view, NULL);
    if (image->image) vk->DestroyImage(vk->device, image->image, NULL);
    if (image->memory) vk->FreeMemory(vk->device, image->memory, NULL);
    *image = (Image){0};
}

static bool create_image(UiVulkan *vk, Image *image, VkExtent2D size, VkFormat format, VkImageUsageFlags usage) {
    if (size.width > vk->properties.limits.maxImageDimension2D ||
        size.height > vk->properties.limits.maxImageDimension2D) return false;
    VkImageCreateInfo info = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D, .format = format, .extent = {size.width, size.height, 1},
        .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = usage};
    if (vk->CreateImage(vk->device, &info, NULL, &image->image) != VK_SUCCESS) return false;
    vk->GetImageMemoryRequirements(vk->device, image->image, &image->requirements);
    return true;
}

static bool bind_image(UiVulkan *vk, Image *image, VkFormat format) {
    return allocate_memory(vk, image->requirements, 0, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &image->memory) &&
        vk->BindImageMemory(vk->device, image->image, image->memory, 0) == VK_SUCCESS &&
        image_view(vk, image->image, format, &image->view);
}

static bool sampler(UiVulkan *vk, VkFilter filter, VkSamplerAddressMode address, VkSampler *out) {
    VkSamplerCreateInfo info = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .magFilter = filter, .minFilter = filter, .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
        .addressModeU = address, .addressModeV = address, .addressModeW = address};
    return vk->CreateSampler(vk->device, &info, NULL, out) == VK_SUCCESS;
}

static bool descriptors(UiVulkan *vk, VkImageView view, VkSampler sample, VkDescriptorSet *set) {
    VkDescriptorSetAllocateInfo alloc = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = vk->descriptor_pool, .descriptorSetCount = 1, .pSetLayouts = &vk->descriptors};
    if (vk->AllocateDescriptorSets(vk->device, &alloc, set) != VK_SUCCESS) return false;
    VkDescriptorImageInfo images[] = {
        {vk->linear, vk->atlas.image.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
        {sample, view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
    };
    VkWriteDescriptorSet writes[2];
    for (uint32_t i = 0; i < 2; i++) {
        writes[i] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = *set, .dstBinding = i, .descriptorCount = 1, .pImageInfo = &images[i],
            .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER};
    }
    vk->UpdateDescriptorSets(vk->device, 2, writes, 0, NULL);
    return true;
}

static bool create_descriptors(UiVulkan *vk) {
    if (!sampler(vk, VK_FILTER_LINEAR, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, &vk->linear) ||
        !sampler(vk, VK_FILTER_NEAREST, VK_SAMPLER_ADDRESS_MODE_REPEAT, &vk->repeat)) return false;
    VkDescriptorSetLayoutBinding bindings[] = {
        {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
        {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
    };
    VkDescriptorSetLayoutCreateInfo layout = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 2, .pBindings = bindings};
    if (vk->CreateDescriptorSetLayout(vk->device, &layout, NULL, &vk->descriptors) != VK_SUCCESS) return false;
    VkDescriptorSetLayoutBinding clip = {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL};
    layout.bindingCount = 1;
    layout.pBindings = &clip;
    if (vk->CreateDescriptorSetLayout(vk->device, &layout, NULL, &vk->clip_layout) != VK_SUCCESS) return false;
    VkDescriptorPoolSize sizes[] = {
        {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 2 * (2 * ASSET_LIMIT + 1)},
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, FRAME_COUNT},
    };
    VkDescriptorPoolCreateInfo pool = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT,
        .maxSets = 2 * ASSET_LIMIT + 1 + FRAME_COUNT, .poolSizeCount = 2, .pPoolSizes = sizes};
    return vk->CreateDescriptorPool(vk->device, &pool, NULL, &vk->descriptor_pool) == VK_SUCCESS;
}


static bool render_pass(UiVulkan *vk) {
    VkAttachmentDescription color = {.format = vk->format, .samples = VK_SAMPLE_COUNT_1_BIT,
        .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED, .finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkAttachmentReference reference = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription subpass = {.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
        .colorAttachmentCount = 1, .pColorAttachments = &reference};
    VkSubpassDependency acquire = {.srcSubpass = VK_SUBPASS_EXTERNAL, .dstSubpass = 0,
        .srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, .dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
        .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT};
    VkRenderPassCreateInfo info = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
        .attachmentCount = 1, .pAttachments = &color, .subpassCount = 1, .pSubpasses = &subpass,
        .dependencyCount = 1, .pDependencies = &acquire};
    return vk->CreateRenderPass(vk->device, &info, NULL, &vk->pass) == VK_SUCCESS;
}

static bool shader(UiVulkan *vk, const uint32_t *code, size_t size, VkShaderModule *module) {
    VkShaderModuleCreateInfo info = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .pCode = code, .codeSize = size};
    return vk->CreateShaderModule(vk->device, &info, NULL, module) == VK_SUCCESS;
}

static bool graphics_pipeline(UiVulkan *vk, VkShaderModule vertex, VkShaderModule fragment) {
    VkPipelineShaderStageCreateInfo stages[] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT,
         .module = vertex, .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
         .module = fragment, .pName = "main"},
    };
    VkVertexInputBindingDescription binding = {0, sizeof(Instance), VK_VERTEX_INPUT_RATE_INSTANCE};
    VkVertexInputAttributeDescription attributes[] = {
        {0, 0, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(Instance, box)},
        {1, 0, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(Instance, clip)},
        {2, 0, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(Instance, fill)},
        {3, 0, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(Instance, stroke)},
        {4, 0, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(Instance, uv)},
        {5, 0, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(Instance, flags)},
        {6, 0, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(Instance, geometry)},
    };
    VkPipelineVertexInputStateCreateInfo input = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
        .vertexBindingDescriptionCount = 1, .pVertexBindingDescriptions = &binding,
        .vertexAttributeDescriptionCount = 7, .pVertexAttributeDescriptions = attributes};
    VkPipelineInputAssemblyStateCreateInfo assembly = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP};
    VkPipelineViewportStateCreateInfo viewport = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .viewportCount = 1, .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo raster = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .polygonMode = VK_POLYGON_MODE_FILL, .lineWidth = 1};
    VkPipelineMultisampleStateCreateInfo samples = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    VkPipelineColorBlendAttachmentState premultiplied = {.blendEnable = VK_TRUE,
        .srcColorBlendFactor = VK_BLEND_FACTOR_ONE, .dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
        .srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE, .dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
        .colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT};
    VkPipelineColorBlendStateCreateInfo blend = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = 1, .pAttachments = &premultiplied};
    const VkDynamicState states[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dynamic = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
        .dynamicStateCount = 2, .pDynamicStates = states};
    VkGraphicsPipelineCreateInfo info = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .stageCount = 2, .pStages = stages, .pVertexInputState = &input, .pInputAssemblyState = &assembly,
        .pViewportState = &viewport, .pRasterizationState = &raster, .pMultisampleState = &samples,
        .pColorBlendState = &blend, .pDynamicState = &dynamic, .layout = vk->layout, .renderPass = vk->pass};
    return vk->CreateGraphicsPipelines(vk->device, VK_NULL_HANDLE, 1, &info, NULL, &vk->pipeline) == VK_SUCCESS;
}

static bool create_pipeline(UiVulkan *vk) {
    VkPushConstantRange screen = {VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 4 * sizeof(float)};
    VkDescriptorSetLayout sets[] = {vk->descriptors, vk->clip_layout};
    VkPipelineLayoutCreateInfo layout = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 2, .pSetLayouts = sets, .pushConstantRangeCount = 1, .pPushConstantRanges = &screen};
    if (vk->CreatePipelineLayout(vk->device, &layout, NULL, &vk->layout) != VK_SUCCESS || !render_pass(vk)) return false;
    VkShaderModule vertex = VK_NULL_HANDLE, fragment = VK_NULL_HANDLE;
    bool ok = shader(vk, vk_ui_vert, sizeof(vk_ui_vert), &vertex) &&
        shader(vk, vk_ui_frag, sizeof(vk_ui_frag), &fragment) && graphics_pipeline(vk, vertex, fragment);
    if (vertex) vk->DestroyShaderModule(vk->device, vertex, NULL);
    if (fragment) vk->DestroyShaderModule(vk->device, fragment, NULL);
    return ok;
}

static bool semaphore(UiVulkan *vk, VkSemaphore *out) {
    VkSemaphoreCreateInfo info = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    return vk->CreateSemaphore(vk->device, &info, NULL, out) == VK_SUCCESS;
}

static bool create_frames(UiVulkan *vk) {
    VkCommandPoolCreateInfo pool = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = vk->graphics_family};
    if (vk->CreateCommandPool(vk->device, &pool, NULL, &vk->command_pool) != VK_SUCCESS) return false;
    VkCommandBufferAllocateInfo alloc = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = vk->command_pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = vk->surface ? FRAME_COUNT : 1};
    VkCommandBuffer buffers[FRAME_COUNT];
    if (vk->AllocateCommandBuffers(vk->device, &alloc, buffers) != VK_SUCCESS) return false;
    VkFenceCreateInfo fence = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkDescriptorSetAllocateInfo descriptors = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = vk->descriptor_pool, .descriptorSetCount = 1, .pSetLayouts = &vk->clip_layout};
    for (uint32_t i = 0; i < alloc.commandBufferCount; i++) {
        Frame *frame = &vk->frames[i];
        frame->commands = buffers[i];
        if (vk->AllocateDescriptorSets(vk->device, &descriptors, &frame->clip_set) != VK_SUCCESS ||
            vk->CreateFence(vk->device, &fence, NULL, &frame->fence) != VK_SUCCESS ||
            (vk->surface && !semaphore(vk, &frame->acquired))) return false;
    }
    return true;
}

static bool framebuffer(UiVulkan *vk, VkImageView view, VkExtent2D size, VkFramebuffer *out) {
    VkFramebufferCreateInfo info = {.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
        .renderPass = vk->pass, .attachmentCount = 1, .pAttachments = &view,
        .width = size.width, .height = size.height, .layers = 1};
    return vk->CreateFramebuffer(vk->device, &info, NULL, out) == VK_SUCCESS;
}

static void destroy_swapchain(UiVulkan *vk, Swapchain *swap) {
    for (uint32_t i = 0; swap->images && i < swap->count; i++) {
        SwapImage *image = &swap->images[i];
        if (image->rendered) vk->DestroySemaphore(vk->device, image->rendered, NULL);
        if (image->framebuffer) vk->DestroyFramebuffer(vk->device, image->framebuffer, NULL);
        if (image->view) vk->DestroyImageView(vk->device, image->view, NULL);
    }
    free(swap->images);
    if (swap->swapchain) vk->DestroySwapchainKHR(vk->device, swap->swapchain, NULL);
    *swap = (Swapchain){0};
}

static VkPresentModeKHR present_mode(UiVulkan *vk) {
    uint32_t count;
    if (vk->GetPhysicalDeviceSurfacePresentModesKHR(vk->physical, vk->surface, &count, NULL) != VK_SUCCESS)
        return VK_PRESENT_MODE_FIFO_KHR;
    VkPresentModeKHR *modes = calloc(count, sizeof(*modes));
    if (!modes) return VK_PRESENT_MODE_FIFO_KHR;
    VkPresentModeKHR chosen = VK_PRESENT_MODE_FIFO_KHR;
    if (vk->GetPhysicalDeviceSurfacePresentModesKHR(vk->physical, vk->surface, &count, modes) == VK_SUCCESS) {
        for (uint32_t i = 0; i < count; i++) {
            if (modes[i] == VK_PRESENT_MODE_MAILBOX_KHR) chosen = modes[i];
        }
    }
    free(modes);
    return chosen;
}

static uint32_t bounded(uint32_t value, uint32_t low, uint32_t high) {
    return value < low ? low : value > high ? high : value;
}

static bool swap_views(UiVulkan *vk, Swapchain *swap) {
    if (vk->GetSwapchainImagesKHR(vk->device, swap->swapchain, &swap->count, NULL) != VK_SUCCESS) return false;
    swap->images = calloc(swap->count, sizeof(*swap->images));
    VkImage *images = calloc(swap->count, sizeof(*images));
    bool ok = swap->images && images &&
        vk->GetSwapchainImagesKHR(vk->device, swap->swapchain, &swap->count, images) == VK_SUCCESS;
    for (uint32_t i = 0; ok && i < swap->count; i++) {
        SwapImage *image = &swap->images[i];
        ok = image_view(vk, images[i], vk->format, &image->view) && semaphore(vk, &image->rendered) &&
            framebuffer(vk, image->view, swap->extent, &image->framebuffer);
        image->image = images[i];
    }
    free(images);
    return ok;
}

static bool rebuild_swapchain(UiVulkan *vk, int width, int height) {
    VkSurfaceCapabilitiesKHR caps;
    if (vk->GetPhysicalDeviceSurfaceCapabilitiesKHR(vk->physical, vk->surface, &caps) != VK_SUCCESS ||
        !(caps.supportedUsageFlags & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) || !caps.supportedCompositeAlpha) return false;
    VkExtent2D size = caps.currentExtent;
    if (size.width == UINT32_MAX) {
        size.width = bounded((uint32_t)width, caps.minImageExtent.width, caps.maxImageExtent.width);
        size.height = bounded((uint32_t)height, caps.minImageExtent.height, caps.maxImageExtent.height);
    }
    if (!size.width || !size.height) return true;
    if (vk->DeviceWaitIdle(vk->device) != VK_SUCCESS) return false;
    vk->completed = vk->serial;
    uint32_t count = caps.minImageCount > FRAME_COUNT ? caps.minImageCount : FRAME_COUNT;
    if (caps.maxImageCount && count > caps.maxImageCount) count = caps.maxImageCount;
    uint32_t families[] = {vk->graphics_family, vk->present_family};
    bool shared = families[0] != families[1];
    vk->present_mode = present_mode(vk);
    VkSwapchainCreateInfoKHR info = {.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR,
        .surface = vk->surface, .minImageCount = count, .imageExtent = size, .imageArrayLayers = 1,
        .imageFormat = vk->format, .imageColorSpace = vk->color_space, .imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
        .imageSharingMode = shared ? VK_SHARING_MODE_CONCURRENT : VK_SHARING_MODE_EXCLUSIVE,
        .queueFamilyIndexCount = shared ? 2 : 0, .pQueueFamilyIndices = shared ? families : NULL,
        .preTransform = caps.currentTransform, .compositeAlpha = caps.supportedCompositeAlpha & (0u - caps.supportedCompositeAlpha),
        .presentMode = vk->present_mode, .clipped = VK_TRUE, .oldSwapchain = vk->swap.swapchain};
    Swapchain next = {.extent = size, .window_width = width, .window_height = height};
    bool ok = vk->CreateSwapchainKHR(vk->device, &info, NULL, &next.swapchain) == VK_SUCCESS && swap_views(vk, &next);
    destroy_swapchain(vk, &vk->swap);
    vk->swap = next;
    vk->resize = false;
    if (ok) ui_linux_profile(vk->present_mode == VK_PRESENT_MODE_MAILBOX_KHR ? "Vulkan MAILBOX" : "Vulkan FIFO");
    return ok;
}

static uint64_t hash_string(const char *text, size_t length) {
    uint64_t hash = UINT64_C(14695981039346656037);
    for (size_t i = 0; i < length; i++) hash = (hash ^ (uint8_t)text[i]) * UINT64_C(1099511628211);
    return hash;
}

static bool wait_frame(UiVulkan *vk, Frame *frame) {
    if (frame->serial <= vk->completed) return true;
    if (vk->WaitForFences(vk->device, 1, &frame->fence, VK_TRUE, UINT64_MAX) != VK_SUCCESS) return false;
    // Graphics submissions share one ordered queue.
    vk->completed = frame->serial;
    return true;
}

static void clear_atlas(Atlas *atlas) {
    for (size_t i = 0; i < GLYPH_LIMIT; i++) {
        if (atlas->glyphs[i].font) cairo_scaled_font_destroy(atlas->glyphs[i].font);
    }
    memset(atlas->glyphs, 0, sizeof(atlas->glyphs));
    atlas->x = atlas->y = atlas->row = 0;
    atlas->left = atlas->top = ATLAS_SIZE;
    atlas->right = atlas->bottom = 0;
    atlas->full = false;
}

static void free_text(TextRun *run) {
    if (run->font) cairo_scaled_font_destroy(run->font);
    if (run->glyphs) cairo_glyph_free(run->glyphs);
    free(run->source);
    *run = (TextRun){0};
}

static bool shape_text(TextRun *run, UiDraw draw, int scale, uint64_t key) {
    size_t family = (size_t)draw.blur;
    char *text = ui_cairo_string(draw.label + family, draw.length - family);
    if (!text) return false;
    cairo_surface_t *surface = cairo_image_surface_create(CAIRO_FORMAT_A8, 0, 0);
    cairo_t *ctx = cairo_create(surface);
    ui_cairo_font(ctx, draw.size * scale, (int)draw.border, draw.label, family, (int)draw.radius);
    run->font = cairo_scaled_font_reference(cairo_get_scaled_font(ctx));
    cairo_status_t status = cairo_scaled_font_text_to_glyphs(run->font, 0, 0, text, -1,
        &run->glyphs, &run->count, NULL, NULL, NULL);
    cairo_destroy(ctx);
    cairo_surface_destroy(surface);
    free(text);
    if (status != CAIRO_STATUS_SUCCESS) return false;
    if (draw.length <= TEXT_KEY_LIMIT) {
        run->source = malloc(draw.length);
        if (run->source) memcpy(run->source, draw.label, draw.length);
    }
    run->key = key;
    run->length = draw.length;
    run->family = family;
    run->size = draw.size;
    run->weight = (int)draw.border;
    run->slant = (int)draw.radius;
    run->scale = scale;
    return true;
}

static TextRun *text_run(UiVulkan *vk, UiDraw draw, int scale, TextRun *temporary) {
    uint64_t key = hash_string(draw.label, draw.length) ^ ((uint64_t)scale << 48) ^
        ((uint64_t)(uint32_t)(int)draw.border << 32) ^ ((uint64_t)(uint32_t)(int)draw.radius << 24) ^ (uint64_t)draw.size;
    TextRun *run = draw.length > TEXT_KEY_LIMIT ? temporary : &vk->text[key % TEXT_CACHE_SIZE];
    if (run->source && run->key == key && run->scale == scale && run->length == draw.length &&
        run->family == (size_t)draw.blur && run->size == draw.size && run->weight == (int)draw.border &&
        run->slant == (int)draw.radius && !memcmp(run->source, draw.label, draw.length)) return run;
    free_text(run);
    return shape_text(run, draw, scale, key) ? run : NULL;
}

static bool raster_glyph(Atlas *atlas, Glyph *entry, cairo_scaled_font_t *font, unsigned long index) {
    cairo_glyph_t glyph = {.index = index};
    cairo_text_extents_t ink;
    cairo_scaled_font_glyph_extents(font, &glyph, 1, &ink);
    int left = (int)floor(ink.x_bearing) - 1, top = (int)floor(ink.y_bearing) - 1;
    int w = (int)ceil(ink.x_bearing + ink.width) - left + 1;
    int h = (int)ceil(ink.y_bearing + ink.height) - top + 1;
    if (ink.width <= 0 || ink.height <= 0 || w > ATLAS_SIZE || h > ATLAS_SIZE) {
        *entry = (Glyph){.font = cairo_scaled_font_reference(font), .index = index};
        return true;
    }
    if (atlas->x + w > ATLAS_SIZE) {
        atlas->x = 0;
        atlas->y += atlas->row;
        atlas->row = 0;
    }
    if (atlas->y + h > ATLAS_SIZE) {
        atlas->full = true;
        return false;
    }

    cairo_surface_t *surface = cairo_image_surface_create(CAIRO_FORMAT_A8, w, h);
    cairo_t *ctx = cairo_create(surface);
    cairo_set_scaled_font(ctx, font);
    glyph.x = -left;
    glyph.y = -top;
    cairo_show_glyphs(ctx, &glyph, 1);
    bool ok = cairo_status(ctx) == CAIRO_STATUS_SUCCESS;
    cairo_destroy(ctx);
    if (ok) {
        cairo_surface_flush(surface);
        int x = atlas->x, y = atlas->y;
        const uint8_t *pixels = cairo_image_surface_get_data(surface);
        int stride = cairo_image_surface_get_stride(surface);
        for (int row = 0; row < h; row++) {
            memcpy(atlas->pixels + (size_t)(y + row) * ATLAS_SIZE + x, pixels + row * stride, (size_t)w);
        }
        *entry = (Glyph){cairo_scaled_font_reference(font), index, x, y, w, h, left, top};
        if (x < atlas->left) atlas->left = x;
        if (y < atlas->top) atlas->top = y;
        if (x + w > atlas->right) atlas->right = x + w;
        if (y + h > atlas->bottom) atlas->bottom = y + h;
        atlas->x += w;
        if (h > atlas->row) atlas->row = h;
    }
    cairo_surface_destroy(surface);
    return ok;
}

static Glyph *cached_glyph(Atlas *atlas, cairo_scaled_font_t *font, unsigned long index) {
    size_t start = (((uintptr_t)font >> 4) ^ (index * UINT64_C(2654435761))) % GLYPH_LIMIT;
    for (size_t i = 0; i < GLYPH_LIMIT; i++) {
        Glyph *glyph = &atlas->glyphs[(start + i) % GLYPH_LIMIT];
        if (glyph->font == font && glyph->index == index) return glyph;
        if (!glyph->font) return raster_glyph(atlas, glyph, font, index) ? glyph : NULL;
    }
    atlas->full = true;
    return NULL;
}

static bool append_instance(UiVulkan *vk, Instance item, VkDescriptorSet set) {
    if (vk->instance_count >= UINT32_MAX) return false;
    if (vk->instance_count == vk->instance_capacity) {
        size_t capacity = vk->instance_capacity ? vk->instance_capacity * 2 : 1024;
        Instance *items = realloc(vk->instances, capacity * sizeof(*items));
        if (!items) return false;
        vk->instances = items;
        vk->instance_capacity = capacity;
    }
    if (!vk->batch_count || vk->batches[vk->batch_count - 1].set != set) {
        if (vk->batch_count == vk->batch_capacity) {
            size_t capacity = vk->batch_capacity ? vk->batch_capacity * 2 : 32;
            Batch *batches = realloc(vk->batches, capacity * sizeof(*batches));
            if (!batches) return false;
            vk->batches = batches;
            vk->batch_capacity = capacity;
        }
        vk->batches[vk->batch_count++] = (Batch){set, (uint32_t)vk->instance_count, 0};
    }
    vk->instances[vk->instance_count++] = item;
    vk->batches[vk->batch_count - 1].count++;
    return true;
}

static UiRect intersection(UiRect a, UiRect b) {
    float x = fmaxf(a.x, b.x), y = fmaxf(a.y, b.y);
    return (UiRect){x, y, fminf(a.x + a.w, b.x + b.w) - x, fminf(a.y + a.h, b.y + b.h) - y};
}

static bool visible(UiRect box, UiRect clip, float spread) {
    UiRect bounds = {box.x - spread, box.y - spread, box.w + spread * 2, box.h + spread * 2};
    UiRect area = intersection(bounds, clip);
    return area.w > 0 && area.h > 0;
}

static bool text_instances(UiVulkan *vk, UiDraw draw, int scale) {
    TextRun temporary = {0}, *run = text_run(vk, draw, scale, &temporary);
    bool ok = run != NULL;
    for (int i = 0; ok && i < run->count; i++) {
        cairo_glyph_t position = run->glyphs[i];
        Glyph *glyph = cached_glyph(&vk->atlas, run->font, position.index);
        if (!glyph) { ok = false; break; }
        if (!glyph->w) continue;
        UiRect box = {(roundf(draw.box.x * scale + (float)position.x) + glyph->left) / scale,
            (roundf(draw.box.y * scale + (float)position.y) + glyph->top) / scale,
            (float)glyph->w / scale, (float)glyph->h / scale};
        if (!visible(box, draw.clip, 0)) continue;
        Instance instance = {.box = box, .clip = draw.clip, .fill = ui_color_linear(draw.fill),
            .uv = {(float)glyph->x / ATLAS_SIZE, (float)glyph->y / ATLAS_SIZE,
                   (float)glyph->w / ATLAS_SIZE, (float)glyph->h / ATLAS_SIZE}, .flags = {UI_TEXT},
            .geometry = {draw.first_clip, ui_clip_end(draw), 0, draw.size}};
        ok = append_instance(vk, instance, vk->atlas.set);
    }
    free_text(&temporary);
    return ok;
}

static uint8_t *stage(UiVulkan *vk, Frame *frame, VkImage image, VkOffset3D offset, VkExtent3D extent,
                      size_t bytes, bool initialized) {
    size_t start = (frame->staged + 3) & ~(size_t)3;
    if (frame->upload_count == ASSET_LIMIT + 1 ||
        !reserve_buffer(vk, &frame->staging, start + bytes, frame->staged, VK_BUFFER_USAGE_TRANSFER_SRC_BIT)) return NULL;
    frame->staged = start + bytes;
    frame->uploads[frame->upload_count++] = (Upload){.image = image, .initialized = initialized,
        .region = {.bufferOffset = start, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                   .imageOffset = offset, .imageExtent = extent}};
    return (uint8_t *)frame->staging.mapping + start;
}

static bool stage_atlas(UiVulkan *vk, Frame *frame) {
    Atlas *atlas = &vk->atlas;
    if (atlas->right <= atlas->left) {
        if (atlas->initialized) return true;
        atlas->left = atlas->top = 0;
        atlas->right = atlas->bottom = 1;
    }
    int w = atlas->right - atlas->left, h = atlas->bottom - atlas->top;
    uint8_t *out = stage(vk, frame, atlas->image.image, (VkOffset3D){atlas->left, atlas->top, 0},
        (VkExtent3D){(uint32_t)w, (uint32_t)h, 1}, (size_t)w * h, atlas->initialized);
    if (!out) return false;
    const uint8_t *in = atlas->pixels + (size_t)atlas->top * ATLAS_SIZE + atlas->left;
    for (int y = 0; y < h; y++) memcpy(out + (size_t)y * w, in + (size_t)y * ATLAS_SIZE, (size_t)w);
    atlas->initialized = true;
    atlas->left = atlas->top = ATLAS_SIZE;
    atlas->right = atlas->bottom = 0;
    ui_render_metrics.atlas_uploads++;
    return true;
}

static void drop_asset(UiVulkan *vk, Asset *asset) {
    for (size_t i = 0; i < 2; i++) {
        if (asset->sets[i]) vk->FreeDescriptorSets(vk->device, vk->descriptor_pool, 1, &asset->sets[i]);
    }
    if (asset->image.memory) vk->asset_bytes -= (size_t)asset->image.requirements.size;
    destroy_image(vk, &asset->image);
    free(asset->source);
    *asset = (Asset){0};
}

static bool evict_asset(UiVulkan *vk) {
    Asset *oldest = NULL;
    for (size_t i = 0; i < ASSET_LIMIT; i++) {
        Asset *asset = &vk->assets[i];
        if (asset->image.image && asset->used <= vk->serial && (!oldest || asset->touch < oldest->touch))
            oldest = asset;
    }
    if (!oldest) return false;
    if (oldest->used > vk->completed) {
        Frame *owner = &vk->frames[(oldest->used - 1) % FRAME_COUNT];
        if (!wait_frame(vk, owner)) return false;
    }
    drop_asset(vk, oldest);
    return true;
}

static cairo_surface_t *raster_asset(UiDraw draw, int scale) {
    if (draw.kind != UI_PATH) return ui_cairo_asset(draw, scale);
    int w = (int)fminf(4096, ceilf(draw.box.w * scale)), h = (int)fminf(4096, ceilf(draw.box.h * scale));
    cairo_surface_t *surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
    cairo_t *ctx = cairo_create(surface);
    cairo_scale(ctx, scale, scale);
    cairo_translate(ctx, -draw.box.x, -draw.box.y);
    bool ok = ui_cairo_path(ctx, draw) && cairo_status(ctx) == CAIRO_STATUS_SUCCESS;
    cairo_destroy(ctx);
    if (ok) return surface;
    cairo_surface_destroy(surface);
    return NULL;
}

static bool upload_asset(UiVulkan *vk, Frame *frame, Asset *asset, cairo_surface_t *surface) {
    cairo_surface_flush(surface);
    size_t w = (size_t)cairo_image_surface_get_width(surface);
    size_t h = (size_t)cairo_image_surface_get_height(surface);
    uint8_t *out = stage(vk, frame, asset->image.image, (VkOffset3D){0},
        (VkExtent3D){(uint32_t)w, (uint32_t)h, 1}, w * h * 4, false);
    if (!out) return false;
    const uint8_t *pixels = cairo_image_surface_get_data(surface);
    int stride = cairo_image_surface_get_stride(surface);
    bool opaque = cairo_image_surface_get_format(surface) == CAIRO_FORMAT_RGB24;
    for (size_t y = 0; y < h; y++) {
        const uint32_t *row = (const uint32_t *)(pixels + y * (size_t)stride);
        for (size_t x = 0; x < w; x++, out += 4) {
            uint32_t argb = row[x];
            out[0] = (uint8_t)(argb >> 16);
            out[1] = (uint8_t)(argb >> 8);
            out[2] = (uint8_t)argb;
            out[3] = opaque ? 255 : (uint8_t)(argb >> 24);
            ui_linearize_pixel(out);
        }
    }
    return true;
}

static cairo_surface_t *scale_asset(cairo_surface_t *source, VkExtent2D size) {
    cairo_surface_t *scaled = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, (int)size.width, (int)size.height);
    cairo_t *ctx = cairo_create(scaled);
    cairo_scale(ctx, (double)size.width / cairo_image_surface_get_width(source),
                     (double)size.height / cairo_image_surface_get_height(source));
    cairo_set_source_surface(ctx, source, 0, 0);
    cairo_pattern_set_extend(cairo_get_source(ctx), CAIRO_EXTEND_PAD);
    cairo_paint(ctx);
    cairo_destroy(ctx);
    return scaled;
}

static bool asset_image(UiVulkan *vk, Image *image, VkExtent2D *size) {
    while (create_image(vk, image, *size, VK_FORMAT_R8G8B8A8_SRGB,
                        VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT)) {
        if (image->requirements.size <= ASSET_BYTES) return true;
        destroy_image(vk, image);
        if (size->width == 1 && size->height == 1) break;
        size->width = (size->width + 1) / 2;
        size->height = (size->height + 1) / 2;
    }
    return false;
}

static bool store_asset(UiVulkan *vk, Frame *frame, Asset **slot, Asset *asset, cairo_surface_t *surface) {
    const VkFormat format = VK_FORMAT_R8G8B8A8_SRGB;
    VkExtent2D size = {(uint32_t)asset->width, (uint32_t)asset->height};
    uint32_t max = vk->properties.limits.maxImageDimension2D;
    while (size.width > max || size.height > max) {
        size.width = (size.width + 1) / 2;
        size.height = (size.height + 1) / 2;
    }
    if (!asset_image(vk, &asset->image, &size)) return false;
    VkDeviceSize bytes = asset->image.requirements.size;
    while (vk->asset_bytes + bytes > ASSET_BYTES || !*slot) {
        if (!evict_asset(vk)) return false;
        if (!*slot) {
            for (size_t i = 0; i < ASSET_LIMIT; i++) {
                if (!vk->assets[i].image.image) { *slot = &vk->assets[i]; break; }
            }
        }
    }
    bool bound = bind_image(vk, &asset->image, format);
    if (asset->image.memory) vk->asset_bytes += (size_t)bytes;
    if (!bound || !descriptors(vk, asset->image.view, vk->linear, &asset->sets[0])) return false;
    cairo_surface_t *pixels = surface;
    if (size.width != (uint32_t)asset->width || size.height != (uint32_t)asset->height)
        pixels = scale_asset(surface, size);
    bool uploaded = cairo_surface_status(pixels) == CAIRO_STATUS_SUCCESS && upload_asset(vk, frame, asset, pixels);
    if (pixels != surface) cairo_surface_destroy(pixels);
    if (!uploaded) return false;
    **slot = *asset;
    ui_render_metrics.texture_allocations++;
    return true;
}

static bool cached_asset(UiVulkan *vk, Frame *frame, UiDraw draw, int scale, Asset **out) {
    // Only raster inputs belong in the key. Fitting, opacity and rounded clipping are shader inputs.
    Asset key = {.kind = draw.kind, .handle = draw.image_handle, .length = draw.image_handle ? 0 : draw.length,
        .scale = draw.kind == UI_RGBA_IMAGE ? 0 : scale,
        .x = draw.kind == UI_PATH ? draw.box.x : 0, .y = draw.kind == UI_PATH ? draw.box.y : 0,
        .w = draw.kind == UI_RGBA_IMAGE ? draw.border : draw.box.w,
        .h = draw.kind == UI_RGBA_IMAGE ? draw.radius : draw.box.h,
        .fill = draw.kind <= UI_SVG_PATH || draw.kind == UI_PATH ? draw.fill : 0,
        .stroke = draw.kind <= UI_SVG_PATH ? draw.stroke : 0,
        .border = draw.kind == UI_PATH ? draw.border : (draw.kind == UI_IMAGE && draw.size == UI_IMAGE_SCALE_DOWN)};
    key.key = key.handle ? key.handle : hash_string(draw.label, key.length);
    Asset *slot = NULL;
    for (size_t i = 0; i < ASSET_LIMIT; i++) {
        Asset *asset = &vk->assets[i];
        if (!asset->image.image) { if (!slot) slot = asset; continue; }
        if (asset->key == key.key && asset->kind == key.kind && asset->handle == key.handle &&
            asset->scale == key.scale && asset->w == key.w && asset->h == key.h &&
            asset->x == key.x && asset->y == key.y &&
            asset->length == key.length && asset->fill == key.fill && asset->stroke == key.stroke &&
            asset->border == key.border && (!key.length || !memcmp(asset->source, draw.label, key.length))) {
            *out = asset;
            return true;
        }
    }
    cairo_surface_t *surface = raster_asset(draw, scale);
    if (!surface) return true;  // Missing or malformed assets are skipped by the software renderer too.
    bool ok = true;
    if (cairo_surface_status(surface) == CAIRO_STATUS_SUCCESS) {
        key.width = cairo_image_surface_get_width(surface);
        key.height = cairo_image_surface_get_height(surface);
        if (key.length) {
            key.source = malloc(key.length);
            if (key.source) memcpy(key.source, draw.label, key.length);
            else ok = false;
        }
        ok = ok && store_asset(vk, frame, &slot, &key, surface);
        if (ok) *out = slot;
        else drop_asset(vk, &key);
    }
    cairo_surface_destroy(surface);
    return ok;
}

static bool asset_instance(UiVulkan *vk, Frame *frame, UiDraw draw, int scale, Instance item) {
    if (!draw.length && !draw.image_handle) return true;
    uint64_t start = ui_render_metrics.enabled ? ui_frame_clock() : 0;
    Asset *asset = NULL;
    bool ok = cached_asset(vk, frame, draw, scale, &asset);
    if (start) ui_render_metrics.upload_ns += ui_frame_clock() - start;
    if (!ok || !asset) return ok;
    asset->used = vk->serial + 1;
    asset->touch = ++vk->touch;
    item.flags[1] = draw.kind == UI_PATH ? 0 : draw.blur;
    item.flags[2] = ui_asset_opacity(draw);
    item.flags[3] = 0;
    item.uv = (UiRect){0, 0, 1, 1};
    bool repeat = draw.kind == UI_RGBA_IMAGE && draw.size == UI_IMAGE_REPEAT;
    if (repeat) {
        item.uv.w = draw.box.w / asset->width;
        item.uv.h = draw.box.h / asset->height;
        if (!asset->sets[1] && !descriptors(vk, asset->image.view, vk->repeat, &asset->sets[1])) return false;
    } else if (draw.kind == UI_RGBA_IMAGE || draw.kind == UI_IMAGE) {
        UiRect fit = ui_fit_image(draw.box, asset->width, asset->height, (int)draw.size);
        item.uv = (UiRect){(draw.box.x - fit.x) / fit.w, (draw.box.y - fit.y) / fit.h,
                           draw.box.w / fit.w, draw.box.h / fit.h};
        item.flags[3] = 2;
    }
    return append_instance(vk, item, asset->sets[repeat]);
}

static bool collect(UiVulkan *vk, Frame *frame, VkExtent2D size, int scale, const UiDraw *draws, size_t count) {
    vk->instance_count = vk->batch_count = 0;
    UiRect screen = {0, 0, (float)size.width / scale, (float)size.height / scale};
    for (size_t i = 0; i < count; i++) {
        UiDraw draw = draws[i];
        draw.clip = intersection(draw.clip, screen);
        if (draw.clip.w <= 0 || draw.clip.h <= 0) continue;
        if (draw.kind == UI_TEXT) {
            if (draw.length && !text_instances(vk, draw, scale)) return false;
            continue;
        }
        float spread = draw.kind == UI_SHADOW ? draw.blur * (4.f / 3.f) : 1.f / scale;
        if (draw.box.w <= 0 || draw.box.h <= 0 || !visible(draw.box, draw.clip, spread)) continue;
        Instance item = {.box = draw.box, .clip = draw.clip, .fill = ui_color_linear(draw.fill),
            .stroke = ui_color_linear(draw.stroke), .uv = {.x = draw.size},
            .flags = {(float)draw.kind, draw.radius, draw.border, draw.blur},
            .geometry = {draw.first_clip, ui_clip_end(draw), draw.curve, 0}};
        if (draw.kind >= UI_SVG && draw.kind <= UI_PATH) {
            if (!asset_instance(vk, frame, draw, scale, item)) return false;
        } else if (!append_instance(vk, item, vk->atlas.set)) return false;
    }
    return true;
}

static void image_barrier(UiVulkan *vk, VkCommandBuffer cmd, VkImage image,
                          VkImageLayout before, VkImageLayout after,
                          VkPipelineStageFlags source, VkPipelineStageFlags target,
                          VkAccessFlags source_access, VkAccessFlags target_access) {
    VkImageMemoryBarrier barrier = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .oldLayout = before, .newLayout = after, .srcAccessMask = source_access, .dstAccessMask = target_access,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = image, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    vk->CmdPipelineBarrier(cmd, source, target, 0, 0, NULL, 0, NULL, 1, &barrier);
}

static void record_uploads(UiVulkan *vk, Frame *frame) {
    VkCommandBuffer cmd = frame->commands;
    for (size_t i = 0; i < frame->upload_count; i++) {
        Upload *upload = &frame->uploads[i];
        image_barrier(vk, cmd, upload->image,
            upload->initialized ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED,
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            upload->initialized ? VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT, upload->initialized ? VK_ACCESS_SHADER_READ_BIT : 0, VK_ACCESS_TRANSFER_WRITE_BIT);
        vk->CmdCopyBufferToImage(cmd, frame->staging.buffer, upload->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                 1, &upload->region);
        image_barrier(vk, cmd, upload->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
    }
}

static void record_pass(UiVulkan *vk, Frame *frame, VkFramebuffer target, VkExtent2D size, int scale) {
    VkCommandBuffer cmd = frame->commands;
    VkClearValue clear = {.color = {.float32 = {0, 0, 0, 0}}};
    VkRect2D area = {.extent = size};
    VkRenderPassBeginInfo info = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
        .renderPass = vk->pass, .framebuffer = target, .renderArea = area, .clearValueCount = 1, .pClearValues = &clear};
    vk->CmdBeginRenderPass(cmd, &info, VK_SUBPASS_CONTENTS_INLINE);
    if (vk->instance_count) {
        VkViewport viewport = {.width = (float)size.width, .height = (float)size.height, .maxDepth = 1};
        struct { float width, height, scale; int clip_base; } screen = {
            viewport.width / scale, viewport.height / scale, (float)scale, (int)(vk->instance_count * 7),
        };
        VkDeviceSize offset = 0;
        vk->CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, vk->pipeline);
        vk->CmdSetViewport(cmd, 0, 1, &viewport);
        vk->CmdSetScissor(cmd, 0, 1, &area);
        vk->CmdBindVertexBuffers(cmd, 0, 1, &frame->instances.buffer, &offset);
        vk->CmdPushConstants(cmd, vk->layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
            0, sizeof(screen), &screen);
        vk->CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, vk->layout, 1, 1, &frame->clip_set, 0, NULL);
        for (size_t i = 0; i < vk->batch_count; i++) {
            Batch *batch = &vk->batches[i];
            vk->CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, vk->layout, 0, 1, &batch->set, 0, NULL);
            vk->CmdDraw(cmd, 4, batch->count, 0, batch->first);
        }
    }
    vk->CmdEndRenderPass(cmd);
}

static void record_output(UiVulkan *vk, VkCommandBuffer cmd, VkImage target, VkExtent2D size, VkBuffer readback) {
    image_barrier(vk, cmd, target, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
        readback ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
        VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
        readback ? VK_PIPELINE_STAGE_TRANSFER_BIT : VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
        VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, readback ? VK_ACCESS_TRANSFER_READ_BIT : 0);
    if (readback) {
        VkBufferImageCopy copy = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
            .imageExtent = {size.width, size.height, 1}};
        vk->CmdCopyImageToBuffer(cmd, target, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readback, 1, &copy);
    }
}

static bool prepare_frame(UiVulkan *vk, Frame *frame, VkExtent2D size, int scale, const UiDraw *draws, size_t count) {
    frame->staged = frame->upload_count = 0;
    if (!collect(vk, frame, size, scale, draws, count)) {
        if (!vk->atlas.full) return false;
        clear_atlas(&vk->atlas);
        if (!collect(vk, frame, size, scale, draws, count)) return false;
    }
    uint64_t start = ui_render_metrics.enabled ? ui_frame_clock() : 0;
    size_t bytes = vk->instance_count * sizeof(Instance);
    size_t clip_count = 0;
    for (size_t i = 0; i < count; i++)
        if (ui_clip_end(draws[i]) > clip_count) clip_count = ui_clip_end(draws[i]);
    size_t clip_bytes = clip_count * sizeof(UiRoundedClip);
    size_t total = bytes ? bytes + clip_bytes : 0;
    VkBuffer previous = frame->instances.buffer;
    if (total > vk->properties.limits.maxStorageBufferRange ||
        !reserve_buffer(vk, &frame->instances, total, 0,
                        VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT)) return false;
    if (bytes) {
        memcpy(frame->instances.mapping, vk->instances, bytes);
        if (clip_bytes) memcpy((uint8_t *)frame->instances.mapping + bytes, draws[0].clips, clip_bytes);
        if (frame->instances.buffer != previous || frame->clip_range != total) {
            VkDescriptorBufferInfo buffer = {frame->instances.buffer, 0, total};
            VkWriteDescriptorSet write = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .dstSet = frame->clip_set, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                .pBufferInfo = &buffer};
            vk->UpdateDescriptorSets(vk->device, 1, &write, 0, NULL);
            frame->clip_range = total;
        }
    }
    if (!stage_atlas(vk, frame)) return false;
    if (start) ui_render_metrics.upload_ns += ui_frame_clock() - start;
    return true;
}

static bool submit_frame(UiVulkan *vk, Frame *frame, SwapImage image, VkExtent2D size, int scale, VkBuffer readback) {
    VkCommandBuffer cmd = frame->commands;
    VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    if (vk->ResetCommandBuffer(cmd, 0) != VK_SUCCESS || vk->BeginCommandBuffer(cmd, &begin) != VK_SUCCESS) return false;
    record_uploads(vk, frame);
    record_pass(vk, frame, image.framebuffer, size, scale);
    record_output(vk, cmd, image.image, size, readback);
    if (vk->EndCommandBuffer(cmd) != VK_SUCCESS || vk->ResetFences(vk->device, 1, &frame->fence) != VK_SUCCESS)
        return false;
    VkPipelineStageFlags acquire = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .waitSemaphoreCount = frame->acquired ? 1 : 0, .pWaitSemaphores = &frame->acquired, .pWaitDstStageMask = &acquire,
        .commandBufferCount = 1, .pCommandBuffers = &cmd,
        .signalSemaphoreCount = image.rendered ? 1 : 0, .pSignalSemaphores = &image.rendered};
    if (vk->QueueSubmit(vk->graphics, 1, &submit, frame->fence) != VK_SUCCESS) return false;
    frame->serial = ++vk->serial;
    return true;
}

static bool create_atlas(UiVulkan *vk) {
    Atlas *atlas = &vk->atlas;
    atlas->pixels = calloc(ATLAS_SIZE, ATLAS_SIZE);
    atlas->left = atlas->top = ATLAS_SIZE;
    VkExtent2D size = {ATLAS_SIZE, ATLAS_SIZE};
    return atlas->pixels &&
        create_image(vk, &atlas->image, size, VK_FORMAT_R8_UNORM, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT) &&
        bind_image(vk, &atlas->image, VK_FORMAT_R8_UNORM) &&
        descriptors(vk, atlas->image.view, vk->linear, &atlas->set);
}

UiVulkan *ui_vulkan_open(Display *display, Window window) {
    UiVulkan *vk = calloc(1, sizeof(*vk));
    if (!vk) return NULL;
    if (!open_instance(vk, display, window) || !open_device(vk)) {
        ui_vulkan_close(vk);
        return NULL;
    }
    if (!display) vk->format = VK_FORMAT_R8G8B8A8_SRGB;
    if (!create_descriptors(vk) ||
        !create_pipeline(vk) || !create_frames(vk) || !create_atlas(vk)) {
        ui_vulkan_close(vk);
        return NULL;
    }
    if (profiling()) fprintf(stderr, "INSTAR_UI Vulkan vendor=0x%04x device=%s target=%s\n",
        vk->properties.vendorID, vk->properties.deviceName, display ? "X11" : "offscreen");
    return vk;
}

void ui_vulkan_close(UiVulkan *vk) {
    if (!vk) return;
    if (vk->device) {
        if (vk->DeviceWaitIdle) vk->DeviceWaitIdle(vk->device);
        destroy_swapchain(vk, &vk->swap);
        for (size_t i = 0; i < FRAME_COUNT; i++) {
            Frame *frame = &vk->frames[i];
            destroy_buffer(vk, &frame->instances);
            destroy_buffer(vk, &frame->staging);
            if (frame->fence) vk->DestroyFence(vk->device, frame->fence, NULL);
            if (frame->acquired) vk->DestroySemaphore(vk->device, frame->acquired, NULL);
        }
        if (vk->command_pool) vk->DestroyCommandPool(vk->device, vk->command_pool, NULL);
        for (size_t i = 0; i < ASSET_LIMIT; i++) drop_asset(vk, &vk->assets[i]);
        if (vk->pipeline) vk->DestroyPipeline(vk->device, vk->pipeline, NULL);
        if (vk->pass) vk->DestroyRenderPass(vk->device, vk->pass, NULL);
        if (vk->layout) vk->DestroyPipelineLayout(vk->device, vk->layout, NULL);
        if (vk->descriptor_pool) vk->DestroyDescriptorPool(vk->device, vk->descriptor_pool, NULL);
        if (vk->descriptors) vk->DestroyDescriptorSetLayout(vk->device, vk->descriptors, NULL);
        if (vk->clip_layout) vk->DestroyDescriptorSetLayout(vk->device, vk->clip_layout, NULL);
        if (vk->linear) vk->DestroySampler(vk->device, vk->linear, NULL);
        if (vk->repeat) vk->DestroySampler(vk->device, vk->repeat, NULL);
        destroy_image(vk, &vk->atlas.image);
        if (vk->DestroyDevice) vk->DestroyDevice(vk->device, NULL);
    }
    if (vk->surface) vk->DestroySurfaceKHR(vk->instance, vk->surface, NULL);
    if (vk->instance && vk->DestroyInstance) vk->DestroyInstance(vk->instance, NULL);
    if (vk->loader) dlclose(vk->loader);
    clear_atlas(&vk->atlas);
    free(vk->atlas.pixels);
    for (size_t i = 0; i < TEXT_CACHE_SIZE; i++) free_text(&vk->text[i]);
    free(vk->instances);
    free(vk->batches);
    free(vk);
}

static bool resize_pending(UiVulkan *vk, int width, int height) {
    return vk->resize || vk->swap.window_width != width || vk->swap.window_height != height;
}

UiVulkanPresent ui_vulkan_present(UiVulkan *vk, int width, int height, const UiDraw *draws, size_t count) {
    uint64_t start = ui_render_metrics.enabled ? ui_frame_clock() : 0;
    Frame *frame = &vk->frames[vk->serial % FRAME_COUNT];
    if (!wait_frame(vk, frame)) return UI_VULKAN_FAILED;
    uint32_t index;
    VkResult result = VK_ERROR_OUT_OF_DATE_KHR;
    for (int attempt = 0; attempt < 2 && result == VK_ERROR_OUT_OF_DATE_KHR; attempt++) {
        if (resize_pending(vk, width, height) && !rebuild_swapchain(vk, width, height)) return UI_VULKAN_FAILED;
        if (resize_pending(vk, width, height) || !vk->swap.swapchain) return UI_VULKAN_PRESENTED;
        result = vk->AcquireNextImageKHR(vk->device, vk->swap.swapchain, UINT64_C(100000000),
                                         frame->acquired, VK_NULL_HANDLE, &index);
        vk->resize = result == VK_ERROR_OUT_OF_DATE_KHR || result == VK_SUBOPTIMAL_KHR;
    }
    if (result == VK_ERROR_OUT_OF_DATE_KHR || result == VK_TIMEOUT || result == VK_NOT_READY) return UI_VULKAN_RETRY;
    if (result != VK_SUCCESS && result != VK_SUBOPTIMAL_KHR) return UI_VULKAN_FAILED;
    if (start) ui_render_metrics.submit_ns += ui_frame_clock() - start;
    if (!prepare_frame(vk, frame, vk->swap.extent, 1, draws, count)) return UI_VULKAN_FAILED;
    if (start) start = ui_frame_clock();
    // Presentation owns this semaphore until the same image is acquired again.
    SwapImage image = vk->swap.images[index];
    if (!submit_frame(vk, frame, image, vk->swap.extent, 1, VK_NULL_HANDLE)) return UI_VULKAN_FAILED;
    VkPresentInfoKHR present = {.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
        .waitSemaphoreCount = 1, .pWaitSemaphores = &image.rendered,
        .swapchainCount = 1, .pSwapchains = &vk->swap.swapchain, .pImageIndices = &index};
    result = vk->QueuePresentKHR(vk->present, &present);
    if (start) ui_render_metrics.submit_ns += ui_frame_clock() - start;
    if (result == VK_ERROR_OUT_OF_DATE_KHR) {
        vk->resize = true;
        return UI_VULKAN_RETRY;
    }
    if (result == VK_SUBOPTIMAL_KHR) vk->resize = true;
    return result == VK_SUCCESS || result == VK_SUBOPTIMAL_KHR ? UI_VULKAN_PRESENTED : UI_VULKAN_FAILED;
}

static bool write_capture(const char *path, VkExtent2D size, uint8_t *rgba) {
    size_t length = (size_t)size.width * size.height;
    for (size_t i = 0; i < length; i++) {
        uint8_t *pixel = rgba + i * 4;
        ui_straight_pixel(pixel);
    }
    return ui_png(path, (int)size.width, (int)size.height, rgba, (size_t)size.width * 4);
}

static bool capture(UiVulkan *vk, const char *path, VkExtent2D size, int scale, const UiDraw *draws, size_t count) {
    Image target = {0};
    SwapImage image = {0};
    Buffer pixels = {0};
    Frame *frame = &vk->frames[0];
    bool ok = create_image(vk, &target, size, vk->format, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT) &&
        bind_image(vk, &target, vk->format) && framebuffer(vk, target.view, size, &image.framebuffer) &&
        create_buffer(vk, &pixels, (size_t)size.width * size.height * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    image.image = target.image;
    if (ok) ok = prepare_frame(vk, frame, size, scale, draws, count) &&
        submit_frame(vk, frame, image, size, scale, pixels.buffer) && wait_frame(vk, frame);
    if (ok) ok = write_capture(path, size, pixels.mapping);
    if (frame->serial > vk->completed) vk->DeviceWaitIdle(vk->device);
    if (image.framebuffer) vk->DestroyFramebuffer(vk->device, image.framebuffer, NULL);
    destroy_image(vk, &target);
    destroy_buffer(vk, &pixels);
    return ok;
}

bool ui_capture(const char *path, int width, int height, int scale, const UiDraw *draws, size_t count) {
    UiLinuxBackend backend = ui_linux_backend();
    if (backend != UI_BACKEND_SOFTWARE) {
        UiVulkan *vk = ui_vulkan_open(NULL, 0);
        VkExtent2D size = {(uint32_t)(width * scale), (uint32_t)(height * scale)};
        bool ok = vk && capture(vk, path, size, scale, draws, count);
        ui_vulkan_close(vk);
        if (ok) return true;
        if (backend == UI_BACKEND_VULKAN) {
            ui_linux_profile("Vulkan capture failed");
            return false;
        }
        ui_linux_profile("Vulkan capture unavailable, using Cairo");
    } else {
        ui_linux_profile("Cairo offscreen");
    }
    return ui_software_capture(path, width, height, scale, draws, count);
}
