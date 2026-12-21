/* SDLop - wrapped Vulkan entry points for offload. Split from
   sdlop_vk_offload.c at its section banners. */
#include "sdlop_vk_offload_internal.h"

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
    TrackedSwapchain **spp = &vk_offload.swapchains;
    while (*spp) {
        TrackedSwapchain *sc = *spp;
        if (sc->dev && sc->dev->device == device) {
            *spp = sc->next;
            free_tracked_swapchain(sc);
        } else {
            spp = &sc->next;
        }
    }

    TrackedDevice *td = NULL;
    TrackedDevice **dpp = &vk_offload.devices;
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
    TrackedDevice *td = find_device(device);
    if (!td || !td->real_gdpa) {
        VkInstance_ inst = (td && td->instance) ? td->instance : vk_offload.instance;
        return (vk_offload.real_gipa && inst) ? vk_offload.real_gipa(inst, pName) : NULL;
    }
    if (vk_offload.active) {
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
    if (!vk_offload.real_gipa) {
        return -1;
    }
    PFN_vkCreateInstance_ p_real =
        VK_CAST(PFN_vkCreateInstance_, vk_offload.real_gipa(NULL, "vkCreateInstance"));
    if (!p_real) {
        return -1;
    }
    VkResult_ res = p_real(pCreateInfo, pAllocator, pInstance);
    if (res == VK_SUCCESS && pInstance && *pInstance) {
        vk_offload.instance = *pInstance;
    }
    return res;
}

static void wrap_vkDestroyInstance(VkInstance_ instance, const void *pAllocator)
{
    if (vk_offload.real_gipa && instance) {
        PFN_vkDestroyInstance_ p_real =
            VK_CAST(PFN_vkDestroyInstance_, vk_offload.real_gipa(instance, "vkDestroyInstance"));
        if (p_real) {
            p_real(instance, pAllocator);
        }
    }
    untrack_gpus_for_instance(instance);
    if (vk_offload.instance == instance) {
        vk_offload.instance = NULL;
    }
}

static VkResult_ wrap_vkCreateDevice(VkPhysicalDevice_ physicalDevice,
                                     const VkDeviceCreateInfo_ *pCreateInfo,
                                     const void *pAllocator,
                                     VkDevice_ *pDevice)
{
    VkInstance_ inst = resolve_instance_for_gpu(physicalDevice);
    if (!vk_offload.real_gipa || !inst) {
        return -1;
    }
    PFN_vkCreateDevice_ p_real =
        VK_CAST(PFN_vkCreateDevice_, vk_offload.real_gipa(inst, "vkCreateDevice"));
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
                vk_offload.real_gipa(inst, "vkGetPhysicalDeviceQueueFamilyProperties"));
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

    td->real_gdpa = VK_CAST(PFN_vkGetDeviceProcAddr_, vk_offload.real_gipa(inst, "vkGetDeviceProcAddr"));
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
            bool ok = (qf < td->qf_count) ? is_transfer_capable_flags(td->qf_flags[qf]) : true;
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
                track_device_queue(td, td->transfer_queue, td->transfer_qf);
            }
        }
    }

    td->next = vk_offload.devices;
    vk_offload.devices = td;
    return res;
}

static PFN_vkVoid_ wrapped_vkGetInstanceProcAddr(VkInstance_ instance, const char *pName)
{
    if (!vk_offload.real_gipa || !pName) {
        return NULL;
    }
    if (instance) {
        vk_offload.instance = instance;
    }
    if (vk_offload.active) {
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
                return vk_offload.real_gipa(NULL, pName);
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
    return vk_offload.real_gipa(instance, pName);
}

SDL_FunctionPointer SDLOP_VulkanOffload_WrapGetInstanceProcAddr(SDL_FunctionPointer real_gipa)
{
    vk_offload.real_gipa = VK_CAST(PFN_vkGetInstanceProcAddr_, real_gipa);
    if (!real_gipa) {
        return NULL;
    }
    return VK_CAST(SDL_FunctionPointer, wrapped_vkGetInstanceProcAddr);
}

void SDLOP_VulkanOffload_Shutdown(void)
{
    while (vk_offload.swapchains) {
        TrackedSwapchain *sc = vk_offload.swapchains;
        vk_offload.swapchains = sc->next;
        free_tracked_swapchain(sc);
    }
    while (vk_offload.devices) {
        TrackedDevice *td = vk_offload.devices;
        vk_offload.devices = td->next;
        free_tracked_device_fields(td);
        free(td);
    }
    while (vk_offload.gpus) {
        TrackedPhysicalDevice *g = vk_offload.gpus;
        vk_offload.gpus = g->next;
        free(g);
    }
    while (vk_offload.surfaces) {
        TrackedSurface *ts = vk_offload.surfaces;
        vk_offload.surfaces = ts->next;
        free(ts);
    }
    vk_offload.instance = NULL;
    vk_offload.active = false;
    vk_offload.probed = false;
    vk_offload.cached_policy = SDLOP_VK_OFFLOAD_AUTO;
    vk_offload.cached_video = NULL;
    vk_offload.cached_decision = false;
}
