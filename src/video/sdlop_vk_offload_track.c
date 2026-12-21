/* SDLop - Vulkan offload tracking tables/helpers. Split from
   sdlop_vk_offload.c at its section banners. */
#include "sdlop_vk_offload_internal.h"
SDLOP_VkOffloadState vk_offload;

void track_gpu_instance(VkPhysicalDevice_ gpu, VkInstance_ instance)
{
    if (!gpu || !instance) {
        return;
    }
    for (TrackedPhysicalDevice *g = vk_offload.gpus; g; g = g->next) {
        if (g->gpu == gpu) {
            g->instance = instance;
            return;
        }
    }
    TrackedPhysicalDevice *g = (TrackedPhysicalDevice *)calloc(1, sizeof(*g));
    if (g) {
        g->gpu = gpu;
        g->instance = instance;
        g->next = vk_offload.gpus;
        vk_offload.gpus = g;
    }
}

VkInstance_ resolve_instance_for_gpu(VkPhysicalDevice_ gpu)
{
    for (TrackedPhysicalDevice *g = vk_offload.gpus; g; g = g->next) {
        if (g->gpu == gpu && g->instance) {
            return g->instance;
        }
    }
    return vk_offload.instance;
}

void untrack_gpus_for_instance(VkInstance_ instance)
{
    TrackedPhysicalDevice **pp = &vk_offload.gpus;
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

const char *const vk_offload_extensions[] = {
    "VK_KHR_surface",
    "VK_EXT_headless_surface",
    NULL
};

/* ------------------------------------------------------------------ */
/* Tracking helpers                                                    */
/* ------------------------------------------------------------------ */

TrackedSurface *find_surface(VkSurfaceKHR_ s)
{
    for (TrackedSurface *ts = vk_offload.surfaces; ts; ts = ts->next) {
        if (ts->surface == s) {
            return ts;
        }
    }
    return NULL;
}

TrackedDevice *find_device(VkDevice_ d)
{
    for (TrackedDevice *td = vk_offload.devices; td; td = td->next) {
        if (td->device == d) {
            return td;
        }
    }
    return NULL;
}

TrackedSwapchain *find_swapchain(VkSwapchainKHR_ sc)
{
    for (TrackedSwapchain *ts = vk_offload.swapchains; ts; ts = ts->next) {
        if (ts->swapchain == sc) {
            return ts;
        }
    }
    return NULL;
}

void track_device_queue(TrackedDevice *td, VkQueue_ queue, uint32_t family)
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

bool find_device_queue_family(TrackedDevice *td, VkQueue_ queue, uint32_t *family_out)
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

bool is_transfer_capable_flags(uint32_t qflags)
{
    return (qflags & (VK_QUEUE_TRANSFER_BIT | VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) != 0;
}

bool ensure_readback_sems(TrackedSwapchain *sc)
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

void destroy_swapchain_staging(TrackedSwapchain *ts)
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

void free_tracked_swapchain(TrackedSwapchain *ts)
{
    if (!ts) {
        return;
    }
    destroy_swapchain_staging(ts);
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
        vk_offload.real_gipa = (PFN_vkGetInstanceProcAddr_)real_gipa;
    }
    PFN_vkGetInstanceProcAddr_ gipa = vk_offload.real_gipa;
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
        ts->next = vk_offload.surfaces;
        vk_offload.surfaces = ts;
    }

    vk_offload.active = true;
    vk_offload.instance = (VkInstance_)instance;
    *surface = (Uint64)s;
    SDL_LogInfo(SDL_LOG_CATEGORY_VIDEO,
                "SDLop: Vulkan offload active on %s via VK_EXT_headless_surface",
                sdlop.video ? sdlop.video->name : "?");
    return true;
}

void SDLOP_VulkanOffload_NotifyDestroySurface(Uint64 surface)
{
    TrackedSurface **pp = &vk_offload.surfaces;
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
    for (TrackedSurface *ts = vk_offload.surfaces; ts; ts = ts->next) {
        if (ts->window == window) {
            ts->window = NULL;
        }
    }
    for (TrackedSwapchain *sc = vk_offload.swapchains; sc; sc = sc->next) {
        if (sc->window == window) {
            sc->window = NULL;
        }
    }
}
