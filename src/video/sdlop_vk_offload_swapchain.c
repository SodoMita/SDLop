/* SDLop - wrapped Vulkan swapchain/presentation entry points.
   Split from sdlop_vk_offload_wrap.c. */
/* SDLop - wrapped Vulkan entry points for offload. Split from
   sdlop_vk_offload.c at its section banners. */
#include "sdlop_vk_offload_internal.h"

VkResult_ wrap_vkEnumeratePhysicalDevices(VkInstance_ instance,
                                                 uint32_t *pPhysicalDeviceCount,
                                                 VkPhysicalDevice_ *pPhysicalDevices)
{
    if (!vk_offload.real_gipa) {
        return -1;
    }
    if (instance) {
        vk_offload.instance = instance;
    }
    PFN_vkEnumeratePhysicalDevices_ p_real =
        VK_CAST(PFN_vkEnumeratePhysicalDevices_, vk_offload.real_gipa(instance, "vkEnumeratePhysicalDevices"));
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
                if (resolve_device_list(instance, stack_devs, stack_names, &cn) &&
                    cn == cap) {
                    for (uint32_t i = 0; i < cn; i++) {
                        stack_info[i].name = stack_names[i];
                        stack_info[i].is_software =
                            !is_hardware_device_type(query_gpu_device_type(vk_offload.real_gipa, instance, stack_devs[i]));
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
        track_gpu_instance(pPhysicalDevices[i], instance);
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
        if (is_hardware_device_type(query_gpu_device_type(vk_offload.real_gipa, instance, pPhysicalDevices[i]))) {
            sorted[out++] = pPhysicalDevices[i];
        }
    }
    for (uint32_t i = 0; i < n; i++) {
        if (!is_hardware_device_type(query_gpu_device_type(vk_offload.real_gipa, instance, pPhysicalDevices[i]))) {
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
                info[i].name = query_gpu_name(vk_offload.real_gipa, instance, sorted[i],
                                              names[i], sizeof(names[i]));
                info[i].is_software =
                    !is_hardware_device_type(query_gpu_device_type(vk_offload.real_gipa, instance, sorted[i]));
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
    VkInstance_ inst = resolve_instance_for_gpu(gpu);
    if (!vk_offload.real_gipa || !inst || !gpu) {
        return -1;
    }
    PFN_vkGetPhysicalDeviceSurfaceSupportKHR_ p_support =
        VK_CAST(PFN_vkGetPhysicalDeviceSurfaceSupportKHR_,
                vk_offload.real_gipa(inst, "vkGetPhysicalDeviceSurfaceSupportKHR"));
    if (!p_support) {
        return -1;
    }
    uint32_t qfc = 0;
    PFN_vkGetPhysicalDeviceQueueFamilyProperties_ p_qf =
        VK_CAST(PFN_vkGetPhysicalDeviceQueueFamilyProperties_,
                vk_offload.real_gipa(inst, "vkGetPhysicalDeviceQueueFamilyProperties"));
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

VkResult_ wrap_vkGetPhysicalDeviceSurfaceSupportKHR(VkPhysicalDevice_ gpu,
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
    if (find_surface(surface)) {
        if (pSupported) {
            *pSupported = VK_TRUE;
        }
        return VK_SUCCESS;
    }
    VkInstance_ inst = resolve_instance_for_gpu(gpu);
    PFN_vkGetPhysicalDeviceSurfaceSupportKHR_ p_real = (vk_offload.real_gipa && inst) ?
        VK_CAST(PFN_vkGetPhysicalDeviceSurfaceSupportKHR_, vk_offload.real_gipa(inst, "vkGetPhysicalDeviceSurfaceSupportKHR")) : NULL;
    return p_real ? p_real(gpu, queueFamilyIndex, surface, pSupported) : -1;
}

VkResult_ wrap_vkGetPhysicalDeviceSurfaceCapabilitiesKHR(VkPhysicalDevice_ gpu,
                                                                  VkSurfaceKHR_ surface,
                                                                  VkSurfaceCapabilitiesKHR_ *pCapabilities)
{
    TrackedSurface *ts = find_surface(surface);
    int supported = ts ? real_surface_supported(gpu, surface) : 1;
    VkInstance_ inst = resolve_instance_for_gpu(gpu);
    PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR_ p_real = (supported != 0 && vk_offload.real_gipa && inst) ?
        VK_CAST(PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR_, vk_offload.real_gipa(inst, "vkGetPhysicalDeviceSurfaceCapabilitiesKHR")) : NULL;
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

VkResult_ wrap_vkGetPhysicalDeviceSurfaceFormatsKHR(VkPhysicalDevice_ gpu,
                                                             VkSurfaceKHR_ surface,
                                                             uint32_t *pSurfaceFormatCount,
                                                             VkSurfaceFormatKHR_ *pSurfaceFormats)
{
    TrackedSurface *ts = find_surface(surface);
    int supported = ts ? real_surface_supported(gpu, surface) : 1;
    VkInstance_ inst = resolve_instance_for_gpu(gpu);
    PFN_vkGetPhysicalDeviceSurfaceFormatsKHR_ p_real = (supported != 0 && vk_offload.real_gipa && inst) ?
        VK_CAST(PFN_vkGetPhysicalDeviceSurfaceFormatsKHR_, vk_offload.real_gipa(inst, "vkGetPhysicalDeviceSurfaceFormatsKHR")) : NULL;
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

VkResult_ wrap_vkGetPhysicalDeviceSurfacePresentModesKHR(VkPhysicalDevice_ gpu,
                                                                 VkSurfaceKHR_ surface,
                                                                 uint32_t *pPresentModeCount,
                                                                 uint32_t *pPresentModes)
{
    TrackedSurface *ts = find_surface(surface);
    int supported = ts ? real_surface_supported(gpu, surface) : 1;
    VkInstance_ inst = resolve_instance_for_gpu(gpu);
    PFN_vkGetPhysicalDeviceSurfacePresentModesKHR_ p_real = (supported != 0 && vk_offload.real_gipa && inst) ?
        VK_CAST(PFN_vkGetPhysicalDeviceSurfacePresentModesKHR_, vk_offload.real_gipa(inst, "vkGetPhysicalDeviceSurfacePresentModesKHR")) : NULL;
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

VkResult_ wrap_vkCreateSwapchainKHR(VkDevice_ device,
                                            const VkSwapchainCreateInfoKHR_ *pCreateInfo,
                                            const void *pAllocator,
                                            VkSwapchainKHR_ *pSwapchain)
{
    TrackedDevice *td = find_device(device);
    if (!td || !pCreateInfo || !pSwapchain) {
        return -1;
    }
    TrackedSurface *ts = find_surface(pCreateInfo->surface);
    VkInstance_ inst = td->instance ? td->instance : resolve_instance_for_gpu(td->gpu);
    PFN_vkCreateSwapchainKHR_ p_real =
        (vk_offload.real_gipa && inst)
            ? VK_CAST(PFN_vkCreateSwapchainKHR_,
                      vk_offload.real_gipa(inst, "vkCreateSwapchainKHR"))
            : td->real_create_swapchain;

    /* Prefer the driver's real headless swapchain when it advertises support.
     * ICDs that reject headless WSI entirely (NVIDIA 470 returns -7 even for
     * the capability query) fall through to the emulated swapchain below. */
    bool real_caps_ok = false;
    if (ts && real_surface_supported(td->gpu, pCreateInfo->surface) != 0 &&
        vk_offload.real_gipa && inst && td->gpu) {
        PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR_ p_caps =
            VK_CAST(PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR_,
                    vk_offload.real_gipa(inst, "vkGetPhysicalDeviceSurfaceCapabilitiesKHR"));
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
                real_sc->next = vk_offload.swapchains;
                vk_offload.swapchains = real_sc;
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
        int mtype = find_device_mem_type(td, req.memoryTypeBits);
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
    sc->next = vk_offload.swapchains;
    vk_offload.swapchains = sc;
    *pSwapchain = sc->swapchain;
    return VK_SUCCESS;
}

VkResult_ wrap_vkGetSwapchainImagesKHR(VkDevice_ device,
                                               VkSwapchainKHR_ swapchain,
                                               uint32_t *pSwapchainImageCount,
                                               VkImage_ *pSwapchainImages)
{
    TrackedSwapchain *sc = find_swapchain(swapchain);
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
    TrackedDevice *td = find_device(device);
    if (td && td->real_get_swapchain_images) {
        return td->real_get_swapchain_images(device, swapchain, pSwapchainImageCount, pSwapchainImages);
    }
    return -1;
}

void wrap_vkDestroySwapchainKHR(VkDevice_ device,
                                       VkSwapchainKHR_ swapchain,
                                       const void *pAllocator)
{
    bool emulated = false;
    TrackedSwapchain **pp = &vk_offload.swapchains;
    while (*pp) {
        TrackedSwapchain *sc = *pp;
        if (sc->swapchain == swapchain) {
            emulated = sc->emulated;
            *pp = sc->next;
            free_tracked_swapchain(sc);
            break;
        }
        pp = &sc->next;
    }
    if (!emulated) {
        TrackedDevice *td = find_device(device);
        if (td && td->real_destroy_swapchain) {
            td->real_destroy_swapchain(device, swapchain, pAllocator);
        }
    }
}

VkResult_ wrap_vkAcquireNextImageKHR(VkDevice_ device,
                                            VkSwapchainKHR_ swapchain,
                                            uint64_t timeout,
                                            VkSemaphore_ semaphore,
                                            VkFence_ fence,
                                            uint32_t *pImageIndex)
{
    (void)timeout;
    TrackedSwapchain *sc = find_swapchain(swapchain);
    if (!sc || !sc->emulated) {
        TrackedDevice *td = find_device(device);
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

    VkQueue_ queue = pick_acquire_queue(sc->dev);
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

VkResult_ wrap_vkQueuePresentKHR(VkQueue_ queue, const VkPresentInfoKHR_ *pPresentInfo)
{
    PFN_vkQueuePresentKHR_ p_present = NULL;
    if (pPresentInfo && pPresentInfo->swapchainCount > 0 && pPresentInfo->pSwapchains) {
        TrackedSwapchain *sc0 = find_swapchain(pPresentInfo->pSwapchains[0]);
        if (sc0 && sc0->dev) {
            p_present = sc0->dev->real_queue_present;
        }
    }
    if (!p_present && vk_offload.devices) {
        p_present = vk_offload.devices->real_queue_present;
    }
    bool all_emulated = pPresentInfo && pPresentInfo->swapchainCount > 0 &&
                        pPresentInfo->pSwapchains;
    if (all_emulated) {
        for (uint32_t i = 0; i < pPresentInfo->swapchainCount; i++) {
            TrackedSwapchain *sc = find_swapchain(pPresentInfo->pSwapchains[i]);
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
        TrackedSwapchain *sc = find_swapchain(pPresentInfo->pSwapchains[i]);
        if (sc && sc->window) {
            VkSemaphore_ out_sem = 0;
            if (readback_swapchain_to_window_fb(sc, pPresentInfo->pImageIndices[i], queue,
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

void wrap_vkGetDeviceQueue(VkDevice_ device,
                                  uint32_t queueFamilyIndex,
                                  uint32_t queueIndex,
                                  VkQueue_ *pQueue)
{
    TrackedDevice *td = find_device(device);
    if (td && td->real_get_device_queue) {
        td->real_get_device_queue(device, queueFamilyIndex, queueIndex, pQueue);
        if (pQueue && *pQueue) {
            track_device_queue(td, *pQueue, queueFamilyIndex);
        }
    }
}

void wrap_vkGetDeviceQueue2(VkDevice_ device,
                                   const VkDeviceQueueInfo2_ *pQueueInfo,
                                   VkQueue_ *pQueue)
{
    TrackedDevice *td = find_device(device);
    if (td && td->real_get_device_queue2) {
        td->real_get_device_queue2(device, pQueueInfo, pQueue);
        if (pQueue && *pQueue && pQueueInfo) {
            track_device_queue(td, *pQueue, pQueueInfo->queueFamilyIndex);
        }
    }
}
