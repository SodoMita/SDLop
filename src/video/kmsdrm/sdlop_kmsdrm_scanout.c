/*
  SDLop - KMSDRM framebuffer helpers, page flips, software scanout, split from sdlop_kmsdrm.c (SDL3 layout).

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/

/*
  SDLop - KMS/DRM video driver (Linux).

  A lean port of SDL3's kmsdrm backend, adapted to SDLop's architecture and
  extended with a zero-copy dumb-buffer software scanout (the wayland driver
  maps its shm buffer directly into the window surface; this driver does the
  same with dumb buffers, so pure software apps never need GBM or EGL).

  Two scanout paths per window:

  - software (default): double-buffered dumb buffers wrapped by an
    SDL_PIXELFORMAT_XRGB8888 surface (SDL_CreateSurfaceFrom, preallocated).
    SDL_UpdateWindowSurface = vsync page flip (drmModePageFlip) with a
    fallback to blocking drmModeSetCrtc when flips are unsupported or
    SDLOP_KMSDRM_NOFLIP=1 is set. No GL, no libgbm required.
  - GL (after SDL_GL_CreateContext): SDL3-style GBM surface + EGL + page
    flip. Requires libgbm + libEGL (dlopen-ed); created lazily so pure
    software apps work on GBM-less (e.g. no-virgl) setups.

  Environment hints:
    SDLOP_KMSDRM_DEVICE=<n|/dev/dri/cardN>  pick the DRM device (default: probe)
    SDLOP_KMSDRM_CONNECTOR=<substr>         pick the output by name, e.g. VGA, HDMI
    SDLOP_KMSDRM_NOFLIP=1                   never page flip; always drmModeSetCrtc
    SDLOP_KMSDRM_FLIP_TIMEOUT_MS=<n>        page flip wait timeout (default 1500)
    SDLOP_KMSDRM_REQUIRE_MASTER=0           do not require DRM master at startup
    SDLOP_KMSDRM_KEEP_MASTER=1              keep DRM master even when a Vulkan
                                            window asks for it (default: hand it
                                            over to VK_KHR_display)
    SDLOP_KMSDRM_VT_SWITCH=1                activate our VT on start; default is
                                            to render without switching so the
                                            user decides when to look
    $TTYNO=<n>                              run on tty<n> and switch to it
    SDLOP_KMSDRM_VT_TAKEOVER=0              leave the console alone entirely
                                            (KD_GRAPHICS/K_OFF/VT_PROCESS)
                                          (default: require it; SDL3 semantics)
    SDLOP_KMSDRM_DOUBLE_BUFFER=1           wait for the flip immediately after
                                          queueing it (GL path; SDL_HINT_VIDEO_DOUBLE_BUFFER)
    SDLOP_KMSDRM_ATOMIC=0                   never use DRM atomic modesetting; always the
                                          legacy drmModeSetCrtc/drmModePageFlip path
                                          (default: try atomic, fall back automatically)

  VRR is enabled automatically when the connector reports VRR_CAPABLE and is
  restored to its saved state on quit. Panel orientation is logged when set.
  VT switching (Ctrl+Alt+Fn) is handled with VT_PROCESS mode: scanout is torn
  down, the console goes back to KD_TEXT with its keyboard handler and the
  cursor plane is taken off on switch-away; presents are dropped until the
  acquire signal so the other VT keeps its terminal, and all of it is restored
  on switch-back. Starting never activates a VT on its own (SDLOP_KMSDRM_VT_SWITCH
  or $TTYNO ask for that): the picture appears on the VT the user is on.
  Vulkan windows (SDL_WINDOW_VULKAN) get a VK_KHR_display surface and own the
  output; the dumb/GL paths re-acquire master in kmsdrm_CreateWindow().

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/

#ifndef _GNU_SOURCE
#define _GNU_SOURCE  /* for SIGRTMIN/SIGRTMAX in VT signal setup */
#endif

#include "sdlop_kmsdrm.h"
#include "internal/sdlop_vt.h"
#include "../sdlop_xcursor.h"
#include "../sdlop_gl_offload.h"
#include "../sdlop_vk_offload.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#ifdef __linux__
#include <sys/epoll.h>
#include <linux/kd.h>
#include <linux/vt.h>
#include <linux/netlink.h>
#include <sys/sysmacros.h>
#include <linux/major.h>
#endif
#include <unistd.h>
#if !defined(_MSC_VER) /* no <strings.h> on MSVC; sdlop_msvc_compat.h provides the macros */
#include <strings.h>
#endif
#include <stdarg.h>
#include <limits.h>


/* ------------------------------------------------------------------ */
/* Framebuffer helpers                                                 */
/* ------------------------------------------------------------------ */

static void KMSDRM_FBDestroyCallback(struct gbm_bo *bo, void *data)
{
    (void)bo;
    KMSDRM_FBInfo *fb_info = (KMSDRM_FBInfo *)data;
    if (fb_info) {
        if (fb_info->drm_fd >= 0 && fb_info->fb_id != 0) {
            SDLOP_DRM_drmModeRmFB(fb_info->drm_fd, fb_info->fb_id);
        }
        free(fb_info);
    }
}

KMSDRM_DeviceData *KMSDRM_GetDevice(void)
{
    return &kmsdrm;
}

void KMSDRM_DestroySwScanout(SDL_Window *window)
{
    KMSDRM_WindowData *windata = (KMSDRM_WindowData *)window->driverdata;
    if (windata) {
        kmsdrm_destroy_dumb(&kmsdrm, windata);
    }
}

static uint32_t kmsdrm_add_fb(int fd, uint32_t w, uint32_t h, uint32_t stride,
                              uint32_t handle, uint32_t fourcc)
{
    uint32_t fb = 0;
    if (SDLOP_DRM_drmModeAddFB2) {
        uint32_t handles[4] = { handle, 0, 0, 0 };
        uint32_t pitches[4] = { stride, 0, 0, 0 };
        uint32_t offsets[4] = { 0, 0, 0, 0 };
        if (SDLOP_DRM_drmModeAddFB2(fd, w, h, fourcc, handles, pitches, offsets, &fb, 0) == 0) {
            return fb;
        }
        fb = 0;
    }
    if (SDLOP_DRM_drmModeAddFB(fd, w, h, 24, 32, stride, handle, &fb) == 0) {
        return fb;
    }
    return 0;
}

KMSDRM_FBInfo *KMSDRM_FBFromBO(int drm_fd, struct gbm_bo *bo)
{
    if (!SDLOP_GBM_Available()) {
        return NULL;
    }

    /* reuse an FB already attached to this BO */
    KMSDRM_FBInfo *fb_info = (KMSDRM_FBInfo *)SDLOP_GBM_gbm_bo_get_user_data(bo);
    if (fb_info) {
        return fb_info;
    }

    fb_info = (KMSDRM_FBInfo *)calloc(1, sizeof(KMSDRM_FBInfo));
    if (!fb_info) {
        return NULL;
    }
    fb_info->drm_fd = drm_fd;

    unsigned w = SDLOP_GBM_gbm_bo_get_width(bo);
    unsigned h = SDLOP_GBM_gbm_bo_get_height(bo);
    uint32_t format = SDLOP_GBM_gbm_bo_get_format(bo);

    int rc = -1;
    uint32_t strides[4] = { 0 }, handles[4] = { 0 }, offsets[4] = { 0 };
    uint64_t modifiers[4] = { 0 };
    int num_planes = 0;

    modifiers[0] = SDLOP_GBM_gbm_bo_get_modifier ? SDLOP_GBM_gbm_bo_get_modifier(bo) : 0;
    num_planes = SDLOP_GBM_gbm_bo_get_plane_count ? SDLOP_GBM_gbm_bo_get_plane_count(bo) : 1;
    if (num_planes < 1) {
        num_planes = 1;
    }
    if (num_planes > 4) {
        num_planes = 4;
    }
    for (int i = 0; i < num_planes; i++) {
        strides[i] = SDLOP_GBM_gbm_bo_get_stride_for_plane ? SDLOP_GBM_gbm_bo_get_stride_for_plane(bo, i) : SDLOP_GBM_gbm_bo_get_stride(bo);
        handles[i] = SDLOP_GBM_gbm_bo_get_handle_for_plane ? SDLOP_GBM_gbm_bo_get_handle_for_plane(bo, i).u32 : SDLOP_GBM_gbm_bo_get_handle(bo).u32;
        offsets[i] = SDLOP_GBM_gbm_bo_get_offset ? SDLOP_GBM_gbm_bo_get_offset(bo, i) : 0;
        modifiers[i] = modifiers[0];
    }

    uint32_t flags = 0;
    if (modifiers[0] && modifiers[0] != DRM_FORMAT_MOD_INVALID) {
        flags = DRM_MODE_FB_MODIFIERS;
    }
    if (SDLOP_DRM_drmModeAddFB2WithModifiers) {
        rc = SDLOP_DRM_drmModeAddFB2WithModifiers(drm_fd, w, h, format, handles, strides, offsets,
                                                  modifiers, &fb_info->fb_id, flags);
    }
    if (rc < 0) {
        strides[0] = SDLOP_GBM_gbm_bo_get_stride(bo);
        handles[0] = SDLOP_GBM_gbm_bo_get_handle(bo).u32;
        uint32_t offs[4] = { 0, 0, 0, 0 };
        uint32_t fmt_handles[4] = { handles[0], 0, 0, 0 };
        uint32_t fmt_pitches[4] = { strides[0], 0, 0, 0 };
        rc = -1;
        if (SDLOP_DRM_drmModeAddFB2) {
            rc = SDLOP_DRM_drmModeAddFB2(drm_fd, w, h, format, fmt_handles, fmt_pitches, offs,
                                         &fb_info->fb_id, 0);
        }
        if (rc < 0) {
            rc = SDLOP_DRM_drmModeAddFB(drm_fd, w, h, 24, 32, strides[0], handles[0], &fb_info->fb_id);
        }
    }
    if (rc < 0) {
        free(fb_info);
        return NULL;
    }

    SDLOP_GBM_gbm_bo_set_user_data(bo, fb_info, KMSDRM_FBDestroyCallback);
    return fb_info;
}

/* ------------------------------------------------------------------ */
/* Page flips                                                          */
/*                                                                     */
/* The kernel keeps the flip cookie until the event arrives. A bool in
 * the window is not enough: a late event would clear a newer flip, and
 * a timeout would leave the kernel holding a pointer to freed memory.
 * Every flip gets its own heap object, matched by the kernel cookie.  */
/* ------------------------------------------------------------------ */

static KMSDRM_Flip *kmsdrm_flip_alloc(KMSDRM_DeviceData *vid, KMSDRM_WindowData *windata)
{
    KMSDRM_DisplayData *dd = windata->display;
    if (windata->flip) {
        errno = EBUSY; /* wlroots-style guard: never queue a second flip */
        return NULL;
    }
    if (!dd || !dd->crtc) {
        errno = ENODEV;
        return NULL;
    }
    KMSDRM_Flip *flip = (KMSDRM_Flip *)calloc(1, sizeof(*flip));
    if (!flip) {
        errno = ENOMEM;
        return NULL;
    }
    flip->crtc_id = dd->crtc->crtc_id;
    flip->window = windata;
    flip->next = vid->flips;
    vid->flips = flip;
    windata->flip = flip;
    return flip;
}

static void kmsdrm_flip_unlink(KMSDRM_DeviceData *vid, KMSDRM_Flip *flip)
{
    KMSDRM_Flip **link = &vid->flips;
    while (*link) {
        if (*link == flip) {
            *link = flip->next;
            flip->next = NULL;
            return;
        }
        link = &(*link)->next;
    }
}

static void kmsdrm_flip_free(KMSDRM_DeviceData *vid, KMSDRM_Flip *flip)
{
    if (!flip) {
        return;
    }
    kmsdrm_flip_unlink(vid, flip);
    if (flip->window && flip->window->flip == flip) {
        flip->window->flip = NULL;
    }
    free(flip);
}

/* Free resources of windows that were destroyed while their flip was still
 * in flight. This runs only after the kernel has signalled the cookie. */
 void kmsdrm_flip_reap(KMSDRM_DeviceData *vid)
{
    KMSDRM_Flip **link = &vid->flips;
    while (*link) {
        KMSDRM_Flip *flip = *link;
        if (!flip->abandoned || !flip->done) {
            link = &flip->next;
            continue;
        }
        *link = flip->next;
        KMSDRM_WindowData *windata = flip->window;
        free(flip);
        if (windata) {
            KMSDRM_DestroyGLSurfaces(windata);
            kmsdrm_destroy_dumb(vid, windata);
            free(windata);
        }
    }
}

/* Free all flip cookies at shutdown: the DRM fd is about to close, so no
 * further events can arrive to reap abandoned ones. */
 void kmsdrm_flip_drain(KMSDRM_DeviceData *vid)
{
    KMSDRM_Flip *flip = vid->flips;
    while (flip) {
        KMSDRM_Flip *next = flip->next;
        KMSDRM_WindowData *windata = flip->window;
        bool abandoned = flip->abandoned;
        free(flip);
        if (windata && abandoned) {
            KMSDRM_DestroyGLSurfaces(windata);
            kmsdrm_destroy_dumb(vid, windata);
            free(windata);
        }
        flip = next;
    }
    vid->flips = NULL;
    for (SDL_Window *w = sdlop.windows; w; w = w->next) {
        KMSDRM_WindowData *windata = (KMSDRM_WindowData *)w->driverdata;
        if (windata && windata->flip) {
            windata->flip = NULL;
        }
    }
}

int KMSDRM_QueueFlip(KMSDRM_DeviceData *vid, KMSDRM_WindowData *windata,
                     uint32_t fb_id, bool use_atomic, uint32_t page_flip_flags)
{
    KMSDRM_Flip *flip = kmsdrm_flip_alloc(vid, windata);
    if (!flip) {
        return -1; /* errno set by kmsdrm_flip_alloc */
    }
    int ret;
    if (use_atomic) {
        ret = KMSDRM_AtomicFlip(vid, windata->display, fb_id, flip);
    } else {
        ret = SDLOP_DRM_drmModePageFlip(vid->drm_fd, flip->crtc_id, fb_id,
                                        page_flip_flags, flip);
    }
    if (ret != 0) {
        int err = errno;
        kmsdrm_flip_free(vid, flip);
        errno = err;
    }
    return ret;
}

void KMSDRM_FlipHandler(int fd, unsigned int frame, unsigned int sec, unsigned int usec,
                        unsigned int crtc_id, void *data)
{
    (void)fd; (void)frame; (void)sec; (void)usec; (void)crtc_id;
    if (data) {
        ((KMSDRM_Flip *)data)->done = true;
    }
}

bool KMSDRM_WaitPageflip(KMSDRM_DeviceData *viddata, KMSDRM_WindowData *windata, int timeout_ms)
{
    KMSDRM_Flip *flip = windata->flip;
    if (!flip) {
        return true;
    }
    drmEventContext ev = { 0 };
    struct pollfd pfd = { 0 };
    int elapsed = 0;
    const int step_ms = 10;

    ev.version = DRM_EVENT_CONTEXT_VERSION;
    ev.page_flip_handler2 = KMSDRM_FlipHandler;

    pfd.fd = viddata->drm_fd;
    pfd.events = POLLIN;

    /* A previous wait already timed out on this flip. Do not stall every
     * subsequent frame for the full timeout: drain non-blocking and report
     * the still-pending flip. The cookie stays alive for PumpEvents/quit. */
    if (flip->timed_out && !flip->done) {
        pfd.revents = 0;
        if (poll(&pfd, 1, 0) > 0 && (pfd.revents & POLLIN)) {
            SDLOP_DRM_drmHandleEvent(viddata->drm_fd, &ev);
        }
        if (!flip->done) {
            return false;
        }
    }

    while (!flip->done) {
        pfd.revents = 0;
        int ret = poll(&pfd, 1, timeout_ms < 0 ? -1 : step_ms);

        if (ret < 0) {
            if (errno == EINTR) {
                continue;
            }
            SDL_LogError(SDL_LOG_CATEGORY_VIDEO, "KMSDRM: poll error waiting for page flip");
            return false; /* keep the cookie: the kernel may still signal it */
        }
        if (timeout_ms >= 0 && ret == 0) {
            elapsed += step_ms;
            if (elapsed >= timeout_ms) {
                if (!flip->timed_out) {
                    SDL_LogError(SDL_LOG_CATEGORY_VIDEO,
                                 "KMSDRM: page flip did not complete within %d ms; "
                                 "keeping the cookie until its event arrives", timeout_ms);
                    flip->timed_out = true;
                }
                return false;
            }
        }
        if (pfd.revents & (POLLHUP | POLLERR | POLLNVAL)) {
            SDL_LogError(SDL_LOG_CATEGORY_VIDEO,
                         "KMSDRM: DRM fd hung up or invalid (revents=0x%x) while waiting for page flip",
                         pfd.revents);
            return false;
        }
        if (pfd.revents & POLLIN) {
            SDLOP_DRM_drmHandleEvent(viddata->drm_fd, &ev);
        }
    }

    kmsdrm_flip_free(viddata, flip);
    kmsdrm_flip_reap(viddata);
    return true;
}

/* ------------------------------------------------------------------ */
/* Software (dumb buffer) scanout                                      */
/* ------------------------------------------------------------------ */

 void kmsdrm_destroy_dumb(KMSDRM_DeviceData *vid, KMSDRM_WindowData *windata)
{
    for (int i = 0; i < 2; i++) {
        if (windata->sw_map[i]) {
            munmap(windata->sw_map[i], (size_t)windata->sw_size);
            windata->sw_map[i] = NULL;
        }
        if (windata->sw_fb_id[i]) {
            SDLOP_DRM_drmModeRmFB(vid->drm_fd, windata->sw_fb_id[i]);
            windata->sw_fb_id[i] = 0;
        }
        if (windata->sw_handle[i]) {
            SDLOP_DRM_drmModeDestroyDumbBuffer(vid->drm_fd, windata->sw_handle[i]);
            windata->sw_handle[i] = 0;
        }
    }
    windata->sw_active = false;
    windata->sw_pitch = 0;
    windata->sw_size = 0;
    windata->sw_draw = 0;
    windata->sw_front = -1;
    windata->sw_cursor_blended = false;
}

 bool kmsdrm_create_dumb(KMSDRM_DeviceData *vid, KMSDRM_WindowData *windata, uint32_t w, uint32_t h)
{
    /* Build the new scanout in local state first. The old dumb buffers -
     * and with them the cached window surface - stay valid until every
     * step has succeeded, so a failure here leaves the window usable
     * instead of dangling the cached surface at unmapped memory. */
    uint32_t new_handle[2] = { 0, 0 }, new_fb[2] = { 0, 0 };
    void *new_map[2] = { NULL, NULL };
    int new_pitch = 0;
    uint64_t new_size = 0;

    for (int i = 0; i < 2; i++) {
        uint32_t handle = 0, pitch = 0;
        uint64_t size = 0;
        int ret = SDLOP_DRM_drmModeCreateDumbBuffer(vid->drm_fd, w, h, 32, 0, &handle, &pitch, &size);
        if (ret != 0) {
            SDL_SetError("drmModeCreateDumbBuffer(%ux%u) failed: %s", w, h, strerror(errno));
            goto failed;
        }
        if (i == 0) { /* both buffers are identical in layout */
            new_pitch = (int)pitch;
            new_size = size;
        }
        uint64_t map_offset = 0;
        if (SDLOP_DRM_drmModeMapDumbBuffer(vid->drm_fd, handle, &map_offset) != 0) {
            SDL_SetError("drmModeMapDumbBuffer failed: %s", strerror(errno));
            SDLOP_DRM_drmModeDestroyDumbBuffer(vid->drm_fd, handle);
            goto failed;
        }
        void *p = mmap(NULL, (size_t)size, PROT_READ | PROT_WRITE, MAP_SHARED, vid->drm_fd, (off_t)map_offset);
        if (p == MAP_FAILED) {
            SDL_SetError("mmap dumb buffer failed: %s", strerror(errno));
            SDLOP_DRM_drmModeDestroyDumbBuffer(vid->drm_fd, handle);
            goto failed;
        }
        uint32_t fb = kmsdrm_add_fb(vid->drm_fd, w, h, pitch, handle, DRM_FORMAT_XRGB8888);
        if (!fb) {
            SDL_SetError("drmModeAddFB failed for dumb buffer");
            munmap(p, (size_t)size);
            SDLOP_DRM_drmModeDestroyDumbBuffer(vid->drm_fd, handle);
            goto failed;
        }
        memset(p, 0, (size_t)size);
        new_handle[i] = handle;
        new_map[i] = p;
        new_fb[i] = fb;
    }

    /* everything is in place: drop the old scanout and adopt the new one */
    kmsdrm_destroy_dumb(vid, windata);
    for (int i = 0; i < 2; i++) {
        windata->sw_handle[i] = new_handle[i];
        windata->sw_fb_id[i] = new_fb[i];
        windata->sw_map[i] = new_map[i];
    }
    windata->sw_pitch = new_pitch;
    windata->sw_size = new_size;
    windata->sw_draw = 0;
    windata->sw_front = -1;
    windata->sw_cursor_blended = false;
    windata->sw_active = true;
    return true;

failed:
    /* destroy only the partial new scanout; the old one is untouched */
    for (int i = 0; i < 2; i++) {
        if (new_map[i]) {
            munmap(new_map[i], (size_t)new_size);
        }
        if (new_fb[i]) {
            SDLOP_DRM_drmModeRmFB(vid->drm_fd, new_fb[i]);
        }
        if (new_handle[i]) {
            SDLOP_DRM_drmModeDestroyDumbBuffer(vid->drm_fd, new_handle[i]);
        }
    }
    return false;
}

/* Fill both dumb buffers with a color (ARGB XRGB8888). */
 void kmsdrm_fill_sw(KMSDRM_WindowData *windata, uint32_t w, uint32_t h, uint32_t argb)
{
    for (int i = 0; i < 2; i++) {
        uint32_t *p = (uint32_t *)windata->sw_map[i];
        if (!p) {
            continue;
        }
        size_t pitch_pix = windata->sw_pitch / 4;
        for (uint32_t y = 0; y < h; y++) {
            uint32_t *row = p + (size_t)y * pitch_pix;
            for (uint32_t x = 0; x < w; x++) {
                row[x] = argb;
            }
        }
    }
}

static void kmsdrm_retarget_surface(SDL_Window *window, KMSDRM_WindowData *windata)
{
    if (!window->surface || !windata->sw_active) {
        return;
    }
    KMSDRM_DisplayData *dd = windata->display;
    window->surface->pixels = windata->sw_map[windata->sw_draw];
    window->surface->pitch = (int)windata->sw_pitch;
    if (window->surface->w != (int)dd->mode.hdisplay || window->surface->h != (int)dd->mode.vdisplay) {
        window->surface->w = (int)dd->mode.hdisplay;
        window->surface->h = (int)dd->mode.vdisplay;
        SDL_SetSurfaceClipRect(window->surface, NULL); /* the old clip may exceed the new size */
    }
}

/* Program the CRTC with the buffer the app just finished (first present,
 * after a mode change, or when page flips are unavailable/disabled). */
static bool kmsdrm_crtc_set(KMSDRM_DeviceData *vid, KMSDRM_WindowData *windata, uint32_t fb_id)
{
    KMSDRM_DisplayData *dd = windata->display;

    if (dd->atomic.available) {
        if (KMSDRM_AtomicModeset(vid, dd, fb_id)) {
            windata->crtc_programmed = true;
            windata->lost_master = false;
            return true;
        }
        int atomic_err = errno;
        SDL_LogWarn(SDL_LOG_CATEGORY_VIDEO,
                    "KMSDRM: atomic modeset failed (%s); falling back to drmModeSetCrtc",
                    strerror(atomic_err));
        if (is_permission_error(atomic_err)) {
            windata->lost_master = true;
        } else if (atomic_err == EINVAL || atomic_err == ENOSYS) {
            /* hard rejection: this driver will not do atomic for this
             * display either; stop paying for a failing ioctl per flip */
            windata->display->atomic.available = false;
        }
        /* fall through to the legacy path */
    }

    int ret = SDLOP_DRM_drmModeSetCrtc(vid->drm_fd, dd->crtc->crtc_id, fb_id, 0, 0,
                                       &dd->connector->connector_id, 1, &dd->mode);
    if (ret != 0) {
        int err = errno;
        if (is_permission_error(err)) {
            windata->lost_master = true;
        }
        return SDL_SetError("drmModeSetCrtc failed: %s", strerror(err));
    }
    windata->crtc_programmed = true;
    windata->lost_master = false;
    return true;
}

/* Present the buffer the app drew into. Returns true on success. */
 bool kmsdrm_present_sw(KMSDRM_DeviceData *vid, SDL_Window *window)
{
    KMSDRM_WindowData *windata = (KMSDRM_WindowData *)window->driverdata;
    /* Between RELDISP and the acquire signal the other VT owns the screen.
     * Presenting here would first fail with EPERM and then re-take master on
     * the next frame, putting our graphics back on the terminal's VT. */
    if (!vid->vt_active) {
        return true; /* drop the frame; the acquire handler asks for a redraw */
    }
    if (!windata->display || !windata->display->connected) {
        return SDL_SetError("KMSDRM: display disconnected (window has no live output)");
    }
    int idx = windata->sw_draw;
    uint32_t fb_id = windata->sw_fb_id[idx];

    /* KMS drivers without a cursor plane (some NVIDIA setups) reject the
     * legacy cursor ioctls. Composite the pointer into the dumb scanout so
     * offloaded Vulkan/GL still gets a visible cursor. */
    kmsdrm_blend_sw_cursor(windata);

    /* If we lost master earlier, try to get it back before programming */
    if (windata->lost_master) {
        if (!kmsdrm_ensure_master(vid)) {
            return SDL_SetError("KMSDRM: no DRM master on %s", vid->devpath);
        }
        windata->lost_master = false;
        windata->crtc_programmed = false; /* CRTC state unknown: reprogram */
    }

    /* Never reuse a buffer while the kernel can still flip to it. */
    if (windata->flip && !KMSDRM_WaitPageflip(vid, windata, flip_timeout_ms())) {
        return SDL_SetError("KMSDRM: previous page flip did not complete");
    }

    bool ok = false;
    const bool use_atomic = windata->display->atomic.available;
    if (!windata->crtc_programmed || vid->no_flip) {
        ok = kmsdrm_crtc_set(vid, windata, fb_id);
    } else {
        int ret = KMSDRM_QueueFlip(vid, windata, fb_id, use_atomic,
                                   DRM_MODE_PAGE_FLIP_EVENT);
        int err = errno;
        if (ret != 0 && err == EBUSY &&
            KMSDRM_WaitPageflip(vid, windata, flip_timeout_ms())) {
            ret = KMSDRM_QueueFlip(vid, windata, fb_id, use_atomic,
                                   DRM_MODE_PAGE_FLIP_EVENT);
            err = errno;
        }
        if (ret == 0) {
            ok = true;
        } else if (is_permission_error(err)) {
            windata->lost_master = true;
            ok = SDL_SetError("KMSDRM: flip failed: no DRM master (%s)", strerror(err));
        } else {
            /* EINVAL after a VT switch/hotplug means the CRTC state changed.
             * Recover with a full modeset; do not latch atomic off for a
             * transient failure. */
            if (!use_atomic && (err == EINVAL || err == ENOSYS)) {
                vid->no_flip = true;
            }
            SDL_LogWarn(SDL_LOG_CATEGORY_VIDEO,
                        "KMSDRM: flip failed (%s); falling back to modeset", strerror(err));
            /* A pending kernel flip must be reaped before a blocking modeset. */
            ok = windata->flip
                     ? SDL_SetError("KMSDRM: page flip still pending")
                     : kmsdrm_crtc_set(vid, windata, fb_id);
        }
    }

    /* Wait for the flip to land, then make the previously displayed buffer
     * the draw buffer. Synchronous vsync, same trade as GL swap with
     * swap interval 1. */
    if (ok && windata->flip && !KMSDRM_WaitPageflip(vid, windata, flip_timeout_ms())) {
        ok = false;
    }

    if (ok) {
        windata->sw_front = idx;
        windata->sw_draw = 1 - idx;
        windata->sw_cursor_blended = false;
        kmsdrm_retarget_surface(window, windata);
    }
    return ok;
}

bool KMSDRM_EnsureSwScanout(SDL_Window *window)
{
    KMSDRM_WindowData *windata = window ? (KMSDRM_WindowData *)window->driverdata : NULL;
    if (!windata || !windata->display) {
        return SDL_SetError("Invalid window");
    }
    if (windata->sw_active) {
        return true;
    }
    KMSDRM_DisplayData *dd = windata->display;
    if (!kmsdrm_create_dumb(&kmsdrm, windata, dd->mode.hdisplay, dd->mode.vdisplay)) {
        return false;
    }
    kmsdrm_fill_sw(windata, dd->mode.hdisplay, dd->mode.vdisplay, windata->clear_color);
    windata->crtc_programmed = false;
    return true;
}

bool KMSDRM_PresentSw(KMSDRM_DeviceData *vid, SDL_Window *window)
{
    return kmsdrm_present_sw(vid ? vid : &kmsdrm, window);
}

static void kmsdrm_destroy_surfaces(KMSDRM_DeviceData *vid, SDL_Window *window)
{
    KMSDRM_WindowData *windata = (KMSDRM_WindowData *)window->driverdata;
    if (!windata) {
        return;
    }

    /* A timed-out flip is still scanned out: keep the buffers alive until
     * its event arrives rather than freeing memory under the kernel. */
    if (windata->flip && !KMSDRM_WaitPageflip(vid, windata, 500)) {
        windata->egl_surface_dirty = true;
        windata->crtc_programmed = false;
        return;
    }

    /* GL side */
    if (windata->gs || windata->gl_offload_active) {
        KMSDRM_DestroyGLSurfaces(windata);
    }

    /* software side */
    kmsdrm_destroy_dumb(vid, windata);

    /* the CRTC keeps showing whatever FB it had; if nothing restores it the
     * next window/present will reprogram it. */
    windata->crtc_programmed = false;
    windata->sw_front = -1;
    windata->sw_cursor_blended = false;
}
void KMSDRM_DestroySurfaces(KMSDRM_DeviceData *vid, SDL_Window *window)
{
    kmsdrm_destroy_surfaces(vid, window);
}

/* Recreate scanout buffers for `mode` (a not-yet-committed mode change). */
bool KMSDRM_RecreateScanout(SDLop_VideoDevice *device, SDL_Window *window,
                            const drmModeModeInfo *mode)
{
    (void)device;
    KMSDRM_DeviceData *vid = &kmsdrm;
    KMSDRM_WindowData *windata = (KMSDRM_WindowData *)window->driverdata;
    if (!windata->display || !windata->display->connected) {
        return SDL_SetError("KMSDRM: display disconnected (window has no live output)");
    }

    if (windata->flip && !KMSDRM_WaitPageflip(vid, windata, 500)) {
        return SDL_SetError("KMSDRM: cannot change mode while a page flip is pending");
    }

    uint32_t w = mode->hdisplay, h = mode->vdisplay;

    if (windata->gl_active) {
        if (windata->gl_offload_active) {
            if (windata->gl_offload_prime) {
                void *saved_ctx = windata->gl_offload_ctx;
                KMSDRM_DestroyGLSurfaces(windata);
                windata->gl_active = true;
                windata->gl_offload_active = true;
                windata->gl_offload_prime = true;
                windata->gl_offload_ctx = saved_ctx;
                windata->egl_surface_dirty = true;
                KMSDRM_DeferEvent(window, KMSDRM_DEFER_SIZE);
                return true;
            }
            if (!kmsdrm_create_dumb(vid, windata, w, h)) {
                return false;
            }
            windata->crtc_programmed = false;
            if (windata->gl_offload_surface && windata->gl_offload_ctx) {
                if (!SDLOP_GLOffload_ResizeSurface(
                        (SDLOP_GLOffloadContext *)windata->gl_offload_ctx,
                        (SDLOP_GLOffloadSurface **)&windata->gl_offload_surface,
                        (int)w, (int)h)) {
                    return false;
                }
                windata->egl_surface_dirty = false;
            } else {
                windata->egl_surface_dirty = true;
            }
            KMSDRM_DeferEvent(window, KMSDRM_DEFER_SIZE);
            return true;
        }
        /* mode-sized GBM/EGL scanout is stale; drop it and let the GL
         * swap path recreate it at the new size */
        KMSDRM_DestroyGLSurfaces(windata);
        windata->gl_active = true;
        return true;
    }

    if (!kmsdrm_create_dumb(vid, windata, w, h)) {
        return false;
    }
    windata->crtc_programmed = false;

    /* resize the cached software surface to the new mode */
    if (window->surface) {
        SDL_Surface *old = window->surface;
        SDL_Surface *s = SDL_CreateSurfaceFrom((int)w, (int)h, SDL_PIXELFORMAT_XRGB8888,
                                               windata->sw_map[windata->sw_draw],
                                               (int)windata->sw_pitch);
        if (s) {
            window->surface = s;
            SDL_DestroySurface(old);
        } else {
            /* the old surface wraps the old dumb buffers, which are gone
             * now; drop it instead of leaving a pointer at unmapped memory
             * (SDL_GetWindowSurface recreates from the current buffers) */
            SDL_DestroySurface(old);
            window->surface = NULL;
            return SDL_SetError("KMSDRM: failed to rebuild the window surface");
        }
    }
    return true;
}
