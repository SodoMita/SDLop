/*
  SDLop - KMSDRM hardware + SDL cursors, split from sdlop_kmsdrm.c (SDL3 layout).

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
/* Hardware cursor (via GBM; unavailable -> cursor hidden, mouse fine) */
/* ------------------------------------------------------------------ */

static bool kmsdrm_ensure_gbm(void)
{
    KMSDRM_DeviceData *vid = &kmsdrm;
    if (vid->gbm_init && vid->gbm_dev) {
        return true;
    }
    if (!SDLOP_GBM_LoadSymbols()) {
        return false; /* software path still works; no cursor */
    }
    /* GBM device creation is harmless without master, but never re-take
     * master just to allocate a cursor while another VT is active. */
    if (vid->vt_active) {
        kmsdrm_ensure_master(vid);
    }
    vid->gbm_dev = SDLOP_GBM_gbm_create_device(vid->drm_fd);
    if (!vid->gbm_dev) {
        SDL_LogDebug(SDL_LOG_CATEGORY_VIDEO, "KMSDRM: gbm_create_device failed");
        return false;
    }
    vid->gbm_init = true;
    return true;
}

void KMSDRM_XCursorQuit(void)
{
    sdlop_cursor_theme_quit();
}

 void kmsdrm_cursor_state_reset(void);

/* SDL cursor image for the hardware cursor (premultiplied ARGB8888,
 * packed rows). kmsdrm_current_cursor NULL = default arrow. */
typedef struct KMSDRM_Cursor
{
    uint32_t *pixels;
    int w, h, hot_x, hot_y;
} KMSDRM_Cursor;

static KMSDRM_Cursor *kmsdrm_current_cursor = NULL;
static bool kmsdrm_cursor_hidden = false; /* SDL_HideCursor() */

 void kmsdrm_cursor_state_reset(void)
{
    kmsdrm_current_cursor = NULL; /* owned by its SDL_Cursor */
    kmsdrm_cursor_hidden = false;
}

 void kmsdrm_cursor_dumb_free(KMSDRM_DisplayData *dd)
{
    KMSDRM_DeviceData *vid = &kmsdrm;
    free(dd->cursor_shadow);
    dd->cursor_shadow = NULL;
    dd->cursor_shadow_size = 0;
    if (dd->cursor_map) {
        munmap(dd->cursor_map, dd->cursor_dumb_size);
        dd->cursor_map = NULL;
    }
    if (dd->cursor_dumb && SDLOP_DRM_drmModeDestroyDumbBuffer) {
        SDLOP_DRM_drmModeDestroyDumbBuffer(vid->drm_fd, dd->cursor_dumb);
    }
    dd->cursor_dumb = 0;
    dd->cursor_dumb_size = 0;
}
/* fill the cursor bo of a display with the current SDL cursor. The shared
 * bitmap helper gives KMSDRM and fbdev the same theme image and alpha. */
static bool kmsdrm_fill_cursor_bo(KMSDRM_DisplayData *dd)
{
    const uint64_t cw = dd->cursor_w, ch = dd->cursor_h;
    if (cw == 0 || ch == 0 || cw > SIZE_MAX / ch / sizeof(uint32_t)) {
        return false;
    }
    const size_t bytes = (size_t)cw * ch * sizeof(uint32_t);
    uint32_t *buf = calloc((size_t)cw * ch, sizeof(uint32_t));
    if (!buf) {
        return false;
    }
    int32_t hot_x = 0, hot_y = 0;
    const KMSDRM_Cursor *cur = kmsdrm_current_cursor;
    const struct sdlop_cursor_bitmap *bitmap = NULL;
    if (cur) {
        if (!cur->pixels || cur->w <= 0 || cur->h <= 0) {
            free(buf);
            return false;
        }
        /* larger images are clipped to the hardware cursor size (stock
         * SDL3 rejects them; a clipped cursor beats none) */
        const int w = cur->w < (int)cw ? cur->w : (int)cw;
        const int h = cur->h < (int)ch ? cur->h : (int)ch;
        for (int y = 0; y < h; y++) {
            memcpy(buf + (size_t)y * cw, cur->pixels + (size_t)y * cur->w, (size_t)w * 4);
        }
        hot_x = SDL_clamp(cur->hot_x, 0, w - 1);
        hot_y = SDL_clamp(cur->hot_y, 0, h - 1);
    } else {
        bitmap = sdlop_system_cursor_bitmap_fit(SDL_SYSTEM_CURSOR_DEFAULT, (int)cw, (int)ch);
        if (bitmap && bitmap->w > 0 && bitmap->h > 0) {
            /* The shared bitmap normally fits the plane, but clip it too so a
             * tiny cursor cap cannot overflow the buffer. */
            const int w = bitmap->w < (int)cw ? bitmap->w : (int)cw;
            const int h = bitmap->h < (int)ch ? bitmap->h : (int)ch;
            for (int y = 0; y < h; y++) {
                memcpy(buf + (size_t)y * cw,
                       bitmap->pixels + (size_t)y * bitmap->w, (size_t)w * 4);
            }
            hot_x = SDL_clamp(bitmap->hot_x, 0, w - 1);
            hot_y = SDL_clamp(bitmap->hot_y, 0, h - 1);
            SDL_LogDebug(SDL_LOG_CATEGORY_VIDEO,
                         "KMSDRM: using shared cursor bitmap (%ux%u, hot %+d,%+d)",
                         bitmap->w, bitmap->h, hot_x, hot_y);
        }
    }

    bool ok = false;
    if (dd->cursor_bo) {
        ok = SDLOP_GBM_gbm_bo_write(dd->cursor_bo, buf, bytes) == 0;
    } else if (dd->cursor_map) {
        memcpy(dd->cursor_map, buf, bytes);
        const uint32_t *px = (const uint32_t *)dd->cursor_map;
        bool any = false;
        for (size_t i = 0; i < (size_t)cw * ch && !any; i++) {
            any = (px[i] & 0xFF000000u) != 0;
        }
        if (!any) {
            SDL_LogDebug(SDL_LOG_CATEGORY_VIDEO, "KMSDRM: cursor image is fully transparent");
        }
        ok = true;
    }

    /* Keep a CPU copy for drivers with no cursor plane: the dumb-buffer
     * present path composites it into the scanout when the plane is absent. */
    if (ok && dd->cursor_shadow_size != bytes) {
        free(dd->cursor_shadow);
        dd->cursor_shadow = malloc(bytes);
        dd->cursor_shadow_size = dd->cursor_shadow ? bytes : 0;
    }
    if (ok && dd->cursor_shadow) {
        memcpy(dd->cursor_shadow, buf, bytes);
    }
    free(buf);
    if (!ok) {
        return false;
    }
    dd->cursor_hot_x = hot_x;
    dd->cursor_hot_y = hot_y;
    return true;
}

/* Composite the cursor into the dumb scanout when the driver has no usable
 * cursor plane. The shadow image is premultiplied ARGB8888, like the cursor
 * BO, so blending is a single over operation. */
 void kmsdrm_blend_sw_cursor(KMSDRM_WindowData *windata)
{
    if (windata->sw_cursor_blended || !windata->sw_active || !windata->sw_map[windata->sw_draw]) {
        return;
    }
    KMSDRM_DisplayData *dd = windata->display;
    if (!dd || dd->cursor_visible || !dd->cursor_shadow || kmsdrm_cursor_hidden) {
        return;
    }
    SDL_Window *focus = sdlop.mouse_focus;
    if (!focus || (KMSDRM_WindowData *)focus->driverdata != windata) {
        return;
    }

    const int cw = (int)dd->cursor_w, ch = (int)dd->cursor_h;
    const int x0 = (int)sdlop.mouse_x - dd->cursor_hot_x;
    const int y0 = (int)sdlop.mouse_y - dd->cursor_hot_y;
    const int dst_w = (int)dd->mode.hdisplay, dst_h = (int)dd->mode.vdisplay;
    const int sx0 = x0 < 0 ? -x0 : 0;
    const int sy0 = y0 < 0 ? -y0 : 0;
    const int sx1 = x0 + cw < dst_w ? cw : dst_w - x0;
    const int sy1 = y0 + ch < dst_h ? ch : dst_h - y0;
    if (sx0 >= sx1 || sy0 >= sy1) {
        windata->sw_cursor_blended = true;
        return;
    }

    const size_t pitch_px = (size_t)windata->sw_pitch / 4;
    uint32_t *dst = (uint32_t *)windata->sw_map[windata->sw_draw];
    for (int y = sy0; y < sy1; y++) {
        uint32_t *row = dst + (size_t)(y0 + y) * pitch_px + (size_t)x0;
        const uint32_t *src = dd->cursor_shadow + (size_t)y * (size_t)cw;
        for (int x = sx0; x < sx1; x++) {
            uint32_t s = src[x];
            uint32_t a = s >> 24;
            if (!a) {
                continue;
            }
            uint32_t d = row[x];
            if (a == 255) {
                row[x] = s;
                continue;
            }
            uint32_t inv = 255u - a;
            uint32_t r = ((d >> 16) & 0xffu) * inv / 255u + ((s >> 16) & 0xffu);
            uint32_t g = ((d >> 8) & 0xffu) * inv / 255u + ((s >> 8) & 0xffu);
            uint32_t b = (d & 0xffu) * inv / 255u + (s & 0xffu);
            row[x] = 0xFF000000u | (r << 16) | (g << 8) | b;
        }
    }
    SDL_LogDebug(SDL_LOG_CATEGORY_VIDEO, "KMSDRM: software cursor composited into dumb scanout");
    windata->sw_cursor_blended = true;
}

 bool kmsdrm_ensure_cursor_bo(KMSDRM_DisplayData *dd)
{
    KMSDRM_DeviceData *vid = &kmsdrm;

    if (dd->cursor_bo || dd->cursor_dumb) {
        return true;
    }
    uint64_t cw = 0, ch = 0;
    if (SDLOP_DRM_drmGetCap(vid->drm_fd, DRM_CAP_CURSOR_WIDTH, &cw) != 0 || cw == 0 || cw > 256) {
        cw = 64;
    }
    if (SDLOP_DRM_drmGetCap(vid->drm_fd, DRM_CAP_CURSOR_HEIGHT, &ch) != 0 || ch == 0 || ch > 256) {
        ch = 64;
    }

    bool have_buffer = false;
    if (kmsdrm_ensure_gbm() &&
        SDLOP_GBM_gbm_device_is_format_supported(vid->gbm_dev, GBM_FORMAT_ARGB8888,
                                                 GBM_BO_USE_CURSOR | GBM_BO_USE_WRITE)) {
        struct gbm_bo *bo = SDLOP_GBM_gbm_bo_create(vid->gbm_dev, (uint32_t)cw, (uint32_t)ch,
                                                    GBM_FORMAT_ARGB8888,
                                                    GBM_BO_USE_CURSOR | GBM_BO_USE_WRITE | GBM_BO_USE_LINEAR);
        if (bo) {
            dd->cursor_bo = bo;
            have_buffer = true;
        }
    }
    if (!have_buffer) {
        /* no GBM (no Mesa, no gbm_create_device): a dumb buffer works just as
           well for drmModeSetCursor2 and needs nothing but libdrm */
        uint32_t handle = 0, pitch = 0;
        uint64_t size = 0;
        if (!SDLOP_DRM_drmModeCreateDumbBuffer ||
            SDLOP_DRM_drmModeCreateDumbBuffer(vid->drm_fd, (uint32_t)cw, (uint32_t)ch, 32, 0,
                                              &handle, &pitch, &size) != 0 ||
            !SDLOP_DRM_drmModeMapDumbBuffer) {
            SDL_LogDebug(SDL_LOG_CATEGORY_VIDEO,
                         "KMSDRM: no cursor buffer (GBM unavailable and no dumb buffer): %s",
                         strerror(errno));
            return false;
        }
        uint64_t offset = 0;
        if (SDLOP_DRM_drmModeMapDumbBuffer(vid->drm_fd, handle, &offset) != 0) {
            SDL_LogDebug(SDL_LOG_CATEGORY_VIDEO, "KMSDRM: cursor dumb map failed: %s", strerror(errno));
            SDLOP_DRM_drmModeDestroyDumbBuffer(vid->drm_fd, handle);
            return false;
        }
        void *map = mmap(NULL, (size_t)size, PROT_READ | PROT_WRITE, MAP_SHARED, vid->drm_fd,
                         (off_t)offset);
        if (map == MAP_FAILED) {
            SDL_LogDebug(SDL_LOG_CATEGORY_VIDEO, "KMSDRM: cursor dumb mmap failed: %s", strerror(errno));
            SDLOP_DRM_drmModeDestroyDumbBuffer(vid->drm_fd, handle);
            return false;
        }
        dd->cursor_dumb = handle;
        dd->cursor_dumb_size = (uint32_t)size;
        dd->cursor_map = (uint8_t *)map;
        SDL_LogDebug(SDL_LOG_CATEGORY_VIDEO,
                     "KMSDRM: hardware cursor from a dumb buffer (%ux%u, GBM unavailable)",
                     (unsigned)cw, (unsigned)ch);
    }
    dd->cursor_w = cw;
    dd->cursor_h = ch;
    dd->cursor_visible = false;
    if (!kmsdrm_fill_cursor_bo(dd)) {
        if (dd->cursor_bo) {
            SDLOP_GBM_gbm_bo_destroy(dd->cursor_bo);
            dd->cursor_bo = NULL;
        }
        kmsdrm_cursor_dumb_free(dd);
        return false;
    }
    return true;
}

 void kmsdrm_show_cursor(KMSDRM_DisplayData *dd)
{
    KMSDRM_DeviceData *vid = &kmsdrm;

    /* A cursor plane ioctl is a DRM commit too: don't put our sprite over
     * the console while switched away. */
    if (!vid->vt_active) {
        return;
    }
    if (dd->cursor_visible || kmsdrm_cursor_hidden) {
        return;
    }
    if (!dd->connected) {
        return;
    }
    if (!kmsdrm_ensure_cursor_bo(dd)) {
        return;
    }
    if (KMSDRM_AtomicCursorAvailable(vid, dd)) {
        if (KMSDRM_AtomicCursorShow(vid, dd, (int32_t)(dd->cursor_hot_x),
                                    (int32_t)(dd->cursor_hot_y))) {
            dd->cursor_visible = true;
            return;
        }
        /* fall through to the legacy ioctls */
    }
    uint32_t handle = dd->cursor_bo ? SDLOP_GBM_gbm_bo_get_handle(dd->cursor_bo).u32 : dd->cursor_dumb;
    int ret = SDLOP_DRM_drmModeSetCursor2(vid->drm_fd, dd->crtc->crtc_id, handle,
                                          (uint32_t)dd->cursor_w, (uint32_t)dd->cursor_h,
                                          dd->cursor_hot_x, dd->cursor_hot_y);
    if (ret != 0) {
        /* SetCursor2 unsupported: try the legacy path */
        ret = SDLOP_DRM_drmModeSetCursor(vid->drm_fd, dd->crtc->crtc_id, handle,
                                         (uint32_t)dd->cursor_w, (uint32_t)dd->cursor_h);
    }
    dd->cursor_visible = (ret == 0);
    if (ret != 0) {
        SDL_LogDebug(SDL_LOG_CATEGORY_VIDEO, "KMSDRM: hardware cursor unavailable: %s", strerror(errno));
    } else {
        SDL_LogDebug(SDL_LOG_CATEGORY_VIDEO, "KMSDRM: hardware cursor on crtc %u (%ux%u)",
                     dd->crtc->crtc_id, (unsigned)dd->cursor_w, (unsigned)dd->cursor_h);
    }
}

void kmsdrm_hide_cursor(KMSDRM_DisplayData *dd)
{
    KMSDRM_DeviceData *vid = &kmsdrm;

    if (!dd->cursor_visible) {
        return;
    }
    if (dd->atomic_cursor.plane_id) {
        if (KMSDRM_AtomicCursorHide(vid, dd)) {
            dd->cursor_visible = false;
            return;
        }
        /* fall through to the legacy ioctl */
    }
    if (dd->crtc) {
        SDLOP_DRM_drmModeSetCursor(vid->drm_fd, dd->crtc->crtc_id, 0, 0, 0);
    }
    dd->cursor_visible = false;
}

 void kmsdrm_move_cursor(KMSDRM_DisplayData *dd, float x, float y)
{
    KMSDRM_DeviceData *vid = &kmsdrm;

    if (!vid->vt_active || !dd->cursor_visible) {
        return;
    }
    int ix = (int)(x - (float)dd->cursor_hot_x), iy = (int)(y - (float)dd->cursor_hot_y);
    if (ix < 0) ix = 0;
    if (iy < 0) iy = 0;
    if (ix > (int)dd->mode.hdisplay - 1) ix = (int)dd->mode.hdisplay - 1;
    if (iy > (int)dd->mode.vdisplay - 1) iy = (int)dd->mode.vdisplay - 1;
    if (dd->atomic_cursor.plane_id) {
        KMSDRM_AtomicCursorShow(vid, dd, (int32_t)x, (int32_t)y);
        return;
    }
    SDLOP_DRM_drmModeMoveCursor(vid->drm_fd, dd->crtc->crtc_id, ix, iy);
}

/* ------------------------------------------------------------------ */
/* SDL cursors on the hardware cursor plane                            */
/* ------------------------------------------------------------------ */

 bool kmsdrm_CreateCursor(SDLop_VideoDevice *device, SDL_Cursor *cursor)
{
    (void)device;
    KMSDRM_Cursor *kc = (KMSDRM_Cursor *)calloc(1, sizeof(*kc));
    if (!kc) {
        return SDL_OutOfMemory();
    }
    if (cursor->surface) {
        /* cursor planes blend premultiplied, and fbdev uses the same helper
         * for the same image, so both console drivers render identically */
        struct sdlop_cursor_bitmap bm;
        uint32_t *owned = NULL;
        if (!sdlop_cursor_bitmap_from_surface(cursor->surface, cursor->hot_x, cursor->hot_y,
                                              &bm, &owned)) {
            free(kc);
            return false;
        }
        kc->pixels = owned;
        kc->w = bm.w;
        kc->h = bm.h;
        kc->hot_x = bm.hot_x;
        kc->hot_y = bm.hot_y;
    } else {
        /* system cursor: the shared theme bitmap keeps KMSDRM and fbdev
         * visually identical, including hotspot and premultiplied alpha */
        const struct sdlop_cursor_bitmap *bm =
            sdlop_system_cursor_bitmap_fit(cursor->system_id, 0, 0);
        if (bm) {
            const size_t n = (size_t)bm->w * (size_t)bm->h;
            kc->pixels = (uint32_t *)SDL_malloc(n * 4);
            if (!kc->pixels) {
                free(kc);
                return SDL_OutOfMemory();
            }
            memcpy(kc->pixels, bm->pixels, n * 4);
            kc->w = bm->w;
            kc->h = bm->h;
            kc->hot_x = bm->hot_x;
            kc->hot_y = bm->hot_y;
        }
    }
    cursor->internal = kc;
    return true;
}

/* re-upload the current image to every display's cursor plane */
void kmsdrm_refresh_cursors(void)
{
    KMSDRM_DeviceData *vid = &kmsdrm;
    for (int i = 0; i < vid->num_displays; ++i) {
        KMSDRM_DisplayData *dd = &vid->displays[i];
        if (!dd->cursor_bo && !dd->cursor_dumb) {
            continue;
        }
        const bool was_visible = dd->cursor_visible;
        if (was_visible) {
            kmsdrm_hide_cursor(dd);
        }
        kmsdrm_fill_cursor_bo(dd);
        if (was_visible || (!kmsdrm_cursor_hidden && dd->connected && sdlop.mouse_focus &&
                            !sdlop.relative_mode_window)) {
            kmsdrm_show_cursor(dd);
            kmsdrm_move_cursor(dd, sdlop.mouse_x, sdlop.mouse_y);
        }
    }
}

 void kmsdrm_FreeCursor(SDLop_VideoDevice *device, SDL_Cursor *cursor)
{
    (void)device;
    KMSDRM_Cursor *kc = (KMSDRM_Cursor *)cursor->internal;
    if (kc) {
        if (kmsdrm_current_cursor == kc) {
            kmsdrm_current_cursor = NULL;
            kmsdrm_refresh_cursors();
        }
        SDL_free(kc->pixels);
        free(kc);
        cursor->internal = NULL;
    }
}

 bool kmsdrm_ShowCursor(SDLop_VideoDevice *device, SDL_Cursor *cursor)
{
    (void)device;
    KMSDRM_DeviceData *vid = &kmsdrm;
    if (!cursor) {
        kmsdrm_cursor_hidden = true;
        for (int i = 0; i < vid->num_displays; ++i) {
            kmsdrm_hide_cursor(&vid->displays[i]);
        }
        return true;
    }
    KMSDRM_Cursor *kc = (KMSDRM_Cursor *)cursor->internal;
    KMSDRM_Cursor *want = (kc && kc->pixels) ? kc : NULL;
    const bool changed = want != kmsdrm_current_cursor;
    kmsdrm_current_cursor = want;
    kmsdrm_cursor_hidden = false;
    if (changed) {
        kmsdrm_refresh_cursors();
    } else if (!sdlop.relative_mode_window) {
        SDL_Window *focus = sdlop.mouse_focus;
        KMSDRM_WindowData *windata = focus ? (KMSDRM_WindowData *)focus->driverdata : NULL;
        if (windata && windata->display) {
            kmsdrm_show_cursor(windata->display);
            kmsdrm_move_cursor(windata->display, sdlop.mouse_x, sdlop.mouse_y);
        }
    }
    return true;
}
