/*
  SDLop example: tilt-to-joystick on-screen keyboard demo.

  A virtual QWERTY keyboard rendered through Vulkan. Device tilt (read via
  SDL's real SDL_Sensor accelerometer API) acts like an analog joystick:
  tilting steers a highlighted-key cursor around the keyboard (4-directional,
  nearest-neighbor focus navigation, with an initial move + repeat-while-held
  like a game menu), and a "fire" input (tap/click, Space, or Return) presses
  the highlighted key.

  All of the navigation/typing logic lives in keyboard_core.h, which has NO
  SDL/Vulkan dependency at all - this file's only job is to (a) get a
  tilt_x/tilt_y pair every frame and (b) turn keyboard_core's quad list into
  Vulkan draw calls. The exact same keyboard_core.h, same quad pipeline
  design and same SDL_Sensor calls are reused unchanged by the Android demo
  (examples/android_vulkan_window/android_vulkan_window.c), which is the
  real target device for an on-screen keyboard; this file exists so the
  shared logic can be exercised and iterated on quickly on desktop Linux.

  Tilt source, in priority order:
   1. A real SDL_SENSOR_ACCEL device, if one is present (this is what runs
      on a phone).
   2. A synthetic evdev accelerometer created via /dev/uinput, fed every
      frame from arrow-key/WASD hold state through the *exact* same
      SDL_Sensor API path real hardware would use (SDLop's evdev sensor
      backend does not distinguish a uinput device from a real one). This
      is for development on a desktop sandbox with no physical
      accelerometer, while still exercising the real sensor code path.
   3. If /dev/uinput is unavailable too, arrow-key/WASD state is converted
      to tilt_x/tilt_y directly in software, bypassing SDL_Sensor entirely,
      so the demo is still usable anywhere.

  Usage: keyboard_demo [--no-sensor]   (--no-sensor skips path 1, useful to
                                         force-exercise the uinput fallback
                                         even when a real sensor exists)
*/
#include <SDL3/SDL.h>
#include <vulkan/vulkan.h>
#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "keyboard_core.h"

#if defined(__linux__) && !defined(__ANDROID__)
#define KBD_HAVE_UINPUT_FALLBACK 1
#include "../tests/uinput_synth.h"
#include <linux/input-event-codes.h>
#endif

#include "shaders/keyboard_quad.vert.inc"
#include "shaders/keyboard_quad.frag.inc"

/* ---- dynamically-resolved Vulkan entry points (same style as
 * vulkan_clear.c: every call goes through SDL's Vulkan loader) ---- */
#define VK_PTR(name) static PFN_##name p_##name
VK_PTR(vkCreateInstance);
VK_PTR(vkDestroyInstance);
VK_PTR(vkEnumeratePhysicalDevices);
VK_PTR(vkGetPhysicalDeviceProperties);
VK_PTR(vkGetPhysicalDeviceQueueFamilyProperties);
VK_PTR(vkGetPhysicalDeviceMemoryProperties);
VK_PTR(vkGetPhysicalDeviceSurfaceSupportKHR);
VK_PTR(vkGetPhysicalDeviceSurfaceCapabilitiesKHR);
VK_PTR(vkGetPhysicalDeviceSurfaceFormatsKHR);
VK_PTR(vkCreateDevice);
VK_PTR(vkGetDeviceProcAddr);
VK_PTR(vkGetDeviceQueue);
VK_PTR(vkCreateSwapchainKHR);
VK_PTR(vkDestroySwapchainKHR);
VK_PTR(vkGetSwapchainImagesKHR);
VK_PTR(vkCreateRenderPass);
VK_PTR(vkDestroyRenderPass);
VK_PTR(vkCreateImageView);
VK_PTR(vkDestroyImageView);
VK_PTR(vkCreateFramebuffer);
VK_PTR(vkDestroyFramebuffer);
VK_PTR(vkCreateCommandPool);
VK_PTR(vkDestroyCommandPool);
VK_PTR(vkAllocateCommandBuffers);
VK_PTR(vkCreateBuffer);
VK_PTR(vkDestroyBuffer);
VK_PTR(vkGetBufferMemoryRequirements);
VK_PTR(vkAllocateMemory);
VK_PTR(vkFreeMemory);
VK_PTR(vkBindBufferMemory);
VK_PTR(vkMapMemory);
VK_PTR(vkUnmapMemory);
VK_PTR(vkCreateShaderModule);
VK_PTR(vkDestroyShaderModule);
VK_PTR(vkCreatePipelineLayout);
VK_PTR(vkDestroyPipelineLayout);
VK_PTR(vkCreateGraphicsPipelines);
VK_PTR(vkDestroyPipeline);
VK_PTR(vkCreateSemaphore);
VK_PTR(vkDestroySemaphore);
VK_PTR(vkCreateFence);
VK_PTR(vkDestroyFence);
VK_PTR(vkAcquireNextImageKHR);
VK_PTR(vkWaitForFences);
VK_PTR(vkResetFences);
VK_PTR(vkResetCommandBuffer);
VK_PTR(vkBeginCommandBuffer);
VK_PTR(vkEndCommandBuffer);
VK_PTR(vkCmdBeginRenderPass);
VK_PTR(vkCmdEndRenderPass);
VK_PTR(vkCmdBindPipeline);
VK_PTR(vkCmdBindVertexBuffers);
VK_PTR(vkCmdDraw);
VK_PTR(vkQueueSubmit);
VK_PTR(vkQueuePresentKHR);
VK_PTR(vkDeviceWaitIdle);
VK_PTR(vkDestroyDevice);
VK_PTR(vkCmdPipelineBarrier);
VK_PTR(vkCmdCopyImageToBuffer);
VK_PTR(vkQueueWaitIdle);

#define vkCreateInstance p_vkCreateInstance
#define vkDestroyInstance p_vkDestroyInstance
#define vkEnumeratePhysicalDevices p_vkEnumeratePhysicalDevices
#define vkGetPhysicalDeviceProperties p_vkGetPhysicalDeviceProperties
#define vkGetPhysicalDeviceQueueFamilyProperties p_vkGetPhysicalDeviceQueueFamilyProperties
#define vkGetPhysicalDeviceMemoryProperties p_vkGetPhysicalDeviceMemoryProperties
#define vkGetPhysicalDeviceSurfaceSupportKHR p_vkGetPhysicalDeviceSurfaceSupportKHR
#define vkGetPhysicalDeviceSurfaceCapabilitiesKHR p_vkGetPhysicalDeviceSurfaceCapabilitiesKHR
#define vkGetPhysicalDeviceSurfaceFormatsKHR p_vkGetPhysicalDeviceSurfaceFormatsKHR
#define vkCreateDevice p_vkCreateDevice
#define vkGetDeviceProcAddr p_vkGetDeviceProcAddr
#define vkGetDeviceQueue p_vkGetDeviceQueue
#define vkCreateSwapchainKHR p_vkCreateSwapchainKHR
#define vkDestroySwapchainKHR p_vkDestroySwapchainKHR
#define vkGetSwapchainImagesKHR p_vkGetSwapchainImagesKHR
#define vkCreateRenderPass p_vkCreateRenderPass
#define vkDestroyRenderPass p_vkDestroyRenderPass
#define vkCreateImageView p_vkCreateImageView
#define vkDestroyImageView p_vkDestroyImageView
#define vkCreateFramebuffer p_vkCreateFramebuffer
#define vkDestroyFramebuffer p_vkDestroyFramebuffer
#define vkCreateCommandPool p_vkCreateCommandPool
#define vkDestroyCommandPool p_vkDestroyCommandPool
#define vkAllocateCommandBuffers p_vkAllocateCommandBuffers
#define vkCreateBuffer p_vkCreateBuffer
#define vkDestroyBuffer p_vkDestroyBuffer
#define vkGetBufferMemoryRequirements p_vkGetBufferMemoryRequirements
#define vkAllocateMemory p_vkAllocateMemory
#define vkFreeMemory p_vkFreeMemory
#define vkBindBufferMemory p_vkBindBufferMemory
#define vkMapMemory p_vkMapMemory
#define vkUnmapMemory p_vkUnmapMemory
#define vkCreateShaderModule p_vkCreateShaderModule
#define vkDestroyShaderModule p_vkDestroyShaderModule
#define vkCreatePipelineLayout p_vkCreatePipelineLayout
#define vkDestroyPipelineLayout p_vkDestroyPipelineLayout
#define vkCreateGraphicsPipelines p_vkCreateGraphicsPipelines
#define vkDestroyPipeline p_vkDestroyPipeline
#define vkCreateSemaphore p_vkCreateSemaphore
#define vkDestroySemaphore p_vkDestroySemaphore
#define vkCreateFence p_vkCreateFence
#define vkDestroyFence p_vkDestroyFence
#define vkAcquireNextImageKHR p_vkAcquireNextImageKHR
#define vkWaitForFences p_vkWaitForFences
#define vkResetFences p_vkResetFences
#define vkResetCommandBuffer p_vkResetCommandBuffer
#define vkBeginCommandBuffer p_vkBeginCommandBuffer
#define vkEndCommandBuffer p_vkEndCommandBuffer
#define vkCmdBeginRenderPass p_vkCmdBeginRenderPass
#define vkCmdEndRenderPass p_vkCmdEndRenderPass
#define vkCmdBindPipeline p_vkCmdBindPipeline
#define vkCmdBindVertexBuffers p_vkCmdBindVertexBuffers
#define vkCmdDraw p_vkCmdDraw
#define vkQueueSubmit p_vkQueueSubmit
#define vkQueuePresentKHR p_vkQueuePresentKHR
#define vkDeviceWaitIdle p_vkDeviceWaitIdle
#define vkDestroyDevice p_vkDestroyDevice
#define vkCmdPipelineBarrier p_vkCmdPipelineBarrier
#define vkCmdCopyImageToBuffer p_vkCmdCopyImageToBuffer
#define vkQueueWaitIdle p_vkQueueWaitIdle

#define VK_CHECK(x)                                                        \
    do {                                                                   \
        VkResult err_ = (x);                                               \
        if (err_ != VK_SUCCESS) {                                          \
            fprintf(stderr, "Vulkan error %d at %s:%d\n", err_, __FILE__, __LINE__); \
            exit(1);                                                       \
        }                                                                  \
    } while (0)

#define LOAD_I(n)                                                          \
    do {                                                                   \
        p_##n = (PFN_##n)gipa(instance, #n);                               \
        if (!p_##n) { fprintf(stderr, "missing instance proc %s\n", #n); return 1; } \
    } while (0)

#define LOAD_D(n)                                                          \
    do {                                                                   \
        p_##n = (PFN_##n)gdpa(device, #n);                                 \
        if (!p_##n) { fprintf(stderr, "missing device proc %s\n", #n); return 1; } \
    } while (0)

/* ---- swapchain (recreated on resize) ---- */
typedef struct {
    VkSwapchainKHR handle;
    VkFormat format;
    VkExtent2D extent;
    uint32_t image_count;
    VkImage images[8];
    VkImageView views[8];
    VkFramebuffer framebuffers[8];
} Swapchain;

static VkPhysicalDevice g_gpu;
static VkDevice g_device;
static VkSurfaceKHR g_surface;
static VkRenderPass g_render_pass;
static uint32_t g_qf;
static Swapchain g_swap;
/* Chosen once before the render pass is built, so the render pass and the
 * swapchain always use the same format (a hardcoded render-pass format can
 * mismatch a swapchain that picked a different one). */
static VkFormat g_surface_format;

static VkFormat pick_surface_format(void)
{
    uint32_t count = 0;
    vkGetPhysicalDeviceSurfaceFormatsKHR(g_gpu, g_surface, &count, NULL);
    VkSurfaceFormatKHR fmts[32];
    if (count > 32) count = 32;
    if (count == 0) return VK_FORMAT_B8G8R8A8_UNORM;
    vkGetPhysicalDeviceSurfaceFormatsKHR(g_gpu, g_surface, &count, fmts);
    for (uint32_t i = 0; i < count; i++) {
        if (fmts[i].format == VK_FORMAT_B8G8R8A8_UNORM || fmts[i].format == VK_FORMAT_R8G8B8A8_UNORM) {
            return fmts[i].format;
        }
    }
    return fmts[0].format;
}

static bool create_swapchain(SDL_Window *window)
{
    int w = 0, h = 0;
    SDL_GetWindowSizeInPixels(window, &w, &h);
    if (w <= 0 || h <= 0) return false;

    VkSurfaceCapabilitiesKHR caps;
    VK_CHECK(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(g_gpu, g_surface, &caps));
    uint32_t fmt_count = 0;
    vkGetPhysicalDeviceSurfaceFormatsKHR(g_gpu, g_surface, &fmt_count, NULL);
    VkSurfaceFormatKHR fmts[32];
    if (fmt_count > 32) fmt_count = 32;
    vkGetPhysicalDeviceSurfaceFormatsKHR(g_gpu, g_surface, &fmt_count, fmts);
    VkSurfaceFormatKHR fmt = fmts[0];
    for (uint32_t i = 0; i < fmt_count; i++) {
        if (fmts[i].format == g_surface_format) { fmt = fmts[i]; break; }
    }

    VkExtent2D extent = caps.currentExtent;
    if (extent.width == 0xFFFFFFFFu) {
        extent.width = (uint32_t)w;
        extent.height = (uint32_t)h;
    }
    uint32_t image_count = caps.minImageCount + 1;
    if (caps.maxImageCount && image_count > caps.maxImageCount) image_count = caps.maxImageCount;
    if (image_count > 8) image_count = 8;

    VkSwapchainCreateInfoKHR sci = {
        .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR,
        .surface = g_surface, .minImageCount = image_count,
        .imageFormat = fmt.format, .imageColorSpace = fmt.colorSpace,
        .imageExtent = extent, .imageArrayLayers = 1,
        .imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
        .imageSharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .preTransform = caps.currentTransform,
        .compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,
        .presentMode = VK_PRESENT_MODE_FIFO_KHR,
        .clipped = VK_TRUE,
    };
    if (vkCreateSwapchainKHR(g_device, &sci, NULL, &g_swap.handle) != VK_SUCCESS) {
        return false;
    }
    g_swap.format = fmt.format;
    g_swap.extent = extent;
    vkGetSwapchainImagesKHR(g_device, g_swap.handle, &g_swap.image_count, NULL);
    if (g_swap.image_count > 8) g_swap.image_count = 8;
    vkGetSwapchainImagesKHR(g_device, g_swap.handle, &g_swap.image_count, g_swap.images);

    for (uint32_t i = 0; i < g_swap.image_count; i++) {
        VkImageViewCreateInfo ivci = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
            .image = g_swap.images[i], .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = g_swap.format,
            .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
        };
        VK_CHECK(vkCreateImageView(g_device, &ivci, NULL, &g_swap.views[i]));
        VkFramebufferCreateInfo fci = {
            .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
            .renderPass = g_render_pass, .attachmentCount = 1, .pAttachments = &g_swap.views[i],
            .width = extent.width, .height = extent.height, .layers = 1,
        };
        VK_CHECK(vkCreateFramebuffer(g_device, &fci, NULL, &g_swap.framebuffers[i]));
    }
    printf("swapchain created: %ux%u, %u images\n", extent.width, extent.height, g_swap.image_count);
    return true;
}

static void destroy_swapchain(void)
{
    vkDeviceWaitIdle(g_device);
    for (uint32_t i = 0; i < g_swap.image_count; i++) {
        vkDestroyFramebuffer(g_device, g_swap.framebuffers[i], NULL);
        vkDestroyImageView(g_device, g_swap.views[i], NULL);
    }
    if (g_swap.handle) vkDestroySwapchainKHR(g_device, g_swap.handle, NULL);
    memset(&g_swap, 0, sizeof(g_swap));
}

/* Dumps the given swapchain image (BGRA8) to a binary PPM (P6, RGB) for
 * automated / headless visual verification - same image-to-buffer readback
 * technique as vulkan_clear.c's pixel-match check, just reading back the
 * whole frame instead of one texel. Test/dev tool only: never called unless
 * SDLOP_KBD_DEMO_DUMP_PPM is set. */
static void dump_ppm(VkDevice device, VkQueue queue, VkCommandPool pool,
                     VkImage image, VkExtent2D extent, const char *path)
{
    size_t rb_size = (size_t)extent.width * extent.height * 4;
    VkBufferCreateInfo bci = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = rb_size,
        .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
    };
    VkBuffer buf;
    VK_CHECK(vkCreateBuffer(device, &bci, NULL, &buf));
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(device, buf, &req);
    VkPhysicalDeviceMemoryProperties memp;
    vkGetPhysicalDeviceMemoryProperties(g_gpu, &memp);
    uint32_t mem_type = 0;
    for (uint32_t i = 0; i < memp.memoryTypeCount; i++) {
        if ((req.memoryTypeBits & (1u << i)) &&
            (memp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) {
            mem_type = i; break;
        }
    }
    VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size, .memoryTypeIndex = mem_type };
    VkDeviceMemory mem;
    VK_CHECK(vkAllocateMemory(device, &mai, NULL, &mem));
    VK_CHECK(vkBindBufferMemory(device, buf, mem, 0));

    VkCommandBuffer cmd;
    VkCommandBufferAllocateInfo cai = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1,
    };
    VK_CHECK(vkAllocateCommandBuffers(device, &cai, &cmd));
    VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    VK_CHECK(vkBeginCommandBuffer(cmd, &bi));
    VkImageMemoryBarrier to_src = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = image, .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
    };
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &to_src);
    VkBufferImageCopy region = {
        .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .imageExtent = { extent.width, extent.height, 1 },
    };
    vkCmdCopyImageToBuffer(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buf, 1, &region);
    VK_CHECK(vkEndCommandBuffer(cmd));

    VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cmd };
    VK_CHECK(vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE));
    VK_CHECK(vkQueueWaitIdle(queue));

    void *map = NULL;
    VK_CHECK(vkMapMemory(device, mem, 0, rb_size, 0, &map));
    FILE *f = fopen(path, "wb");
    if (f) {
        fprintf(f, "P6\n%u %u\n255\n", extent.width, extent.height);
        const uint8_t *px = (const uint8_t *)map;
        for (uint32_t i = 0; i < extent.width * extent.height; i++) {
            uint8_t b = px[i * 4 + 0], g = px[i * 4 + 1], r = px[i * 4 + 2];
            fputc(r, f); fputc(g, f); fputc(b, f);
        }
        fclose(f);
        printf("wrote screenshot: %s (%ux%u)\n", path, extent.width, extent.height);
    }
    vkUnmapMemory(device, mem);
    vkFreeMemory(device, mem, NULL);
    vkDestroyBuffer(device, buf, NULL);
}

static VkShaderModule make_shader(const uint32_t *code, size_t words)
{
    VkShaderModuleCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = words * sizeof(uint32_t), .pCode = code,
    };
    VkShaderModule mod = VK_NULL_HANDLE;
    VK_CHECK(vkCreateShaderModule(g_device, &ci, NULL, &mod));
    return mod;
}

int main(int argc, char *argv[])
{
    bool allow_real_sensor = true;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--no-sensor") == 0) allow_real_sensor = false;
        if (strcmp(argv[i], "--offload") == 0) SDL_SetHint("SDLOP_VK_OFFLOAD", "force");
    }

#ifdef KBD_HAVE_UINPUT_FALLBACK
    /* The evdev worker only scans for devices at SDL_Init(SDL_INIT_SENSOR)
     * time (no hot-plug rescan), so a synthetic device must exist *before*
     * that call to be picked up - create it speculatively now. Harmless if
     * never fed: it just reports zero tilt. */
    UInputDevice *synth_accel = uinput_synth_create_sensor("sdlop-keyboard-demo-accel", false);
#endif

    if (!SDL_Init(SDL_INIT_VIDEO)) {
        fprintf(stderr, "SDL_Init(VIDEO) failed: %s\n", SDL_GetError());
        return 1;
    }
    SDL_InitSubSystem(SDL_INIT_SENSOR);

    SDL_Window *window = SDL_CreateWindow("SDLop - tilt-to-joystick keyboard", 480, 800,
                                          SDL_WINDOW_VULKAN | SDL_WINDOW_RESIZABLE);
    if (!window) {
        fprintf(stderr, "SDL_CreateWindow failed: %s\n", SDL_GetError());
        return 1;
    }

    if (!SDL_Vulkan_LoadLibrary(NULL)) {
        fprintf(stderr, "SDL_Vulkan_LoadLibrary failed: %s\n", SDL_GetError());
        return 1;
    }
    PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)SDL_Vulkan_GetVkGetInstanceProcAddr();
    p_vkCreateInstance = (PFN_vkCreateInstance)gipa(NULL, "vkCreateInstance");

    Uint32 ext_count = 0;
    char const *const *exts = SDL_Vulkan_GetInstanceExtensions(&ext_count);
    VkApplicationInfo app_info = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "sdlop_keyboard_demo", .apiVersion = VK_API_VERSION_1_0,
    };
    VkInstanceCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &app_info,
        .enabledExtensionCount = ext_count, .ppEnabledExtensionNames = exts,
    };
    VkInstance instance;
    VK_CHECK(vkCreateInstance(&ici, NULL, &instance));

    LOAD_I(vkDestroyInstance);
    LOAD_I(vkEnumeratePhysicalDevices);
    LOAD_I(vkGetPhysicalDeviceProperties);
    LOAD_I(vkGetPhysicalDeviceQueueFamilyProperties);
    LOAD_I(vkGetPhysicalDeviceMemoryProperties);
    LOAD_I(vkGetPhysicalDeviceSurfaceSupportKHR);
    LOAD_I(vkGetPhysicalDeviceSurfaceCapabilitiesKHR);
    LOAD_I(vkGetPhysicalDeviceSurfaceFormatsKHR);
    LOAD_I(vkCreateDevice);
    LOAD_I(vkGetDeviceProcAddr);

    if (!SDL_Vulkan_CreateSurface(window, instance, NULL, &g_surface)) {
        fprintf(stderr, "SDL_Vulkan_CreateSurface failed: %s\n", SDL_GetError());
        return 1;
    }

    uint32_t gpu_count = 0;
    VK_CHECK(vkEnumeratePhysicalDevices(instance, &gpu_count, NULL));
    if (gpu_count == 0) { fprintf(stderr, "no Vulkan physical devices\n"); return 1; }
    VkPhysicalDevice gpus[16];
    if (gpu_count > 16) gpu_count = 16;
    VK_CHECK(vkEnumeratePhysicalDevices(instance, &gpu_count, gpus));

    g_gpu = VK_NULL_HANDLE;
    g_qf = UINT32_MAX;
    for (uint32_t i = 0; i < gpu_count && g_gpu == VK_NULL_HANDLE; i++) {
        uint32_t qf_count = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(gpus[i], &qf_count, NULL);
        VkQueueFamilyProperties qfp[32];
        if (qf_count > 32) qf_count = 32;
        vkGetPhysicalDeviceQueueFamilyProperties(gpus[i], &qf_count, qfp);
        for (uint32_t j = 0; j < qf_count; j++) {
            VkBool32 present_ok = VK_FALSE;
            if ((qfp[j].queueFlags & VK_QUEUE_GRAPHICS_BIT) &&
                vkGetPhysicalDeviceSurfaceSupportKHR(gpus[i], j, g_surface, &present_ok) == VK_SUCCESS &&
                present_ok) {
                g_gpu = gpus[i]; g_qf = j; break;
            }
        }
    }
    if (g_gpu == VK_NULL_HANDLE) { fprintf(stderr, "no graphics+present queue family\n"); return 1; }
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(g_gpu, &props);
    printf("Vulkan device: %s (queue family %u)\n", props.deviceName, g_qf);

    float prio = 1.0f;
    VkDeviceQueueCreateInfo dqci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = g_qf, .queueCount = 1, .pQueuePriorities = &prio,
    };
    const char *dev_exts[] = { VK_KHR_SWAPCHAIN_EXTENSION_NAME };
    VkDeviceCreateInfo dci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1, .pQueueCreateInfos = &dqci,
        .enabledExtensionCount = 1, .ppEnabledExtensionNames = dev_exts,
    };
    VK_CHECK(vkCreateDevice(g_gpu, &dci, NULL, &g_device));
    PFN_vkGetDeviceProcAddr gdpa = (PFN_vkGetDeviceProcAddr)gipa(instance, "vkGetDeviceProcAddr");
    VkDevice device = g_device; /* for LOAD_D macro */

    LOAD_D(vkGetDeviceQueue);
    LOAD_D(vkCreateSwapchainKHR);
    LOAD_D(vkDestroySwapchainKHR);
    LOAD_D(vkGetSwapchainImagesKHR);
    LOAD_D(vkCreateRenderPass);
    LOAD_D(vkDestroyRenderPass);
    LOAD_D(vkCreateImageView);
    LOAD_D(vkDestroyImageView);
    LOAD_D(vkCreateFramebuffer);
    LOAD_D(vkDestroyFramebuffer);
    LOAD_D(vkCreateCommandPool);
    LOAD_D(vkDestroyCommandPool);
    LOAD_D(vkAllocateCommandBuffers);
    LOAD_D(vkCreateBuffer);
    LOAD_D(vkDestroyBuffer);
    LOAD_D(vkGetBufferMemoryRequirements);
    LOAD_D(vkAllocateMemory);
    LOAD_D(vkFreeMemory);
    LOAD_D(vkBindBufferMemory);
    LOAD_D(vkMapMemory);
    LOAD_D(vkUnmapMemory);
    LOAD_D(vkCreateShaderModule);
    LOAD_D(vkDestroyShaderModule);
    LOAD_D(vkCreatePipelineLayout);
    LOAD_D(vkDestroyPipelineLayout);
    LOAD_D(vkCreateGraphicsPipelines);
    LOAD_D(vkDestroyPipeline);
    LOAD_D(vkCreateSemaphore);
    LOAD_D(vkDestroySemaphore);
    LOAD_D(vkCreateFence);
    LOAD_D(vkDestroyFence);
    LOAD_D(vkAcquireNextImageKHR);
    LOAD_D(vkWaitForFences);
    LOAD_D(vkResetFences);
    LOAD_D(vkResetCommandBuffer);
    LOAD_D(vkBeginCommandBuffer);
    LOAD_D(vkEndCommandBuffer);
    LOAD_D(vkCmdBeginRenderPass);
    LOAD_D(vkCmdEndRenderPass);
    LOAD_D(vkCmdBindPipeline);
    LOAD_D(vkCmdBindVertexBuffers);
    LOAD_D(vkCmdDraw);
    LOAD_D(vkQueueSubmit);
    LOAD_D(vkQueuePresentKHR);
    LOAD_D(vkDeviceWaitIdle);
    LOAD_D(vkDestroyDevice);
    LOAD_D(vkCmdPipelineBarrier);
    LOAD_D(vkCmdCopyImageToBuffer);
    LOAD_D(vkQueueWaitIdle);

    VkQueue queue;
    vkGetDeviceQueue(g_device, g_qf, 0, &queue);

    /* Query the real surface format first; the render pass and every later
     * swapchain (re)creation use it, so they can never disagree. */
    g_surface_format = pick_surface_format();
    VkAttachmentDescription att = {
        .format = g_surface_format, .samples = VK_SAMPLE_COUNT_1_BIT,
        .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED, .finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
    };
    VkAttachmentReference ref = { 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
    VkSubpassDescription sub = {
        .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
        .colorAttachmentCount = 1, .pColorAttachments = &ref,
    };
    VkRenderPassCreateInfo rpci = {
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
        .attachmentCount = 1, .pAttachments = &att, .subpassCount = 1, .pSubpasses = &sub,
    };
    VK_CHECK(vkCreateRenderPass(g_device, &rpci, NULL, &g_render_pass));

    if (!create_swapchain(window)) { fprintf(stderr, "initial swapchain creation failed\n"); return 1; }

    /* ---- quad pipeline: no vertex buffer, 6 verts/instance from
     * gl_VertexIndex, one instance per quad (KBCQuad is the instance
     * record: x,y,w,h,r,g,b,a - uploaded straight from keyboard_core.h,
     * no conversion) ---- */
    VkShaderModule vs = make_shader(keyboard_quad_vert_spv,
                                    sizeof(keyboard_quad_vert_spv) / sizeof(keyboard_quad_vert_spv[0]));
    VkShaderModule fs = make_shader(keyboard_quad_frag_spv,
                                    sizeof(keyboard_quad_frag_spv) / sizeof(keyboard_quad_frag_spv[0]));

    VkPipelineLayoutCreateInfo plci = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
    VkPipelineLayout pipeline_layout;
    VK_CHECK(vkCreatePipelineLayout(g_device, &plci, NULL, &pipeline_layout));

    VkVertexInputBindingDescription binding = { 0, sizeof(KBCQuad), VK_VERTEX_INPUT_RATE_INSTANCE };
    VkVertexInputAttributeDescription attrs[2] = {
        { 0, 0, VK_FORMAT_R32G32B32A32_SFLOAT, 0 },                 /* x,y,w,h */
        { 1, 0, VK_FORMAT_R32G32B32A32_SFLOAT, sizeof(float) * 4 }, /* r,g,b,a */
    };
    VkPipelineVertexInputStateCreateInfo visci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
        .vertexBindingDescriptionCount = 1, .pVertexBindingDescriptions = &binding,
        .vertexAttributeDescriptionCount = 2, .pVertexAttributeDescriptions = attrs,
    };
    VkPipelineInputAssemblyStateCreateInfo ia = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
    };
    VkViewport viewport = { 0, 0, (float)g_swap.extent.width, (float)g_swap.extent.height, 0.0f, 1.0f };
    VkRect2D scissor = { { 0, 0 }, g_swap.extent };
    VkPipelineViewportStateCreateInfo vpci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .viewportCount = 1, .pViewports = &viewport, .scissorCount = 1, .pScissors = &scissor,
    };
    VkPipelineRasterizationStateCreateInfo raster = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE,
        .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE, .lineWidth = 1.0f,
    };
    VkPipelineMultisampleStateCreateInfo msaa = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT,
    };
    VkPipelineColorBlendAttachmentState blend = {
        .blendEnable = VK_TRUE,
        .srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA,
        .dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
        .colorBlendOp = VK_BLEND_OP_ADD,
        .srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE,
        .dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO,
        .alphaBlendOp = VK_BLEND_OP_ADD,
        .colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                          VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT,
    };
    VkPipelineColorBlendStateCreateInfo cbsci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = 1, .pAttachments = &blend,
    };
    VkPipelineShaderStageCreateInfo stages[2] = {
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vs, .pName = "main" },
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fs, .pName = "main" },
    };
    VkGraphicsPipelineCreateInfo gpci = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .stageCount = 2, .pStages = stages,
        .pVertexInputState = &visci, .pInputAssemblyState = &ia,
        .pViewportState = &vpci, .pRasterizationState = &raster, .pMultisampleState = &msaa,
        .pColorBlendState = &cbsci, .layout = pipeline_layout, .renderPass = g_render_pass, .subpass = 0,
    };
    VkPipeline pipeline = VK_NULL_HANDLE;
    VK_CHECK(vkCreateGraphicsPipelines(g_device, VK_NULL_HANDLE, 1, &gpci, NULL, &pipeline));

    /* instance buffer: host-visible+coherent, persistently mapped */
    VkBufferCreateInfo bci = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = sizeof(KBCQuad) * KBC_MAX_QUADS,
        .usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
    };
    VkBuffer instance_buf;
    VK_CHECK(vkCreateBuffer(g_device, &bci, NULL, &instance_buf));
    VkMemoryRequirements mreq;
    vkGetBufferMemoryRequirements(g_device, instance_buf, &mreq);
    VkPhysicalDeviceMemoryProperties memp;
    vkGetPhysicalDeviceMemoryProperties(g_gpu, &memp);
    uint32_t mem_type = 0;
    VkMemoryPropertyFlags want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    for (uint32_t i = 0; i < memp.memoryTypeCount; i++) {
        if ((mreq.memoryTypeBits & (1u << i)) && (memp.memoryTypes[i].propertyFlags & want) == want) {
            mem_type = i; break;
        }
    }
    VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mreq.size, .memoryTypeIndex = mem_type };
    VkDeviceMemory instance_mem;
    VK_CHECK(vkAllocateMemory(g_device, &mai, NULL, &instance_mem));
    VK_CHECK(vkBindBufferMemory(g_device, instance_buf, instance_mem, 0));
    void *instance_map = NULL;
    VK_CHECK(vkMapMemory(g_device, instance_mem, 0, bci.size, 0, &instance_map));

    VkCommandPoolCreateInfo cpci = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .queueFamilyIndex = g_qf, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
    };
    VkCommandPool pool;
    VK_CHECK(vkCreateCommandPool(g_device, &cpci, NULL, &pool));
    VkCommandBuffer cmd_bufs[8];
    VkCommandBufferAllocateInfo cai = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = g_swap.image_count,
    };
    VK_CHECK(vkAllocateCommandBuffers(g_device, &cai, cmd_bufs));

    VkSemaphore sem_acquire, sem_render;
    VkSemaphoreCreateInfo semci = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
    VK_CHECK(vkCreateSemaphore(g_device, &semci, NULL, &sem_acquire));
    VK_CHECK(vkCreateSemaphore(g_device, &semci, NULL, &sem_render));
    VkFence fence;
    VkFenceCreateInfo fci2 = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, .flags = VK_FENCE_CREATE_SIGNALED_BIT };
    VK_CHECK(vkCreateFence(g_device, &fci2, NULL, &fence));

    /* ---- sensor setup ---- */
    SDL_Sensor *accel = NULL;
    bool using_synthetic = false;
    {
        int count = 0;
        SDL_SensorID *ids = SDL_GetSensors(&count);
        SDL_SensorID real_id = 0, synth_id = 0;
        for (int i = 0; ids && i < count; i++) {
            if (SDL_GetSensorTypeForID(ids[i]) != SDL_SENSOR_ACCEL) continue;
            const char *name = SDL_GetSensorNameForID(ids[i]);
            if (name && strstr(name, "sdlop-keyboard-demo")) {
                synth_id = ids[i];
            } else if (allow_real_sensor) {
                real_id = ids[i];
            }
        }
        SDL_SensorID chosen = real_id ? real_id : synth_id;
        if (chosen) {
            accel = SDL_OpenSensor(chosen);
            using_synthetic = (chosen == synth_id);
        }
        SDL_free(ids);
    }
    if (accel) {
        printf("tilt source: %s accelerometer (\"%s\")\n",
               using_synthetic ? "synthetic/uinput" : "real", SDL_GetSensorName(accel));
    } else {
        printf("tilt source: no SDL_Sensor available, using raw keyboard-driven tilt\n");
    }
    printf("controls: Arrow keys / WASD = tilt the \"joystick\"; Space / Return / click = press the highlighted key\n");

    KBCState kb;
    kbc_init(&kb);

    float sw_tilt_x = 0.0f, sw_tilt_y = 0.0f; /* used only if no SDL_Sensor at all */

    /* ---- headless/automated-test hooks (dev tool only) ----
     * SDLOP_KBD_DEMO_MAX_FRAMES=N: exit after N frames instead of running
     *   until the window closes (there's no window to close under the
     *   dummy video driver).
     * SDLOP_KBD_DEMO_DUMP_PPM=path: write the final frame as a PPM
     *   screenshot just before exiting, for visual verification without a
     *   real display (same image-to-buffer readback vulkan_clear.c uses).
     * SDLOP_KBD_DEMO_SCRIPT=1: drive tilt/confirm from a fixed timed
     *   script instead of real input, so navigation + typing + submit can
     *   be exercised with no keyboard/mouse/sensor present at all. */
    const char *max_frames_s = SDL_getenv("SDLOP_KBD_DEMO_MAX_FRAMES");
    const char *dump_path = SDL_getenv("SDLOP_KBD_DEMO_DUMP_PPM");
    bool scripted = SDL_getenv("SDLOP_KBD_DEMO_SCRIPT") != NULL;
    int max_frames = max_frames_s ? atoi(max_frames_s) : -1;
    int frame_no = 0;
    float script_t = 0.0f;
    int last_selected = kb.selected;
    int last_text_len = 0;

    bool running = true;
    Uint64 last_ns = SDL_GetTicksNS();
    while (running) {
        SDL_Event ev;
        bool resized = false;
        while (SDL_PollEvent(&ev)) {
            if (ev.type == SDL_EVENT_QUIT || ev.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED) {
                running = false;
            } else if (ev.type == SDL_EVENT_WINDOW_RESIZED) {
                resized = true;
            }
        }
        if (!running) break;
        if (resized) {
            destroy_swapchain();
            if (!create_swapchain(window)) break;
        }

        Uint64 now_ns = SDL_GetTicksNS();
        float dt = (float)((now_ns - last_ns) / 1e9);
        if (dt > 0.1f) dt = 0.1f; /* clamp huge pauses (window drag, etc.) */
        last_ns = now_ns;

        const bool *keys = SDL_GetKeyboardState(NULL);
        float kx = (keys[SDL_SCANCODE_RIGHT] || keys[SDL_SCANCODE_D]) -
                   (keys[SDL_SCANCODE_LEFT] || keys[SDL_SCANCODE_A]);
        float ky = (keys[SDL_SCANCODE_DOWN] || keys[SDL_SCANCODE_S]) -
                   (keys[SDL_SCANCODE_UP] || keys[SDL_SCANCODE_W]);
        bool confirm = keys[SDL_SCANCODE_SPACE] || keys[SDL_SCANCODE_RETURN] ||
                       (SDL_GetMouseState(NULL, NULL) & SDL_BUTTON_MASK(SDL_BUTTON_LEFT)) != 0;

        if (scripted) {
            /* Fixed timed script, independent of any real input: exercises
             * tilt-driven navigation, character entry and ENTER submit so
             * the demo can be verified with no display/keyboard/sensor at
             * all (see SDLOP_KBD_DEMO_SCRIPT above). */
            struct { float t0, t1, dx, dy; bool fire; } steps[] = {
                { 0.00f, 1.00f,  0,  1, false }, /* tilt down: row1 -> ASDFGHJKL */
                { 1.00f, 1.20f,  0,  1, true  }, /* confirm: type that letter */
                { 1.20f, 2.20f,  1,  0, false }, /* tilt right along the row */
                { 2.20f, 2.40f,  1,  0, true  }, /* confirm: type another letter */
                { 2.40f, 3.40f,  0,  1, false }, /* tilt down toward bottom row */
                { 3.40f, 3.60f,  0,  1, true  }, /* confirm: type/activate */
                { 3.60f, 4.60f,  1,  0, false }, /* tilt right toward ENT */
                { 4.60f, 4.80f,  1,  0, true  }, /* confirm: submit (ENTER) */
            };
            kx = ky = 0.0f;
            confirm = false;
            for (size_t i = 0; i < sizeof(steps) / sizeof(steps[0]); i++) {
                if (script_t >= steps[i].t0 && script_t < steps[i].t1) {
                    kx = steps[i].dx; ky = steps[i].dy; confirm = steps[i].fire;
                    break;
                }
            }
            script_t += dt;
        }

#ifdef KBD_HAVE_UINPUT_FALLBACK
        if (synth_accel) {
            /* Feed the synthetic device every frame regardless of whether
             * it ends up being the chosen sensor, through the real evdev
             * uinput ioctls - exactly like a physical device's driver
             * would. Range matches uinput_synth_create_sensor's -32768..
             * 32767 ABS_X/Y setup. */
            int32_t raw_x = (int32_t)(kx * 12000.0f);
            int32_t raw_y = (int32_t)(ky * 12000.0f);
            uinput_synth_abs(synth_accel, ABS_X, raw_x);
            uinput_synth_abs(synth_accel, ABS_Y, raw_y);
            uinput_synth_abs(synth_accel, ABS_Z, 0);
            uinput_synth_syn(synth_accel);
        }
#endif

        float tilt_x, tilt_y;
        if (scripted) {
            /* deterministic: skip sensor/smoothing noise entirely */
            tilt_x = kx;
            tilt_y = ky;
        } else if (accel) {
            SDL_PumpEvents();
            float data[3] = { 0, 0, 0 };
            SDL_GetSensorData(accel, data, 3);
            /* Normalize: synthetic device reports raw -32768..32767 counts
             * we picked (~12000 at full tilt); a real accelerometer reports
             * m/s^2 (~9.8 at full tilt on one axis). Both divisors land a
             * firm tilt comfortably past KBC_DEADZONE (0.35). */
            float div = using_synthetic ? 9000.0f : 6.0f;
            tilt_x = data[0] / div;
            tilt_y = data[1] / div;
        } else {
            /* last-resort: drive tilt directly from key state, no sensor */
            sw_tilt_x += (kx - sw_tilt_x) * SDL_min(1.0f, dt * 10.0f);
            sw_tilt_y += (ky - sw_tilt_y) * SDL_min(1.0f, dt * 10.0f);
            tilt_x = sw_tilt_x;
            tilt_y = sw_tilt_y;
        }
        if (tilt_x > 1.0f) tilt_x = 1.0f;
        if (tilt_x < -1.0f) tilt_x = -1.0f;
        if (tilt_y > 1.0f) tilt_y = 1.0f;
        if (tilt_y < -1.0f) tilt_y = -1.0f;

        kbc_update(&kb, tilt_x, tilt_y, confirm, dt);
        if (kb.selected != last_selected) {
            printf("selected key: \"%s\"\n", kb.keys[kb.selected].label);
            last_selected = kb.selected;
        }
        if (kb.text_len != last_text_len) {
            printf("text buffer: \"%s\"\n", kb.text);
            last_text_len = kb.text_len;
        }
        if (kb.submit_count > 0) {
            static int last_seen = 0;
            if (kb.submit_count != last_seen) {
                printf("submitted: \"%s\"\n", kb.last_submitted);
                last_seen = kb.submit_count;
            }
        }
        kbc_build_quads(&kb);

        memcpy(instance_map, kb.quads, sizeof(KBCQuad) * (size_t)kb.num_quads);

        VK_CHECK(vkWaitForFences(g_device, 1, &fence, VK_TRUE, UINT64_MAX));

        uint32_t idx = 0;
        VkResult acq = vkAcquireNextImageKHR(g_device, g_swap.handle, UINT64_MAX, sem_acquire, VK_NULL_HANDLE, &idx);
        if (acq == VK_ERROR_OUT_OF_DATE_KHR) {
            destroy_swapchain();
            if (!create_swapchain(window)) break;
            continue;
        }
        VK_CHECK(vkResetFences(g_device, 1, &fence));

        VkCommandBuffer cmd = cmd_bufs[idx];
        VK_CHECK(vkResetCommandBuffer(cmd, 0));
        VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
        VK_CHECK(vkBeginCommandBuffer(cmd, &bi));

        VkClearValue clear = { .color.float32 = { 0.02f, 0.02f, 0.04f, 1.0f } };
        VkRenderPassBeginInfo rbi = {
            .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
            .renderPass = g_render_pass, .framebuffer = g_swap.framebuffers[idx],
            .renderArea = { { 0, 0 }, g_swap.extent }, .clearValueCount = 1, .pClearValues = &clear,
        };
        vkCmdBeginRenderPass(cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
        VkDeviceSize offset = 0;
        vkCmdBindVertexBuffers(cmd, 0, 1, &instance_buf, &offset);
        vkCmdDraw(cmd, 6, (uint32_t)kb.num_quads, 0, 0);
        vkCmdEndRenderPass(cmd);
        VK_CHECK(vkEndCommandBuffer(cmd));

        VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        VkSubmitInfo si = {
            .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
            .waitSemaphoreCount = 1, .pWaitSemaphores = &sem_acquire, .pWaitDstStageMask = &wait_stage,
            .commandBufferCount = 1, .pCommandBuffers = &cmd,
            .signalSemaphoreCount = 1, .pSignalSemaphores = &sem_render,
        };
        VK_CHECK(vkQueueSubmit(queue, 1, &si, fence));

        VkPresentInfoKHR pi = {
            .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
            .waitSemaphoreCount = 1, .pWaitSemaphores = &sem_render,
            .swapchainCount = 1, .pSwapchains = &g_swap.handle, .pImageIndices = &idx,
        };
        VkResult pres = vkQueuePresentKHR(queue, &pi);
        if (pres == VK_ERROR_OUT_OF_DATE_KHR || pres == VK_SUBOPTIMAL_KHR) {
            destroy_swapchain();
            if (!create_swapchain(window)) break;
        } else {
            VK_CHECK(pres);
        }

        frame_no++;
        if (max_frames >= 0 && frame_no >= max_frames) {
            if (dump_path) {
                VK_CHECK(vkQueueWaitIdle(queue));
                dump_ppm(g_device, queue, pool, g_swap.images[idx], g_swap.extent, dump_path);
            }
            running = false;
        }

        SDL_Delay(8);
    }

    VK_CHECK(vkDeviceWaitIdle(g_device));
    if (accel) SDL_CloseSensor(accel);
#ifdef KBD_HAVE_UINPUT_FALLBACK
    if (synth_accel) uinput_synth_destroy(synth_accel);
#endif
    vkUnmapMemory(g_device, instance_mem);
    vkFreeMemory(g_device, instance_mem, NULL);
    vkDestroyBuffer(g_device, instance_buf, NULL);
    vkDestroyPipeline(g_device, pipeline, NULL);
    vkDestroyPipelineLayout(g_device, pipeline_layout, NULL);
    vkDestroyShaderModule(g_device, vs, NULL);
    vkDestroyShaderModule(g_device, fs, NULL);
    vkDestroySemaphore(g_device, sem_acquire, NULL);
    vkDestroySemaphore(g_device, sem_render, NULL);
    vkDestroyFence(g_device, fence, NULL);
    vkDestroyCommandPool(g_device, pool, NULL);
    destroy_swapchain();
    vkDestroyRenderPass(g_device, g_render_pass, NULL);
    vkDestroyDevice(g_device, NULL);
    SDL_Vulkan_DestroySurface(instance, g_surface, NULL);
    vkDestroyInstance(instance, NULL);
    SDL_DestroyWindow(window);
    SDL_Quit();
    return 0;
}
