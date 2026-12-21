/*
  SDLop - Wayland shm buffers + software window surface, split from
  sdlop_wayland.c (SDL3 layout).

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/


#include "internal/sdlop_internal.h"
#include "internal/scancode_evdev.h"
#include "sdlop_wayland_internal.h"
#include "sdlop_wayland_scroll.h"

/* dlopen-ed libwayland-client (SDL3-style); must precede every
 * *-client-protocol.h include (their inlines compile against the
 * SDLOP_WL_* pointers) */
#include "sdlop_wayland_dyn.h"
#include "../sdlop_egl_dyn.h"

#include "pointer-constraints-client-protocol.h"
#include "relative-pointer-client-protocol.h"
#include "xdg-decoration-client-protocol.h"
#include "idle-inhibit-client-protocol.h"
#include "keyboard-shortcuts-inhibit-client-protocol.h"
#include "xdg-activation-client-protocol.h"
#include "viewporter-client-protocol.h"
#include "fractional-scale-v1-client-protocol.h"
#include "cursor-shape-v1-client-protocol.h"
#include "xdg-toplevel-icon-v1-client-protocol.h"
#include "xdg-dialog-v1-client-protocol.h"
#include "alpha-modifier-v1-client-protocol.h"
#include "pointer-warp-v1-client-protocol.h"
#include "pointer-gestures-unstable-v1-client-protocol.h"
#include "xdg-foreign-unstable-v2-client-protocol.h"
#include "../sdlop_xcursor.h"

#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <sys/mman.h>
#include <unistd.h>
#ifdef __linux__
#include <linux/input-event-codes.h>
#endif
/* Wayland's protocol defines wl_pointer.button codes as Linux
 * input-event-codes regardless of OS (matching SDL3's SDL_waylandevents.c). */
#ifndef BTN_LEFT
#define BTN_LEFT    0x110
#define BTN_RIGHT   0x111
#define BTN_MIDDLE  0x112
#define BTN_SIDE    0x113
#define BTN_EXTRA   0x114
#define BTN_FORWARD 0x115
#define BTN_BACK    0x116
#endif

#include "xdg-shell-client-protocol.h"

/* wayland-protocols < 1.32 (Debian 12, Ubuntu 22.04) predates the
 * xdg_toplevel "suspended" state; the value is fixed by the protocol */
#ifndef XDG_TOPLEVEL_STATE_SUSPENDED_SINCE_VERSION
#define XDG_TOPLEVEL_STATE_SUSPENDED 9
#endif

/* SDL surface pitches and wl_shm strides are int/int32_t even though the
 * byte counts are computed in size_t; never let w * 4 wrap on the way in. */

/* ------------------------------------------------------------------ */
/* shm buffers                                                         */
/* ------------------------------------------------------------------ */
/*
  Software presentation follows the wl_buffer contract: a committed buffer
  belongs to the compositor until wl_buffer.release and is never written
  while it is busy.

  - The window surface's pixels are a client-side shadow at a fixed address
    between presents (like stock SDL3's framebuffer), so applications may
    keep the pointer.
  - SDL_UpdateWindowSurface(Rects) copies into a free buffer of a small
    per-window cycle (normally 2, a 3rd only while the compositor holds the
    others) and commits it. Each buffer remembers the shadow region it has
    not seen yet, so a present copies the new damage plus what that buffer
    missed - in steady state the damage of the last two presents, not the
    whole window.
  - Release events go to a private event queue: looking for a free buffer
    never dispatches input or window events behind the application's back.
    Only when every buffer is held does a present wait for a release.
  - Resizes keep the memory: each buffer of the cycle owns a wl_shm_pool
    with some headroom, and a new size only costs a new wl_buffer on it
    (made when the buffer is next used, once the compositor has released
    the old one). Fresh memory is mapped only for growth beyond the
    headroom, or to give memory back after a large shrink.
  - Until something is presented a window shows its clear colour: a 1x1
    buffer scaled to the window by wp_viewporter (no per-pixel fill when a
    window is created), or a filled full-size buffer without viewporter.
*/

static void shm_buffer_release(void *data, struct wl_buffer *buffer)
{
    WaylandShmBuffer *b = (WaylandShmBuffer *)data;
    if (buffer == b->retired) {
        wl_buffer_destroy(buffer); /* of an older size: its memory is free again */
        b->retired = NULL;
    }
    b->busy = false;
}

static const struct wl_buffer_listener shm_buffer_listener = {
    shm_buffer_release,
};

static void rect_add(SDL_Rect *acc, const SDL_Rect *r)
{
    if (r->w <= 0 || r->h <= 0) {
        return;
    }
    if (acc->w <= 0 || acc->h <= 0) {
        *acc = *r;
        return;
    }
    const int x0 = SDL_min(acc->x, r->x), y0 = SDL_min(acc->y, r->y);
    const int x1 = SDL_max(acc->x + acc->w, r->x + r->w), y1 = SDL_max(acc->y + acc->h, r->y + r->h);
    acc->x = x0;
    acc->y = y0;
    acc->w = x1 - x0;
    acc->h = y1 - y0;
}

/* the clear colour as a buffer pixel: transparent windows start fully
 * transparent unless a colour was set (as on X11) */
 uint32_t window_clear_xrgb(SDL_Window *window)
{
    const WaylandWindowData *wd = (const WaylandWindowData *)window->driverdata;
    const uint32_t rgb = ((uint32_t)window->clear_r << 16) | ((uint32_t)window->clear_g << 8) | window->clear_b;
    if (wd && wd->transparent) {
        return wd->clear_explicit ? (rgb | 0xff000000u) : 0;
    }
    return rgb;
}

/* the opaque region lets the compositor skip blending (stock: every
 * window but transparent or translucent ones). Parts outside the surface
 * are ignored by the compositor, so it needn't follow the size. */
 void window_update_opaque_region(SDL_Window *window, WaylandWindowData *wd)
{
    if (!wd->transparent && window->opacity >= 1.0f) {
        struct wl_region *region = wl_compositor_create_region(wl_data.compositor);
        wl_region_add(region, 0, 0, INT32_MAX, INT32_MAX);
        wl_surface_set_opaque_region(wd->surface, region);
        wl_region_destroy(region);
    } else {
        wl_surface_set_opaque_region(wd->surface, NULL);
    }
}

 void fill_xrgb(void *pixels, size_t npix, uint32_t color)
{
    uint32_t *p = (uint32_t *)pixels;
    if (color == 0) {
        memset(p, 0, npix * 4);
        return;
    }
    for (size_t i = 0; i < npix; i++) {
        p[i] = color;
    }
}

/* memfd-backed XRGB8888 (ARGB8888 for transparent windows) wl_buffer; the
 * pool and fd are not kept (the buffer keeps the memory alive, the
 * compositor has its own mapping) */
static struct wl_buffer *shm_create_wl_buffer(int w, int h, bool alpha, bool populate, void **map_out,
                                              size_t *size_out)
{
    const size_t stride = (size_t)w * 4;
    const size_t size = stride * (size_t)h;
    int fd = SDLOP_ShmCreate("sdlop-shm", size);
    if (fd < 0) {
        SDL_SetError("wl_shm backing store creation failed: %s", strerror(errno));
        return NULL;
    }
    /* buffers of the cycle are written completely at least once: fault
     * the pages in with one call instead of one fault per page */
    int mmap_flags = MAP_SHARED;
#ifdef MAP_POPULATE
    if (populate) {
        mmap_flags |= MAP_POPULATE;
    }
#else
    (void)populate;
#endif
    void *map = mmap(NULL, size, PROT_READ | PROT_WRITE, mmap_flags, fd, 0);
    if (map == MAP_FAILED) {
        close(fd);
        SDL_SetError("mmap failed: %s", strerror(errno));
        return NULL;
    }
    struct wl_shm_pool *pool = wl_shm_create_pool(wl_data.shm, fd, (int32_t)size);
    struct wl_buffer *buffer = pool ? wl_shm_pool_create_buffer(pool, 0, w, h, (int32_t)stride,
                                                                     alpha ? WL_SHM_FORMAT_ARGB8888 : WL_SHM_FORMAT_XRGB8888)
                                    : NULL;
    if (pool) {
        wl_shm_pool_destroy(pool);
    }
    close(fd);
    if (!buffer) {
        munmap(map, size);
        SDL_SetError("wl_shm buffer creation failed");
        return NULL;
    }
    *map_out = map;
    *size_out = size;
    return buffer;
}

static void shm_destroy_all(WaylandWindowData *wd)
{
    for (int i = 0; i < wd->num_shm; i++) {
        /* destroying a buffer the compositor still shows is allowed for
         * wl_shm (it keeps its own mapping); a late release is dropped */
        WaylandShmBuffer *b = &wd->shm[i];
        if (b->buffer) {
            wl_buffer_destroy(b->buffer);
        }
        if (b->retired) {
            wl_buffer_destroy(b->retired);
        }
        if (b->pool) {
            wl_shm_pool_destroy(b->pool);
        }
        if (b->map) {
            munmap(b->map, b->size);
        }
    }
    memset(wd->shm, 0, sizeof(wd->shm));
    wd->num_shm = 0;
    wd->front = NULL;
    wd->offload_buf = NULL;
}

/* the cycle's buffers follow the window size: a new size retires their
 * wl_buffers (destroyed now, or on release when the compositor holds one)
 * but keeps their memory */
 void shm_set_size(WaylandWindowData *wd, int w, int h)
{
    if (wd->buffer_w == w && wd->buffer_h == h) {
        return;
    }
    for (int i = 0; i < wd->num_shm; i++) {
        WaylandShmBuffer *b = &wd->shm[i];
        if (b->buffer) {
            if (b->busy) {
                b->retired = b->buffer; /* a busy buffer has no retired one yet */
            } else {
                wl_buffer_destroy(b->buffer);
            }
            b->buffer = NULL;
        }
        b->stale.x = b->stale.y = 0;
        b->stale.w = w;
        b->stale.h = h;
    }
    wd->front = NULL;
    wd->offload_buf = NULL;
    wd->buffer_w = w;
    wd->buffer_h = h;
}

/* give b a wl_buffer of the cycle's size (b is not busy) */
static bool shm_buffer_prepare(WaylandWindowData *wd, WaylandShmBuffer *b)
{
    if (b->buffer) {
        return true;
    }
    size_t stride, need;
    if (!SDL_size_mul_check_overflow((size_t)wd->buffer_w, 4, &stride) ||
        !SDL_size_mul_check_overflow(stride, (size_t)wd->buffer_h, &need)) {
        return SDL_SetError("Window size overflow");
    }
    if (!b->pool || b->size < need || b->size / 4 > need) {
        /* new memory: growth beyond the headroom, or a large shrink */
        const size_t page = 4096;
        size_t headroom, rounded;
        if (!SDL_size_add_check_overflow(need, need / 4, &headroom) ||
            !SDL_size_add_check_overflow(headroom, page - 1, &rounded)) {
            return SDL_SetError("Window size overflow");
        }
        const size_t size = rounded / page * page;
        /* wl_shm_create_pool takes an int32_t size */
        if (size > (size_t)INT32_MAX) {
            return SDL_SetError("Window size overflow");
        }
        if (b->pool) {
            wl_shm_pool_destroy(b->pool);
            b->pool = NULL;
        }
        if (b->map) {
            munmap(b->map, b->size);
            b->map = NULL;
        }
        int fd = SDLOP_ShmCreate("sdlop-shm", size);
        if (fd < 0) {
            return SDL_SetError("wl_shm backing store creation failed: %s", strerror(errno));
        }
        /* written completely at least once: fault the pages in with one
         * call instead of one fault per page */
        int mmap_flags = MAP_SHARED;
#ifdef MAP_POPULATE
        mmap_flags |= MAP_POPULATE;
#endif
        void *map = mmap(NULL, size, PROT_READ | PROT_WRITE, mmap_flags, fd, 0);
        if (map == MAP_FAILED) {
            close(fd);
            return SDL_SetError("mmap failed: %s", strerror(errno));
        }
        b->pool = wl_shm_create_pool(wl_data.shm, fd, (int32_t)size);
        close(fd);
        if (!b->pool) {
            munmap(map, size);
            return SDL_SetError("wl_shm pool creation failed");
        }
        b->map = map;
        b->size = size;
    }
    b->buffer = wl_shm_pool_create_buffer(b->pool, 0, wd->buffer_w, wd->buffer_h, (int32_t)stride,
                                          wd->transparent ? WL_SHM_FORMAT_ARGB8888 : WL_SHM_FORMAT_XRGB8888);
    if (!b->buffer) {
        return SDL_SetError("wl_shm buffer creation failed");
    }
    wl_proxy_set_queue((struct wl_proxy *)b->buffer, wl_data.shm_queue);
    wl_buffer_add_listener(b->buffer, &shm_buffer_listener, b);
    b->stale.x = 0;
    b->stale.y = 0;
    b->stale.w = wd->buffer_w;
    b->stale.h = wd->buffer_h;
    return true;
}

static WaylandShmBuffer *shm_add_buffer(WaylandWindowData *wd)
{
    WaylandShmBuffer *b = &wd->shm[wd->num_shm];
    memset(b, 0, sizeof(*b));
    if (!shm_buffer_prepare(wd, b)) {
        return NULL;
    }
    wd->num_shm++;
    return b;
}

/* read what the compositor has sent (waiting up to timeout_ms for more) and
 * dispatch the buffer-release queue only; other events stay queued for
 * the next SDL_PumpEvents */
static void shm_dispatch_releases(int timeout_ms)
{
    struct wl_display *display = wl_data.display;
    struct wl_event_queue *queue = wl_data.shm_queue;
    while (wl_display_prepare_read_queue(display, queue) != 0) {
        wl_display_dispatch_queue_pending(display, queue);
    }
    wl_display_flush(display);
    struct pollfd pfd = { wl_display_get_fd(display), POLLIN, 0 };
    if (poll(&pfd, 1, timeout_ms) > 0 && (pfd.revents & POLLIN)) {
        wl_display_read_events(display);
    } else {
        wl_display_cancel_read(display);
    }
    wl_display_dispatch_queue_pending(display, queue);
}

static WaylandShmBuffer *shm_pick_free(WaylandWindowData *wd)
{
    /* the free buffer that missed the least: smallest copy - after a
     * resize preferably one whose memory already fits the new size */
    size_t stride, need;
    if (!SDL_size_mul_check_overflow((size_t)wd->buffer_w, 4, &stride) ||
        !SDL_size_mul_check_overflow(stride, (size_t)wd->buffer_h, &need)) {
        return NULL;
    }
    WaylandShmBuffer *best = NULL;
    Sint64 best_score = 0;
    for (int i = 0; i < wd->num_shm; i++) {
        WaylandShmBuffer *b = &wd->shm[i];
        if (b->busy) {
            continue;
        }
        const bool fits = b->buffer || (b->pool && b->size >= need && b->size / 4 <= need);
        const Sint64 score = (Sint64)b->stale.w * b->stale.h + (fits ? 0 : ((Sint64)1 << 40));
        if (!best || score < best_score) {
            best = b;
            best_score = score;
        }
    }
    return best;
}

/* a buffer the compositor does not hold */
static WaylandShmBuffer *shm_acquire_any(WaylandWindowData *wd);
 WaylandShmBuffer *shm_acquire(WaylandWindowData *wd)
{
    WaylandShmBuffer *b = shm_acquire_any(wd);
    return (b && shm_buffer_prepare(wd, b)) ? b : NULL;
}

static WaylandShmBuffer *shm_acquire_any(WaylandWindowData *wd)
{
    WaylandShmBuffer *b = shm_pick_free(wd);
    if (b) {
        return b;
    }
    shm_dispatch_releases(0);
    if ((b = shm_pick_free(wd)) != NULL) {
        return b;
    }
    if (wd->num_shm < SDLOP_WL_SHM_MAX_BUFFERS) {
        return shm_add_buffer(wd);
    }
    /* all held (compositor still reading them): wait for a release, but
     * do not hang forever on a compositor that keeps them */
    for (int waited_ms = 0; waited_ms < 2000; waited_ms += 50) {
        shm_dispatch_releases(50);
        if ((b = shm_pick_free(wd)) != NULL) {
            return b;
        }
        if (wl_display_get_error(wl_data.display)) {
            SDL_SetError("Wayland connection error while waiting for a window buffer");
            return NULL;
        }
    }
    SDL_SetError("Compositor did not release any of the %d window buffers", wd->num_shm);
    return NULL;
}

/* bring b up to date with the shadow */
static void shm_copy_from_shadow(WaylandWindowData *wd, WaylandShmBuffer *b)
{
    const SDL_Rect r = b->stale;
    b->stale.w = b->stale.h = 0;
    if (r.w <= 0 || r.h <= 0 || !wd->shadow) {
        return;
    }
    const size_t pitch = (size_t)wd->buffer_w * 4;
    const Uint8 *src = (const Uint8 *)wd->shadow + (size_t)r.y * pitch + (size_t)r.x * 4;
    Uint8 *dst = (Uint8 *)b->map + (size_t)r.y * pitch + (size_t)r.x * 4;
    if (r.x == 0 && r.w == wd->buffer_w) {
        memcpy(dst, src, pitch * (size_t)r.h);
        return;
    }
    for (int y = 0; y < r.h; y++) {
        memcpy(dst, src, (size_t)r.w * 4);
        src += pitch;
        dst += pitch;
    }
}

/* scale the window's buffers are rendered at (1 unless HIGH_PIXEL_DENSITY) */
static double window_buffer_scale(SDL_Window *window)
{
    WaylandWindowData *wd = (WaylandWindowData *)window->driverdata;
    return (wd && (window->flags & SDL_WINDOW_HIGH_PIXEL_DENSITY)) ? wd->scale_factor : 1.0;
}

static int point_to_pixel(int points, double scale)
{
    double v = (double)points * scale;
    /* SDL_lround() is undefined outside long's range and the int cast would
     * overflow outside int's range. Clamp before rounding; map non-finite
     * values to the low bound, which the existing check turns into a safe 1. */
    if (SDL_isnan(v) || SDL_isinf(v)) {
        v = (double)INT_MIN;
    }
    v = SDL_clamp(v, (double)INT_MIN, (double)INT_MAX);
    const int p = (int)SDL_lround(v);
    return p > 0 ? p : 1;
}

void SDLOP_Wayland_GetWindowPixelSize(SDL_Window *window, int *pw, int *ph)
{
    const double scale = window_buffer_scale(window);
    *pw = point_to_pixel(window->w > 0 ? window->w : 1, scale);
    *ph = point_to_pixel(window->h > 0 ? window->h : 1, scale);
}

/* viewport destination, requested only when it changes (w <= 0: unset) */
static void viewport_set_dest(WaylandWindowData *wd, int w, int h)
{
    if (!wd->viewport) {
        return;
    }
    if (w <= 0 || h <= 0) {
        w = h = -1;
    }
    if (wd->dest_w != w || wd->dest_h != h) {
        wp_viewport_set_destination(wd->viewport, w, h);
        wd->dest_w = w;
        wd->dest_h = h;
    }
}

/* Geometry for a buffer of bw x bh pixels showing the whole window. The app
 * can reach the wl_surface (SDL_PROP_WINDOW_WAYLAND_SURFACE_POINTER) and may
 * have left a buffer scale or transform pending or committed (e.g. for its
 * own rendering), so both are set with every attach of ours: a 1x1 buffer at
 * scale 2 is even a protocol error (size not a multiple of the scale). */
 void surface_set_buffer_geometry(SDL_Window *window, WaylandWindowData *wd, int bw, int bh)
{
    const int w = window->w > 0 ? window->w : 1;
    const int h = window->h > 0 ? window->h : 1;
    int32_t scale = 1;
    if (bw == w && bh == h) {
        viewport_set_dest(wd, -1, -1);
    } else if (wd->viewport) {
        viewport_set_dest(wd, w, h);
    } else {
        /* integer scales only without a viewport (scale_factor is rounded
         * up then); a stale buffer of another size stays unscaled */
        scale = (int32_t)SDL_lround(window_buffer_scale(window));
        if (scale < 1 || bw % scale != 0 || bh % scale != 0) {
            scale = 1;
        }
    }
    if (wl_data.compositor_version >= 3) {
        wl_surface_set_buffer_scale(wd->surface, scale);
    }
    if (wl_data.compositor_version >= 2) {
        wl_surface_set_buffer_transform(wd->surface, WL_OUTPUT_TRANSFORM_NORMAL);
    }
}

/* attach + damage + commit one buffer of the cycle */
 void shm_commit(WaylandWindowData *wd, WaylandShmBuffer *b, const SDL_Rect *rects, int numrects)
{
    /* damage is relative to the previous buffer; after the clear colour (or
     * nothing) everything changed */
    const bool full = !wd->front || !rects || numrects <= 0;
    SDL_Window *window = wd->window;
    surface_set_buffer_geometry(window, wd, wd->buffer_w, wd->buffer_h);
    wl_surface_attach(wd->surface, b->buffer, 0, 0);
    if (full) {
        wl_surface_damage_buffer(wd->surface, 0, 0, INT32_MAX, INT32_MAX);
    } else {
        for (int i = 0; i < numrects; i++) {
            wl_surface_damage_buffer(wd->surface, rects[i].x, rects[i].y, rects[i].w, rects[i].h);
        }
    }
    wl_surface_commit(wd->surface);
    b->busy = true;
    wd->front = b;
    wd->mapped = true;
    wl_display_flush(wl_data.display);
}

/* show the clear colour (no content presented at this size yet) */
static bool window_attach_clear(SDL_Window *window, WaylandWindowData *wd)
{
    const uint32_t color = window_clear_xrgb(window);
    const int w = window->w > 0 ? window->w : 1;
    const int h = window->h > 0 ? window->h : 1;
    if (wl_data.compositor_version >= 3) {
        wl_surface_set_buffer_scale(wd->surface, 1);
    }
    if (wl_data.compositor_version >= 2) {
        wl_surface_set_buffer_transform(wd->surface, WL_OUTPUT_TRANSFORM_NORMAL);
    }
    if (wd->viewport) {
        if (!wd->clear_buffer || wd->clear_buffer_color != color) {
            /* immutable once created: a new colour gets a new buffer */
            if (wd->clear_buffer) {
                wl_buffer_destroy(wd->clear_buffer);
                wd->clear_buffer = NULL;
            }
            void *map = NULL;
            size_t size = 0;
            wd->clear_buffer = shm_create_wl_buffer(1, 1, wd->transparent, false, &map, &size);
            if (!wd->clear_buffer) {
                return false;
            }
            *(uint32_t *)map = color;
            munmap(map, size);
            wd->clear_buffer_color = color;
        }
        wl_surface_attach(wd->surface, wd->clear_buffer, 0, 0);
        viewport_set_dest(wd, w, h);
    } else {
        int pw, ph;
        SDLOP_Wayland_GetWindowPixelSize(window, &pw, &ph);
        shm_set_size(wd, pw, ph);
        WaylandShmBuffer *b = shm_acquire(wd);
        if (!b) {
            return false;
        }
        fill_xrgb(b->map, (size_t)pw * (size_t)ph, color);
        b->stale.x = b->stale.y = 0;
        b->stale.w = pw;
        b->stale.h = ph;
        surface_set_buffer_geometry(window, wd, pw, ph);
        wl_surface_attach(wd->surface, b->buffer, 0, 0);
        b->busy = true;
    }
    wl_surface_damage_buffer(wd->surface, 0, 0, INT32_MAX, INT32_MAX);
    wd->front = NULL;
    return true;
}

/* window size changed. Nothing is reallocated here: the shm buffers
 * follow the size of whatever is presented next, the window surface's
 * shadow is resized by SDL_GetWindowSurface / after the next
 * SDL_UpdateWindowSurface (wayland_ResizeWindowFramebuffer) and GL offload
 * frames at the next swap, so a burst of configures costs nothing until
 * the application draws. Native EGL windows are resized right away
 * (wl_egl_window_resize only records the size for the next swap). */
 bool window_resize_buffers(SDL_Window *window, int w, int h)
{
    WaylandWindowData *wd = (WaylandWindowData *)window->driverdata;
    if (!wd) {
        return false;
    }
    SDLOP_Wayland_GL_WindowResized(window);
    if (wd->gl_active && !wd->gl_offload_active) {
        /* native EGL buffers (resized above) get the same geometry with
         * EGL's next commit */
        surface_set_buffer_geometry(window, wd, w, h);
    }
    return true;
}

/* new pixel size after a size or scale change: resize the buffers and
 * report it (stock: PIXEL_SIZE_CHANGED only when the pixel size changed) */
 void window_update_pixel_size(SDL_Window *window, bool force_resize)
{
    WaylandWindowData *wd = (WaylandWindowData *)window->driverdata;
    int pw, ph;
    SDLOP_Wayland_GetWindowPixelSize(window, &pw, &ph);
    const bool changed = pw != wd->pixel_w || ph != wd->pixel_h;
    if (changed || force_resize) {
        window_resize_buffers(window, pw, ph);
    }
    if (changed) {
        wd->pixel_w = pw;
        wd->pixel_h = ph;
        SDLOP_SendWindowEvent(window, SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED, pw, ph);
    }
}

/* a new preferred scale for the window's surface */
 void window_commit(SDL_Window *window);
 void window_set_scale_factor(SDL_Window *window, double factor)
{
    WaylandWindowData *wd = (WaylandWindowData *)window->driverdata;
    if (!wd || factor <= 0.0) {
        return;
    }
    if (!wd->viewport) {
        factor = SDL_ceil(factor); /* only integer buffer scales then */
    }
    if (SDL_fabs(factor - wd->scale_factor) < 1e-6) {
        return;
    }
    wd->scale_factor = factor;
    window->display_scale = (float)factor;
    SDLOP_SendWindowEvent(window, SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED, 0, 0);
    if (window->flags & SDL_WINDOW_HIGH_PIXEL_DENSITY) {
        const int old_w = wd->pixel_w, old_h = wd->pixel_h;
        window_update_pixel_size(window, false);
        if ((wd->pixel_w != old_w || wd->pixel_h != old_h) && !(window->flags & SDL_WINDOW_HIDDEN)) {
            window_commit(window); /* clear colour at the new size until the app presents */
        }
    }
}


/* without fractional scale / preferred_buffer_scale: the largest scale of
 * the outputs the surface is on (kept while it is on none) */
 void window_update_output_scale(SDL_Window *window)
{
    WaylandWindowData *wd = (WaylandWindowData *)window->driverdata;
    if (!wd || wd->fractional || wd->buffer_scale_received || wd->num_entered == 0) {
        return;
    }
    float scale = 0.0f;
    for (int i = 0; i < wd->num_entered; i++) {
        const float s = wayland_output_scale(wd->entered[i]);
        scale = s > scale ? s : scale;
    }
    window_set_scale_factor(window, scale);
}

 void window_destroy_buffers(WaylandWindowData *wd)
{
    shm_destroy_all(wd);
    if (wd->clear_buffer) {
        wl_buffer_destroy(wd->clear_buffer);
        wd->clear_buffer = NULL;
    }
    free(wd->shadow);
    wd->shadow = NULL;
    wd->shadow_w = wd->shadow_h = 0;
    wd->buffer_w = wd->buffer_h = 0;
}

/* (re)show the window's content: the last presented buffer, else the
 * software surface, else the clear colour */
 void window_commit(SDL_Window *window)
{
    WaylandWindowData *wd = (WaylandWindowData *)window->driverdata;
    if (!wd || !wd->configured) {
        return;
    }
    if (wd->gl_active && !wd->gl_offload_active) {
        return; /* native Wayland EGL owns buffer management for this window */
    }
    int w, h;
    SDLOP_Wayland_GetWindowPixelSize(window, &w, &h);
    if (wd->front && wd->buffer_w == w && wd->buffer_h == h) {
        /* contents are not modified while attached: re-attaching is fine */
        WaylandShmBuffer *b = wd->front;
        wd->front = NULL; /* full damage */
        shm_commit(wd, b, NULL, 0);
        return;
    }
    if (wd->shadow && wd->shadow_w == w && wd->shadow_h == h) {
        shm_set_size(wd, w, h);
        WaylandShmBuffer *b = shm_acquire(wd);
        if (b) {
            shm_copy_from_shadow(wd, b);
            shm_commit(wd, b, NULL, 0);
            return;
        }
    }
    if (window_attach_clear(window, wd)) {
        wl_surface_commit(wd->surface);
        wd->mapped = true;
    }
}

/* ------------------------------------------------------------------ */
/* software window surface                                             */
/* ------------------------------------------------------------------ */

 bool wayland_CreateWindowFramebuffer(SDLop_VideoDevice *device, SDL_Window *window, SDL_Surface **surface)
{
    (void)device;
    WaylandWindowData *wd = (WaylandWindowData *)window->driverdata;
    if (!wd) {
        return SDL_SetError("Invalid window");
    }
    int w, h;
    SDLOP_Wayland_GetWindowPixelSize(window, &w, &h);
    shm_set_size(wd, w, h);
    if (!wd->shadow || wd->shadow_w != w || wd->shadow_h != h) {
        size_t pixels, bytes;
        if (!SDL_size_mul_check_overflow((size_t)w, (size_t)h, &pixels) ||
            !SDL_size_mul_check_overflow(pixels, 4, &bytes)) {
            return SDL_SetError("Window size overflow");
        }
        void *shadow = malloc(bytes);
        if (!shadow) {
            return SDL_OutOfMemory();
        }
        fill_xrgb(shadow, pixels, window_clear_xrgb(window));
        free(wd->shadow);
        wd->shadow = shadow;
        wd->shadow_w = w;
        wd->shadow_h = h;
    }
    /* buffers may hold GL offload frames or an older surface: resync */
    for (int i = 0; i < wd->num_shm; i++) {
        wd->shm[i].stale.x = wd->shm[i].stale.y = 0;
        wd->shm[i].stale.w = w;
        wd->shm[i].stale.h = h;
    }
    /* transparent windows: ARGB8888 (wl_shm's is premultiplied, as stock
     * hands it to the app) */
    int pitch;
    if (!wayland_rgb_pitch(w, &pitch)) {
        return SDL_SetError("Window size overflow");
    }
    SDL_Surface *s = SDL_CreateSurfaceFrom(w, h, wd->transparent ? SDL_PIXELFORMAT_ARGB8888 : SDL_PIXELFORMAT_XRGB8888,
                                           wd->shadow, pitch);
    if (!s) {
        return false;
    }
    *surface = s;
    return true;
}

 bool wayland_UpdateWindowFramebuffer(SDLop_VideoDevice *device, SDL_Window *window, const SDL_Rect *rects, int numrects)
{
    (void)device;
    WaylandWindowData *wd = (WaylandWindowData *)window->driverdata;
    if (!wd || !wd->configured || wd->gl_active) {
        return SDL_SetError("Window surface is not presentable");
    }
    if (!wd->shadow) {
        return SDL_SetError("Window surface is not valid");
    }
    /* drawn before a resize reached the surface: present it at the size it
     * was drawn at (the core resizes the surface right after) */
    shm_set_size(wd, wd->shadow_w, wd->shadow_h);
    const SDL_Rect all = { 0, 0, wd->buffer_w, wd->buffer_h };
    SDL_Rect damage = { 0, 0, 0, 0 };
    if (rects && numrects > 0) {
        for (int i = 0; i < numrects; i++) {
            SDL_Rect clipped;
            if (SDL_GetRectIntersection(&rects[i], &all, &clipped)) {
                rect_add(&damage, &clipped);
            }
        }
        if (damage.w <= 0) {
            return true; /* nothing on screen changes */
        }
    } else {
        damage = all;
    }
    for (int i = 0; i < wd->num_shm; i++) {
        rect_add(&wd->shm[i].stale, &damage);
    }
    WaylandShmBuffer *b = shm_acquire(wd);
    if (!b) {
        return false;
    }
    shm_copy_from_shadow(wd, b);
    shm_commit(wd, b, rects, numrects);
    return true;
}

/* the window surface follows the window's pixel size, in place: a new
 * shadow at the clear colour (presented frames stay on screen until the
 * application presents at the new size) */
 bool wayland_ResizeWindowFramebuffer(SDLop_VideoDevice *device, SDL_Window *window, SDL_Surface *surface)
{
    (void)device;
    WaylandWindowData *wd = (WaylandWindowData *)window->driverdata;
    if (!wd || !wd->shadow) {
        return true;
    }
    int w, h;
    SDLOP_Wayland_GetWindowPixelSize(window, &w, &h);
    if (w <= 0 || h <= 0 || (wd->shadow_w == w && wd->shadow_h == h)) {
        return true;
    }
    size_t pixels, bytes;
    if (!SDL_size_mul_check_overflow((size_t)w, (size_t)h, &pixels) ||
        !SDL_size_mul_check_overflow(pixels, 4, &bytes)) {
        return SDL_SetError("Window size overflow");
    }
    int pitch;
    if (!wayland_rgb_pitch(w, &pitch)) {
        return SDL_SetError("Window size overflow");
    }
    void *shadow = malloc(bytes);
    if (!shadow) {
        return SDL_OutOfMemory();
    }
    fill_xrgb(shadow, pixels, window_clear_xrgb(window));
    free(wd->shadow);
    wd->shadow = shadow;
    wd->shadow_w = w;
    wd->shadow_h = h;
    SDLOP_SetSurfacePixels(surface, shadow, w, h, pitch);
    return true;
}

 void wayland_DestroyWindowFramebuffer(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    WaylandWindowData *wd = (WaylandWindowData *)window->driverdata;
    /* the SDL_Surface wraps the shadow: free both; the last presented
     * buffer stays on screen */
    if (window->surface) {
        SDL_DestroySurface(window->surface);
        window->surface = NULL;
    }
    if (wd) {
        free(wd->shadow);
        wd->shadow = NULL;
        wd->shadow_w = wd->shadow_h = 0;
    }
}

