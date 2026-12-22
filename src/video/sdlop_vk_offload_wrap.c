/* SDLop - Platform-agnostic headless GPU Vulkan offload: wrapped Vulkan entry points. Zlib license, see LICENSE. */

#include "sdlop_vk_offload_internal.h"
#ifdef SDLop_VIDEO_WAYLAND
#include "wayland/sdlop_wayland_internal.h"
#endif
#if !defined(_MSC_VER) /* MSVC has no <strings.h>; the build force-includes sdlop_msvc_compat.h */
#include <strings.h>
#endif

/* ------------------------------------------------------------------ */
/* Wrapped Vulkan entry points                                         */
/* ------------------------------------------------------------------ */

static VkResult_ wrap_vkEnumeratePhysicalDevices(VkInstance_ instance,
                                                 uint32_t *pPhysicalDeviceCount,
                                                 VkPhysicalDevice_ *pPhysicalDevices)
{
    if (!sdlop_vk_offload.real_gipa) {
        return -1;
    }
    if (instance) {
        sdlop_vk_offload.instance = instance;
    }
    PFN_vkEnumeratePhysicalDevices_ p_real =
        VK_CAST(PFN_vkEnumeratePhysicalDevices_, sdlop_vk_offload.real_gipa(instance, "vkEnumeratePhysicalDevices"));
    if (!p_real) {
        return -1;
    }
    VkResult_ res = p_real(instance, pPhysicalDeviceCount, pPhysicalDevices);
    if (res != VK_SUCCESS || !pPhysicalDeviceCount || *pPhysicalDeviceCount == 0) {
        return res;
    }
    if (!pPhysicalDevices) {
        /* The count-only query of the standard two-call enumeration. Selection
         * cannot run here (there is no array to inspect yet), but a strict
         * selector that matches nothing has to make *this* call fail too: if
         * the count succeeds, an application never sees an error at all and
         * simply renders on whatever device the list ends up holding.
         *
         * The verdict comes from the real list, so resolve it once into a
         * stack buffer here and let the array call reuse it. An earlier version
         * queried the loader again with a NULL array from inside this call,
         * which pushes the ICD through a second count-only path; Mesa's loader
         * keeps an allocation there that is never freed before exit and
         * LeakSanitizer reports it against us (2 x 128 bytes in CI). Going
         * through the array path only costs one memcpy and keeps the loader's
         * own bookkeeping in the shape it expects. */
        if (SDLOP_GPU_HasSelection(SDLOP_GPU_API_VULKAN) && SDLOP_GPU_SelectionIsStrict()) {
            if (*pPhysicalDeviceCount <= 32) {
                SDLOP_GPUDeviceInfo stack_info[32];
                char stack_names[32][160];
                VkPhysicalDevice_ stack_devs[32];
                const uint32_t cap = *pPhysicalDeviceCount;
                uint32_t cn = cap;
                if (SDLOP_resolve_device_list(instance, stack_devs, stack_names, &cn) &&
                    cn == cap) {
                    for (uint32_t i = 0; i < cn; i++) {
                        stack_info[i].name = stack_names[i];
                        stack_info[i].is_software =
                            !SDLOP_is_hardware_device_type(SDLOP_query_gpu_device_type(sdlop_vk_offload.real_gipa, instance, stack_devs[i]));
                        stack_info[i].handle = (void *)stack_devs[i];
                    }
                    int dummy = -1;
                    if (SDLOP_GPU_PickDevice(SDLOP_GPU_API_VULKAN, stack_info, (int)cn, &dummy) ==
                        SDLOP_GPU_PICK_NO_MATCH) {
                        return VK_ERROR_INITIALIZATION_FAILED;
                    }
                }
            }
        }
        return res;
    }
    for (uint32_t i = 0; i < *pPhysicalDeviceCount; i++) {
        SDLOP_track_gpu_instance(pPhysicalDevices[i], instance);
    }
    if (*pPhysicalDeviceCount == 0) {
        return res;
    }

    /* Stable-partition hardware GPUs ahead of software (CPU / lavapipe) devices
     * so callers picking physicalDevices[0] automatically get the hardware GPU. */
    uint32_t n = *pPhysicalDeviceCount;
    VkPhysicalDevice_ *sorted = (VkPhysicalDevice_ *)calloc(n, sizeof(*sorted));
    if (!sorted) {
        return res;
    }
    uint32_t out = 0;
    for (uint32_t i = 0; i < n; i++) {
        if (SDLOP_is_hardware_device_type(SDLOP_query_gpu_device_type(sdlop_vk_offload.real_gipa, instance, pPhysicalDevices[i]))) {
            sorted[out++] = pPhysicalDevices[i];
        }
    }
    for (uint32_t i = 0; i < n; i++) {
        if (!SDLOP_is_hardware_device_type(SDLOP_query_gpu_device_type(sdlop_vk_offload.real_gipa, instance, pPhysicalDevices[i]))) {
            sorted[out++] = pPhysicalDevices[i];
        }
    }
    memcpy(pPhysicalDevices, sorted, n * sizeof(*sorted));

    /* An explicit SDLOP_VULKAN_GPU / SDLOP_GPU selector moves the chosen
     * device to index 0 rather than filtering the list: applications enumerate
     * freely and may count devices, so the list must keep its size. Everything
     * downstream (including real_surface_supported, which the offload wrapper
     * uses to decide whether the ICD can present) then sees the requested GPU
     * as physicalDevices[0]. */
    if (SDLOP_GPU_HasSelection(SDLOP_GPU_API_VULKAN)) {
        SDLOP_GPUDeviceInfo *info = (SDLOP_GPUDeviceInfo *)calloc(n, sizeof(*info));
        char(*names)[160] = (char(*)[160])calloc(n, 160);
        if (info && names) {
            for (uint32_t i = 0; i < n; i++) {
                info[i].name = SDLOP_query_gpu_name(sdlop_vk_offload.real_gipa, instance, sorted[i],
                                              names[i], sizeof(names[i]));
                info[i].is_software =
                    !SDLOP_is_hardware_device_type(SDLOP_query_gpu_device_type(sdlop_vk_offload.real_gipa, instance, sorted[i]));
                info[i].handle = (void *)sorted[i];
            }
            int chosen = -1;
            const SDLOP_GPUPickResult pick = SDLOP_GPU_PickDevice(SDLOP_GPU_API_VULKAN, info, (int)n, &chosen);
            if (pick == SDLOP_GPU_PICK_NO_MATCH && SDLOP_GPU_SelectionIsStrict()) {
                /* The caller asked for a specific GPU and it is not here. Return
                 * a failure rather than a list the caller would read as "the
                 * GPUs I asked for are absent, so I will use the first one" --
                 * rendering on the wrong device silently is the thing this
                 * feature exists to prevent. SDL_GetError() names the selector
                 * and the devices that do exist. */
                free(names);
                free(info);
                free(sorted);
                memset(pPhysicalDevices, 0, n * sizeof(*sorted));
                *pPhysicalDeviceCount = 0;
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            if (pick == SDLOP_GPU_PICK_OK) {
                if (chosen > 0) {
                    /* move the chosen device to the front, keeping every other
                     * entry: apps may count devices and index into the list */
                    VkPhysicalDevice_ picked = sorted[chosen];
                    memmove(&sorted[1], &sorted[0], (size_t)chosen * sizeof(*sorted));
                    sorted[0] = picked;
                }
                SDL_LogInfo(SDL_LOG_CATEGORY_VIDEO, "SDLop: Vulkan GPU selected: %s",
                            info[chosen].name ? info[chosen].name : "(unnamed)");
            }
        }
        free(names);
        free(info);
    }
    memcpy(pPhysicalDevices, sorted, n * sizeof(*sorted));
    free(sorted);
    return res;
}

/* Ask the ICD (not the wrapper) whether the tracked headless surface has real
 * WSI support. Returns 1 supported, 0 unsupported, -1 if the ICD exposes no
 * surface-support query (e.g. a mock loader). */
static int real_surface_supported(VkPhysicalDevice_ gpu, VkSurfaceKHR_ surface)
{
    VkInstance_ inst = SDLOP_resolve_instance_for_gpu(gpu);
    if (!sdlop_vk_offload.real_gipa || !inst || !gpu) {
        return -1;
    }
    PFN_vkGetPhysicalDeviceSurfaceSupportKHR_ p_support =
        VK_CAST(PFN_vkGetPhysicalDeviceSurfaceSupportKHR_,
                sdlop_vk_offload.real_gipa(inst, "vkGetPhysicalDeviceSurfaceSupportKHR"));
    if (!p_support) {
        return -1;
    }
    uint32_t qfc = 0;
    PFN_vkGetPhysicalDeviceQueueFamilyProperties_ p_qf =
        VK_CAST(PFN_vkGetPhysicalDeviceQueueFamilyProperties_,
                sdlop_vk_offload.real_gipa(inst, "vkGetPhysicalDeviceQueueFamilyProperties"));
    if (p_qf) {
        p_qf(gpu, &qfc, NULL);
    }
    if (qfc == 0 || qfc > 64) {
        qfc = qfc > 64 ? 64 : 1;
    }
    for (uint32_t i = 0; i < qfc; i++) {
        VkBool32_ supported = VK_FALSE;
        if (p_support(gpu, i, surface, &supported) == VK_SUCCESS && supported) {
            return 1;
        }
    }
    return 0;
}

static VkResult_ wrap_vkGetPhysicalDeviceSurfaceSupportKHR(VkPhysicalDevice_ gpu,
                                                             uint32_t queueFamilyIndex,
                                                             VkSurfaceKHR_ surface,
                                                             VkBool32_ *pSupported)
{
    (void)gpu;
    (void)queueFamilyIndex;
    /* Our headless surfaces are not real WSI surfaces: presentation is
     * emulated by the readback wrapper, so every graphics queue can present.
     * Answer before asking the ICD -- NVIDIA 470 reports VK_FALSE here even
     * though its queues are perfectly usable for headless rendering. */
    if (SDLOP_find_surface(surface)) {
        if (pSupported) {
            *pSupported = VK_TRUE;
        }
        return VK_SUCCESS;
    }
    VkInstance_ inst = SDLOP_resolve_instance_for_gpu(gpu);
    PFN_vkGetPhysicalDeviceSurfaceSupportKHR_ p_real = (sdlop_vk_offload.real_gipa && inst) ?
        VK_CAST(PFN_vkGetPhysicalDeviceSurfaceSupportKHR_, sdlop_vk_offload.real_gipa(inst, "vkGetPhysicalDeviceSurfaceSupportKHR")) : NULL;
    return p_real ? p_real(gpu, queueFamilyIndex, surface, pSupported) : -1;
}

static VkResult_ wrap_vkGetPhysicalDeviceSurfaceCapabilitiesKHR(VkPhysicalDevice_ gpu,
                                                                  VkSurfaceKHR_ surface,
                                                                  VkSurfaceCapabilitiesKHR_ *pCapabilities)
{
    TrackedSurface *ts = SDLOP_find_surface(surface);
    int supported = ts ? real_surface_supported(gpu, surface) : 1;
    VkInstance_ inst = SDLOP_resolve_instance_for_gpu(gpu);
    PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR_ p_real = (supported != 0 && sdlop_vk_offload.real_gipa && inst) ?
        VK_CAST(PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR_, sdlop_vk_offload.real_gipa(inst, "vkGetPhysicalDeviceSurfaceCapabilitiesKHR")) : NULL;
    if (p_real) {
        VkResult_ res = p_real(gpu, surface, pCapabilities);
        if (res == VK_SUCCESS) {
            if (pCapabilities && ts &&
                (pCapabilities->currentExtent.width == 0xFFFFFFFFu ||
                 pCapabilities->currentExtent.height == 0xFFFFFFFFu)) {
                pCapabilities->currentExtent.width = ts->window && ts->window->w > 0 ? (uint32_t)ts->window->w : 640u;
                pCapabilities->currentExtent.height = ts->window && ts->window->h > 0 ? (uint32_t)ts->window->h : 480u;
            }
            return res;
        }
        if (!ts) {
            return res;
        }
    } else if (!ts) {
        return -1;
    }

    /* ICDs without headless WSI (e.g. NVIDIA 470) return an error here. The
     * emulated swapchain does not depend on driver surface support, so expose
     * a minimal, self-consistent capability set instead. */
    if (!pCapabilities) {
        return VK_SUCCESS;
    }
    uint32_t w = (ts->window && ts->window->w > 0) ? (uint32_t)ts->window->w : 640u;
    uint32_t h = (ts->window && ts->window->h > 0) ? (uint32_t)ts->window->h : 480u;
    memset(pCapabilities, 0, sizeof(*pCapabilities));
    pCapabilities->minImageCount = 2;
    pCapabilities->maxImageCount = 0;
    pCapabilities->currentExtent.width = w;
    pCapabilities->currentExtent.height = h;
    pCapabilities->minImageExtent.width = 1;
    pCapabilities->minImageExtent.height = 1;
    pCapabilities->maxImageExtent.width = w;
    pCapabilities->maxImageExtent.height = h;
    pCapabilities->maxImageArrayLayers = 1;
    pCapabilities->supportedTransforms = 0x00000001u; /* IDENTITY */
    pCapabilities->currentTransform = 0x00000001u;
    pCapabilities->supportedCompositeAlpha = 0x00000001u; /* OPAQUE */
    pCapabilities->supportedUsageFlags =
        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    return VK_SUCCESS;
}

static VkResult_ wrap_vkGetPhysicalDeviceSurfaceFormatsKHR(VkPhysicalDevice_ gpu,
                                                             VkSurfaceKHR_ surface,
                                                             uint32_t *pSurfaceFormatCount,
                                                             VkSurfaceFormatKHR_ *pSurfaceFormats)
{
    TrackedSurface *ts = SDLOP_find_surface(surface);
    int supported = ts ? real_surface_supported(gpu, surface) : 1;
    VkInstance_ inst = SDLOP_resolve_instance_for_gpu(gpu);
    PFN_vkGetPhysicalDeviceSurfaceFormatsKHR_ p_real = (supported != 0 && sdlop_vk_offload.real_gipa && inst) ?
        VK_CAST(PFN_vkGetPhysicalDeviceSurfaceFormatsKHR_, sdlop_vk_offload.real_gipa(inst, "vkGetPhysicalDeviceSurfaceFormatsKHR")) : NULL;
    if (p_real) {
        VkResult_ res = p_real(gpu, surface, pSurfaceFormatCount, pSurfaceFormats);
        if (res == VK_SUCCESS && (!ts || !pSurfaceFormatCount || *pSurfaceFormatCount > 0)) {
            return res;
        }
        if (!ts) {
            return res;
        }
    } else if (!ts) {
        return -1;
    }
    if (!pSurfaceFormatCount) {
        return VK_SUCCESS;
    }
    if (pSurfaceFormats) {
        pSurfaceFormats[0].format = VK_FORMAT_B8G8R8A8_UNORM;
        pSurfaceFormats[0].colorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    }
    *pSurfaceFormatCount = 1;
    return VK_SUCCESS;
}

static VkResult_ wrap_vkGetPhysicalDeviceSurfacePresentModesKHR(VkPhysicalDevice_ gpu,
                                                                 VkSurfaceKHR_ surface,
                                                                 uint32_t *pPresentModeCount,
                                                                 uint32_t *pPresentModes)
{
    TrackedSurface *ts = SDLOP_find_surface(surface);
    int supported = ts ? real_surface_supported(gpu, surface) : 1;
    VkInstance_ inst = SDLOP_resolve_instance_for_gpu(gpu);
    PFN_vkGetPhysicalDeviceSurfacePresentModesKHR_ p_real = (supported != 0 && sdlop_vk_offload.real_gipa && inst) ?
        VK_CAST(PFN_vkGetPhysicalDeviceSurfacePresentModesKHR_, sdlop_vk_offload.real_gipa(inst, "vkGetPhysicalDeviceSurfacePresentModesKHR")) : NULL;
    if (p_real) {
        VkResult_ res = p_real(gpu, surface, pPresentModeCount, pPresentModes);
        if (res == VK_SUCCESS && (!ts || !pPresentModeCount || *pPresentModeCount > 0)) {
            return res;
        }
        if (!ts) {
            return res;
        }
    } else if (!ts) {
        return -1;
    }
    if (!pPresentModeCount) {
        return VK_SUCCESS;
    }
    if (pPresentModes) {
        pPresentModes[0] = VK_PRESENT_MODE_FIFO_KHR;
    }
    *pPresentModeCount = 1;
    return VK_SUCCESS;
}

static VkResult_ wrap_vkCreateSwapchainKHR(VkDevice_ device,
                                            const VkSwapchainCreateInfoKHR_ *pCreateInfo,
                                            const void *pAllocator,
                                            VkSwapchainKHR_ *pSwapchain)
{
    TrackedDevice *td = SDLOP_find_device(device);
    if (!td || !pCreateInfo || !pSwapchain) {
        return -1;
    }
    TrackedSurface *ts = SDLOP_find_surface(pCreateInfo->surface);
    VkInstance_ inst = td->instance ? td->instance : SDLOP_resolve_instance_for_gpu(td->gpu);
    PFN_vkCreateSwapchainKHR_ p_real =
        (sdlop_vk_offload.real_gipa && inst)
            ? VK_CAST(PFN_vkCreateSwapchainKHR_,
                      sdlop_vk_offload.real_gipa(inst, "vkCreateSwapchainKHR"))
            : td->real_create_swapchain;

    /* Prefer the driver's real headless swapchain when it advertises support.
     * ICDs that reject headless WSI entirely (NVIDIA 470 returns -7 even for
     * the capability query) fall through to the emulated swapchain below. */
    bool real_caps_ok = false;
    if (ts && real_surface_supported(td->gpu, pCreateInfo->surface) != 0 &&
        sdlop_vk_offload.real_gipa && inst && td->gpu) {
        PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR_ p_caps =
            VK_CAST(PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR_,
                    sdlop_vk_offload.real_gipa(inst, "vkGetPhysicalDeviceSurfaceCapabilitiesKHR"));
        if (p_caps) {
            VkSurfaceCapabilitiesKHR_ caps;
            memset(&caps, 0, sizeof(caps));
            real_caps_ok = p_caps(td->gpu, pCreateInfo->surface, &caps) == VK_SUCCESS &&
                           (caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) != 0;
        }
    }
    if (!ts || real_caps_ok) {
        VkSwapchainCreateInfoKHR_ ci = *pCreateInfo;
        if (ts) {
            ci.imageUsage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        }
        *pSwapchain = 0;
        VkResult_ res = p_real ? p_real(device, &ci, pAllocator, pSwapchain) : -1;
        if (!ts) {
            return res;
        }
        if (res == VK_SUCCESS && *pSwapchain) {
            TrackedSwapchain *real_sc = (TrackedSwapchain *)calloc(1, sizeof(*real_sc));
            if (real_sc) {
                real_sc->swapchain = *pSwapchain;
                real_sc->dev = td;
                real_sc->window = ts->window;
                real_sc->width = pCreateInfo->imageExtent.width;
                real_sc->height = pCreateInfo->imageExtent.height;
                real_sc->format = pCreateInfo->imageFormat;
                real_sc->sharing_mode = pCreateInfo->imageSharingMode;
                if (pCreateInfo->imageSharingMode == VK_SHARING_MODE_CONCURRENT &&
                    pCreateInfo->pQueueFamilyIndices && td->has_transfer_qf) {
                    for (uint32_t i = 0; i < pCreateInfo->queueFamilyIndexCount; i++) {
                        if (pCreateInfo->pQueueFamilyIndices[i] == td->transfer_qf) {
                            real_sc->concurrent_has_transfer_qf = true;
                            break;
                        }
                    }
                }
                if (td->real_get_swapchain_images) {
                    uint32_t ic = 0;
                    if (td->real_get_swapchain_images(device, *pSwapchain, &ic, NULL) == VK_SUCCESS && ic > 0) {
                        real_sc->images = (VkImage_ *)calloc(ic, sizeof(VkImage_));
                        if (real_sc->images &&
                            td->real_get_swapchain_images(device, *pSwapchain, &ic, real_sc->images) == VK_SUCCESS) {
                            real_sc->image_count = ic;
                        }
                    }
                }
                real_sc->next = sdlop_vk_offload.swapchains;
                sdlop_vk_offload.swapchains = real_sc;
            }
            return res;
        }
    }

    /* Emulated swapchain: allocate plain images and let the present wrapper
     * read them back into the window's shm/dumb framebuffer. */
    if (!td->p_create_image || !td->p_destroy_image || !td->p_get_image_mem_req ||
        !td->p_alloc_mem || !td->p_free_mem || !td->p_bind_image_mem) {
        SDL_SetError("Vulkan offload needs vkCreateImage/vkAllocateMemory for emulated swapchains");
        return VK_ERROR_INITIALIZATION_FAILED;
    }

    uint32_t count = pCreateInfo->minImageCount ? pCreateInfo->minImageCount : 2;
    if (count > 8) {
        count = 8;
    }
    uint32_t w = pCreateInfo->imageExtent.width;
    uint32_t h = pCreateInfo->imageExtent.height;
    if (!w || !h) {
        w = (ts->window && ts->window->w > 0) ? (uint32_t)ts->window->w : 640u;
        h = (ts->window && ts->window->h > 0) ? (uint32_t)ts->window->h : 480u;
    }

    TrackedSwapchain *sc = (TrackedSwapchain *)calloc(1, sizeof(*sc));
    if (!sc) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    sc->images = (VkImage_ *)calloc(count, sizeof(*sc->images));
    sc->image_mem = (VkDeviceMemory_ *)calloc(count, sizeof(*sc->image_mem));
    if (!sc->images || !sc->image_mem) {
        free(sc->images);
        free(sc->image_mem);
        free(sc);
        return VK_ERROR_INITIALIZATION_FAILED;
    }

    uint32_t created = 0;
    for (; created < count; created++) {
        VkImageCreateInfo_ ici;
        memset(&ici, 0, sizeof(ici));
        ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        ici.imageType = VK_IMAGE_TYPE_2D;
        ici.format = pCreateInfo->imageFormat;
        ici.extent.width = w;
        ici.extent.height = h;
        ici.extent.depth = 1;
        ici.mipLevels = 1;
        ici.arrayLayers = pCreateInfo->imageArrayLayers ? pCreateInfo->imageArrayLayers : 1;
        ici.samples = VK_SAMPLE_COUNT_1_BIT;
        ici.tiling = VK_IMAGE_TILING_OPTIMAL;
        ici.usage = pCreateInfo->imageUsage |
                    VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                    VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        ici.sharingMode = pCreateInfo->imageSharingMode;
        ici.queueFamilyIndexCount = pCreateInfo->queueFamilyIndexCount;
        ici.pQueueFamilyIndices = pCreateInfo->pQueueFamilyIndices;
        ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

        if (td->p_create_image(td->device, &ici, NULL, &sc->images[created]) != VK_SUCCESS ||
            !sc->images[created]) {
            break;
        }

        VkMemoryRequirements_ req;
        memset(&req, 0, sizeof(req));
        td->p_get_image_mem_req(td->device, sc->images[created], &req);
        int mtype = SDLOP_find_device_mem_type(td, req.memoryTypeBits);
        if (mtype < 0) {
            break;
        }

        VkMemoryAllocateInfo_ mai;
        memset(&mai, 0, sizeof(mai));
        mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        mai.allocationSize = req.size;
        mai.memoryTypeIndex = (uint32_t)mtype;
        if (td->p_alloc_mem(td->device, &mai, NULL, &sc->image_mem[created]) != VK_SUCCESS ||
            !sc->image_mem[created]) {
            break;
        }
        if (td->p_bind_image_mem(td->device, sc->images[created], sc->image_mem[created], 0) != VK_SUCCESS) {
            break;
        }
    }
    if (created != count) {
        for (uint32_t i = 0; i < created; i++) {
            if (sc->images[i] && td->p_destroy_image) {
                td->p_destroy_image(td->device, sc->images[i], NULL);
            }
            if (sc->image_mem[i] && td->p_free_mem) {
                td->p_free_mem(td->device, sc->image_mem[i], NULL);
            }
        }
        free(sc->images);
        free(sc->image_mem);
        free(sc);
        SDL_SetError("Failed to allocate emulated Vulkan swapchain images");
        return VK_ERROR_INITIALIZATION_FAILED;
    }

    sc->dev = td;
    sc->window = ts->window;
    sc->width = w;
    sc->height = h;
    sc->format = pCreateInfo->imageFormat;
    sc->sharing_mode = pCreateInfo->imageSharingMode;
    sc->image_count = count;
    sc->emulated = true;
    if (pCreateInfo->imageSharingMode == VK_SHARING_MODE_CONCURRENT &&
        pCreateInfo->pQueueFamilyIndices && td->has_transfer_qf) {
        for (uint32_t i = 0; i < pCreateInfo->queueFamilyIndexCount; i++) {
            if (pCreateInfo->pQueueFamilyIndices[i] == td->transfer_qf) {
                sc->concurrent_has_transfer_qf = true;
                break;
            }
        }
    }

    sc->swapchain = (VkSwapchainKHR_)(uintptr_t)sc;
    sc->next = sdlop_vk_offload.swapchains;
    sdlop_vk_offload.swapchains = sc;
    *pSwapchain = sc->swapchain;
    return VK_SUCCESS;
}

static VkResult_ wrap_vkGetSwapchainImagesKHR(VkDevice_ device,
                                               VkSwapchainKHR_ swapchain,
                                               uint32_t *pSwapchainImageCount,
                                               VkImage_ *pSwapchainImages)
{
    TrackedSwapchain *sc = SDLOP_find_swapchain(swapchain);
    if (sc && sc->emulated) {
        if (!pSwapchainImageCount) {
            return VK_SUCCESS;
        }
        if (pSwapchainImages) {
            uint32_t n = (*pSwapchainImageCount < sc->image_count)
                ? *pSwapchainImageCount : sc->image_count;
            memcpy(pSwapchainImages, sc->images, n * sizeof(*pSwapchainImages));
        }
        *pSwapchainImageCount = sc->image_count;
        return VK_SUCCESS;
    }
    TrackedDevice *td = SDLOP_find_device(device);
    if (td && td->real_get_swapchain_images) {
        return td->real_get_swapchain_images(device, swapchain, pSwapchainImageCount, pSwapchainImages);
    }
    return -1;
}

static void wrap_vkDestroySwapchainKHR(VkDevice_ device,
                                       VkSwapchainKHR_ swapchain,
                                       const void *pAllocator)
{
    bool emulated = false;
    TrackedSwapchain **pp = &sdlop_vk_offload.swapchains;
    while (*pp) {
        TrackedSwapchain *sc = *pp;
        if (sc->swapchain == swapchain) {
            emulated = sc->emulated;
            *pp = sc->next;
            SDLOP_free_tracked_swapchain(sc);
            break;
        }
        pp = &sc->next;
    }
    if (!emulated) {
        TrackedDevice *td = SDLOP_find_device(device);
        if (td && td->real_destroy_swapchain) {
            td->real_destroy_swapchain(device, swapchain, pAllocator);
        }
    }
}

static VkResult_ wrap_vkAcquireNextImageKHR(VkDevice_ device,
                                            VkSwapchainKHR_ swapchain,
                                            uint64_t timeout,
                                            VkSemaphore_ semaphore,
                                            VkFence_ fence,
                                            uint32_t *pImageIndex)
{
    (void)timeout;
    TrackedSwapchain *sc = SDLOP_find_swapchain(swapchain);
    if (!sc || !sc->emulated) {
        TrackedDevice *td = SDLOP_find_device(device);
        if (td && td->real_acquire_next_image) {
            return td->real_acquire_next_image(device, swapchain, timeout, semaphore, fence, pImageIndex);
        }
        return -1;
    }
    if (!pImageIndex || sc->image_count == 0) {
        return -1;
    }

    *pImageIndex = sc->acquire_index % sc->image_count;
    sc->acquire_index++;

    VkQueue_ queue = SDLOP_pick_acquire_queue(sc->dev);
    if ((semaphore || fence) && queue && sc->dev && sc->dev->p_queue_submit) {
        VkSubmitInfo_ si;
        memset(&si, 0, sizeof(si));
        si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        if (semaphore) {
            si.signalSemaphoreCount = 1;
            si.pSignalSemaphores = &semaphore;
        }
        VkResult_ res = sc->dev->p_queue_submit(queue, 1, &si, fence);
        if (res != VK_SUCCESS) {
            return res;
        }
    } else if (fence && (!queue || !sc->dev || !sc->dev->p_queue_submit)) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    return VK_SUCCESS;
}

static VkResult_ wrap_vkQueuePresentKHR(VkQueue_ queue, const VkPresentInfoKHR_ *pPresentInfo)
{
    PFN_vkQueuePresentKHR_ p_present = NULL;
    if (pPresentInfo && pPresentInfo->swapchainCount > 0 && pPresentInfo->pSwapchains) {
        TrackedSwapchain *sc0 = SDLOP_find_swapchain(pPresentInfo->pSwapchains[0]);
        if (sc0 && sc0->dev) {
            p_present = sc0->dev->real_queue_present;
        }
    }
    if (!p_present && sdlop_vk_offload.devices) {
        p_present = sdlop_vk_offload.devices->real_queue_present;
    }
    bool all_emulated = pPresentInfo && pPresentInfo->swapchainCount > 0 &&
                        pPresentInfo->pSwapchains;
    if (all_emulated) {
        for (uint32_t i = 0; i < pPresentInfo->swapchainCount; i++) {
            TrackedSwapchain *sc = SDLOP_find_swapchain(pPresentInfo->pSwapchains[i]);
            if (!sc || !sc->emulated) {
                all_emulated = false;
                break;
            }
        }
    }
    if (!p_present && !all_emulated) {
        return -1;
    }

    if (!pPresentInfo || !pPresentInfo->pSwapchains || !pPresentInfo->pImageIndices ||
        pPresentInfo->swapchainCount == 0) {
        return p_present ? p_present(queue, pPresentInfo) : VK_SUCCESS;
    }

    /* Chain readbacks sequentially so each swapchain's semaphore wait consumes
       the previous one; the single p_present call waits on the final
       chained_sem (transitively after all readbacks and caller wait
       semaphores) and preserves pPresentInfo->pResults for every swapchain. */
    uint32_t cur_wait_count = pPresentInfo->waitSemaphoreCount;
    const VkSemaphore_ *cur_wait_sems = pPresentInfo->pWaitSemaphores;
    VkSemaphore_ chained_sem = 0;

    for (uint32_t i = 0; i < pPresentInfo->swapchainCount; i++) {
        TrackedSwapchain *sc = SDLOP_find_swapchain(pPresentInfo->pSwapchains[i]);
        if (sc && sc->window) {
            VkSemaphore_ out_sem = 0;
            if (SDLOP_readback_swapchain_to_window_fb(sc, pPresentInfo->pImageIndices[i], queue,
                                                cur_wait_count, cur_wait_sems, &out_sem)) {
                chained_sem = out_sem;
                cur_wait_count = 1;
                cur_wait_sems = &chained_sem;
            }
        }
    }

    if (all_emulated) {
        if (pPresentInfo->pResults) {
            for (uint32_t i = 0; i < pPresentInfo->swapchainCount; i++) {
                pPresentInfo->pResults[i] = VK_SUCCESS;
            }
        }
        return VK_SUCCESS;
    }

    VkPresentInfoKHR_ pi = *pPresentInfo;
    pi.waitSemaphoreCount = cur_wait_count;
    pi.pWaitSemaphores = cur_wait_sems;

    return p_present(queue, &pi);
}

static void wrap_vkGetDeviceQueue(VkDevice_ device,
                                  uint32_t queueFamilyIndex,
                                  uint32_t queueIndex,
                                  VkQueue_ *pQueue)
{
    TrackedDevice *td = SDLOP_find_device(device);
    if (td && td->real_get_device_queue) {
        td->real_get_device_queue(device, queueFamilyIndex, queueIndex, pQueue);
        if (pQueue && *pQueue) {
            SDLOP_track_device_queue(td, *pQueue, queueFamilyIndex);
        }
    }
}

static void wrap_vkGetDeviceQueue2(VkDevice_ device,
                                   const VkDeviceQueueInfo2_ *pQueueInfo,
                                   VkQueue_ *pQueue)
{
    TrackedDevice *td = SDLOP_find_device(device);
    if (td && td->real_get_device_queue2) {
        td->real_get_device_queue2(device, pQueueInfo, pQueue);
        if (pQueue && *pQueue && pQueueInfo) {
            SDLOP_track_device_queue(td, *pQueue, pQueueInfo->queueFamilyIndex);
        }
    }
}

static void free_tracked_device_fields(TrackedDevice *td)
{
    while (td->queues) {
        TrackedQueue *tq = td->queues;
        td->queues = tq->next;
        free(tq);
    }
    free(td->qf_flags);
    td->qf_flags = NULL;
}

static void wrap_vkDestroyDevice(VkDevice_ device, const void *pAllocator)
{
    TrackedSwapchain **spp = &sdlop_vk_offload.swapchains;
    while (*spp) {
        TrackedSwapchain *sc = *spp;
        if (sc->dev && sc->dev->device == device) {
            *spp = sc->next;
            SDLOP_free_tracked_swapchain(sc);
        } else {
            spp = &sc->next;
        }
    }

    TrackedDevice *td = NULL;
    TrackedDevice **dpp = &sdlop_vk_offload.devices;
    while (*dpp) {
        if ((*dpp)->device == device) {
            td = *dpp;
            *dpp = td->next;
            break;
        }
        dpp = &(*dpp)->next;
    }

    if (td) {
        PFN_vkDestroyDevice_ real_destroy = td->real_destroy_device;
        free_tracked_device_fields(td);
        free(td);
        if (real_destroy) {
            real_destroy(device, pAllocator);
        }
    }
}

static PFN_vkVoid_ wrap_vkGetDeviceProcAddr(VkDevice_ device, const char *pName)
{
    if (!pName) {
        return NULL;
    }
    TrackedDevice *td = SDLOP_find_device(device);
    if (!td || !td->real_gdpa) {
        VkInstance_ inst = (td && td->instance) ? td->instance : sdlop_vk_offload.instance;
        return (sdlop_vk_offload.real_gipa && inst) ? sdlop_vk_offload.real_gipa(inst, pName) : NULL;
    }
    if (sdlop_vk_offload.active) {
        if (strcmp(pName, "vkGetDeviceQueue") == 0 && td->real_get_device_queue) {
            return VK_VOID(wrap_vkGetDeviceQueue);
        }
        if (strcmp(pName, "vkGetDeviceQueue2") == 0 && td->real_get_device_queue2) {
            return VK_VOID(wrap_vkGetDeviceQueue2);
        }
        if (strcmp(pName, "vkCreateSwapchainKHR") == 0) {
            return VK_VOID(wrap_vkCreateSwapchainKHR);
        }
        if (strcmp(pName, "vkDestroySwapchainKHR") == 0) {
            return VK_VOID(wrap_vkDestroySwapchainKHR);
        }
        if (strcmp(pName, "vkGetSwapchainImagesKHR") == 0) {
            return VK_VOID(wrap_vkGetSwapchainImagesKHR);
        }
        if (strcmp(pName, "vkAcquireNextImageKHR") == 0) {
            return VK_VOID(wrap_vkAcquireNextImageKHR);
        }
        if (strcmp(pName, "vkQueuePresentKHR") == 0) {
            return VK_VOID(wrap_vkQueuePresentKHR);
        }
        if (strcmp(pName, "vkDestroyDevice") == 0) {
            return VK_VOID(wrap_vkDestroyDevice);
        }
    }
    return td->real_gdpa(device, pName);
}

static VkResult_ wrap_vkCreateInstance(const void *pCreateInfo,
                                       const void *pAllocator,
                                       VkInstance_ *pInstance)
{
    if (!sdlop_vk_offload.real_gipa) {
        return -1;
    }
    PFN_vkCreateInstance_ p_real =
        VK_CAST(PFN_vkCreateInstance_, sdlop_vk_offload.real_gipa(NULL, "vkCreateInstance"));
    if (!p_real) {
        return -1;
    }
    VkResult_ res = p_real(pCreateInfo, pAllocator, pInstance);
    if (res == VK_SUCCESS && pInstance && *pInstance) {
        sdlop_vk_offload.instance = *pInstance;
    }
    return res;
}

static void wrap_vkDestroyInstance(VkInstance_ instance, const void *pAllocator)
{
    if (sdlop_vk_offload.real_gipa && instance) {
        PFN_vkDestroyInstance_ p_real =
            VK_CAST(PFN_vkDestroyInstance_, sdlop_vk_offload.real_gipa(instance, "vkDestroyInstance"));
        if (p_real) {
            p_real(instance, pAllocator);
        }
    }
    SDLOP_untrack_gpus_for_instance(instance);
    if (sdlop_vk_offload.instance == instance) {
        sdlop_vk_offload.instance = NULL;
    }
}

static VkResult_ wrap_vkCreateDevice(VkPhysicalDevice_ physicalDevice,
                                     const VkDeviceCreateInfo_ *pCreateInfo,
                                     const void *pAllocator,
                                     VkDevice_ *pDevice)
{
    VkInstance_ inst = SDLOP_resolve_instance_for_gpu(physicalDevice);
    if (!sdlop_vk_offload.real_gipa || !inst) {
        return -1;
    }
    PFN_vkCreateDevice_ p_real =
        VK_CAST(PFN_vkCreateDevice_, sdlop_vk_offload.real_gipa(inst, "vkCreateDevice"));
    if (!p_real) {
        return -1;
    }
    VkResult_ res = p_real(physicalDevice, pCreateInfo, pAllocator, pDevice);
    if (res != VK_SUCCESS || !pDevice || !*pDevice) {
        return res;
    }

    TrackedDevice *td = (TrackedDevice *)calloc(1, sizeof(*td));
    if (!td) {
        return res;
    }
    td->device = *pDevice;
    td->instance = inst;
    td->gpu = physicalDevice;

    PFN_vkGetPhysicalDeviceQueueFamilyProperties_ p_qf_props =
        VK_CAST(PFN_vkGetPhysicalDeviceQueueFamilyProperties_,
                sdlop_vk_offload.real_gipa(inst, "vkGetPhysicalDeviceQueueFamilyProperties"));
    if (p_qf_props) {
        uint32_t qfc = 0;
        p_qf_props(physicalDevice, &qfc, NULL);
        if (qfc > 0) {
            VkQueueFamilyProperties_ *props = (VkQueueFamilyProperties_ *)calloc(qfc, sizeof(*props));
            td->qf_flags = (uint32_t *)calloc(qfc, sizeof(uint32_t));
            if (props && td->qf_flags) {
                p_qf_props(physicalDevice, &qfc, props);
                td->qf_count = qfc;
                for (uint32_t i = 0; i < qfc; i++) {
                    td->qf_flags[i] = props[i].queueFlags;
                }
            } else {
                free(td->qf_flags);
                td->qf_flags = NULL;
            }
            free(props);
        }
    }

    td->real_gdpa = VK_CAST(PFN_vkGetDeviceProcAddr_, sdlop_vk_offload.real_gipa(inst, "vkGetDeviceProcAddr"));
    PFN_vkGetDeviceProcAddr_ gdpa = td->real_gdpa;
    if (gdpa) {
        td->real_destroy_device = VK_CAST(PFN_vkDestroyDevice_, gdpa(*pDevice, "vkDestroyDevice"));
        td->real_get_device_queue = VK_CAST(PFN_vkGetDeviceQueue_, gdpa(*pDevice, "vkGetDeviceQueue"));
        td->real_get_device_queue2 = VK_CAST(PFN_vkGetDeviceQueue2_, gdpa(*pDevice, "vkGetDeviceQueue2"));
        td->real_create_swapchain = VK_CAST(PFN_vkCreateSwapchainKHR_, gdpa(*pDevice, "vkCreateSwapchainKHR"));
        td->real_destroy_swapchain = VK_CAST(PFN_vkDestroySwapchainKHR_, gdpa(*pDevice, "vkDestroySwapchainKHR"));
        td->real_get_swapchain_images = VK_CAST(PFN_vkGetSwapchainImagesKHR_, gdpa(*pDevice, "vkGetSwapchainImagesKHR"));
        td->real_queue_present = VK_CAST(PFN_vkQueuePresentKHR_, gdpa(*pDevice, "vkQueuePresentKHR"));
        td->real_acquire_next_image =
            VK_CAST(PFN_vkAcquireNextImageKHR_, gdpa(*pDevice, "vkAcquireNextImageKHR"));

        td->p_create_image = VK_CAST(PFN_vkCreateImage_, gdpa(*pDevice, "vkCreateImage"));
        td->p_destroy_image = VK_CAST(PFN_vkDestroyImage_, gdpa(*pDevice, "vkDestroyImage"));
        td->p_get_image_mem_req =
            VK_CAST(PFN_vkGetImageMemoryRequirements_, gdpa(*pDevice, "vkGetImageMemoryRequirements"));
        td->p_bind_image_mem =
            VK_CAST(PFN_vkBindImageMemory_, gdpa(*pDevice, "vkBindImageMemory"));

        td->p_create_buffer = VK_CAST(PFN_vkCreateBuffer_, gdpa(*pDevice, "vkCreateBuffer"));
        td->p_destroy_buffer = VK_CAST(PFN_vkDestroyBuffer_, gdpa(*pDevice, "vkDestroyBuffer"));
        td->p_get_buf_mem_req = VK_CAST(PFN_vkGetBufferMemoryRequirements_, gdpa(*pDevice, "vkGetBufferMemoryRequirements"));
        td->p_alloc_mem = VK_CAST(PFN_vkAllocateMemory_, gdpa(*pDevice, "vkAllocateMemory"));
        td->p_free_mem = VK_CAST(PFN_vkFreeMemory_, gdpa(*pDevice, "vkFreeMemory"));
        td->p_bind_buf_mem = VK_CAST(PFN_vkBindBufferMemory_, gdpa(*pDevice, "vkBindBufferMemory"));
        td->p_map_mem = VK_CAST(PFN_vkMapMemory_, gdpa(*pDevice, "vkMapMemory"));
        td->p_unmap_mem = VK_CAST(PFN_vkUnmapMemory_, gdpa(*pDevice, "vkUnmapMemory"));
        td->p_invalidate_mapped_ranges =
            VK_CAST(PFN_vkInvalidateMappedMemoryRanges_, gdpa(*pDevice, "vkInvalidateMappedMemoryRanges"));
        td->p_create_cmd_pool = VK_CAST(PFN_vkCreateCommandPool_, gdpa(*pDevice, "vkCreateCommandPool"));
        td->p_destroy_cmd_pool = VK_CAST(PFN_vkDestroyCommandPool_, gdpa(*pDevice, "vkDestroyCommandPool"));
        td->p_alloc_cmd_bufs = VK_CAST(PFN_vkAllocateCommandBuffers_, gdpa(*pDevice, "vkAllocateCommandBuffers"));
        td->p_reset_cmd_buf = VK_CAST(PFN_vkResetCommandBuffer_, gdpa(*pDevice, "vkResetCommandBuffer"));
        td->p_begin_cmd_buf = VK_CAST(PFN_vkBeginCommandBuffer_, gdpa(*pDevice, "vkBeginCommandBuffer"));
        td->p_end_cmd_buf = VK_CAST(PFN_vkEndCommandBuffer_, gdpa(*pDevice, "vkEndCommandBuffer"));
        td->p_cmd_barrier = VK_CAST(PFN_vkCmdPipelineBarrier_, gdpa(*pDevice, "vkCmdPipelineBarrier"));
        td->p_cmd_copy_img_to_buf = VK_CAST(PFN_vkCmdCopyImageToBuffer_, gdpa(*pDevice, "vkCmdCopyImageToBuffer"));
        td->p_create_fence = VK_CAST(PFN_vkCreateFence_, gdpa(*pDevice, "vkCreateFence"));
        td->p_destroy_fence = VK_CAST(PFN_vkDestroyFence_, gdpa(*pDevice, "vkDestroyFence"));
        td->p_reset_fences = VK_CAST(PFN_vkResetFences_, gdpa(*pDevice, "vkResetFences"));
        td->p_wait_fences = VK_CAST(PFN_vkWaitForFences_, gdpa(*pDevice, "vkWaitForFences"));
        td->p_create_sem = VK_CAST(PFN_vkCreateSemaphore_, gdpa(*pDevice, "vkCreateSemaphore"));
        td->p_destroy_sem = VK_CAST(PFN_vkDestroySemaphore_, gdpa(*pDevice, "vkDestroySemaphore"));
        td->p_queue_submit = VK_CAST(PFN_vkQueueSubmit_, gdpa(*pDevice, "vkQueueSubmit"));
    }

    if (pCreateInfo && pCreateInfo->pQueueCreateInfos) {
        uint32_t chosen_flags = 0;
        for (uint32_t i = 0; i < pCreateInfo->queueCreateInfoCount; i++) {
            uint32_t qf = pCreateInfo->pQueueCreateInfos[i].queueFamilyIndex;
            bool ok = (qf < td->qf_count) ? SDLOP_is_transfer_capable_flags(td->qf_flags[qf]) : true;
            if (ok && pCreateInfo->pQueueCreateInfos[i].queueCount > 0) {
                td->transfer_qf = qf;
                td->has_transfer_qf = true;
                chosen_flags = pCreateInfo->pQueueCreateInfos[i].flags;
                if (chosen_flags == 0) {
                    break;
                }
            }
        }
        if (td->has_transfer_qf) {
            if (chosen_flags == 0 && td->real_get_device_queue) {
                td->real_get_device_queue(*pDevice, td->transfer_qf, 0, &td->transfer_queue);
            } else if (td->real_get_device_queue2) {
                VkDeviceQueueInfo2_ qi2;
                memset(&qi2, 0, sizeof(qi2));
                qi2.sType = 1000145003u; /* VK_STRUCTURE_TYPE_DEVICE_QUEUE_INFO_2 */
                qi2.flags = chosen_flags;
                qi2.queueFamilyIndex = td->transfer_qf;
                qi2.queueIndex = 0;
                td->real_get_device_queue2(*pDevice, &qi2, &td->transfer_queue);
            }
            if (td->transfer_queue) {
                SDLOP_track_device_queue(td, td->transfer_queue, td->transfer_qf);
            }
        }
    }

    td->next = sdlop_vk_offload.devices;
    sdlop_vk_offload.devices = td;
    return res;
}

static PFN_vkVoid_ wrapped_vkGetInstanceProcAddr(VkInstance_ instance, const char *pName)
{
    if (!sdlop_vk_offload.real_gipa || !pName) {
        return NULL;
    }
    if (instance) {
        sdlop_vk_offload.instance = instance;
    }
    if (sdlop_vk_offload.active) {
        if (strcmp(pName, "vkGetInstanceProcAddr") == 0) {
            return VK_VOID(wrapped_vkGetInstanceProcAddr);
        }
        if (!instance) {
            if (strcmp(pName, "vkCreateInstance") == 0) {
                return VK_VOID(wrap_vkCreateInstance);
            }
            if (strcmp(pName, "vkEnumerateInstanceExtensionProperties") == 0 ||
                strcmp(pName, "vkEnumerateInstanceLayerProperties") == 0 ||
                strcmp(pName, "vkEnumerateInstanceVersion") == 0) {
                return sdlop_vk_offload.real_gipa(NULL, pName);
            }
            return NULL;
        }
        if (strcmp(pName, "vkDestroyInstance") == 0) {
            return VK_VOID(wrap_vkDestroyInstance);
        }
        if (strcmp(pName, "vkEnumeratePhysicalDevices") == 0) {
            return VK_VOID(wrap_vkEnumeratePhysicalDevices);
        }
        if (strcmp(pName, "vkGetPhysicalDeviceSurfaceSupportKHR") == 0) {
            return VK_VOID(wrap_vkGetPhysicalDeviceSurfaceSupportKHR);
        }
        if (strcmp(pName, "vkGetPhysicalDeviceSurfaceCapabilitiesKHR") == 0) {
            return VK_VOID(wrap_vkGetPhysicalDeviceSurfaceCapabilitiesKHR);
        }
        if (strcmp(pName, "vkGetPhysicalDeviceSurfaceFormatsKHR") == 0) {
            return VK_VOID(wrap_vkGetPhysicalDeviceSurfaceFormatsKHR);
        }
        if (strcmp(pName, "vkGetPhysicalDeviceSurfacePresentModesKHR") == 0) {
            return VK_VOID(wrap_vkGetPhysicalDeviceSurfacePresentModesKHR);
        }
        if (strcmp(pName, "vkCreateDevice") == 0) {
            return VK_VOID(wrap_vkCreateDevice);
        }
        if (strcmp(pName, "vkDestroyDevice") == 0) {
            return VK_VOID(wrap_vkDestroyDevice);
        }
        if (strcmp(pName, "vkGetDeviceProcAddr") == 0) {
            return VK_VOID(wrap_vkGetDeviceProcAddr);
        }
        if (strcmp(pName, "vkGetDeviceQueue") == 0) {
            return VK_VOID(wrap_vkGetDeviceQueue);
        }
        if (strcmp(pName, "vkGetDeviceQueue2") == 0) {
            return VK_VOID(wrap_vkGetDeviceQueue2);
        }
        if (strcmp(pName, "vkCreateSwapchainKHR") == 0) {
            return VK_VOID(wrap_vkCreateSwapchainKHR);
        }
        if (strcmp(pName, "vkDestroySwapchainKHR") == 0) {
            return VK_VOID(wrap_vkDestroySwapchainKHR);
        }
        if (strcmp(pName, "vkGetSwapchainImagesKHR") == 0) {
            return VK_VOID(wrap_vkGetSwapchainImagesKHR);
        }
        if (strcmp(pName, "vkAcquireNextImageKHR") == 0) {
            return VK_VOID(wrap_vkAcquireNextImageKHR);
        }
        if (strcmp(pName, "vkQueuePresentKHR") == 0) {
            return VK_VOID(wrap_vkQueuePresentKHR);
        }
    }
    return sdlop_vk_offload.real_gipa(instance, pName);
}

SDL_FunctionPointer SDLOP_VulkanOffload_WrapGetInstanceProcAddr(SDL_FunctionPointer real_gipa)
{
    sdlop_vk_offload.real_gipa = VK_CAST(PFN_vkGetInstanceProcAddr_, real_gipa);
    if (!real_gipa) {
        return NULL;
    }
    return VK_CAST(SDL_FunctionPointer, wrapped_vkGetInstanceProcAddr);
}

void SDLOP_VulkanOffload_Shutdown(void)
{
    while (sdlop_vk_offload.swapchains) {
        TrackedSwapchain *sc = sdlop_vk_offload.swapchains;
        sdlop_vk_offload.swapchains = sc->next;
        SDLOP_free_tracked_swapchain(sc);
    }
    while (sdlop_vk_offload.devices) {
        TrackedDevice *td = sdlop_vk_offload.devices;
        sdlop_vk_offload.devices = td->next;
        free_tracked_device_fields(td);
        free(td);
    }
    while (sdlop_vk_offload.gpus) {
        TrackedPhysicalDevice *g = sdlop_vk_offload.gpus;
        sdlop_vk_offload.gpus = g->next;
        free(g);
    }
    while (sdlop_vk_offload.surfaces) {
        TrackedSurface *ts = sdlop_vk_offload.surfaces;
        sdlop_vk_offload.surfaces = ts->next;
        free(ts);
    }
    sdlop_vk_offload.instance = NULL;
    sdlop_vk_offload.active = false;
    sdlop_vk_offload.probed = false;
    sdlop_vk_offload.cached_policy = SDLOP_VK_OFFLOAD_AUTO;
    sdlop_vk_offload.cached_video = NULL;
    sdlop_vk_offload.cached_decision = false;
}
