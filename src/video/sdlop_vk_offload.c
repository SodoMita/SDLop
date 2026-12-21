/*
  SDLop - Platform-agnostic headless GPU Vulkan offload.

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/

#include "sdlop_vk_offload_internal.h"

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

bool is_hardware_device_type(uint32_t device_type)
{
    return device_type == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ||
           device_type == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ||
           device_type == VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU;
}

uint32_t query_gpu_device_type(PFN_vkGetInstanceProcAddr_ gipa,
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
const char *query_gpu_name(PFN_vkGetInstanceProcAddr_ gipa,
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
bool resolve_device_list(VkInstance_ instance,
                                VkPhysicalDevice_ *devs, char (*names)[160],
                                uint32_t *count_io)
{
    if (!devs || !names || !count_io || *count_io == 0) {
        return false;
    }
    PFN_vkEnumeratePhysicalDevices_ p_real =
        VK_CAST(PFN_vkEnumeratePhysicalDevices_, vk_offload.real_gipa(instance, "vkEnumeratePhysicalDevices"));
    if (!p_real) {
        return false;
    }
    const uint32_t cap = *count_io;
    uint32_t n = cap;
    if (p_real(instance, &n, devs) != VK_SUCCESS || n != cap) {
        return false;
    }
    for (uint32_t i = 0; i < n; i++) {
        const char *name = query_gpu_name(vk_offload.real_gipa, instance, devs[i],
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
                    uint32_t dtype = query_gpu_device_type(gipa, inst, gpus[i]);
                    if (!is_hardware_device_type(dtype)) {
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
        vk_offload.real_gipa = (PFN_vkGetInstanceProcAddr_)real_gipa;
    }
    PFN_vkGetInstanceProcAddr_ gipa = vk_offload.real_gipa;
    SDLOP_VulkanOffloadPolicy policy = SDLOP_VulkanOffload_GetPolicy();

    if (vk_offload.probed &&
        vk_offload.cached_policy == policy &&
        vk_offload.cached_video == sdlop.video) {
        vk_offload.active = vk_offload.cached_decision;
        return vk_offload.cached_decision;
    }

    vk_offload.probed = true;
    vk_offload.cached_policy = policy;
    vk_offload.cached_video = sdlop.video;
    vk_offload.cached_decision = false;

    if (!gipa || policy == SDLOP_VK_OFFLOAD_NEVER) {
        vk_offload.active = false;
        return false;
    }

    if (!has_instance_extension(gipa, "VK_KHR_surface") ||
        !has_instance_extension(gipa, "VK_EXT_headless_surface")) {
        vk_offload.active = false;
        return false;
    }

    if (policy == SDLOP_VK_OFFLOAD_FORCE) {
        vk_offload.cached_decision = true;
        vk_offload.active = true;
        return true;
    }

    /* SDLOP_VK_OFFLOAD_AUTO */
    const char *drv = sdlop.video ? sdlop.video->name : "";
    bool is_kmsdrm = (strcmp(drv, "kmsdrm") == 0);
    bool is_wayland = (strcmp(drv, "wayland") == 0);

    if (sdlop.video && sdlop.video->Vulkan_CreateSurface && !is_kmsdrm && !is_wayland) {
        /* Custom/future driver with native Vulkan WSI: prefer native WSI. */
        vk_offload.active = false;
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

    vk_offload.cached_decision = decision;
    vk_offload.active = decision;
    return decision;
}

bool SDLOP_VulkanOffload_IsActive(void)
{
    return vk_offload.active;
}

char const *const *SDLOP_VulkanOffload_GetInstanceExtensions(Uint32 *count)
{
    if (count) {
        *count = 2;
    }
    return vk_offload_extensions;
}
