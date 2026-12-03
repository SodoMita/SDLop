/*
 * DriftKeys-SDLop Android Vulkan smoke test.
 *
 * Exercises the whole new Android backend end to end: SDL_Init -> window ->
 * Vulkan instance/surface/swapchain -> per-frame render -> touch input.
 * No link-time dependency on libvulkan.so: every Vulkan entry point is
 * resolved at runtime through SDL_Vulkan_GetVkGetInstanceProcAddr(), the
 * same loader SDLop's own Android_Vulkan_CreateSurface() uses.
 *
 * Also doubles as the Android half of the tilt-to-joystick on-screen
 * keyboard demo: device tilt (read through a real SDL_Sensor accelerometer,
 * exactly like a game would) steers the highlighted key, and a touch
 * anywhere on screen is the "fire"/confirm input that presses it. All of
 * the navigation/typing/quad-layout logic lives in keyboard_core.h, which
 * is shared VERBATIM with the desktop demo (examples/keyboard_demo.c) -
 * this file's only Android-specific job is getting tilt from SDL_Sensor,
 * getting confirm from touch events, and rasterizing the resulting quad
 * list through this same Vulkan boilerplate.
 */
#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>
#include <SDL3/SDLop.h> /* SDLop_AndroidSetRenderingActive (surface handshake) */
#include <android/log.h>
#include <vulkan/vulkan.h>
#include <string.h>
#include <stdlib.h>

#include "../keyboard_core.h"
#include "../shaders/keyboard_quad_push.vert.inc"
#include "../shaders/keyboard_quad_push.frag.inc"

#define LOG_TAG "DriftKeysSDLop"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

static PFN_vkGetInstanceProcAddr gipa;
#define VK_FN(inst, name) ((PFN_##name)gipa((inst), #name))

typedef struct Swapchain
{
    VkSwapchainKHR handle;
    VkFormat format;
    VkExtent2D extent;
    uint32_t image_count;
    VkImage images[8];
    VkImageView views[8];
    VkFramebuffer framebuffers[8];
} Swapchain;

static VkInstance g_instance;
static VkSurfaceKHR g_surface;
static VkPhysicalDevice g_phys;
static VkDevice g_device;
static uint32_t g_queue_family;
static VkQueue g_queue;
static VkRenderPass g_render_pass;
static VkCommandPool g_cmd_pool;
static VkCommandBuffer g_cmd_bufs[8];
static VkSemaphore g_sem_acquire, g_sem_render;
static VkFence g_fence;
static Swapchain g_swap;
/* Actual surface format, queried before the render pass is built so the two
 * can never disagree (VK_FORMAT_UNDEFINED until the first swapchain). */
static VkFormat g_surface_format;

/* keyboard quad pipeline: unlike the desktop demo's instanced-vertex-buffer
 * version (examples/keyboard_demo.c), this pushes one KBCQuad (rect+color)
 * per draw call via push constants and does zero host-visible memory
 * allocation. That is a deliberate, Android-specific choice: on at least
 * one Android emulator/ICD combination in this project's test environment,
 * vkMapMemory on a host-visible VkDeviceMemory silently returned a bad
 * pointer under memory pressure (the mapping's underlying mmap failed, but
 * the call still reported VK_SUCCESS), which crashed on first write. A
 * render technique with no mapped buffer at all sidesteps that class of
 * failure entirely and is simple/robust enough for a UI with at most a few
 * hundred quads per frame. keyboard_core.h itself is unaffected either way
 * - only how its KBCQuad output gets turned into draw calls differs. */
static VkPipelineLayout g_kb_pipeline_layout;
static VkPipeline g_kb_pipeline;

static VkShaderModule make_shader_module(const uint32_t *code, size_t words)
{
    PFN_vkCreateShaderModule createModule = VK_FN(g_instance, vkCreateShaderModule);
    VkShaderModuleCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = words * sizeof(uint32_t), .pCode = code,
    };
    VkShaderModule mod = VK_NULL_HANDLE;
    if (createModule(g_device, &ci, NULL, &mod) != VK_SUCCESS) {
        LOGE("vkCreateShaderModule failed");
    }
    return mod;
}

/* One-time setup: pipeline only - no instance/vertex buffer, no device
 * memory allocation of any kind (see the push-constant note above). Call
 * once after the render pass exists; independent of swapchain extent (the
 * viewport/scissor below are dynamic) so it does not need to be rebuilt on
 * resize. */
static bool create_keyboard_pipeline(void)
{
    VkShaderModule vs = make_shader_module(keyboard_quad_push_vert_spv,
                                           sizeof(keyboard_quad_push_vert_spv) / sizeof(keyboard_quad_push_vert_spv[0]));
    VkShaderModule fs = make_shader_module(keyboard_quad_push_frag_spv,
                                           sizeof(keyboard_quad_push_frag_spv) / sizeof(keyboard_quad_push_frag_spv[0]));
    if (!vs || !fs) return false;

    PFN_vkCreatePipelineLayout createLayout = VK_FN(g_instance, vkCreatePipelineLayout);
    VkPushConstantRange pc_range = {
        .stageFlags = VK_SHADER_STAGE_VERTEX_BIT, .offset = 0, .size = sizeof(KBCQuad),
    };
    VkPipelineLayoutCreateInfo plci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .pushConstantRangeCount = 1, .pPushConstantRanges = &pc_range,
    };
    if (createLayout(g_device, &plci, NULL, &g_kb_pipeline_layout) != VK_SUCCESS) {
        LOGE("vkCreatePipelineLayout failed");
        return false;
    }

    /* No vertex buffer at all: every vertex is derived from gl_VertexIndex
     * in the shader, and the quad's rect/color come from push constants. */
    VkPipelineVertexInputStateCreateInfo visci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
    };
    VkPipelineInputAssemblyStateCreateInfo ia = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
    };
    /* Viewport/scissor are dynamic so this pipeline survives swapchain
     * resize (rotation, multi-window) without being rebuilt. */
    VkDynamicState dyn_states[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    VkPipelineDynamicStateCreateInfo dyn = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
        .dynamicStateCount = 2, .pDynamicStates = dyn_states,
    };
    VkPipelineViewportStateCreateInfo vpci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .viewportCount = 1, .scissorCount = 1,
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
        .pColorBlendState = &cbsci, .pDynamicState = &dyn,
        .layout = g_kb_pipeline_layout, .renderPass = g_render_pass, .subpass = 0,
    };
    PFN_vkCreateGraphicsPipelines createPipelines = VK_FN(g_instance, vkCreateGraphicsPipelines);
    if (createPipelines(g_device, VK_NULL_HANDLE, 1, &gpci, NULL, &g_kb_pipeline) != VK_SUCCESS) {
        LOGE("vkCreateGraphicsPipelines failed");
        return false;
    }

    PFN_vkDestroyShaderModule destroyModule = VK_FN(g_instance, vkDestroyShaderModule);
    destroyModule(g_device, vs, NULL);
    destroyModule(g_device, fs, NULL);
    return true;
}

static void destroy_keyboard_pipeline(void)
{
    PFN_vkDestroyPipeline destroyPipeline = VK_FN(g_instance, vkDestroyPipeline);
    PFN_vkDestroyPipelineLayout destroyLayout = VK_FN(g_instance, vkDestroyPipelineLayout);
    if (g_kb_pipeline) destroyPipeline(g_device, g_kb_pipeline, NULL);
    if (g_kb_pipeline_layout) destroyLayout(g_device, g_kb_pipeline_layout, NULL);
}

/* Build (or rebuild) the render pass from the ACTUAL surface format. Creating
 * it from a hardcoded format while the swapchain may pick another is a
 * framebuffer/render-pass mismatch (validation error / undefined rendering);
 * deriving both from the same queried format removes that whole class of bug. */
static void create_render_pass(VkFormat format)
{
    PFN_vkCreateRenderPass createRenderPass = VK_FN(g_instance, vkCreateRenderPass);
    PFN_vkDestroyRenderPass destroyRenderPass = VK_FN(g_instance, vkDestroyRenderPass);
    if (g_render_pass) {
        destroyRenderPass(g_device, g_render_pass, NULL);
        g_render_pass = VK_NULL_HANDLE;
    }
    VkAttachmentDescription attach = { 0 };
    attach.format = format;
    attach.samples = VK_SAMPLE_COUNT_1_BIT;
    attach.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    attach.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    attach.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    attach.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    VkAttachmentReference ref = { .attachment = 0, .layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
    VkSubpassDescription subpass = { 0 };
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = 1;
    subpass.pColorAttachments = &ref;
    VkRenderPassCreateInfo rpci = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO };
    rpci.attachmentCount = 1;
    rpci.pAttachments = &attach;
    rpci.subpassCount = 1;
    rpci.pSubpasses = &subpass;
    createRenderPass(g_device, &rpci, NULL, &g_render_pass);
}

static bool create_swapchain(SDL_Window *window)
{
    int w = 0, h = 0;
    SDL_GetWindowSizeInPixels(window, &w, &h);
    if (w <= 0 || h <= 0) {
        return false;
    }

    PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR getCaps = VK_FN(g_instance, vkGetPhysicalDeviceSurfaceCapabilitiesKHR);
    PFN_vkGetPhysicalDeviceSurfaceFormatsKHR getFormats = VK_FN(g_instance, vkGetPhysicalDeviceSurfaceFormatsKHR);
    PFN_vkCreateSwapchainKHR createSwapchain = VK_FN(g_instance, vkCreateSwapchainKHR);
    PFN_vkGetSwapchainImagesKHR getImages = VK_FN(g_instance, vkGetSwapchainImagesKHR);
    PFN_vkCreateImageView createView = VK_FN(g_instance, vkCreateImageView);
    PFN_vkCreateFramebuffer createFb = VK_FN(g_instance, vkCreateFramebuffer);

    VkSurfaceCapabilitiesKHR caps;
    getCaps(g_phys, g_surface, &caps);

    uint32_t fmt_count = 0;
    getFormats(g_phys, g_surface, &fmt_count, NULL);
    VkSurfaceFormatKHR formats[32];
    if (fmt_count > 32) fmt_count = 32;
    if (fmt_count == 0) {
        LOGE("no surface formats reported");
        return false;
    }
    getFormats(g_phys, g_surface, &fmt_count, formats);
    VkSurfaceFormatKHR chosen = formats[0];
    for (uint32_t i = 0; i < fmt_count; i++) {
        if (formats[i].format == VK_FORMAT_B8G8R8A8_UNORM || formats[i].format == VK_FORMAT_R8G8B8A8_UNORM) {
            chosen = formats[i];
            break;
        }
    }

    /* Keep the render pass in lockstep with the swapchain format. On the first
     * call g_surface_format is UNDEFINED, so this builds it; on a later call
     * with a different format it rebuilds the render pass and the pipeline
     * that depends on it. */
    bool format_changed = (chosen.format != g_surface_format);
    if (format_changed) {
        g_surface_format = chosen.format;
        create_render_pass(g_surface_format);
    }

    VkExtent2D extent = caps.currentExtent;
    if (extent.width == 0xFFFFFFFFu) {
        extent.width = (uint32_t)w;
        extent.height = (uint32_t)h;
    }

    uint32_t image_count = caps.minImageCount + 1;
    if (caps.maxImageCount > 0 && image_count > caps.maxImageCount) {
        image_count = caps.maxImageCount;
    }
    if (image_count > 8) image_count = 8;

    VkSwapchainCreateInfoKHR sci = { .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR };
    sci.surface = g_surface;
    sci.minImageCount = image_count;
    sci.imageFormat = chosen.format;
    sci.imageColorSpace = chosen.colorSpace;
    sci.imageExtent = extent;
    sci.imageArrayLayers = 1;
    sci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    sci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    sci.preTransform = caps.currentTransform;
    sci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    sci.presentMode = VK_PRESENT_MODE_FIFO_KHR;
    sci.clipped = VK_TRUE;

    if (createSwapchain(g_device, &sci, NULL, &g_swap.handle) != VK_SUCCESS) {
        LOGE("vkCreateSwapchainKHR failed");
        return false;
    }
    g_swap.format = chosen.format;
    g_swap.extent = extent;

    getImages(g_device, g_swap.handle, &g_swap.image_count, NULL);
    if (g_swap.image_count > 8) g_swap.image_count = 8;
    getImages(g_device, g_swap.handle, &g_swap.image_count, g_swap.images);

    for (uint32_t i = 0; i < g_swap.image_count; i++) {
        VkImageViewCreateInfo vci = { .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
        vci.image = g_swap.images[i];
        vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vci.format = g_swap.format;
        vci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        vci.subresourceRange.levelCount = 1;
        vci.subresourceRange.layerCount = 1;
        createView(g_device, &vci, NULL, &g_swap.views[i]);

        VkFramebufferCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO };
        fci.renderPass = g_render_pass;
        fci.attachmentCount = 1;
        fci.pAttachments = &g_swap.views[i];
        fci.width = extent.width;
        fci.height = extent.height;
        fci.layers = 1;
        createFb(g_device, &fci, NULL, &g_swap.framebuffers[i]);
    }

    /* If the render pass was rebuilt and a pipeline already exists (i.e. this
     * is a recreation, not the initial build), rebuild the pipeline against
     * the new render pass. On the initial call g_kb_pipeline is still NULL and
     * main() creates it after this returns. */
    if (format_changed && g_kb_pipeline) {
        destroy_keyboard_pipeline();
        if (!create_keyboard_pipeline()) {
            LOGE("pipeline rebuild after format change failed");
            return false;
        }
    }

    LOGI("swapchain created: %ux%u, %u images", extent.width, extent.height, g_swap.image_count);
    return true;
}

static void destroy_swapchain(void);

/* Tear down the VkSurfaceKHR (which wraps a specific ANativeWindow) and wrap
 * the window's current native window again. Needed after backgrounding or
 * VK_ERROR_SURFACE_LOST_KHR: the old surface is bound to a dead ANativeWindow
 * and cannot present even after a swapchain rebuild. Pumps events while
 * waiting for the new surface to arrive from the Java UI thread (bounded). */
static bool recreate_surface(SDL_Window *window)
{
    /* A VkSurfaceKHR must outlive every swapchain created from it, and the
     * swapchain's images/views/framebuffers reference it. Destroy and clear
     * the swapchain (idling the device first) BEFORE destroying the surface,
     * otherwise we destroy a surface with a live swapchain (invalid lifetime)
     * and create_swapchain() would overwrite the old handle/arrays, leaking
     * them. Idempotent: a no-op if HIDDEN already tore the swapchain down. */
    destroy_swapchain();

    PFN_vkDestroySurfaceKHR destroySurface = VK_FN(g_instance, vkDestroySurfaceKHR);
    if (g_surface) {
        destroySurface(g_instance, g_surface, NULL);
        g_surface = VK_NULL_HANDLE;
    }
    for (int attempt = 0; attempt < 100; attempt++) {
        SDL_PumpEvents();
        if (SDL_Vulkan_CreateSurface(window, g_instance, NULL, &g_surface)) {
            return true;
        }
        SDL_Delay(10);
    }
    LOGE("recreate_surface: no native window after retries: %s", SDL_GetError());
    return false;
}

static void destroy_swapchain(void)
{
    PFN_vkDeviceWaitIdle waitIdle = VK_FN(g_instance, vkDeviceWaitIdle);
    PFN_vkDestroyFramebuffer destroyFb = VK_FN(g_instance, vkDestroyFramebuffer);
    PFN_vkDestroyImageView destroyView = VK_FN(g_instance, vkDestroyImageView);
    PFN_vkDestroySwapchainKHR destroySwapchain = VK_FN(g_instance, vkDestroySwapchainKHR);
    if (g_device) waitIdle(g_device);
    for (uint32_t i = 0; i < g_swap.image_count; i++) {
        if (g_swap.framebuffers[i]) destroyFb(g_device, g_swap.framebuffers[i], NULL);
        if (g_swap.views[i]) destroyView(g_device, g_swap.views[i], NULL);
    }
    if (g_swap.handle) destroySwapchain(g_device, g_swap.handle, NULL);
    memset(&g_swap, 0, sizeof(g_swap));
}

int main(int argc, char *argv[])
{
    (void)argc; (void)argv;
    LOGI("DriftKeys-SDLop Android Vulkan smoke test starting");

    if (!SDL_Init(SDL_INIT_VIDEO)) {
        LOGE("SDL_Init failed: %s", SDL_GetError());
        return 1;
    }
    SDL_InitSubSystem(SDL_INIT_SENSOR);

    SDL_Window *window = SDL_CreateWindow("DriftKeys-SDLop", 1080, 2280, SDL_WINDOW_VULKAN | SDL_WINDOW_FULLSCREEN);
    if (!window) {
        LOGE("SDL_CreateWindow failed: %s", SDL_GetError());
        return 1;
    }

    if (!SDL_Vulkan_LoadLibrary(NULL)) {
        LOGE("SDL_Vulkan_LoadLibrary failed: %s", SDL_GetError());
        return 1;
    }
    gipa = (PFN_vkGetInstanceProcAddr)SDL_Vulkan_GetVkGetInstanceProcAddr();

    Uint32 ext_count = 0;
    char const *const *exts = SDL_Vulkan_GetInstanceExtensions(&ext_count);

    PFN_vkCreateInstance createInstance = (PFN_vkCreateInstance)gipa(NULL, "vkCreateInstance");
    VkApplicationInfo app_info = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO };
    app_info.pApplicationName = "DriftKeys-SDLop";
    app_info.apiVersion = VK_API_VERSION_1_1;
    VkInstanceCreateInfo ici = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };
    ici.pApplicationInfo = &app_info;
    ici.enabledExtensionCount = ext_count;
    ici.ppEnabledExtensionNames = exts;
    if (createInstance(&ici, NULL, &g_instance) != VK_SUCCESS) {
        LOGE("vkCreateInstance failed");
        return 1;
    }

    /* On Android the real ANativeWindow arrives asynchronously from the Java
     * UI thread's surfaceCreated/surfaceChanged callbacks; SDL_CreateWindow
     * above may have run before that happened, so its cached native-window
     * pointer can still be NULL. recreate_surface() pumps events while waiting
     * for the surface to show up (bounded) before asking Vulkan to wrap it. */
    if (!recreate_surface(window)) {
        LOGE("SDL_Vulkan_CreateSurface failed: %s", SDL_GetError());
        return 1;
    }

    PFN_vkEnumeratePhysicalDevices enumPhys = VK_FN(g_instance, vkEnumeratePhysicalDevices);
    PFN_vkGetPhysicalDeviceQueueFamilyProperties getQueueProps = VK_FN(g_instance, vkGetPhysicalDeviceQueueFamilyProperties);
    PFN_vkGetPhysicalDeviceSurfaceSupportKHR getSurfaceSupport = VK_FN(g_instance, vkGetPhysicalDeviceSurfaceSupportKHR);
    PFN_vkCreateDevice createDevice = VK_FN(g_instance, vkCreateDevice);

    uint32_t phys_count = 0;
    enumPhys(g_instance, &phys_count, NULL);
    if (phys_count == 0) {
        LOGE("no Vulkan physical devices");
        return 1;
    }
    VkPhysicalDevice devices[8];
    if (phys_count > 8) phys_count = 8;
    enumPhys(g_instance, &phys_count, devices);
    g_phys = devices[0];

    uint32_t qf_count = 0;
    getQueueProps(g_phys, &qf_count, NULL);
    VkQueueFamilyProperties qfs[16];
    if (qf_count > 16) qf_count = 16;
    getQueueProps(g_phys, &qf_count, qfs);
    g_queue_family = UINT32_MAX;
    for (uint32_t i = 0; i < qf_count; i++) {
        VkBool32 present = VK_FALSE;
        getSurfaceSupport(g_phys, i, g_surface, &present);
        if ((qfs[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && present) {
            g_queue_family = i;
            break;
        }
    }
    if (g_queue_family == UINT32_MAX) {
        LOGE("no graphics+present queue family");
        return 1;
    }

    float prio = 1.0f;
    VkDeviceQueueCreateInfo dqci = { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO };
    dqci.queueFamilyIndex = g_queue_family;
    dqci.queueCount = 1;
    dqci.pQueuePriorities = &prio;
    const char *dev_exts[] = { VK_KHR_SWAPCHAIN_EXTENSION_NAME };
    VkDeviceCreateInfo dci = { .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO };
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &dqci;
    dci.enabledExtensionCount = 1;
    dci.ppEnabledExtensionNames = dev_exts;
    if (createDevice(g_phys, &dci, NULL, &g_device) != VK_SUCCESS) {
        LOGE("vkCreateDevice failed");
        return 1;
    }
    gipa = (PFN_vkGetInstanceProcAddr)SDL_Vulkan_GetVkGetInstanceProcAddr(); /* keep using the instance-level loader */
    PFN_vkGetDeviceQueue getDeviceQueue = VK_FN(g_instance, vkGetDeviceQueue);
    getDeviceQueue(g_device, g_queue_family, 0, &g_queue);

    /* The render pass is built inside create_swapchain() from the actual
     * queried surface format (g_surface_format starts UNDEFINED), so the two
     * always agree; no hardcoded format here. */
    if (!create_swapchain(window)) {
        return 1;
    }

    PFN_vkCreateCommandPool createCmdPool = VK_FN(g_instance, vkCreateCommandPool);
    PFN_vkAllocateCommandBuffers allocCmdBufs = VK_FN(g_instance, vkAllocateCommandBuffers);
    VkCommandPoolCreateInfo cpci = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
    cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    cpci.queueFamilyIndex = g_queue_family;
    createCmdPool(g_device, &cpci, NULL, &g_cmd_pool);
    VkCommandBufferAllocateInfo cbai = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
    cbai.commandPool = g_cmd_pool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    /* Allocate the maximum (8) once, not the initial swapchain's image count:
     * a recreated swapchain may return more images, and indexing g_cmd_bufs by
     * the acquired image index must always be valid. */
    cbai.commandBufferCount = 8;
    allocCmdBufs(g_device, &cbai, g_cmd_bufs);

    PFN_vkCreateSemaphore createSem = VK_FN(g_instance, vkCreateSemaphore);
    PFN_vkCreateFence createFence = VK_FN(g_instance, vkCreateFence);
    VkSemaphoreCreateInfo semci = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
    createSem(g_device, &semci, NULL, &g_sem_acquire);
    createSem(g_device, &semci, NULL, &g_sem_render);
    VkFenceCreateInfo fci2 = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, .flags = VK_FENCE_CREATE_SIGNALED_BIT };
    createFence(g_device, &fci2, NULL, &g_fence);

    PFN_vkAcquireNextImageKHR acquireNext = VK_FN(g_instance, vkAcquireNextImageKHR);
    PFN_vkQueuePresentKHR queuePresent = VK_FN(g_instance, vkQueuePresentKHR);
    PFN_vkQueueSubmit queueSubmit = VK_FN(g_instance, vkQueueSubmit);
    PFN_vkWaitForFences waitFences = VK_FN(g_instance, vkWaitForFences);
    PFN_vkResetFences resetFences = VK_FN(g_instance, vkResetFences);
    PFN_vkBeginCommandBuffer beginCb = VK_FN(g_instance, vkBeginCommandBuffer);
    PFN_vkEndCommandBuffer endCb = VK_FN(g_instance, vkEndCommandBuffer);
    PFN_vkCmdBeginRenderPass cmdBeginRp = VK_FN(g_instance, vkCmdBeginRenderPass);
    PFN_vkCmdEndRenderPass cmdEndRp = VK_FN(g_instance, vkCmdEndRenderPass);
    PFN_vkResetCommandBuffer resetCb = VK_FN(g_instance, vkResetCommandBuffer);
    PFN_vkCmdBindPipeline cmdBindPipeline = VK_FN(g_instance, vkCmdBindPipeline);
    PFN_vkCmdPushConstants cmdPushConstants = VK_FN(g_instance, vkCmdPushConstants);
    PFN_vkCmdSetViewport cmdSetViewport = VK_FN(g_instance, vkCmdSetViewport);
    PFN_vkCmdSetScissor cmdSetScissor = VK_FN(g_instance, vkCmdSetScissor);
    PFN_vkCmdDraw cmdDraw = VK_FN(g_instance, vkCmdDraw);

    if (!create_keyboard_pipeline()) {
        LOGE("create_keyboard_pipeline failed");
        return 1;
    }

    /* Real tilt source: this is the whole point of reusing keyboard_core.h
     * on Android - a genuine SDL_Sensor accelerometer, not a desktop
     * fallback. If no accelerometer is present (unusual on a phone, but
     * possible on some emulators), the keyboard still works via touch-only
     * navigation would require drag gestures - out of scope here, so this
     * just logs it and the on-screen joystick indicator stays centered. */
    SDL_Sensor *accel = NULL;
    {
        int count = 0;
        SDL_SensorID *ids = SDL_GetSensors(&count);
        for (int i = 0; ids && i < count; i++) {
            if (SDL_GetSensorTypeForID(ids[i]) == SDL_SENSOR_ACCEL) {
                accel = SDL_OpenSensor(ids[i]);
                break;
            }
        }
        SDL_free(ids);
    }
    LOGI("tilt source: %s", accel ? SDL_GetSensorName(accel) : "none (no accelerometer found)");

    KBCState kb;
    kbc_init(&kb);
    bool touch_down = false;
    Uint64 last_ns = SDL_GetTicksNS();

    LOGI("entering main loop");
    bool running = true;
    Uint64 frame = 0;
    /* Surface lifecycle: the native loop persists across Activity
     * destruction/recreation. While backgrounded (HIDDEN) we submit no GPU
     * work; on SHOWN we rebuild the VkSurface + swapchain against the new
     * ANativeWindow before rendering again. */
    bool surface_valid = true;
    bool need_surface_recreate = false;
    while (running) {
        SDL_Event ev;
        while (SDL_PollEvent(&ev)) {
            switch (ev.type) {
            case SDL_EVENT_QUIT:
                running = false;
                break;
            case SDL_EVENT_FINGER_DOWN:
                LOGI("finger down at (%.3f, %.3f)", ev.tfinger.x, ev.tfinger.y);
                touch_down = true; /* "fire": confirm the tilt-highlighted key */
                break;
            case SDL_EVENT_FINGER_UP:
                LOGI("finger up at (%.3f, %.3f)", ev.tfinger.x, ev.tfinger.y);
                touch_down = false;
                break;
            case SDL_EVENT_WINDOW_HIDDEN:
                /* Backgrounded: stop rendering and idle the device BEFORE the
                 * surface is destroyed (onPause precedes surfaceDestroyed), so
                 * no in-flight present touches a dead surface. */
                LOGI("window hidden: pausing rendering");
                surface_valid = false;
                destroy_swapchain(); /* vkDeviceWaitIdle + tear down swapchain */
                /* Tell the library the renderer has quiesced. This is what
                 * releases the blocked Java surfaceDestroyed callback - the
                 * handshake waits for renderer shutdown, not mere event
                 * delivery, so it must be signalled only after the device is
                 * idle and the swapchain is gone. */
                SDLop_AndroidSetRenderingActive(false);
                break;
            case SDL_EVENT_WINDOW_SHOWN:
                LOGI("window shown: scheduling surface recreation");
                need_surface_recreate = true;
                break;
            case SDL_EVENT_WINDOW_RESIZED:
                LOGI("window resized to %dx%d", ev.window.data1, ev.window.data2);
                if (surface_valid) {
                    destroy_swapchain();
                    if (!create_swapchain(window)) {
                        /* Rebuild from the surface up on the next iteration. */
                        surface_valid = false;
                        need_surface_recreate = true;
                    }
                }
                break;
            default:
                break;
            }
        }
        if (!running) break;

        /* Rebuild the surface + swapchain after backgrounding / surface loss. */
        if (need_surface_recreate) {
            if (recreate_surface(window) && create_swapchain(window)) {
                surface_valid = true;
                need_surface_recreate = false;
                /* Rendering resumes: a later surface destruction must wait for
                 * us to quiesce again rather than auto-acknowledging. */
                SDLop_AndroidSetRenderingActive(true);
            }
        }
        if (!surface_valid) {
            SDL_Delay(10); /* idle while backgrounded; keep pumping events */
            continue;
        }

        /* Wait for the previous submit, but do NOT reset the fence until just
         * before the next submit: an acquire failure below `continue`s without
         * submitting, and a reset-but-unsignaled fence would hang the next wait. */
        waitFences(g_device, 1, &g_fence, VK_TRUE, UINT64_MAX);

        uint32_t image_index = 0;
        VkResult acq = acquireNext(g_device, g_swap.handle, UINT64_MAX, g_sem_acquire, VK_NULL_HANDLE, &image_index);
        if (acq == VK_ERROR_SURFACE_LOST_KHR) {
            surface_valid = false;
            need_surface_recreate = true;
            continue;
        }
        if (acq == VK_ERROR_OUT_OF_DATE_KHR) {
            destroy_swapchain();
            if (!create_swapchain(window)) {
                surface_valid = false;
                need_surface_recreate = true;
            }
            continue;
        }
        if (acq != VK_SUCCESS && acq != VK_SUBOPTIMAL_KHR) {
            LOGE("vkAcquireNextImageKHR failed: %d", (int)acq);
            SDL_Delay(10);
            continue;
        }

        /* ---- tilt-to-joystick keyboard update (identical logic to
         * examples/keyboard_demo.c - only the tilt/confirm sources differ) ---- */
        Uint64 now_ns = SDL_GetTicksNS();
        float dt = (float)((now_ns - last_ns) / 1e9);
        if (dt > 0.1f) dt = 0.1f;
        last_ns = now_ns;

        float tilt_x = 0.0f, tilt_y = 0.0f;
        if (accel) {
            float data[3] = { 0, 0, 0 };
            SDL_GetSensorData(accel, data, 3);
            /* Real accelerometer: ~9.8 m/s^2 at full tilt on one axis.
             * Phone-in-hand axis convention: tilting the right edge down
             * (physical +X) should move the cursor right, and tilting the
             * top edge down (physical -Y, i.e. away from the user) should
             * move it down on screen - matches holding the phone upright
             * in portrait like a game controller. */
            tilt_x = data[0] / 6.0f;
            tilt_y = -data[1] / 6.0f;
        }
        if (tilt_x > 1.0f) tilt_x = 1.0f;
        if (tilt_x < -1.0f) tilt_x = -1.0f;
        if (tilt_y > 1.0f) tilt_y = 1.0f;
        if (tilt_y < -1.0f) tilt_y = -1.0f;

        kbc_update(&kb, tilt_x, tilt_y, touch_down, dt);
        if (kb.submit_count > 0) {
            static int last_seen = 0;
            if (kb.submit_count != last_seen) {
                LOGI("submitted: \"%s\"", kb.last_submitted);
                last_seen = kb.submit_count;
            }
        }
        kbc_build_quads(&kb);

        VkCommandBuffer cb = g_cmd_bufs[image_index];
        resetCb(cb, 0);
        VkCommandBufferBeginInfo cbbi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
        beginCb(cb, &cbbi);

        VkClearValue clear = { .color = { { 0.02f, 0.02f, 0.04f, 1.0f } } };
        VkRenderPassBeginInfo rpbi = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
        rpbi.renderPass = g_render_pass;
        rpbi.framebuffer = g_swap.framebuffers[image_index];
        rpbi.renderArea.extent = g_swap.extent;
        rpbi.clearValueCount = 1;
        rpbi.pClearValues = &clear;
        cmdBeginRp(cb, &rpbi, VK_SUBPASS_CONTENTS_INLINE);

        VkViewport viewport = { 0, 0, (float)g_swap.extent.width, (float)g_swap.extent.height, 0.0f, 1.0f };
        VkRect2D scissor = { { 0, 0 }, g_swap.extent };
        cmdSetViewport(cb, 0, 1, &viewport);
        cmdSetScissor(cb, 0, 1, &scissor);
        cmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, g_kb_pipeline);
        /* No vertex/instance buffer: one push-constant update + one
         * 6-vertex draw per quad. See the note above create_keyboard_pipeline
         * for why this avoids a mapped host-visible buffer on Android. */
        for (int i = 0; i < kb.num_quads; i++) {
            cmdPushConstants(cb, g_kb_pipeline_layout, VK_SHADER_STAGE_VERTEX_BIT,
                              0, sizeof(KBCQuad), &kb.quads[i]);
            cmdDraw(cb, 6, 1, 0, 0);
        }

        cmdEndRp(cb);
        endCb(cb);

        VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO };
        si.waitSemaphoreCount = 1;
        si.pWaitSemaphores = &g_sem_acquire;
        si.pWaitDstStageMask = &wait_stage;
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cb;
        si.signalSemaphoreCount = 1;
        si.pSignalSemaphores = &g_sem_render;
        resetFences(g_device, 1, &g_fence);
        queueSubmit(g_queue, 1, &si, g_fence);

        VkPresentInfoKHR pi = { .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR };
        pi.waitSemaphoreCount = 1;
        pi.pWaitSemaphores = &g_sem_render;
        pi.swapchainCount = 1;
        pi.pSwapchains = &g_swap.handle;
        pi.pImageIndices = &image_index;
        VkResult pres = queuePresent(g_queue, &pi);
        if (pres == VK_ERROR_SURFACE_LOST_KHR) {
            surface_valid = false;
            need_surface_recreate = true;
        } else if (pres == VK_ERROR_OUT_OF_DATE_KHR || pres == VK_SUBOPTIMAL_KHR) {
            destroy_swapchain();
            if (!create_swapchain(window)) {
                surface_valid = false;
                need_surface_recreate = true;
            }
        } else if (pres != VK_SUCCESS) {
            LOGE("vkQueuePresentKHR failed: %d", (int)pres);
        }

        frame++;
        if (frame % 60 == 0) {
            LOGI("frame %llu rendered", (unsigned long long)frame);
        }
    }

    LOGI("exiting main loop, frame=%llu", (unsigned long long)frame);
    if (accel) SDL_CloseSensor(accel);
    waitFences(g_device, 1, &g_fence, VK_TRUE, UINT64_MAX);
    destroy_keyboard_pipeline();
    destroy_swapchain();
    if (g_surface) {
        PFN_vkDestroySurfaceKHR destroySurface = VK_FN(g_instance, vkDestroySurfaceKHR);
        destroySurface(g_instance, g_surface, NULL);
        g_surface = VK_NULL_HANDLE;
    }
    SDL_DestroyWindow(window);
    SDL_Quit();
    return 0;
}
