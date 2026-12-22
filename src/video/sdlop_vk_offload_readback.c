/* SDLop - Platform-agnostic headless GPU Vulkan offload: staging readback into the software framebuffer. Zlib license, see LICENSE. */

#include "sdlop_vk_offload_internal.h"
#ifdef SDLop_VIDEO_WAYLAND
#include "wayland/sdlop_wayland_internal.h"
#endif
#if !defined(_MSC_VER) /* MSVC has no <strings.h>; the build force-includes sdlop_msvc_compat.h */
#include <strings.h>
#endif

/* ------------------------------------------------------------------ */
/* Staging readback into software framebuffer                          */
/* ------------------------------------------------------------------ */

static int find_host_mem_type(TrackedDevice *dev, uint32_t type_bits, bool *is_coherent_out)
{
    VkInstance_ inst = dev->instance ? dev->instance : SDLOP_resolve_instance_for_gpu(dev->gpu);
    if (!sdlop_vk_offload.real_gipa || !dev->gpu || !inst) {
        return -1;
    }
    PFN_vkGetPhysicalDeviceMemoryProperties_ p_memprops =
        VK_CAST(PFN_vkGetPhysicalDeviceMemoryProperties_, sdlop_vk_offload.real_gipa(inst, "vkGetPhysicalDeviceMemoryProperties"));
    if (!p_memprops) {
        return -1;
    }
    VkPhysicalDeviceMemoryProperties_ mp;
    memset(&mp, 0, sizeof(mp));
    p_memprops(dev->gpu, &mp);

    const uint32_t wanted = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    for (uint32_t i = 0; i < mp.memoryTypeCount && i < 32; i++) {
        if ((type_bits & (1u << i)) && ((mp.memoryTypes[i].propertyFlags & wanted) == wanted)) {
            if (is_coherent_out) {
                *is_coherent_out = true;
            }
            return (int)i;
        }
    }
    if (dev->p_invalidate_mapped_ranges) {
        for (uint32_t i = 0; i < mp.memoryTypeCount && i < 32; i++) {
            if ((type_bits & (1u << i)) &&
                ((mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) != 0)) {
                if (is_coherent_out) {
                    *is_coherent_out = false;
                }
                return (int)i;
            }
        }
    }
    return -1;
}

int SDLOP_find_device_mem_type(TrackedDevice *dev, uint32_t type_bits)
{
    VkInstance_ inst = dev->instance ? dev->instance : SDLOP_resolve_instance_for_gpu(dev->gpu);
    if (!sdlop_vk_offload.real_gipa || !dev->gpu || !inst) {
        return -1;
    }
    PFN_vkGetPhysicalDeviceMemoryProperties_ p_memprops =
        VK_CAST(PFN_vkGetPhysicalDeviceMemoryProperties_, sdlop_vk_offload.real_gipa(inst, "vkGetPhysicalDeviceMemoryProperties"));
    if (!p_memprops) {
        return -1;
    }
    VkPhysicalDeviceMemoryProperties_ mp;
    memset(&mp, 0, sizeof(mp));
    p_memprops(dev->gpu, &mp);

    for (uint32_t i = 0; i < mp.memoryTypeCount && i < 32; i++) {
        if ((type_bits & (1u << i)) &&
            (mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
            return (int)i;
        }
    }
    for (uint32_t i = 0; i < mp.memoryTypeCount && i < 32; i++) {
        if (type_bits & (1u << i)) {
            return (int)i;
        }
    }
    return -1;
}

static bool ensure_cmd_pool_and_bufs(TrackedDevice *d, uint32_t qf,
                                     VkCommandPool_ *pool_io, uint32_t *pool_qf_io,
                                     uint32_t count, VkCommandBuffer_ *bufs_out)
{
    if (*pool_io && *pool_qf_io != qf) {
        if (d->p_destroy_cmd_pool) {
            d->p_destroy_cmd_pool(d->device, *pool_io, NULL);
        }
        *pool_io = 0;
        for (uint32_t i = 0; i < count; i++) {
            bufs_out[i] = NULL;
        }
    }
    if (!*pool_io) {
        VkCommandPoolCreateInfo_ cpci;
        memset(&cpci, 0, sizeof(cpci));
        cpci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        cpci.queueFamilyIndex = qf;

        if (d->p_create_cmd_pool(d->device, &cpci, NULL, pool_io) != VK_SUCCESS || !*pool_io) {
            return false;
        }
        *pool_qf_io = qf;

        VkCommandBufferAllocateInfo_ cbai;
        memset(&cbai, 0, sizeof(cbai));
        cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        cbai.commandPool = *pool_io;
        cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cbai.commandBufferCount = count;

        if (d->p_alloc_cmd_bufs(d->device, &cbai, bufs_out) != VK_SUCCESS) {
            d->p_destroy_cmd_pool(d->device, *pool_io, NULL);
            *pool_io = 0;
            for (uint32_t i = 0; i < count; i++) {
                bufs_out[i] = NULL;
            }
            return false;
        }
        for (uint32_t i = 0; i < count; i++) {
            if (!bufs_out[i]) {
                d->p_destroy_cmd_pool(d->device, *pool_io, NULL);
                *pool_io = 0;
                return false;
            }
        }
    }
    return true;
}

static bool ensure_swapchain_staging(TrackedSwapchain *sc,
                                     uint32_t readback_qf,
                                     bool need_qfot,
                                     uint32_t present_qf)
{
    if (sc->staging_failed || !sc->dev || sc->width == 0 || sc->height == 0) {
        return false;
    }

    TrackedDevice *d = sc->dev;
    if (!d->p_create_buffer || !d->p_get_buf_mem_req || !d->p_alloc_mem ||
        !d->p_bind_buf_mem || !d->p_map_mem || !d->p_create_cmd_pool ||
        !d->p_alloc_cmd_bufs || !d->p_reset_cmd_buf || !d->p_begin_cmd_buf ||
        !d->p_end_cmd_buf || !d->p_cmd_barrier || !d->p_cmd_copy_img_to_buf ||
        !d->p_create_fence || !d->p_reset_fences || !d->p_wait_fences ||
        !d->p_create_sem || !d->p_destroy_sem || !d->p_queue_submit) {
        sc->staging_failed = true;
        return false;
    }

    if (!sc->staging_init) {
        VkDeviceSize_ bytes = (VkDeviceSize_)sc->width * (VkDeviceSize_)sc->height * 4u;

        VkBufferCreateInfo_ bci;
        memset(&bci, 0, sizeof(bci));
        bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bci.size = bytes;
        bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

        if (d->p_create_buffer(d->device, &bci, NULL, &sc->staging_buf) != VK_SUCCESS || !sc->staging_buf) {
            sc->staging_failed = true;
            return false;
        }

        VkMemoryRequirements_ req;
        memset(&req, 0, sizeof(req));
        d->p_get_buf_mem_req(d->device, sc->staging_buf, &req);

        bool is_coherent = true;
        int mtype = find_host_mem_type(d, req.memoryTypeBits, &is_coherent);
        if (mtype < 0) {
            SDLOP_destroy_swapchain_staging(sc);
            sc->staging_failed = true;
            return false;
        }
        sc->staging_coherent = is_coherent;

        VkMemoryAllocateInfo_ mai;
        memset(&mai, 0, sizeof(mai));
        mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        mai.allocationSize = req.size;
        mai.memoryTypeIndex = (uint32_t)mtype;

        if (d->p_alloc_mem(d->device, &mai, NULL, &sc->staging_mem) != VK_SUCCESS || !sc->staging_mem) {
            SDLOP_destroy_swapchain_staging(sc);
            sc->staging_failed = true;
            return false;
        }
        if (d->p_bind_buf_mem(d->device, sc->staging_buf, sc->staging_mem, 0) != VK_SUCCESS) {
            SDLOP_destroy_swapchain_staging(sc);
            sc->staging_failed = true;
            return false;
        }
        if (d->p_map_mem(d->device, sc->staging_mem, 0, bytes, 0, &sc->staging_mapped) != VK_SUCCESS ||
            !sc->staging_mapped) {
            SDLOP_destroy_swapchain_staging(sc);
            sc->staging_failed = true;
            return false;
        }

        VkFenceCreateInfo_ fci;
        memset(&fci, 0, sizeof(fci));
        fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        if (d->p_create_fence(d->device, &fci, NULL, &sc->fence) != VK_SUCCESS || !sc->fence) {
            SDLOP_destroy_swapchain_staging(sc);
            sc->staging_failed = true;
            return false;
        }

        sc->staging_size = bytes;
        sc->staging_init = true;
    }

    if (!SDLOP_ensure_readback_sems(sc)) {
        SDLOP_destroy_swapchain_staging(sc);
        sc->staging_failed = true;
        return false;
    }

    if (!ensure_cmd_pool_and_bufs(d, readback_qf, &sc->cmd_pool, &sc->cmd_pool_qf, 1, &sc->cmd_buf)) {
        SDLOP_destroy_swapchain_staging(sc);
        sc->staging_failed = true;
        return false;
    }

    if (need_qfot) {
        VkCommandBuffer_ pres_bufs[2] = { sc->pres_rel_cb, sc->pres_acq_cb };
        if (!ensure_cmd_pool_and_bufs(d, present_qf, &sc->pres_cmd_pool, &sc->pres_cmd_pool_qf, 2, pres_bufs)) {
            SDLOP_destroy_swapchain_staging(sc);
            sc->staging_failed = true;
            return false;
        }
        sc->pres_rel_cb = pres_bufs[0];
        sc->pres_acq_cb = pres_bufs[1];

        VkSemaphoreCreateInfo_ sci;
        memset(&sci, 0, sizeof(sci));
        sci.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
        if (!sc->qfot_rel_sem &&
            (d->p_create_sem(d->device, &sci, NULL, &sc->qfot_rel_sem) != VK_SUCCESS || !sc->qfot_rel_sem)) {
            SDLOP_destroy_swapchain_staging(sc);
            sc->staging_failed = true;
            return false;
        }
        if (!sc->qfot_acq_sem &&
            (d->p_create_sem(d->device, &sci, NULL, &sc->qfot_acq_sem) != VK_SUCCESS || !sc->qfot_acq_sem)) {
            SDLOP_destroy_swapchain_staging(sc);
            sc->staging_failed = true;
            return false;
        }
    }

    return true;
}

static void copy_vk_pixels_to_xrgb8888(const uint8_t *src,
                                       uint32_t src_w, uint32_t src_h,
                                       uint32_t format,
                                       void *dst_pixels, int dst_pitch,
                                       int dst_w, int dst_h)
{
    int copy_w = (int)src_w < dst_w ? (int)src_w : dst_w;
    int copy_h = (int)src_h < dst_h ? (int)src_h : dst_h;
    bool is_rgba = (format == VK_FORMAT_R8G8B8A8_UNORM || format == VK_FORMAT_R8G8B8A8_SRGB);
    size_t src_stride = (size_t)src_w * 4u;
    size_t row_bytes = (size_t)copy_w * 4u;
    uint8_t *dst_base = (uint8_t *)dst_pixels;

    for (int y = 0; y < copy_h; y++) {
        const uint8_t *src_row = src + (size_t)y * src_stride;
        uint8_t *dst_row = dst_base + (size_t)y * (size_t)dst_pitch;
        if (!is_rgba) {
            memcpy(dst_row, src_row, row_bytes);
        } else {
            uint32_t *dst32 = (uint32_t *)dst_row;
            for (int x = 0; x < copy_w; x++) {
                uint32_t r = src_row[x * 4 + 0];
                uint32_t g = src_row[x * 4 + 1];
                uint32_t b = src_row[x * 4 + 2];
                dst32[x] = 0xFF000000u | (r << 16) | (g << 8) | b;
            }
        }
    }
}

VkQueue_ SDLOP_pick_acquire_queue(TrackedDevice *d)
{
    if (!d) {
        return NULL;
    }
    if (d->transfer_queue) {
        return d->transfer_queue;
    }
    for (TrackedQueue *q = d->queues; q; q = q->next) {
        if (q->family < d->qf_count &&
            SDLOP_is_transfer_capable_flags(d->qf_flags[q->family])) {
            return q->queue;
        }
    }
    if (d->real_get_device_queue && d->qf_count > 0) {
        uint32_t qf = d->has_transfer_qf ? d->transfer_qf : 0;
        for (uint32_t i = 0; i < d->qf_count; i++) {
            if (SDLOP_is_transfer_capable_flags(d->qf_flags[i])) {
                qf = i;
                break;
            }
        }
        VkQueue_ q = NULL;
        d->real_get_device_queue(d->device, qf, 0, &q);
        if (q) {
            SDLOP_track_device_queue(d, q, qf);
        }
        return q;
    }
    return NULL;
}

static bool choose_readback_queue(TrackedDevice *d, TrackedSwapchain *sc, VkQueue_ present_queue,
                                  uint32_t *present_qf_out, uint32_t *readback_qf_out,
                                  VkQueue_ *readback_queue_out, bool *need_qfot_out)
{
    uint32_t present_qf = 0;
    bool know_present_qf = SDLOP_find_device_queue_family(d, present_queue, &present_qf);
    if (know_present_qf) {
        bool present_can_transfer = (present_qf < d->qf_count)
            ? SDLOP_is_transfer_capable_flags(d->qf_flags[present_qf])
            : true;
        if (present_can_transfer) {
            *present_qf_out = present_qf;
            *readback_qf_out = present_qf;
            *readback_queue_out = present_queue;
            *need_qfot_out = false;
            return true;
        }
        if (!d->has_transfer_qf || !d->transfer_queue) {
            return false;
        }
        *present_qf_out = present_qf;
        *readback_qf_out = d->transfer_qf;
        *readback_queue_out = d->transfer_queue;
        *need_qfot_out = !(sc->sharing_mode == VK_SHARING_MODE_CONCURRENT &&
                           sc->concurrent_has_transfer_qf);
        return true;
    }

    /* Refuse untracked queues rather than guessing a queue family index;
       submitting command buffers tagged with d->transfer_qf on a queue from
       another family violates Vulkan and can cause device loss. */
    return false;
}

bool SDLOP_readback_swapchain_to_window_fb(TrackedSwapchain *sc, uint32_t image_index,
                                            VkQueue_ present_queue,
                                            uint32_t in_wait_count,
                                            const VkSemaphore_ *in_wait_sems,
                                            VkSemaphore_ *out_sem)
{
    if (!sc || !sc->window || !sc->images || image_index >= sc->image_count) {
        return false;
    }
    if (!sdlop.video ||
        !sdlop.video->CreateWindowFramebuffer ||
        !sdlop.video->UpdateWindowFramebuffer) {
        return false;
    }

    TrackedDevice *d = sc->dev;
    uint32_t present_qf = 0, readback_qf = 0;
    VkQueue_ readback_queue = NULL;
    bool need_qfot = false;
    if (!choose_readback_queue(d, sc, present_queue, &present_qf, &readback_qf,
                               &readback_queue, &need_qfot)) {
        return false;
    }

    if (!ensure_swapchain_staging(sc, readback_qf, need_qfot, present_qf)) {
        return false;
    }

    /* Present-wait semaphores are per image: reusing one for another image
     * would signal it while the previous present may still be using it. */
    VkSemaphore_ rsem = sc->readback_sems[image_index];

    VkImage_ img = sc->images[image_index];

    if (d->p_reset_fences(d->device, 1, &sc->fence) != VK_SUCCESS ||
        d->p_reset_cmd_buf(sc->cmd_buf, 0) != VK_SUCCESS) {
        return false;
    }
    if (need_qfot &&
        (d->p_reset_cmd_buf(sc->pres_rel_cb, 0) != VK_SUCCESS ||
         d->p_reset_cmd_buf(sc->pres_acq_cb, 0) != VK_SUCCESS)) {
        return false;
    }

    VkCommandBufferBeginInfo_ cbbi;
    memset(&cbbi, 0, sizeof(cbbi));
    cbbi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    cbbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;

    if (need_qfot) {
        if (d->p_begin_cmd_buf(sc->pres_rel_cb, &cbbi) != VK_SUCCESS) {
            return false;
        }
        VkImageMemoryBarrier_ qf_rel;
        memset(&qf_rel, 0, sizeof(qf_rel));
        qf_rel.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        qf_rel.srcAccessMask = in_wait_count ? 0u : VK_ACCESS_MEMORY_WRITE_BIT;
        qf_rel.dstAccessMask = 0u;
        qf_rel.oldLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        qf_rel.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        qf_rel.srcQueueFamilyIndex = present_qf;
        qf_rel.dstQueueFamilyIndex = readback_qf;
        qf_rel.image = img;
        qf_rel.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        qf_rel.subresourceRange.levelCount = 1;
        qf_rel.subresourceRange.layerCount = 1;
        d->p_cmd_barrier(sc->pres_rel_cb,
                         VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                         VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                         0, 0, NULL, 0, NULL, 1, &qf_rel);
        if (d->p_end_cmd_buf(sc->pres_rel_cb) != VK_SUCCESS) {
            return false;
        }
    }

    if (d->p_begin_cmd_buf(sc->cmd_buf, &cbbi) != VK_SUCCESS) {
        return false;
    }

    VkImageMemoryBarrier_ to_src;
    memset(&to_src, 0, sizeof(to_src));
    to_src.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    to_src.srcAccessMask = (!need_qfot && !in_wait_count) ? VK_ACCESS_MEMORY_WRITE_BIT : 0u;
    to_src.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    to_src.oldLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    to_src.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    to_src.srcQueueFamilyIndex = need_qfot ? present_qf : VK_QUEUE_FAMILY_IGNORED;
    to_src.dstQueueFamilyIndex = need_qfot ? readback_qf : VK_QUEUE_FAMILY_IGNORED;
    to_src.image = img;
    to_src.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    to_src.subresourceRange.levelCount = 1;
    to_src.subresourceRange.layerCount = 1;

    d->p_cmd_barrier(sc->cmd_buf,
                     (!need_qfot && !in_wait_count) ? VK_PIPELINE_STAGE_ALL_COMMANDS_BIT
                                                    : VK_PIPELINE_STAGE_TRANSFER_BIT,
                     VK_PIPELINE_STAGE_TRANSFER_BIT,
                     0, 0, NULL, 0, NULL, 1, &to_src);

    VkBufferImageCopy_ region;
    memset(&region, 0, sizeof(region));
    region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    region.imageSubresource.layerCount = 1;
    region.imageExtent.width = sc->width;
    region.imageExtent.height = sc->height;
    region.imageExtent.depth = 1;

    d->p_cmd_copy_img_to_buf(sc->cmd_buf, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                             sc->staging_buf, 1, &region);

    if (!sc->staging_coherent) {
        VkMemoryBarrier_ host_mb;
        memset(&host_mb, 0, sizeof(host_mb));
        host_mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
        host_mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        host_mb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
        d->p_cmd_barrier(sc->cmd_buf,
                         VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_HOST_BIT,
                         0, 1, &host_mb, 0, NULL, 0, NULL);
    }

    VkImageMemoryBarrier_ to_present = to_src;
    to_present.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    to_present.dstAccessMask = 0u;
    to_present.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    to_present.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    to_present.srcQueueFamilyIndex = need_qfot ? readback_qf : VK_QUEUE_FAMILY_IGNORED;
    to_present.dstQueueFamilyIndex = need_qfot ? present_qf : VK_QUEUE_FAMILY_IGNORED;

    d->p_cmd_barrier(sc->cmd_buf,
                     VK_PIPELINE_STAGE_TRANSFER_BIT,
                     VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                     0, 0, NULL, 0, NULL, 1, &to_present);

    if (d->p_end_cmd_buf(sc->cmd_buf) != VK_SUCCESS) {
        return false;
    }

    if (need_qfot) {
        if (d->p_begin_cmd_buf(sc->pres_acq_cb, &cbbi) != VK_SUCCESS) {
            return false;
        }
        VkImageMemoryBarrier_ qf_acq;
        memset(&qf_acq, 0, sizeof(qf_acq));
        qf_acq.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        qf_acq.srcAccessMask = 0u;
        qf_acq.dstAccessMask = 0u;
        qf_acq.oldLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        qf_acq.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        qf_acq.srcQueueFamilyIndex = readback_qf;
        qf_acq.dstQueueFamilyIndex = present_qf;
        qf_acq.image = img;
        qf_acq.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        qf_acq.subresourceRange.levelCount = 1;
        qf_acq.subresourceRange.layerCount = 1;
        d->p_cmd_barrier(sc->pres_acq_cb,
                         VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                         VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                         0, 0, NULL, 0, NULL, 1, &qf_acq);
        if (d->p_end_cmd_buf(sc->pres_acq_cb) != VK_SUCCESS) {
            return false;
        }
    }

    VkFlags_ stack_stages[16];
    VkFlags_ *wait_stages = NULL;
    if (in_wait_count > 0) {
        wait_stages = (in_wait_count <= 16)
            ? stack_stages
            : (VkFlags_ *)calloc(in_wait_count, sizeof(VkFlags_));
        if (!wait_stages) {
            return false;
        }
        VkFlags_ st = need_qfot ? VK_PIPELINE_STAGE_ALL_COMMANDS_BIT : VK_PIPELINE_STAGE_TRANSFER_BIT;
        for (uint32_t i = 0; i < in_wait_count; i++) {
            wait_stages[i] = st;
        }
    }

    if (need_qfot) {
        VkSubmitInfo_ si1;
        memset(&si1, 0, sizeof(si1));
        si1.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        si1.waitSemaphoreCount = in_wait_count;
        si1.pWaitSemaphores = in_wait_sems;
        si1.pWaitDstStageMask = wait_stages;
        si1.commandBufferCount = 1;
        si1.pCommandBuffers = &sc->pres_rel_cb;
        si1.signalSemaphoreCount = 1;
        si1.pSignalSemaphores = &sc->qfot_rel_sem;
        VkResult_ sres = d->p_queue_submit(present_queue, 1, &si1, 0);
        if (wait_stages && wait_stages != stack_stages) {
            free(wait_stages);
        }
        if (sres != VK_SUCCESS) {
            return false;
        }

        VkFlags_ rel_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
        VkSubmitInfo_ si2;
        memset(&si2, 0, sizeof(si2));
        si2.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        si2.waitSemaphoreCount = 1;
        si2.pWaitSemaphores = &sc->qfot_rel_sem;
        si2.pWaitDstStageMask = &rel_stage;
        si2.commandBufferCount = 1;
        si2.pCommandBuffers = &sc->cmd_buf;
        si2.signalSemaphoreCount = 1;
        si2.pSignalSemaphores = &sc->qfot_acq_sem;
        if (d->p_queue_submit(readback_queue, 1, &si2, sc->fence) != VK_SUCCESS) {
            return false;
        }

        VkFlags_ acq_stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        VkSubmitInfo_ si3;
        memset(&si3, 0, sizeof(si3));
        si3.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        si3.waitSemaphoreCount = 1;
        si3.pWaitSemaphores = &sc->qfot_acq_sem;
        si3.pWaitDstStageMask = &acq_stage;
        si3.commandBufferCount = 1;
        si3.pCommandBuffers = &sc->pres_acq_cb;
        si3.signalSemaphoreCount = 1;
        si3.pSignalSemaphores = &rsem;
        if (d->p_queue_submit(present_queue, 1, &si3, 0) != VK_SUCCESS) {
            return false;
        }
    } else {
        VkSubmitInfo_ si;
        memset(&si, 0, sizeof(si));
        si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        si.waitSemaphoreCount = in_wait_count;
        si.pWaitSemaphores = in_wait_sems;
        si.pWaitDstStageMask = wait_stages;
        si.commandBufferCount = 1;
        si.pCommandBuffers = &sc->cmd_buf;
        si.signalSemaphoreCount = 1;
        si.pSignalSemaphores = &rsem;
        VkResult_ sres = d->p_queue_submit(readback_queue, 1, &si, sc->fence);
        if (wait_stages && wait_stages != stack_stages) {
            free(wait_stages);
        }
        if (sres != VK_SUCCESS) {
            return false;
        }
    }

    *out_sem = rsem;

    if (d->p_wait_fences(d->device, 1, &sc->fence, VK_TRUE, UINT64_MAX) != VK_SUCCESS) {
        return true; /* semaphore already chained; skip CPU blit */
    }

    SDL_Window *win = sc->window;
    int ww = win->w > 0 ? win->w : (int)sc->width;
    int wh = win->h > 0 ? win->h : (int)sc->height;
    if (win->surface && (win->surface->w != ww || win->surface->h != wh)) {
        if (sdlop.video->DestroyWindowFramebuffer) {
            sdlop.video->DestroyWindowFramebuffer(sdlop.video, win);
        } else {
            SDL_DestroySurface(win->surface);
            win->surface = NULL;
        }
    }
    if (!win->surface) {
        if (!sdlop.video->CreateWindowFramebuffer(sdlop.video, win, &win->surface)) {
            return true;
        }
    }
    if (!win->surface || !win->surface->pixels) {
        return true;
    }

    if (!sc->staging_coherent) {
        VkMappedMemoryRange_ range;
        memset(&range, 0, sizeof(range));
        range.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;
        range.memory = sc->staging_mem;
        range.offset = 0;
        range.size = VK_WHOLE_SIZE;
        if (!d->p_invalidate_mapped_ranges ||
            d->p_invalidate_mapped_ranges(d->device, 1, &range) != VK_SUCCESS) {
            return true;
        }
    }

    copy_vk_pixels_to_xrgb8888((const uint8_t *)sc->staging_mapped,
                               sc->width, sc->height, sc->format,
                               win->surface->pixels, win->surface->pitch,
                               win->surface->w, win->surface->h);

    SDL_Rect rect = { 0, 0, win->surface->w, win->surface->h };
    sdlop.video->UpdateWindowFramebuffer(sdlop.video, win, &rect, 1);
    SDLOP_SendWindowEvent(win, SDL_EVENT_WINDOW_EXPOSED, 0, 0);
    return true;
}
