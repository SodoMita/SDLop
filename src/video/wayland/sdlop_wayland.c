/*
  SDLop - Wayland video driver.

  Windowing (wl_compositor + xdg-shell) and fallback input (wl_seat:
  keyboard + pointer). When the asyncinput-style evdev worker is running,
  seat input is ignored for the covered device class (evdev wins - lower
  latency); the wl_keyboard keymap is still used for layout translation.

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
 bool wayland_rgb_pitch(int w, int *pitch)
{
    size_t p;

    if (w <= 0 || !SDL_size_mul_check_overflow((size_t)w, 4, &p) || p > INT_MAX) {
        return false;
    }
    *pitch = (int)p;
    return true;
}

WaylandDeviceData wl_data;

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
static uint32_t window_clear_xrgb(SDL_Window *window)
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
static void window_update_opaque_region(SDL_Window *window, WaylandWindowData *wd)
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

static void fill_xrgb(void *pixels, size_t npix, uint32_t color)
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
static void shm_set_size(WaylandWindowData *wd, int w, int h)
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
static WaylandShmBuffer *shm_acquire(WaylandWindowData *wd)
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
static void surface_set_buffer_geometry(SDL_Window *window, WaylandWindowData *wd, int bw, int bh)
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
static void shm_commit(WaylandWindowData *wd, WaylandShmBuffer *b, const SDL_Rect *rects, int numrects)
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
static bool window_resize_buffers(SDL_Window *window, int w, int h)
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
static void window_update_pixel_size(SDL_Window *window, bool force_resize)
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
static void window_commit(SDL_Window *window);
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

static void window_destroy_buffers(WaylandWindowData *wd)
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
static void window_commit(SDL_Window *window)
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
static bool wayland_ResizeWindowFramebuffer(SDLop_VideoDevice *device, SDL_Window *window, SDL_Surface *surface)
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

/* ------------------------------------------------------------------ */
/* internals shared with the GL/Vulkan modules                         */
/* ------------------------------------------------------------------ */

uint32_t SDLOP_Wayland_GetSelectionSerial(void)
{
    /* set_selection wants the serial of a recent input event; compositors
     * accept the keyboard focus serial too */
    return wl_data.input_serial ? wl_data.input_serial : wl_data.keyboard_serial;
}

struct wl_display *SDLOP_Wayland_GetDisplay(void)
{
    return wl_data.display;
}

struct wl_surface *SDLOP_Wayland_GetWindowSurfaceHandle(SDL_Window *window)
{
    WaylandWindowData *wd = window ? (WaylandWindowData *)window->driverdata : NULL;
    return wd ? wd->surface : NULL;
}

void SDLOP_Wayland_SetGLActive(SDL_Window *window, bool active)
{
    WaylandWindowData *wd = window ? (WaylandWindowData *)window->driverdata : NULL;
    if (wd) {
        wd->gl_active = active;
        if (active) {
            /* native EGL buffers (pixel size) replace the clear colour's
             * geometry with EGL's next commit */
            int pw, ph;
            SDLOP_Wayland_GetWindowPixelSize(window, &pw, &ph);
            surface_set_buffer_geometry(window, wd, pw, ph);
        }
    }
}

bool SDLOP_Wayland_IsGLActive(SDL_Window *window)
{
    WaylandWindowData *wd = window ? (WaylandWindowData *)window->driverdata : NULL;
    return wd ? wd->gl_active : false;
}

void *SDLOP_Wayland_GetGLSurfaceSlot(SDL_Window *window)
{
    WaylandWindowData *wd = window ? (WaylandWindowData *)window->driverdata : NULL;
    return wd ? &wd->gl_surface : NULL;
}

void *SDLOP_Wayland_GetGLEGLWindowSlot(SDL_Window *window)
{
    WaylandWindowData *wd = window ? (WaylandWindowData *)window->driverdata : NULL;
    return wd ? &wd->gl_egl_window : NULL;
}

void SDLOP_Wayland_SetGLOffloadActive(SDL_Window *window, bool active)
{
    WaylandWindowData *wd = window ? (WaylandWindowData *)window->driverdata : NULL;
    if (wd) {
        wd->gl_offload_active = active;
    }
}

bool SDLOP_Wayland_IsGLOffloadActive(SDL_Window *window)
{
    WaylandWindowData *wd = window ? (WaylandWindowData *)window->driverdata : NULL;
    return wd ? wd->gl_offload_active : false;
}

void *SDLOP_Wayland_GetGLOffloadContextSlot(SDL_Window *window)
{
    WaylandWindowData *wd = window ? (WaylandWindowData *)window->driverdata : NULL;
    return wd ? &wd->gl_offload_ctx : NULL;
}

bool SDLOP_Wayland_CompositorHasHardwareBuffers(void)
{
    return wl_data.has_dmabuf || wl_data.has_wl_drm;
}

/* GL offload without dmabuf: frames are read back into a buffer of the same
 * cycle as software presentation (so the offload also never writes a
 * buffer the compositor holds). Without pixels_out this only sizes the
 * cycle; with it, a free buffer is reserved for PresentOffloadShm. */
bool SDLOP_Wayland_AcquireOffloadShm(SDL_Window *window, void **pixels_out, int *pitch_out, int *w_out, int *h_out)
{
    WaylandWindowData *wd = window ? (WaylandWindowData *)window->driverdata : NULL;
    if (!wd) {
        return SDL_SetError("Invalid window");
    }
    int w, h;
    SDLOP_Wayland_GetWindowPixelSize(window, &w, &h);
    shm_set_size(wd, w, h);
    if (pixels_out) {
        WaylandShmBuffer *b = wd->offload_buf;
        if (!b) {
            b = shm_acquire(wd);
            if (!b) {
                return false;
            }
        }
        /* overwritten by the GL frame: out of sync with any shadow */
        b->stale.x = b->stale.y = 0;
        b->stale.w = w;
        b->stale.h = h;
        wd->offload_buf = b;
        *pixels_out = b->map;
    }
    if (pitch_out) {
        int pitch;
        if (!wayland_rgb_pitch(wd->buffer_w, &pitch)) {
            return SDL_SetError("Window size overflow");
        }
        *pitch_out = pitch;
    }
    if (w_out) {
        *w_out = wd->buffer_w;
    }
    if (h_out) {
        *h_out = wd->buffer_h;
    }
    return true;
}

bool SDLOP_Wayland_PresentOffloadShm(SDL_Window *window)
{
    WaylandWindowData *wd = window ? (WaylandWindowData *)window->driverdata : NULL;
    if (!wd || !wd->offload_buf) {
        return SDL_SetError("Window has no acquired shm buffer");
    }
    WaylandShmBuffer *b = wd->offload_buf;
    wd->offload_buf = NULL;
    if (!wd->configured) {
        /* xsurface_configure commits wd->front once the handshake arrives */
        wd->front = b;
        return true;
    }
    shm_commit(wd, b, NULL, 0);
    return true;
}

/* ------------------------------------------------------------------ */
/* xdg-shell listeners                                                 */
/* ------------------------------------------------------------------ */

static void wm_base_ping(void *data, struct xdg_wm_base *wm_base, uint32_t serial)
{
    (void)data;
    xdg_wm_base_pong(wm_base, serial);
}

 const struct xdg_wm_base_listener wm_base_listener = {
    wm_base_ping,
};

/*
  Interactive resizes (as stock SDL3): while the toplevel is in the
  resizing state, compositors send a configure for every pointer motion,
  far more than a client can draw. A configure is applied only once the
  frame callback of the last applied one has fired - i.e. the compositor
  has shown a frame of that size - and the newest configure replaces any
  older one that is still waiting (acking the newest serial acks them all).
  So at most one size per presented frame reaches the application, each
  with RESIZED, PIXEL_SIZE_CHANGED and EXPOSED.

  The commit that answers the ack is the application's next frame; only a
  window without presented content gets the clear colour committed right
  away. A configure kept waiting longer than SDLOP_WL_RESIZE_STALL_MS (an
  application that stopped drawing, or a hidden output that sends no frame
  callbacks) is applied and committed anyway. Outside interactive resizes
  every configure is applied immediately.
*/
#define SDLOP_WL_RESIZE_STALL_MS 100

static void window_apply_configure(SDL_Window *window, uint32_t serial, bool force_commit);

static void window_frame_done(void *data, struct wl_callback *cb, uint32_t time)
{
    SDL_Window *window = (SDL_Window *)data;
    WaylandWindowData *wd = (WaylandWindowData *)window->driverdata;
    (void)time;
    wl_callback_destroy(cb);
    if (!wd || wd->frame_cb != cb) {
        return;
    }
    wd->frame_cb = NULL;
    if (wd->ack_pending && wd->xsurface) {
        window_apply_configure(window, wd->ack_serial, false);
    }
}

static const struct wl_callback_listener window_frame_listener = {
    window_frame_done,
};

/* ask for a frame callback with the surface's next commit, whoever makes
 * it (a software present, Mesa's eglSwapBuffers, the clear colour) */
static void window_request_frame(SDL_Window *window, WaylandWindowData *wd)
{
    if (!wd->frame_cb) {
        wd->frame_cb = wl_surface_frame(wd->surface);
        wl_callback_add_listener(wd->frame_cb, &window_frame_listener, window);
    }
}

static void window_cancel_frame(WaylandWindowData *wd)
{
    if (wd->frame_cb) {
        wl_callback_destroy(wd->frame_cb);
        wd->frame_cb = NULL;
    }
    wd->ack_pending = false;
    wd->ack_pending_since = 0;
    wd->resizing = false;
}

static void xsurface_configure(void *data, struct xdg_surface *xsurface, uint32_t serial)
{
    SDL_Window *window = (SDL_Window *)data;
    WaylandWindowData *wd = (WaylandWindowData *)window->driverdata;
    (void)xsurface;
    if (wd->configured && wd->resizing && wd->frame_cb) {
        /* the last applied size is not on screen yet: keep the newest */
        const Uint64 now = SDL_GetTicks();
        if (!wd->ack_pending) {
            wd->ack_pending_since = now;
        }
        wd->ack_pending = true;
        wd->ack_serial = serial;
        if (now - wd->ack_pending_since < SDLOP_WL_RESIZE_STALL_MS) {
            return;
        }
        window_apply_configure(window, serial, true); /* stalled */
        return;
    }
    window_apply_configure(window, serial, false);
}

static void window_apply_configure(SDL_Window *window, uint32_t serial, bool force_commit)
{
    WaylandWindowData *wd = (WaylandWindowData *)window->driverdata;
    wd->ack_pending = false;
    wd->ack_pending_since = 0;
    xdg_surface_ack_configure(wd->xsurface, serial);
    wd->configured = true;
    bool resized = false;

    if (wd->pending_w > 0 && wd->pending_h > 0 &&
        (wd->pending_w != window->w || wd->pending_h != window->h)) {
        window->w = wd->pending_w;
        window->h = wd->pending_h;
        resized = true;
        SDLOP_SendWindowEvent(window, SDL_EVENT_WINDOW_RESIZED, window->w, window->h);
        window_update_pixel_size(window, true);
        /* Stock 3.2.10 sends SAFE_AREA_CHANGED with every size change on
         * Wayland (measured: 4 SAFE for 4 resizes) and exactly one
         * MOVED(0,0) per window once a size is applied. The previous guard
         * additionally required this to be the FIRST configure, but
         * sway/wlroots send toplevel configure(0,0) first, so the block
         * only ever ran when first was already false - never fired. */
        SDLOP_SendWindowEvent(window, SDL_EVENT_WINDOW_SAFE_AREA_CHANGED, 0, 0);
        if (!wd->moved_reported) {
            wd->moved_reported = true;
            SDLOP_SendWindowEvent(window, SDL_EVENT_WINDOW_MOVED, 0, 0);
        }
    }
    if (window->flags & SDL_WINDOW_HIDDEN) {
        return;
    }
    if (wd->resizing) {
        window_request_frame(window, wd);
        if (resized) {
            /* redraw now: the application's frame answers the ack */
            SDLOP_SendWindowEvent(window, SDL_EVENT_WINDOW_EXPOSED, 0, 0);
            if (!force_commit && (wd->front || wd->gl_active)) {
                wl_display_flush(wl_data.display);
                return;
            }
        }
    }
    window_commit(window);
}

/* a configure kept waiting by an interactive resize for too long */
 void window_check_resize_stall(SDL_Window *window)
{
    WaylandWindowData *wd = (WaylandWindowData *)window->driverdata;
    if (wd && wd->ack_pending && wd->xsurface &&
        SDL_GetTicks() - wd->ack_pending_since >= SDLOP_WL_RESIZE_STALL_MS) {
        window_apply_configure(window, wd->ack_serial, true);
    }
}

static const struct xdg_surface_listener xsurface_listener = {
    xsurface_configure,
};

static void toplevel_configure(void *data, struct xdg_toplevel *toplevel, int32_t width, int32_t height, struct wl_array *states)
{
    SDL_Window *window = (SDL_Window *)data;
    WaylandWindowData *wd = (WaylandWindowData *)window->driverdata;
    (void)toplevel;

    wd->pending_w = width;
    wd->pending_h = height;

    /* update maximized/fullscreen flags */
    bool maximized = false, fullscreen = false, suspended = false, resizing = false;
    const uint32_t *s;
    wl_array_for_each(s, states) {
        if (*s == XDG_TOPLEVEL_STATE_RESIZING) {
            resizing = true;
        } else if (*s == XDG_TOPLEVEL_STATE_MAXIMIZED) {
            maximized = true;
        } else if (*s == XDG_TOPLEVEL_STATE_FULLSCREEN) {
            fullscreen = true;
        } else if (*s == XDG_TOPLEVEL_STATE_SUSPENDED) {
            suspended = true;
        }
    }
    if (maximized && !(window->flags & SDL_WINDOW_MAXIMIZED)) {
        window->flags |= SDL_WINDOW_MAXIMIZED;
        SDLOP_SendWindowEvent(window, SDL_EVENT_WINDOW_MAXIMIZED, 0, 0);
    } else if (!maximized && (window->flags & SDL_WINDOW_MAXIMIZED)) {
        window->flags &= ~SDL_WINDOW_MAXIMIZED;
        SDLOP_SendWindowEvent(window, SDL_EVENT_WINDOW_RESTORED, 0, 0);
    }
    if (fullscreen && !(window->flags & SDL_WINDOW_FULLSCREEN)) {
        window->flags |= SDL_WINDOW_FULLSCREEN;
        SDLOP_SendWindowEvent(window, SDL_EVENT_WINDOW_ENTER_FULLSCREEN, 0, 0);
    } else if (!fullscreen && (window->flags & SDL_WINDOW_FULLSCREEN)) {
        window->flags &= ~SDL_WINDOW_FULLSCREEN;
        SDLOP_SendWindowEvent(window, SDL_EVENT_WINDOW_LEAVE_FULLSCREEN, 0, 0);
    }
    (void)suspended;
    wd->resizing = resizing; /* for the xdg_surface.configure that follows */
}

static void toplevel_close(void *data, struct xdg_toplevel *toplevel)
{
    SDL_Window *window = (SDL_Window *)data;
    (void)toplevel;
    SDLOP_SendWindowEvent(window, SDL_EVENT_WINDOW_CLOSE_REQUESTED, 0, 0);
}

static void toplevel_bounds(void *data, struct xdg_toplevel *toplevel, int32_t width, int32_t height)
{
    (void)data;
    (void)toplevel;
    (void)width;
    (void)height;
}

static void toplevel_caps(void *data, struct xdg_toplevel *toplevel, struct wl_array *capabilities)
{
    (void)data;
    (void)toplevel;
    (void)capabilities;
}

static const struct xdg_toplevel_listener toplevel_listener = {
    toplevel_configure,
    toplevel_close,
    toplevel_bounds,
    toplevel_caps,
};

/* ------------------------------------------------------------------ */
/* driver interface                                                    */
/* ------------------------------------------------------------------ */

 void wayland_Quit(SDLop_VideoDevice *device);
static bool wayland_SetWindowIcon(SDLop_VideoDevice *device, SDL_Window *window, SDL_Surface *icon);
static bool wayland_SetWindowOpacity(SDLop_VideoDevice *device, SDL_Window *window, float opacity);

 bool wayland_Init(SDLop_VideoDevice *device)
{
    memset(&wl_data, 0, sizeof(wl_data));

    const char *display_name = getenv("WAYLAND_DISPLAY");
    if (!display_name && !SDL_GetHint(SDL_HINT_VIDEO_DRIVER)) {
        /* don't fail hard when probing: no wayland session */
        return SDL_SetError("WAYLAND_DISPLAY not set");
    }

    /* SDL3-style: libwayland-client is dlopen-ed, never linked */
    if (!SDLOP_Wayland_LoadSymbols()) {
        return false;
    }

    wl_data.display = wl_display_connect(NULL);
    if (!wl_data.display) {
        return SDL_SetError("Could not connect to Wayland display");
    }
    wl_data.registry = wl_display_get_registry(wl_data.display);
    wl_registry_add_listener(wl_data.registry, &registry_listener, &wl_data);
    if (wl_display_roundtrip(wl_data.display) < 0) {
        SDLOP_Wayland_Clipboard_Quit();
        SDLOP_Wayland_TextInput_Quit();
        SDLOP_Wayland_Tablet_Quit();
        wl_display_disconnect(wl_data.display);
        wl_data.display = NULL;
        return SDL_SetError("Wayland registry roundtrip failed");
    }
    if (!wl_data.compositor || !wl_data.wm_base || !wl_data.shm) {
        SDLOP_Wayland_Clipboard_Quit();
        SDLOP_Wayland_TextInput_Quit();
        SDLOP_Wayland_Tablet_Quit();
        wl_display_disconnect(wl_data.display);
        wl_data.display = NULL;
        return SDL_SetError("Wayland compositor missing required globals (wl_compositor/xdg_wm_base/wl_shm)");
    }
    /* second roundtrip so seat capabilities (keyboard/pointer) arrive */
    wl_display_roundtrip(wl_data.display);
    wl_data.shm_queue = wl_display_create_queue(wl_data.display);
    if (!wl_data.shm_queue) {
        wayland_Quit(device);
        return SDL_SetError("wl_display_create_queue failed");
    }

    /* system clipboard when the compositor has wl_data_device_manager;
     * otherwise the generic in-process clipboard (hooks left NULL) */
    const bool clip = SDLOP_Wayland_Clipboard_Available();
    const bool prim = SDLOP_Wayland_PrimarySelection_Available();
    device->GetWindowSizeInPixels = wayland_GetWindowSizeInPixels;
    device->SetWindowIcon = wl_data.toplevel_icon_manager ? wayland_SetWindowIcon : NULL;
    device->SetWindowOpacity = wl_data.alpha_modifier ? wayland_SetWindowOpacity : NULL;
    device->StartTextInput = wayland_StartTextInput;
    device->StopTextInput = wayland_StopTextInput;
    device->UpdateTextInputArea = wayland_UpdateTextInputArea;
    device->ClearComposition = wayland_ClearComposition;
    device->ResizeWindowFramebuffer = wayland_ResizeWindowFramebuffer;
    device->SetClipboardData = clip ? SDLOP_Wayland_SetClipboardData : NULL;
    device->GetClipboardData = clip ? SDLOP_Wayland_GetClipboardData : NULL;
    device->HasClipboardData = clip ? SDLOP_Wayland_HasClipboardData : NULL;
    device->GetTextMimeTypes = clip ? SDLOP_Wayland_GetTextMimeTypes : NULL;
    device->SetPrimarySelectionText = prim ? SDLOP_Wayland_SetPrimarySelectionText : NULL;
    device->GetPrimarySelectionText = prim ? SDLOP_Wayland_GetPrimarySelectionText : NULL;
    device->HasPrimarySelectionText = prim ? SDLOP_Wayland_HasPrimarySelectionText : NULL;
    return true;
}

 void wayland_Quit(SDLop_VideoDevice *device)
{
    (void)device;
    SDLOP_Wayland_GL_Deinit();
    SDLOP_Wayland_Clipboard_Quit();
    SDLOP_Wayland_TextInput_Quit();
    SDLOP_Wayland_Tablet_Quit();
    wayland_release_pointer_lock();
    if (wl_data.confined_pointer) {
        zwp_confined_pointer_v1_destroy(wl_data.confined_pointer);
    }
    wayland_cursor_quit();
    if (wl_data.decoration_manager) {
        zxdg_decoration_manager_v1_destroy(wl_data.decoration_manager);
    }
    if (wl_data.idle_inhibit_manager) {
        zwp_idle_inhibit_manager_v1_destroy(wl_data.idle_inhibit_manager);
    }
    if (wl_data.shortcuts_inhibit_manager) {
        zwp_keyboard_shortcuts_inhibit_manager_v1_destroy(wl_data.shortcuts_inhibit_manager);
    }
    if (wl_data.activation) {
        xdg_activation_v1_destroy(wl_data.activation);
    }
    if (wl_data.pointer_constraints) {
        zwp_pointer_constraints_v1_destroy(wl_data.pointer_constraints);
    }
    if (wl_data.relative_manager) {
        zwp_relative_pointer_manager_v1_destroy(wl_data.relative_manager);
    }
    if (wl_data.keyboard) {
        wl_keyboard_destroy(wl_data.keyboard);
    }
    for (size_t i = 0; i < SDL_arraysize(hit_test_cursors); i++) {
        free_cursor_data(hit_test_cursors[i]);
        hit_test_cursors[i] = NULL;
    }
    if (wl_data.cursor_shape_device) {
        wp_cursor_shape_device_v1_destroy(wl_data.cursor_shape_device);
    }
    if (wl_data.cursor_shape_manager) {
        wp_cursor_shape_manager_v1_destroy(wl_data.cursor_shape_manager);
    }
    if (wl_data.toplevel_icon_manager) {
        xdg_toplevel_icon_manager_v1_destroy(wl_data.toplevel_icon_manager);
    }
    if (wl_data.exporter) {
        zxdg_exporter_v2_destroy(wl_data.exporter);
    }
    if (wl_data.wm_dialog) {
        xdg_wm_dialog_v1_destroy(wl_data.wm_dialog);
    }
    if (wl_data.alpha_modifier) {
        wp_alpha_modifier_v1_destroy(wl_data.alpha_modifier);
    }
    if (wl_data.pointer_warp) {
        wp_pointer_warp_v1_destroy(wl_data.pointer_warp);
    }
    destroy_pinch_gesture();
    if (wl_data.pointer_gestures) {
        if (zwp_pointer_gestures_v1_get_version(wl_data.pointer_gestures) >=
            ZWP_POINTER_GESTURES_V1_RELEASE_SINCE_VERSION) {
            zwp_pointer_gestures_v1_release(wl_data.pointer_gestures);
        } else {
            zwp_pointer_gestures_v1_destroy(wl_data.pointer_gestures);
        }
    }
    if (wl_data.pointer) {
        wl_pointer_destroy(wl_data.pointer);
    }
    for (int i = 0; i < wl_data.num_outputs; i++) {
        if (wl_data.outputs[i].display_id) {
            SDLOP_DelDisplay(wl_data.outputs[i].display_id, false);
            wl_data.outputs[i].display_id = 0;
        }
        wl_output_destroy(wl_data.outputs[i].output);
        wl_data.outputs[i].output = NULL;
    }
    wl_data.num_outputs = 0;
    if (wl_data.seat) {
        if (wl_data.touch) {
            wl_touch_destroy(wl_data.touch);
            wl_data.touch = NULL;
        }
        wl_seat_destroy(wl_data.seat);
        wl_data.seat = NULL;
    }
    if (wl_data.wm_base) {
        xdg_wm_base_destroy(wl_data.wm_base);
    }
    if (wl_data.fractional_manager) {
        wp_fractional_scale_manager_v1_destroy(wl_data.fractional_manager);
    }
    if (wl_data.viewporter) {
        wp_viewporter_destroy(wl_data.viewporter);
    }
    if (wl_data.shm_queue) {
        wl_event_queue_destroy(wl_data.shm_queue);
    }
    if (wl_data.shm) {
        wl_shm_destroy(wl_data.shm);
    }
    if (wl_data.compositor) {
        wl_compositor_destroy(wl_data.compositor);
    }
    if (wl_data.registry) {
        wl_registry_destroy(wl_data.registry);
    }
    if (wl_data.display) {
        wl_display_flush(wl_data.display);
        wl_display_disconnect(wl_data.display);
    }
    memset(&wl_data, 0, sizeof(wl_data));
    SDLOP_Wayland_UnloadSymbols();
}

/* (Re)create the xdg role objects and start the configure handshake. Used at
 * creation and on every remap: hiding destroys the role objects (as stock
 * SDL3's Wayland driver does), so showing is a fresh handshake instead of a
 * re-commit of an unmapped surface - compositors require a new configure
 * before any buffer may be attached again ("xdg_surface has never been
 * configured" otherwise). */
/* xdg_toplevel min/max size: SDL limits, or the fixed size of a
 * non-resizable window */
 void apply_size_limits(SDL_Window *window)
{
    WaylandWindowData *wd = (WaylandWindowData *)window->driverdata;
    if (!wd || !wd->toplevel) {
        return;
    }
    int min_w = window->min_w, min_h = window->min_h, max_w = window->max_w, max_h = window->max_h;
    if (!(window->flags & SDL_WINDOW_RESIZABLE) && !(window->flags & (SDL_WINDOW_FULLSCREEN | SDL_WINDOW_MAXIMIZED))) {
        min_w = max_w = window->w;
        min_h = max_h = window->h;
    }
    xdg_toplevel_set_min_size(wd->toplevel, min_w, min_h);
    xdg_toplevel_set_max_size(wd->toplevel, max_w, max_h);
}

/* SDL3 window properties: the native Wayland objects, as stock SDL
 * publishes them (apps with their own renderer: wgpu, bgfx, ...). The xdg
 * role objects follow hide/show and popup re-creation. */
static void wayland_update_window_props(SDL_Window *window)
{
    WaylandWindowData *wd = (WaylandWindowData *)window->driverdata;
    /* window->props directly: SDL_GetWindowProperties() rejects a window
     * that is still being created */
    if (!window->props) {
        if (!wd) {
            return;
        }
        window->props = SDL_CreateProperties();
    }
    const SDL_PropertiesID props = window->props;
    if (!props) {
        return;
    }
    SDL_SetPointerProperty(props, SDL_PROP_WINDOW_WAYLAND_DISPLAY_POINTER, wd ? wl_data.display : NULL);
    SDL_SetPointerProperty(props, SDL_PROP_WINDOW_WAYLAND_SURFACE_POINTER, wd ? wd->surface : NULL);
    SDL_SetPointerProperty(props, SDL_PROP_WINDOW_WAYLAND_VIEWPORT_POINTER, wd ? wd->viewport : NULL);
    SDL_SetPointerProperty(props, SDL_PROP_WINDOW_WAYLAND_XDG_SURFACE_POINTER, wd ? wd->xsurface : NULL);
    SDL_SetPointerProperty(props, SDL_PROP_WINDOW_WAYLAND_XDG_TOPLEVEL_POINTER, wd ? wd->toplevel : NULL);
    SDL_SetPointerProperty(props, SDL_PROP_WINDOW_WAYLAND_XDG_POPUP_POINTER, wd ? wd->popup : NULL);
}

static void destroy_window_icon(WaylandWindowData *wd)
{
    if (wd->icon) {
        xdg_toplevel_icon_v1_destroy(wd->icon); /* before its buffers */
        wd->icon = NULL;
    }
    for (int i = 0; i < wd->num_icon_buffers; i++) {
        wl_buffer_destroy(wd->icon_buffers[i]);
    }
    free(wd->icon_buffers);
    wd->icon_buffers = NULL;
    wd->num_icon_buffers = 0;
}

static int icon_size_compare(const void *a, const void *b)
{
    const SDL_Surface *s1 = *(SDL_Surface *const *)a, *s2 = *(SDL_Surface *const *)b;
    return (s1->w * s1->h > s2->w * s2->h) - (s1->w * s1->h < s2->w * s2->h);
}

/* xdg_toplevel_icon_v1 (stock): one square buffer per integer scale of the
 * icon's alternate images, non-square images centred; the icon object is
 * immutable once set, so every call builds a new one */
static bool wayland_SetWindowIcon(SDLop_VideoDevice *device, SDL_Window *window, SDL_Surface *icon)
{
    (void)device;
    WaylandWindowData *wd = (WaylandWindowData *)window->driverdata;
    if (!wd) {
        return SDL_SetError("Invalid window");
    }
    int count = 0;
    SDL_Surface **images = SDL_GetSurfaceImages(icon, &count);
    if (!images) {
        return false;
    }
    /* ascending size: the largest image of each scale wins */
    SDL_qsort(images, (size_t)count, sizeof(*images), icon_size_compare);
    destroy_window_icon(wd);
    wd->icon_buffers = (struct wl_buffer **)calloc((size_t)count, sizeof(*wd->icon_buffers));
    if (!wd->icon_buffers) {
        SDL_free(images);
        return SDL_OutOfMemory();
    }
    wd->icon = xdg_toplevel_icon_manager_v1_create_icon(wl_data.toplevel_icon_manager);
    const int base = SDL_max(icon->w, icon->h);
    bool ok = base > 0;
    for (int i = 0; ok && i < count; i++) {
        const int size = SDL_max(images[i]->w, images[i]->h);
        const int scale = size / base;
        if (scale < 1) {
            continue; /* smaller than the base image (stock) */
        }
        SDL_Surface *s = images[i]->format == SDL_PIXELFORMAT_ARGB8888
                             ? images[i]
                             : SDL_ConvertSurface(images[i], SDL_PIXELFORMAT_ARGB8888);
        struct wl_buffer *b = NULL;
        if (s) {
            b = create_shm_argb_buffer((const uint32_t *)s->pixels, s->w, s->h, s->pitch / 4, size, size,
                                       (size - s->w) / 2, (size - s->h) / 2);
            if (s != images[i]) {
                SDL_DestroySurface(s);
            }
        }
        if (!b) {
            ok = SDL_SetError("wayland: failed to create an icon buffer");
            break;
        }
        wd->icon_buffers[wd->num_icon_buffers++] = b;
        xdg_toplevel_icon_v1_add_buffer(wd->icon, b, scale);
    }
    SDL_free(images);
    if (!ok) {
        destroy_window_icon(wd);
        return false;
    }
    if (wd->toplevel) {
        xdg_toplevel_icon_manager_v1_set_icon(wl_data.toplevel_icon_manager, wd->toplevel, wd->icon);
    }
    wl_display_flush(wl_data.display);
    return true;
}

/* xdg_dialog_v1 (stock): modal state of a toplevel with a parent; without
 * the protocol the parent relation alone is all the compositor gets */
static void apply_modal(SDL_Window *window, bool modal)
{
    WaylandWindowData *wd = (WaylandWindowData *)window->driverdata;
    if (!wd || !wd->toplevel || !wl_data.wm_dialog) {
        return;
    }
    if (modal) {
        if (!wd->dialog) {
            wd->dialog = xdg_wm_dialog_v1_get_xdg_dialog(wl_data.wm_dialog, wd->toplevel);
        }
        xdg_dialog_v1_set_modal(wd->dialog);
    } else if (wd->dialog) {
        xdg_dialog_v1_unset_modal(wd->dialog);
    }
}

 bool wayland_SetWindowModal(SDLop_VideoDevice *device, SDL_Window *window, bool modal)
{
    (void)device;
    apply_modal(window, modal);
    wl_display_flush(wl_data.display);
    return true;
}

/* wp_alpha_modifier_v1 (stock): the compositor multiplies the surface
 * alpha; double-buffered, so commit it now unless EGL commits every frame
 * anyway (a bare commit does not touch the attached buffer) */
static bool wayland_SetWindowOpacity(SDLop_VideoDevice *device, SDL_Window *window, float opacity)
{
    (void)device;
    WaylandWindowData *wd = (WaylandWindowData *)window->driverdata;
    if (!wd) {
        return SDL_SetError("Invalid window");
    }
    if (!wd->alpha) {
        wd->alpha = wp_alpha_modifier_v1_get_surface(wl_data.alpha_modifier, wd->surface);
    }
    wp_alpha_modifier_surface_v1_set_multiplier(wd->alpha, (uint32_t)((double)UINT32_MAX * (double)opacity));
    window->opacity = opacity; /* the region follows it now */
    window_update_opaque_region(window, wd);
    if (wd->configured) {
        if (wd->gl_active && !wd->gl_offload_active) {
            wl_surface_commit(wd->surface);
        } else {
            window_commit(window);
        }
    }
    wl_display_flush(wl_data.display);
    return true;
}

/* xdg-foreign (stock): SDL_PROP_WINDOW_WAYLAND_XDG_TOPLEVEL_EXPORT_HANDLE_STRING
 * names the toplevel to other clients, e.g. the file chooser portal
 * ("wayland:<handle>" parent) */
static void exported_handle(void *data, struct zxdg_exported_v2 *exported, const char *handle)
{
    (void)exported;
    SDL_Window *window = (SDL_Window *)data;
    if (!window->props) { /* still being created: SDL_GetWindowProperties() refuses it */
        window->props = SDL_CreateProperties();
    }
    if (window->props) {
        SDL_SetStringProperty(window->props, SDL_PROP_WINDOW_WAYLAND_XDG_TOPLEVEL_EXPORT_HANDLE_STRING, handle);
    }
}

static const struct zxdg_exported_v2_listener exported_listener = { exported_handle };

static void destroy_role_objects(WaylandWindowData *wd)
{
    if (wd->exported) {
        zxdg_exported_v2_destroy(wd->exported);
        wd->exported = NULL;
        if (wd->window && wd->window->props) {
            SDL_SetStringProperty(wd->window->props, SDL_PROP_WINDOW_WAYLAND_XDG_TOPLEVEL_EXPORT_HANDLE_STRING, NULL);
        }
    }
    if (wd->dialog) {
        xdg_dialog_v1_destroy(wd->dialog); /* before its toplevel */
        wd->dialog = NULL;
    }
    if (wd->decoration) {
        zxdg_toplevel_decoration_v1_destroy(wd->decoration); /* before its toplevel */
        wd->decoration = NULL;
    }
    if (wd->toplevel) {
        xdg_toplevel_destroy(wd->toplevel);
        wd->toplevel = NULL;
    }
    if (wd->popup) {
        xdg_popup_destroy(wd->popup);
        wd->popup = NULL;
    }
    if (wd->xsurface) {
        xdg_surface_destroy(wd->xsurface);
        wd->xsurface = NULL;
    }
}

/* xdg_popup: placed relative to the parent surface at the SDL offset */
static void popup_configure(void *data, struct xdg_popup *popup, int32_t x, int32_t y, int32_t width, int32_t height)
{
    SDL_Window *window = (SDL_Window *)data;
    WaylandWindowData *wd = (WaylandWindowData *)window->driverdata;
    (void)popup;
    if (width > 0 && height > 0) {
        wd->pending_w = width;
        wd->pending_h = height;
    }
    if (window->parent) {
        const int nx = window->parent->x + x;
        const int ny = window->parent->y + y;
        if (nx != window->x || ny != window->y) {
            window->x = nx;
            window->y = ny;
            SDLOP_SendWindowEvent(window, SDL_EVENT_WINDOW_MOVED, nx, ny); /* reported parent-relative */
        }
    }
}

static void popup_done(void *data, struct xdg_popup *popup)
{
    (void)popup;
    /* dismissed by the compositor (click outside a popup menu) */
    SDL_HideWindow((SDL_Window *)data);
}

static void popup_repositioned(void *data, struct xdg_popup *popup, uint32_t token)
{
    (void)data;
    (void)popup;
    (void)token;
}

static const struct xdg_popup_listener popup_listener = {
    popup_configure,
    popup_done,
    popup_repositioned,
};

static bool create_popup_role(SDL_Window *window)
{
    WaylandWindowData *wd = (WaylandWindowData *)window->driverdata;
    WaylandWindowData *pd = window->parent ? (WaylandWindowData *)window->parent->driverdata : NULL;
    if (!pd || !pd->xsurface) {
        xdg_surface_destroy(wd->xsurface);
        wd->xsurface = NULL;
        return SDL_SetError("Popup parent window is not mapped");
    }
    struct xdg_positioner *pos = xdg_wm_base_create_positioner(wl_data.wm_base);
    xdg_positioner_set_size(pos, window->w, window->h);
    xdg_positioner_set_anchor_rect(pos, window->popup_offset_x, window->popup_offset_y, 1, 1);
    xdg_positioner_set_anchor(pos, XDG_POSITIONER_ANCHOR_TOP_LEFT);
    xdg_positioner_set_gravity(pos, XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT);
    /* stock SDL3: keep menus on screen by sliding/flipping */
    xdg_positioner_set_constraint_adjustment(pos, XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_X |
                                                      XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_Y |
                                                      XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_X |
                                                      XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_Y);
    wd->popup = xdg_surface_get_popup(wd->xsurface, pd->xsurface, pos);
    xdg_positioner_destroy(pos);
    if (!wd->popup) {
        xdg_surface_destroy(wd->xsurface);
        wd->xsurface = NULL;
        return SDL_SetError("xdg_surface_get_popup failed");
    }
    xdg_popup_add_listener(wd->popup, &popup_listener, window);
    wd->moved_reported = true; /* popup positions come from popup_configure */
    if (window->flags & SDL_WINDOW_TOOLTIP) {
        /* tooltips never take input */
        struct wl_region *empty = wl_compositor_create_region(wl_data.compositor);
        wl_surface_set_input_region(wd->surface, empty);
        wl_region_destroy(empty);
    } else if (wl_data.seat && wl_data.input_serial && !(window->flags & SDL_WINDOW_NOT_FOCUSABLE)) {
        /* popup menus take the keyboard and are dismissed on outside clicks */
        xdg_popup_grab(wd->popup, wl_data.seat, wl_data.input_serial);
    }
    wl_surface_commit(wd->surface);
    return true;
}

static bool wayland_create_role_objects_raw(SDL_Window *window)
{
    WaylandWindowData *wd = (WaylandWindowData *)window->driverdata;
    wd->xsurface = xdg_wm_base_get_xdg_surface(wl_data.wm_base, wd->surface);
    if (!wd->xsurface) {
        return SDL_SetError("xdg_wm_base_get_xdg_surface failed");
    }
    xdg_surface_add_listener(wd->xsurface, &xsurface_listener, window);
    if (SDLOP_WINDOW_IS_POPUP(window)) {
        return create_popup_role(window);
    }
    wd->toplevel = xdg_surface_get_toplevel(wd->xsurface);
    if (!wd->toplevel) {
        xdg_surface_destroy(wd->xsurface);
        wd->xsurface = NULL;
        return SDL_SetError("xdg_surface_get_toplevel failed");
    }
    xdg_toplevel_add_listener(wd->toplevel, &toplevel_listener, window);
    xdg_toplevel_set_title(wd->toplevel, window->title ? window->title : "SDLop");
    xdg_toplevel_set_app_id(wd->toplevel, SDLOP_GetAppID());
    if (wd->icon) {
        /* re-shown window: a fresh toplevel (an icon can be set on many) */
        xdg_toplevel_icon_manager_v1_set_icon(wl_data.toplevel_icon_manager, wd->toplevel, wd->icon);
    }
    if (wl_data.decoration_manager) {
        wd->decoration = zxdg_decoration_manager_v1_get_toplevel_decoration(wl_data.decoration_manager, wd->toplevel);
        zxdg_toplevel_decoration_v1_set_mode(wd->decoration, (window->flags & SDL_WINDOW_BORDERLESS)
                                                                 ? ZXDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE
                                                                 : ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
    }
    if (wl_data.exporter) {
        wd->exported = zxdg_exporter_v2_export_toplevel(wl_data.exporter, wd->surface);
        zxdg_exported_v2_add_listener(wd->exported, &exported_listener, window);
    }
    apply_size_limits(window);
    if (window->parent && window->parent->driverdata &&
        ((WaylandWindowData *)window->parent->driverdata)->toplevel) {
        xdg_toplevel_set_parent(wd->toplevel, ((WaylandWindowData *)window->parent->driverdata)->toplevel);
    }
    if ((window->flags & SDL_WINDOW_MODAL) && window->parent) {
        apply_modal(window, true);
    }
    if (window->flags & SDL_WINDOW_FULLSCREEN) {
        xdg_toplevel_set_fullscreen(wd->toplevel, NULL);
    }
    if (window->flags & SDL_WINDOW_MAXIMIZED) {
        xdg_toplevel_set_maximized(wd->toplevel);
    }
    /* kick off the configure sequence (buffer is attached by
     * xsurface_configure once the compositor answers) */
    wl_surface_commit(wd->surface);
    return true;
}

static bool wayland_create_role_objects(SDL_Window *window)
{
    const bool ok = wayland_create_role_objects_raw(window);
    wayland_update_window_props(window);
    return ok;
}

 bool wayland_CreateWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    WaylandWindowData *wd = (WaylandWindowData *)calloc(1, sizeof(*wd));
    if (!wd) {
        return SDL_OutOfMemory();
    }
    wd->surface = wl_compositor_create_surface(wl_data.compositor);
    if (!wd->surface) {
        free(wd);
        return SDL_SetError("wl_compositor_create_surface failed");
    }
    wl_surface_add_listener(wd->surface, &surface_listener, window);
    wd->window = window;
    wd->dest_w = wd->dest_h = -1;
    wd->transparent = (window->flags & SDL_WINDOW_TRANSPARENT) != 0;
    window->driverdata = wd; /* window_clear_xrgb() needs it from here on */
    window_update_opaque_region(window, wd);
    if (wd->transparent && sdlop_glattrs.alpha_size == 0) {
        sdlop_glattrs.alpha_size = 8; /* an EGL config with alpha (stock) */
    }
    if (wl_data.viewporter) {
        wd->viewport = wp_viewporter_get_viewport(wl_data.viewporter, wd->surface);
    }
    /* fractional scales need the viewport (stock) */
    if (wl_data.fractional_manager && wd->viewport) {
        wd->fractional = wp_fractional_scale_manager_v1_get_fractional_scale(wl_data.fractional_manager, wd->surface);
        wp_fractional_scale_v1_add_listener(wd->fractional, &fractional_listener, window);
    }
    /* initial scale until the compositor tells (stock): the parent's for
     * popups, else the largest output scale */
    wd->scale_factor = 1.0;
    if (SDLOP_WINDOW_IS_POPUP(window) && window->parent && window->parent->driverdata) {
        wd->scale_factor = ((WaylandWindowData *)window->parent->driverdata)->scale_factor;
    } else {
        for (int i = 0; i < wl_data.num_outputs; i++) {
            if (wl_data.outputs[i].scale > wd->scale_factor) {
                wd->scale_factor = wl_data.outputs[i].scale;
            }
        }
    }
    window->display_scale = (float)wd->scale_factor;
    window->driverdata = wd;
    SDLOP_Wayland_GetWindowPixelSize(window, &wd->pixel_w, &wd->pixel_h);

    if (!wayland_create_role_objects(window)) {
        if (wd->fractional) {
            wp_fractional_scale_v1_destroy(wd->fractional);
        }
        if (wd->viewport) {
            wp_viewport_destroy(wd->viewport);
        }
        wl_surface_destroy(wd->surface);
        window->driverdata = NULL;
        free(wd);
        return false;
    }
    if (sdlop.suspend_screensaver && wl_data.idle_inhibit_manager) {
        wd->idle_inhibitor = zwp_idle_inhibit_manager_v1_create_inhibitor(wl_data.idle_inhibit_manager, wd->surface);
    }
    wayland_update_window_props(window);
    wl_display_roundtrip(wl_data.display);
    return true;
}

 void wayland_DestroyWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    WaylandWindowData *wd = (WaylandWindowData *)window->driverdata;
    if (!wd) {
        return;
    }
    window_cancel_frame(wd);
    if (wl_data.pointer_focus == window) {
        wl_data.pointer_focus = NULL;
    }
    if (wl_data.relative_lock_window == window) {
        wayland_release_pointer_lock();
        wl_data.relative_lock_window = NULL;
    }
    if (wl_data.confine_window == window) {
        zwp_confined_pointer_v1_destroy(wl_data.confined_pointer);
        wl_data.confined_pointer = NULL;
        wl_data.confine_window = NULL;
    }
    if (wd->idle_inhibitor) {
        zwp_idle_inhibitor_v1_destroy(wd->idle_inhibitor);
    }
    if (wd->shortcuts_inhibitor) {
        zwp_keyboard_shortcuts_inhibitor_v1_destroy(wd->shortcuts_inhibitor);
    }
    SDLOP_Wayland_GL_WindowDestroyed(window);
    SDLOP_Wayland_TextInput_WindowDestroyed(window);
    SDLOP_Wayland_Tablet_WindowDestroyed(window);
    if (wl_data.pinch_focus == window) {
        wl_data.pinch_focus = NULL;
    }
    if (window->surface) {
        SDL_DestroySurface(window->surface);
        window->surface = NULL;
    }
    destroy_role_objects(wd);
    destroy_window_icon(wd);
    if (wd->alpha) {
        wp_alpha_modifier_surface_v1_destroy(wd->alpha);
    }
    if (wd->fractional) {
        wp_fractional_scale_v1_destroy(wd->fractional);
    }
    if (wd->viewport) {
        wp_viewport_destroy(wd->viewport);
    }
    if (wd->surface) {
        wl_surface_destroy(wd->surface);
    }
    window_destroy_buffers(wd);
    free(wd);
    window->driverdata = NULL;
    wayland_update_window_props(window);
}

 void wayland_ShowWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    WaylandWindowData *wd = (WaylandWindowData *)window->driverdata;
    if (!wd) {
        return;
    }
    if (!wd->toplevel && !wd->popup) {
        /* remap after hide: fresh role objects + configure handshake;
         * xsurface_configure attaches the buffer */
        if (wayland_create_role_objects(window)) {
            wl_display_flush(wl_data.display);
        }
        return;
    }
    window_commit(window);
    wl_display_flush(wl_data.display);
}

 void wayland_HideWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    WaylandWindowData *wd = (WaylandWindowData *)window->driverdata;
    if (!wd) {
        return;
    }
    /* Unmap the stock way: destroy the role objects first - leaving them on
     * a buffer-less surface strands the xdg_surface in a state where the
     * next buffer attach is a protocol error, and a bare commit alone will
     * not restart the configure handshake. */
    destroy_role_objects(wd);
    window_cancel_frame(wd); /* an unmapped surface gets no frame callbacks */
    wayland_update_window_props(window);
    wl_surface_attach(wd->surface, NULL, 0, 0);
    wl_surface_commit(wd->surface);
    wd->configured = false;
    wd->mapped = false;
    wd->pending_w = 0;
    wd->pending_h = 0;
    wl_display_flush(wl_data.display);
}

 bool wayland_SetWindowTitle(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    WaylandWindowData *wd = (WaylandWindowData *)window->driverdata;
    if (wd && wd->toplevel) {
        xdg_toplevel_set_title(wd->toplevel, window->title);
        wl_display_flush(wl_data.display);
    }
    return true;
}

 bool wayland_SetWindowSize(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    /* clients can only suggest sizes on Wayland; update buffer and let the
     * compositor confirm via configure */
    WaylandWindowData *wd = (WaylandWindowData *)window->driverdata;
    int pw, ph;
    SDLOP_Wayland_GetWindowPixelSize(window, &pw, &ph);
    window_resize_buffers(window, pw, ph);
    apply_size_limits(window);
    window_commit(window);
    wl_display_flush(wl_data.display);
    SDLOP_SendWindowEvent(window, SDL_EVENT_WINDOW_RESIZED, window->w, window->h);
    if (wd) {
        wd->pixel_w = pw;
        wd->pixel_h = ph;
    }
    SDLOP_SendWindowEvent(window, SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED, pw, ph);
    /* stock pairs SAFE_AREA_CHANGED with every size change, including this
     * client-initiated one (measured on 3.2.10 with the behaviour probe) */
    SDLOP_SendWindowEvent(window, SDL_EVENT_WINDOW_SAFE_AREA_CHANGED, 0, 0);
    return true;
}

 bool wayland_SetWindowPosition(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    WaylandWindowData *wd = (WaylandWindowData *)window->driverdata;
    if (SDLOP_WINDOW_IS_POPUP(window) && wd) {
        /* xdg_popup positions are fixed at creation (reposition needs
         * xdg_wm_base v3): remap with the new offset, as SDL3 does */
        if (wd->popup) {
            destroy_role_objects(wd);
            wl_surface_attach(wd->surface, NULL, 0, 0);
            wl_surface_commit(wd->surface);
            wd->configured = false;
            wd->mapped = false;
            if (!wayland_create_role_objects(window)) {
                return false;
            }
            wl_display_flush(wl_data.display);
        }
        return true;
    }
    return SDL_SetError("Wayland does not allow absolute window positioning");
}

 void wayland_MinimizeWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    WaylandWindowData *wd = (WaylandWindowData *)window->driverdata;
    if (wd && wd->toplevel) {
        xdg_toplevel_set_minimized(wd->toplevel);
        wl_display_flush(wl_data.display);
        window->flags |= SDL_WINDOW_MINIMIZED;
        SDLOP_SendWindowEvent(window, SDL_EVENT_WINDOW_MINIMIZED, 0, 0);
    }
}

 void wayland_MaximizeWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    WaylandWindowData *wd = (WaylandWindowData *)window->driverdata;
    if (wd && wd->toplevel) {
        xdg_toplevel_set_maximized(wd->toplevel);
        wl_display_flush(wl_data.display);
    }
}

 void wayland_RestoreWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    WaylandWindowData *wd = (WaylandWindowData *)window->driverdata;
    if (wd && wd->toplevel) {
        xdg_toplevel_unset_maximized(wd->toplevel);
        xdg_toplevel_unset_fullscreen(wd->toplevel);
        wl_display_flush(wl_data.display);
    }
}

 bool wayland_SetWindowFullscreen(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    WaylandWindowData *wd = (WaylandWindowData *)window->driverdata;
    if (!wd || !wd->toplevel) {
        return SDL_SetError("Invalid window");
    }
    if (window->flags & SDL_WINDOW_FULLSCREEN) {
        xdg_toplevel_set_fullscreen(wd->toplevel, NULL);
    } else {
        xdg_toplevel_unset_fullscreen(wd->toplevel);
    }
    wl_display_flush(wl_data.display);
    return true;
}

/* xdg-activation: ask the compositor to activate (raise / focus) a
 * surface; whether it complies is its policy (SDL3 does the same) */
static void activation_done(void *data, struct xdg_activation_token_v1 *token, const char *token_str)
{
    SDL_Window *window = (SDL_Window *)data;
    WaylandWindowData *wd = SDLOP_WindowValid(window) ? (WaylandWindowData *)window->driverdata : NULL;
    if (wd && wd->surface && wl_data.activation) {
        xdg_activation_v1_activate(wl_data.activation, token_str, wd->surface);
    }
    xdg_activation_token_v1_destroy(token);
}

static const struct xdg_activation_token_v1_listener activation_token_listener = {
    activation_done,
};

 void request_activation(SDL_Window *window)
{
    WaylandWindowData *wd = (WaylandWindowData *)window->driverdata;
    if (!wd || !wl_data.activation) {
        return;
    }
    struct xdg_activation_token_v1 *token = xdg_activation_v1_get_activation_token(wl_data.activation);
    xdg_activation_token_v1_add_listener(token, &activation_token_listener, window);
    if (wl_data.seat && wl_data.pointer_serial) {
        xdg_activation_token_v1_set_serial(token, wl_data.pointer_serial, wl_data.seat);
    }
    xdg_activation_token_v1_set_surface(token, wd->surface);
    xdg_activation_token_v1_commit(token);
    wl_display_flush(wl_data.display);
}

 void wayland_RaiseWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    request_activation(window);
}

 void wayland_SetWindowClearColor(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    WaylandWindowData *wd = (WaylandWindowData *)window->driverdata;
    if (wd) {
        wd->clear_explicit = true;
    }
    if (!wd || !wd->configured || (wd->gl_active && !wd->gl_offload_active)) {
        return;
    }
    if (wd->shadow) {
        /* as on X11: the software surface is cleared and presented */
        fill_xrgb(wd->shadow, (size_t)wd->shadow_w * (size_t)wd->shadow_h, window_clear_xrgb(window));
        wayland_UpdateWindowFramebuffer(device, window, NULL, 0);
    } else if (!wd->front && !(window->flags & SDL_WINDOW_HIDDEN)) {
        /* still showing the clear colour: show the new one */
        window_commit(window);
    }
    wl_display_flush(wl_data.display);
}
