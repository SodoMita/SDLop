/*
  SDLop - Platform-agnostic headless GPU Vulkan offload.

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/

#include "sdlop_vk_offload_internal.h"
#ifdef SDLop_VIDEO_WAYLAND
#include "wayland/sdlop_wayland_internal.h"
#endif

SDLOP_VkOffloadState sdlop_vk_offload;

void SDLOP_track_gpu_instance(VkPhysicalDevice_ gpu, VkInstance_ instance)
{
    if (!gpu || !instance) {
        return;
    }
    for (TrackedPhysicalDevice *g = sdlop_vk_offload.gpus; g; g = g->next) {
        if (g->gpu == gpu) {
            g->instance = instance;
            return;
        }
    }
    TrackedPhysicalDevice *g = (TrackedPhysicalDevice *)calloc(1, sizeof(*g));
    if (g) {
        g->gpu = gpu;
        g->instance = instance;
        g->next = sdlop_vk_offload.gpus;
        sdlop_vk_offload.gpus = g;
    }
}

VkInstance_ SDLOP_resolve_instance_for_gpu(VkPhysicalDevice_ gpu)
{
    for (TrackedPhysicalDevice *g = sdlop_vk_offload.gpus; g; g = g->next) {
        if (g->gpu == gpu && g->instance) {
            return g->instance;
        }
    }
    return sdlop_vk_offload.instance;
}

void SDLOP_untrack_gpus_for_instance(VkInstance_ instance)
{
    TrackedPhysicalDevice **pp = &sdlop_vk_offload.gpus;
    while (*pp) {
        TrackedPhysicalDevice *g = *pp;
        if (g->instance == instance) {
            *pp = g->next;
            free(g);
        } else {
            pp = &g->next;
        }
    }
}

const char *const sdlop_vk_offload_extensions[] = {
    "VK_KHR_surface",
    "VK_EXT_headless_surface",
    NULL
};

/* ------------------------------------------------------------------ */
/* Policy & extension helpers                                          */
/* ------------------------------------------------------------------ */

SDLOP_VulkanOffloadPolicy SDLOP_VulkanOffload_GetPolicy(void)
{
    /* SDL_SetHint or the environment; the Vulkan options before the global one */
    static const char *const names[] = { SDLOP_HINT_VULKAN_OFFLOAD, SDLOP_HINT_VK_OFFLOAD, SDLOP_HINT_OFFLOAD, NULL };
    const char *v = SDLOP_HintFirst(names);
    if (!v || !*v || strcasecmp(v, "auto") == 0) {
        return SDLOP_VK_OFFLOAD_AUTO;
    }
    if (strcmp(v, "0") == 0 || strcasecmp(v, "off") == 0 ||
        strcasecmp(v, "false") == 0 || strcasecmp(v, "no") == 0) {
        return SDLOP_VK_OFFLOAD_NEVER;
    }
    if (strcmp(v, "1") == 0 || strcasecmp(v, "on") == 0 ||
        strcasecmp(v, "true") == 0 || strcasecmp(v, "yes") == 0 ||
        strcasecmp(v, "force") == 0) {
        return SDLOP_VK_OFFLOAD_FORCE;
    }
    return SDLOP_VK_OFFLOAD_AUTO;
}

static bool has_instance_extension(PFN_vkGetInstanceProcAddr_ gipa,
                                   const char *name)
{
    if (!gipa || !name) {
        return false;
    }
    PFN_vkEnumerateInstanceExtensionProperties_ p_enum =
        VK_CAST(PFN_vkEnumerateInstanceExtensionProperties_, gipa(NULL, "vkEnumerateInstanceExtensionProperties"));
    if (!p_enum) {
        return false;
    }
    uint32_t count = 0;
    if (p_enum(NULL, &count, NULL) != VK_SUCCESS || count == 0) {
        return false;
    }
    VkExtensionProperties_ *props = (VkExtensionProperties_ *)calloc(count, sizeof(*props));
    if (!props) {
        return false;
    }
    bool found = false;
    if (p_enum(NULL, &count, props) == VK_SUCCESS) {
        for (uint32_t i = 0; i < count; i++) {
            if (strcmp(props[i].extensionName, name) == 0) {
                found = true;
                break;
            }
        }
    }
    free(props);
    return found;
}

static bool has_device_extension(PFN_vkGetInstanceProcAddr_ gipa,
                                 VkInstance_ instance, VkPhysicalDevice_ gpu,
                                 const char *name)
{
    if (!gipa || !instance || !gpu || !name) {
        return false;
    }
    PFN_vkEnumerateDeviceExtensionProperties_ p_enum =
        VK_CAST(PFN_vkEnumerateDeviceExtensionProperties_,
                gipa(instance, "vkEnumerateDeviceExtensionProperties"));
    if (!p_enum) {
        return false;
    }
    uint32_t count = 0;
    if (p_enum(gpu, NULL, &count, NULL) != VK_SUCCESS || count == 0) {
        return false;
    }
    VkExtensionProperties_ *props = (VkExtensionProperties_ *)calloc(count, sizeof(*props));
    if (!props) {
        return false;
    }
    bool found = false;
    if (p_enum(gpu, NULL, &count, props) == VK_SUCCESS) {
        for (uint32_t i = 0; i < count; i++) {
            if (strcmp(props[i].extensionName, name) == 0) {
                found = true;
                break;
            }
        }
    }
    free(props);
    return found;
}

static uint32_t query_gpu_vendor(PFN_vkGetInstanceProcAddr_ gipa,
                                 VkInstance_ instance, VkPhysicalDevice_ gpu)
{
    PFN_vkGetPhysicalDeviceProperties_ p_props =
        VK_CAST(PFN_vkGetPhysicalDeviceProperties_, gipa(instance, "vkGetPhysicalDeviceProperties"));
    if (!p_props) {
        return 0;
    }
    VkPhysicalDevicePropertiesBuf_ buf;
    memset(&buf, 0, sizeof(buf));
    p_props(gpu, &buf);
    uint32_t vendor = 0;
    memcpy(&vendor, buf.bytes + 8, sizeof(vendor));
    return vendor;
}

/* Proper native KMS WSI capability probe. Merely seeing a VkDisplayKHR is not
 * enough: the ICD must also expose a mode and a plane that can drive it, swapchain
 * support on the device, and a surface that reports formats and present modes.
 * This deliberately stops short of creating a swapchain/presenting, because a
 * broken driver can hang the machine at that point. */
static bool native_kms_wsi_supported(PFN_vkGetInstanceProcAddr_ gipa,
                                     VkInstance_ instance, VkPhysicalDevice_ gpu)
{
    if (!has_device_extension(gipa, instance, gpu, "VK_KHR_swapchain")) {
        return false;
    }

    PFN_vkGetPhysicalDeviceQueueFamilyProperties_ p_queues =
        VK_CAST(PFN_vkGetPhysicalDeviceQueueFamilyProperties_,
                gipa(instance, "vkGetPhysicalDeviceQueueFamilyProperties"));
    PFN_vkGetPhysicalDeviceDisplayPropertiesKHR_ p_displays =
        VK_CAST(PFN_vkGetPhysicalDeviceDisplayPropertiesKHR_,
                gipa(instance, "vkGetPhysicalDeviceDisplayPropertiesKHR"));
    PFN_vkGetDisplayModePropertiesKHR_ p_modes =
        VK_CAST(PFN_vkGetDisplayModePropertiesKHR_,
                gipa(instance, "vkGetDisplayModePropertiesKHR"));
    PFN_vkGetPhysicalDeviceDisplayPlanePropertiesKHR_ p_planes =
        VK_CAST(PFN_vkGetPhysicalDeviceDisplayPlanePropertiesKHR_,
                gipa(instance, "vkGetPhysicalDeviceDisplayPlanePropertiesKHR"));
    PFN_vkGetDisplayPlaneSupportedDisplaysKHR_ p_plane_displays =
        VK_CAST(PFN_vkGetDisplayPlaneSupportedDisplaysKHR_,
                gipa(instance, "vkGetDisplayPlaneSupportedDisplaysKHR"));
    PFN_vkGetDisplayPlaneCapabilitiesKHR_ p_plane_caps =
        VK_CAST(PFN_vkGetDisplayPlaneCapabilitiesKHR_,
                gipa(instance, "vkGetDisplayPlaneCapabilitiesKHR"));
    PFN_vkCreateDisplayPlaneSurfaceKHR_ p_create_surface =
        VK_CAST(PFN_vkCreateDisplayPlaneSurfaceKHR_,
                gipa(instance, "vkCreateDisplayPlaneSurfaceKHR"));
    PFN_vkDestroySurfaceKHR_ p_destroy_surface =
        VK_CAST(PFN_vkDestroySurfaceKHR_, gipa(instance, "vkDestroySurfaceKHR"));
    PFN_vkGetPhysicalDeviceSurfaceSupportKHR_ p_surface_support =
        VK_CAST(PFN_vkGetPhysicalDeviceSurfaceSupportKHR_,
                gipa(instance, "vkGetPhysicalDeviceSurfaceSupportKHR"));
    PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR_ p_surface_caps =
        VK_CAST(PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR_,
                gipa(instance, "vkGetPhysicalDeviceSurfaceCapabilitiesKHR"));
    PFN_vkGetPhysicalDeviceSurfaceFormatsKHR_ p_surface_formats =
        VK_CAST(PFN_vkGetPhysicalDeviceSurfaceFormatsKHR_,
                gipa(instance, "vkGetPhysicalDeviceSurfaceFormatsKHR"));
    PFN_vkGetPhysicalDeviceSurfacePresentModesKHR_ p_surface_modes =
        VK_CAST(PFN_vkGetPhysicalDeviceSurfacePresentModesKHR_,
                gipa(instance, "vkGetPhysicalDeviceSurfacePresentModesKHR"));

    if (!p_queues || !p_displays || !p_modes || !p_planes || !p_plane_displays ||
        !p_plane_caps || !p_create_surface || !p_destroy_surface ||
        !p_surface_support || !p_surface_caps || !p_surface_formats ||
        !p_surface_modes) {
        return false;
    }

    uint32_t queue_count = 0;
    p_queues(gpu, &queue_count, NULL);
    uint32_t graphics_queue = UINT32_MAX;
    if (queue_count) {
        VkQueueFamilyProperties_ *queues =
            (VkQueueFamilyProperties_ *)calloc(queue_count, sizeof(*queues));
        if (!queues) {
            return false;
        }
        p_queues(gpu, &queue_count, queues);
        for (uint32_t i = 0; i < queue_count; i++) {
            if (queues[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
                graphics_queue = i;
                break;
            }
        }
        free(queues);
    }
    if (graphics_queue == UINT32_MAX) {
        return false;
    }

    bool ok = false;
    uint32_t display_count = 0;
    VkDisplayPropertiesKHR_ *displays = NULL;
    VkDisplayModePropertiesKHR_ *modes = NULL;
    VkDisplayPlanePropertiesKHR_ *planes = NULL;
    VkDisplayKHR_ *plane_displays = NULL;

    if (p_displays(gpu, &display_count, NULL) != VK_SUCCESS || display_count == 0) {
        return false;
    }
    displays = (VkDisplayPropertiesKHR_ *)calloc(display_count, sizeof(*displays));
    if (!displays) {
        goto clean;
    }
    if (p_displays(gpu, &display_count, displays) != VK_SUCCESS) {
        goto clean;
    }

    for (uint32_t d = 0; d < display_count && !ok; d++) {
        uint32_t mode_count = 0;
        if (p_modes(gpu, displays[d].display, &mode_count, NULL) != VK_SUCCESS ||
            mode_count == 0) {
            continue;
        }
        free(modes);
        modes = (VkDisplayModePropertiesKHR_ *)calloc(mode_count, sizeof(*modes));
        if (!modes) {
            goto clean;
        }
        if (p_modes(gpu, displays[d].display, &mode_count, modes) != VK_SUCCESS) {
            continue;
        }

        uint32_t plane_count = 0;
        if (p_planes(gpu, &plane_count, NULL) != VK_SUCCESS || plane_count == 0) {
            continue;
        }
        free(planes);
        planes = (VkDisplayPlanePropertiesKHR_ *)calloc(plane_count, sizeof(*planes));
        if (!planes) {
            goto clean;
        }
        if (p_planes(gpu, &plane_count, planes) != VK_SUCCESS) {
            continue;
        }

        for (uint32_t m = 0; m < mode_count && !ok; m++) {
            for (uint32_t p = 0; p < plane_count && !ok; p++) {
                if (planes[p].currentDisplay != displays[d].display &&
                    planes[p].currentDisplay != 0) {
                    continue;
                }

                uint32_t supported_count = 0;
                if (p_plane_displays(gpu, p, &supported_count, NULL) != VK_SUCCESS ||
                    supported_count == 0) {
                    continue;
                }
                free(plane_displays);
                plane_displays = (VkDisplayKHR_ *)calloc(supported_count, sizeof(*plane_displays));
                if (!plane_displays) {
                    goto clean;
                }
                if (p_plane_displays(gpu, p, &supported_count, plane_displays) != VK_SUCCESS) {
                    continue;
                }
                bool display_supported = false;
                for (uint32_t s = 0; s < supported_count; s++) {
                    if (plane_displays[s] == displays[d].display) {
                        display_supported = true;
                        break;
                    }
                }
                if (!display_supported) {
                    continue;
                }

                VkDisplayPlaneCapabilitiesKHR_ caps;
                memset(&caps, 0, sizeof(caps));
                if (p_plane_caps(gpu, modes[m].displayMode, p, &caps) != VK_SUCCESS ||
                    !(caps.supportedAlpha & VK_DISPLAY_PLANE_ALPHA_OPAQUE_BIT_KHR)) {
                    continue;
                }

                VkExtent2D_ extent = modes[m].parameters.visibleRegion;
                if (caps.maxSrcExtent.width && extent.width > caps.maxSrcExtent.width) extent.width = caps.maxSrcExtent.width;
                if (caps.maxSrcExtent.height && extent.height > caps.maxSrcExtent.height) extent.height = caps.maxSrcExtent.height;
                if (extent.width == 0 || extent.height == 0 ||
                    extent.width < caps.minSrcExtent.width ||
                    extent.height < caps.minSrcExtent.height) {
                    continue;
                }

                VkDisplaySurfaceCreateInfoKHR_ sci;
                memset(&sci, 0, sizeof(sci));
                sci.sType = VK_STRUCTURE_TYPE_DISPLAY_SURFACE_CREATE_INFO_KHR;
                sci.displayMode = modes[m].displayMode;
                sci.planeIndex = p;
                sci.planeStackIndex = 0;
                sci.transform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
                sci.globalAlpha = 1.0f;
                sci.alphaMode = VK_DISPLAY_PLANE_ALPHA_OPAQUE_BIT_KHR;
                sci.imageExtent = extent;

                VkSurfaceKHR_ surface = 0;
                if (p_create_surface(instance, &sci, NULL, &surface) != VK_SUCCESS || !surface) {
                    continue;
                }

                VkBool32_ supported = VK_FALSE;
                uint32_t format_count = 0, present_count = 0;
                VkSurfaceCapabilitiesKHR_ surface_caps;
                memset(&surface_caps, 0, sizeof(surface_caps));
                if (p_surface_support(gpu, graphics_queue, surface, &supported) == VK_SUCCESS &&
                    supported &&
                    p_surface_caps(gpu, surface, &surface_caps) == VK_SUCCESS &&
                    p_surface_formats(gpu, surface, &format_count, NULL) == VK_SUCCESS &&
                    format_count > 0 &&
                    p_surface_modes(gpu, surface, &present_count, NULL) == VK_SUCCESS &&
                    present_count > 0) {
                    ok = true;
                }
                p_destroy_surface(instance, surface, NULL);
            }
        }
    }

clean:
    free(plane_displays);
    free(planes);
    free(modes);
    free(displays);
    return ok;
}

bool SDLOP_is_hardware_device_type(uint32_t device_type)
{
    return device_type == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ||
           device_type == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ||
           device_type == VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU;
}

uint32_t SDLOP_query_gpu_device_type(PFN_vkGetInstanceProcAddr_ gipa,
                                      VkInstance_ instance,
                                      VkPhysicalDevice_ gpu)
{
    PFN_vkGetPhysicalDeviceProperties_ p_props =
        VK_CAST(PFN_vkGetPhysicalDeviceProperties_, gipa(instance, "vkGetPhysicalDeviceProperties"));
    if (!p_props) {
        return VK_PHYSICAL_DEVICE_TYPE_OTHER;
    }
    VkPhysicalDevicePropertiesBuf_ buf;
    memset(&buf, 0, sizeof(buf));
    p_props(gpu, &buf);
    uint32_t api_version = 0, device_type = 0;
    memcpy(&api_version, buf.bytes + 0, sizeof(api_version));
    memcpy(&device_type, buf.bytes + 16, sizeof(device_type));
    if (api_version < VK_API_VERSION_1_0) {
        return VK_PHYSICAL_DEVICE_TYPE_OTHER;
    }
    return device_type;
}

/* VkPhysicalDeviceProperties: deviceName is char[256] at offset 20, after
 * apiVersion, driverVersion, vendorID, deviceID and deviceType. */
const char *SDLOP_query_gpu_name(PFN_vkGetInstanceProcAddr_ gipa,
                                  VkInstance_ instance,
                                  VkPhysicalDevice_ gpu,
                                  char *scratch, size_t scratch_len)
{
    PFN_vkGetPhysicalDeviceProperties_ p_props =
        VK_CAST(PFN_vkGetPhysicalDeviceProperties_, gipa(instance, "vkGetPhysicalDeviceProperties"));
    if (!p_props || !scratch || scratch_len == 0) {
        return NULL;
    }
    VkPhysicalDevicePropertiesBuf_ buf;
    memset(&buf, 0, sizeof(buf));
    p_props(gpu, &buf);
    const char *name = (const char *)(buf.bytes + 20);
    const size_t n = strnlen(name, 255);
    if (n == 0) {
        return NULL;
    }
    const size_t copy = n < scratch_len - 1 ? n : scratch_len - 1;
    memcpy(scratch, name, copy);
    scratch[copy] = '\0';
    return scratch;
}

/* Fetch the physical-device list into caller-supplied storage, going through
 * the real vkEnumeratePhysicalDevices array path only. Returns false when the
 * list does not fit or the enumeration fails. */
bool SDLOP_resolve_device_list(VkInstance_ instance,
                                VkPhysicalDevice_ *devs, char (*names)[160],
                                uint32_t *count_io)
{
    if (!devs || !names || !count_io || *count_io == 0) {
        return false;
    }
    PFN_vkEnumeratePhysicalDevices_ p_real =
        VK_CAST(PFN_vkEnumeratePhysicalDevices_, sdlop_vk_offload.real_gipa(instance, "vkEnumeratePhysicalDevices"));
    if (!p_real) {
        return false;
    }
    const uint32_t cap = *count_io;
    uint32_t n = cap;
    if (p_real(instance, &n, devs) != VK_SUCCESS || n != cap) {
        return false;
    }
    for (uint32_t i = 0; i < n; i++) {
        const char *name = SDLOP_query_gpu_name(sdlop_vk_offload.real_gipa, instance, devs[i],
                                          names[i], sizeof(names[i]));
        if (!name) {
            names[i][0] = '\0';
        }
    }
    *count_io = n;
    return true;
}

static void probe_vulkan_devices(PFN_vkGetInstanceProcAddr_ gipa,
                                 bool check_native_wsi,
                                 bool *has_hw_gpu_out,
                                 bool *native_wsi_ok_out)
{
    *has_hw_gpu_out = false;
    *native_wsi_ok_out = false;

    PFN_vkCreateInstance_ p_create = VK_CAST(PFN_vkCreateInstance_, gipa(NULL, "vkCreateInstance"));
    if (!p_create) {
        return;
    }

    const char *exts[2] = { "VK_KHR_surface", "VK_KHR_display" };
    uint32_t ext_count = 0;
    if (check_native_wsi &&
        has_instance_extension(gipa, "VK_KHR_surface") &&
        has_instance_extension(gipa, "VK_KHR_display")) {
        ext_count = 2;
    }

    VkApplicationInfo_ app;
    memset(&app, 0, sizeof(app));
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.pApplicationName = "SDLop-probe";
    app.apiVersion = VK_API_VERSION_1_0;

    VkInstanceCreateInfo_ ici;
    memset(&ici, 0, sizeof(ici));
    ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ici.pApplicationInfo = &app;
    ici.enabledExtensionCount = ext_count;
    ici.ppEnabledExtensionNames = ext_count ? exts : NULL;

    VkInstance_ inst = NULL;
    if (p_create(&ici, NULL, &inst) != VK_SUCCESS || !inst) {
        if (ext_count > 0) {
            ici.enabledExtensionCount = 0;
            ici.ppEnabledExtensionNames = NULL;
            if (p_create(&ici, NULL, &inst) != VK_SUCCESS || !inst) {
                return;
            }
            ext_count = 0;
        } else {
            return;
        }
    }

    PFN_vkEnumeratePhysicalDevices_ p_enum =
        VK_CAST(PFN_vkEnumeratePhysicalDevices_, gipa(inst, "vkEnumeratePhysicalDevices"));

    if (p_enum) {
        uint32_t count = 0;
        if (p_enum(inst, &count, NULL) == VK_SUCCESS && count > 0) {
            VkPhysicalDevice_ *gpus = (VkPhysicalDevice_ *)calloc(count, sizeof(*gpus));
            if (gpus && p_enum(inst, &count, gpus) == VK_SUCCESS) {
                for (uint32_t i = 0; i < count; i++) {
                    uint32_t dtype = SDLOP_query_gpu_device_type(gipa, inst, gpus[i]);
                    if (!SDLOP_is_hardware_device_type(dtype)) {
                        continue;
                    }
                    *has_hw_gpu_out = true;

                    /* NVIDIA's proprietary VK_KHR_display implementation
                     * reports full display/plane support but hangs under real
                     * swapchain use on the 470 driver. Keep auto policy on the
                     * safe offload path for it; --native / offload=0 opts in. */
                    if (query_gpu_vendor(gipa, inst, gpus[i]) == VK_VENDOR_ID_NVIDIA) {
                        continue;
                    }
                    if (native_kms_wsi_supported(gipa, inst, gpus[i])) {
                        *native_wsi_ok_out = true;
                    }
                }
            }
            free(gpus);
        }
    }

    PFN_vkDestroyInstance_ p_destroy =
        VK_CAST(PFN_vkDestroyInstance_, gipa(inst, "vkDestroyInstance"));
    if (p_destroy) {
        p_destroy(inst, NULL);
    }
}

bool SDLOP_VulkanOffload_ShouldUseOffload(SDL_FunctionPointer real_gipa)
{
    if (real_gipa) {
        sdlop_vk_offload.real_gipa = (PFN_vkGetInstanceProcAddr_)real_gipa;
    }
    PFN_vkGetInstanceProcAddr_ gipa = sdlop_vk_offload.real_gipa;
    SDLOP_VulkanOffloadPolicy policy = SDLOP_VulkanOffload_GetPolicy();

    if (sdlop_vk_offload.probed &&
        sdlop_vk_offload.cached_policy == policy &&
        sdlop_vk_offload.cached_video == sdlop.video) {
        sdlop_vk_offload.active = sdlop_vk_offload.cached_decision;
        return sdlop_vk_offload.cached_decision;
    }

    sdlop_vk_offload.probed = true;
    sdlop_vk_offload.cached_policy = policy;
    sdlop_vk_offload.cached_video = sdlop.video;
    sdlop_vk_offload.cached_decision = false;

    if (!gipa || policy == SDLOP_VK_OFFLOAD_NEVER) {
        sdlop_vk_offload.active = false;
        return false;
    }

    if (!has_instance_extension(gipa, "VK_KHR_surface") ||
        !has_instance_extension(gipa, "VK_EXT_headless_surface")) {
        sdlop_vk_offload.active = false;
        return false;
    }

    if (policy == SDLOP_VK_OFFLOAD_FORCE) {
        sdlop_vk_offload.cached_decision = true;
        sdlop_vk_offload.active = true;
        return true;
    }

    /* SDLOP_VK_OFFLOAD_AUTO */
    const char *drv = sdlop.video ? sdlop.video->name : "";
    bool is_kmsdrm = (strcmp(drv, "kmsdrm") == 0);
    bool is_wayland = (strcmp(drv, "wayland") == 0);

    if (sdlop.video && sdlop.video->Vulkan_CreateSurface && !is_kmsdrm && !is_wayland) {
        /* Custom/future driver with native Vulkan WSI: prefer native WSI. */
        sdlop_vk_offload.active = false;
        return false;
    }

    bool has_hw_gpu = false;
    bool native_wsi_ok = false;
    probe_vulkan_devices(gipa, is_kmsdrm, &has_hw_gpu, &native_wsi_ok);

    bool decision = false;
    if (!sdlop.video || !sdlop.video->Vulkan_CreateSurface) {
        /* Driver without native Vulkan WSI (e.g. dummy, framebuffer-only drivers). */
        decision = has_hw_gpu;
    } else if (is_wayland) {
#ifdef SDLop_VIDEO_WAYLAND
        decision = has_hw_gpu && !SDLOP_Wayland_CompositorHasHardwareBuffers();
#else
        decision = has_hw_gpu;
#endif
    } else if (is_kmsdrm) {
        /* Prefer native KMS WSI only when the full display/plane/surface probe
         * succeeded; otherwise use the headless/shm offload path. The probe
         * result already accounts for usable GPUs, so this also avoids picking
         * a native path on CPU-only ICDs with no KMS displays. */
        decision = !native_wsi_ok;
    }

    sdlop_vk_offload.cached_decision = decision;
    sdlop_vk_offload.active = decision;
    return decision;
}

bool SDLOP_VulkanOffload_IsActive(void)
{
    return sdlop_vk_offload.active;
}

char const *const *SDLOP_VulkanOffload_GetInstanceExtensions(Uint32 *count)
{
    if (count) {
        *count = 2;
    }
    return sdlop_vk_offload_extensions;
}

/* ------------------------------------------------------------------ */
/* Tracking helpers                                                    */
/* ------------------------------------------------------------------ */

TrackedSurface *SDLOP_find_surface(VkSurfaceKHR_ s)
{
    for (TrackedSurface *ts = sdlop_vk_offload.surfaces; ts; ts = ts->next) {
        if (ts->surface == s) {
            return ts;
        }
    }
    return NULL;
}

TrackedDevice *SDLOP_find_device(VkDevice_ d)
{
    for (TrackedDevice *td = sdlop_vk_offload.devices; td; td = td->next) {
        if (td->device == d) {
            return td;
        }
    }
    return NULL;
}

TrackedSwapchain *SDLOP_find_swapchain(VkSwapchainKHR_ sc)
{
    for (TrackedSwapchain *ts = sdlop_vk_offload.swapchains; ts; ts = ts->next) {
        if (ts->swapchain == sc) {
            return ts;
        }
    }
    return NULL;
}

void SDLOP_track_device_queue(TrackedDevice *td, VkQueue_ queue, uint32_t family)
{
    if (!td || !queue) {
        return;
    }
    for (TrackedQueue *tq = td->queues; tq; tq = tq->next) {
        if (tq->queue == queue) {
            tq->family = family;
            return;
        }
    }
    TrackedQueue *tq = (TrackedQueue *)calloc(1, sizeof(*tq));
    if (tq) {
        tq->queue = queue;
        tq->family = family;
        tq->next = td->queues;
        td->queues = tq;
    }
}

bool SDLOP_find_device_queue_family(TrackedDevice *td, VkQueue_ queue, uint32_t *family_out)
{
    if (!td || !queue) {
        return false;
    }
    for (TrackedQueue *tq = td->queues; tq; tq = tq->next) {
        if (tq->queue == queue) {
            if (family_out) {
                *family_out = tq->family;
            }
            return true;
        }
    }
    return false;
}

bool SDLOP_is_transfer_capable_flags(uint32_t qflags)
{
    return (qflags & (VK_QUEUE_TRANSFER_BIT | VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) != 0;
}

bool SDLOP_ensure_readback_sems(TrackedSwapchain *sc)
{
    TrackedDevice *dev = sc->dev;
    uint32_t n = sc->image_count;
    if (!dev || !dev->p_create_sem || !dev->p_destroy_sem || n == 0) {
        return false;
    }
    if (sc->readback_sems && sc->readback_sem_count == n) {
        return true;
    }
    /* The image count is fixed for a swapchain; this only guards against a
     * late vkGetSwapchainImagesKHR reporting a different count. */
    if (sc->readback_sems) {
        for (uint32_t i = 0; i < sc->readback_sem_count; i++) {
            if (sc->readback_sems[i]) {
                dev->p_destroy_sem(dev->device, sc->readback_sems[i], NULL);
            }
        }
        free(sc->readback_sems);
        sc->readback_sems = NULL;
        sc->readback_sem_count = 0;
    }
    sc->readback_sems = (VkSemaphore_ *)calloc(n, sizeof(VkSemaphore_));
    if (!sc->readback_sems) {
        return false;
    }
    VkSemaphoreCreateInfo_ sci;
    memset(&sci, 0, sizeof(sci));
    sci.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    sc->readback_sem_count = n;
    for (uint32_t i = 0; i < n; i++) {
        if (dev->p_create_sem(dev->device, &sci, NULL, &sc->readback_sems[i]) != VK_SUCCESS ||
            !sc->readback_sems[i]) {
            for (uint32_t j = 0; j < i; j++) {
                if (sc->readback_sems[j]) {
                    dev->p_destroy_sem(dev->device, sc->readback_sems[j], NULL);
                }
            }
            free(sc->readback_sems);
            sc->readback_sems = NULL;
            sc->readback_sem_count = 0;
            return false;
        }
    }
    return true;
}

void SDLOP_destroy_swapchain_staging(TrackedSwapchain *ts)
{
    if (!ts || !ts->dev) {
        return;
    }
    TrackedDevice *dev = ts->dev;
    if (ts->staging_mapped && dev->p_unmap_mem && ts->staging_mem) {
        dev->p_unmap_mem(dev->device, ts->staging_mem);
        ts->staging_mapped = NULL;
    }
    if (ts->readback_sems && dev->p_destroy_sem) {
        for (uint32_t i = 0; i < ts->readback_sem_count; i++) {
            if (ts->readback_sems[i]) {
                dev->p_destroy_sem(dev->device, ts->readback_sems[i], NULL);
            }
        }
        free(ts->readback_sems);
        ts->readback_sems = NULL;
        ts->readback_sem_count = 0;
    }
    if (ts->qfot_rel_sem && dev->p_destroy_sem) {
        dev->p_destroy_sem(dev->device, ts->qfot_rel_sem, NULL);
        ts->qfot_rel_sem = 0;
    }
    if (ts->qfot_acq_sem && dev->p_destroy_sem) {
        dev->p_destroy_sem(dev->device, ts->qfot_acq_sem, NULL);
        ts->qfot_acq_sem = 0;
    }
    if (ts->fence && dev->p_destroy_fence) {
        dev->p_destroy_fence(dev->device, ts->fence, NULL);
        ts->fence = 0;
    }
    if (ts->pres_cmd_pool && dev->p_destroy_cmd_pool) {
        dev->p_destroy_cmd_pool(dev->device, ts->pres_cmd_pool, NULL);
        ts->pres_cmd_pool = 0;
        ts->pres_rel_cb = NULL;
        ts->pres_acq_cb = NULL;
    }
    if (ts->cmd_pool && dev->p_destroy_cmd_pool) {
        dev->p_destroy_cmd_pool(dev->device, ts->cmd_pool, NULL);
        ts->cmd_pool = 0;
        ts->cmd_buf = NULL;
    }
    if (ts->staging_buf && dev->p_destroy_buffer) {
        dev->p_destroy_buffer(dev->device, ts->staging_buf, NULL);
        ts->staging_buf = 0;
    }
    if (ts->staging_mem && dev->p_free_mem) {
        dev->p_free_mem(dev->device, ts->staging_mem, NULL);
        ts->staging_mem = 0;
    }
    ts->staging_size = 0;
    ts->staging_init = false;
}

void SDLOP_free_tracked_swapchain(TrackedSwapchain *ts)
{
    if (!ts) {
        return;
    }
    SDLOP_destroy_swapchain_staging(ts);
    if (ts->emulated && ts->dev) {
        TrackedDevice *dev = ts->dev;
        for (uint32_t i = 0; i < ts->image_count; i++) {
            if (ts->images && ts->images[i] && dev->p_destroy_image) {
                dev->p_destroy_image(dev->device, ts->images[i], NULL);
            }
            if (ts->image_mem && ts->image_mem[i] && dev->p_free_mem) {
                dev->p_free_mem(dev->device, ts->image_mem[i], NULL);
            }
        }
        free(ts->image_mem);
        ts->image_mem = NULL;
    }
    free(ts->images);
    free(ts);
}

bool SDLOP_VulkanOffload_CreateSurface(SDL_FunctionPointer real_gipa,
                                       SDL_Window *window,
                                       void *instance,
                                       const void *allocator,
                                       Uint64 *surface)
{
    if (!window || !instance || !surface) {
        return SDL_SetError("Invalid arguments for Vulkan headless surface");
    }
    if (real_gipa) {
        sdlop_vk_offload.real_gipa = (PFN_vkGetInstanceProcAddr_)real_gipa;
    }
    PFN_vkGetInstanceProcAddr_ gipa = sdlop_vk_offload.real_gipa;
    if (!gipa) {
        return SDL_SetError("Vulkan loader not loaded");
    }

    PFN_vkCreateHeadlessSurfaceEXT_ p_create =
        VK_CAST(PFN_vkCreateHeadlessSurfaceEXT_, gipa((VkInstance_)instance, "vkCreateHeadlessSurfaceEXT"));
    if (!p_create) {
        return SDL_SetError("vkCreateHeadlessSurfaceEXT not available (missing VK_EXT_headless_surface?)");
    }

    VkHeadlessSurfaceCreateInfoEXT_ ci;
    memset(&ci, 0, sizeof(ci));
    ci.sType = VK_STRUCTURE_TYPE_HEADLESS_SURFACE_CREATE_INFO_EXT;

    VkSurfaceKHR_ s = 0;
    VkResult_ res = p_create((VkInstance_)instance, &ci, allocator, &s);
    if (res != VK_SUCCESS || !s) {
        return SDL_SetError("vkCreateHeadlessSurfaceEXT failed: %d", (int)res);
    }

    TrackedSurface *ts = (TrackedSurface *)calloc(1, sizeof(*ts));
    if (ts) {
        ts->surface = s;
        ts->instance = (VkInstance_)instance;
        ts->window = window;
        ts->next = sdlop_vk_offload.surfaces;
        sdlop_vk_offload.surfaces = ts;
    }

    sdlop_vk_offload.active = true;
    sdlop_vk_offload.instance = (VkInstance_)instance;
    *surface = (Uint64)s;
    SDL_LogInfo(SDL_LOG_CATEGORY_VIDEO,
                "SDLop: Vulkan offload active on %s via VK_EXT_headless_surface",
                sdlop.video ? sdlop.video->name : "?");
    return true;
}

void SDLOP_VulkanOffload_NotifyDestroySurface(Uint64 surface)
{
    TrackedSurface **pp = &sdlop_vk_offload.surfaces;
    while (*pp) {
        TrackedSurface *ts = *pp;
        if (ts->surface == (VkSurfaceKHR_)surface) {
            *pp = ts->next;
            free(ts);
            return;
        }
        pp = &ts->next;
    }
}

void SDLOP_VulkanOffload_NotifyWindowDestroyed(SDL_Window *window)
{
    if (!window) {
        return;
    }
    for (TrackedSurface *ts = sdlop_vk_offload.surfaces; ts; ts = ts->next) {
        if (ts->window == window) {
            ts->window = NULL;
        }
    }
    for (TrackedSwapchain *sc = sdlop_vk_offload.swapchains; sc; sc = sc->next) {
        if (sc->window == window) {
            sc->window = NULL;
        }
    }
}
