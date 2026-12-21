/*
  SDLop - Wayland pointer (wl_pointer, cursor, pinch), split from sdlop_wayland.c (SDL3 layout).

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
/* wl_pointer                                                          */
/* ------------------------------------------------------------------ */

/* ------------------------------------------------------------------ */
/* built-in cursor (lean: no cursor-theme dependency)                  */
/* ------------------------------------------------------------------ */

#define CURSOR_W 16
#define CURSOR_H 16

/* classic arrow, 'X' = black outline, 'x' = white fill, ' ' = transparent */
static const char *arrow_rows[CURSOR_H] = {
    "X               ",
    "XX              ",
    "XxX             ",
    "XxxX            ",
    "XxxxX           ",
    "XxxxxX          ",
    "XxxxxxxX        ",
    "XxxxxxxxxX      ",
    "XxxxxxxxxxX     ",
    "XxxxxxxXxxxX    ",
    "XxxXxxxX XxX    ",
    "XX  XxX   XxX   ",
    "X    XX    XxX  ",
    "            XxX ",
    "             XX ",
    "                ",
};

static struct wl_surface *cursor_surface;


/* stock Wayland_GetSystemCursorShape */
static uint32_t system_cursor_shape(SDL_SystemCursor id)
{
    switch (id) {
    case SDL_SYSTEM_CURSOR_DEFAULT:
        return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT;
    case SDL_SYSTEM_CURSOR_TEXT:
        return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_TEXT;
    case SDL_SYSTEM_CURSOR_WAIT:
        return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_WAIT;
    case SDL_SYSTEM_CURSOR_CROSSHAIR:
        return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_CROSSHAIR;
    case SDL_SYSTEM_CURSOR_PROGRESS:
        return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_PROGRESS;
    case SDL_SYSTEM_CURSOR_NWSE_RESIZE:
        return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NWSE_RESIZE;
    case SDL_SYSTEM_CURSOR_NESW_RESIZE:
        return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NESW_RESIZE;
    case SDL_SYSTEM_CURSOR_EW_RESIZE:
        return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_EW_RESIZE;
    case SDL_SYSTEM_CURSOR_NS_RESIZE:
        return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NS_RESIZE;
    case SDL_SYSTEM_CURSOR_MOVE:
        return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ALL_SCROLL;
    case SDL_SYSTEM_CURSOR_NOT_ALLOWED:
        return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NOT_ALLOWED;
    case SDL_SYSTEM_CURSOR_POINTER:
        return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_POINTER;
    case SDL_SYSTEM_CURSOR_NW_RESIZE:
        return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NW_RESIZE;
    case SDL_SYSTEM_CURSOR_N_RESIZE:
        return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_N_RESIZE;
    case SDL_SYSTEM_CURSOR_NE_RESIZE:
        return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NE_RESIZE;
    case SDL_SYSTEM_CURSOR_E_RESIZE:
        return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_E_RESIZE;
    case SDL_SYSTEM_CURSOR_SE_RESIZE:
        return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_SE_RESIZE;
    case SDL_SYSTEM_CURSOR_S_RESIZE:
        return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_S_RESIZE;
    case SDL_SYSTEM_CURSOR_SW_RESIZE:
        return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_SW_RESIZE;
    case SDL_SYSTEM_CURSOR_W_RESIZE:
        return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_W_RESIZE;
    default:
        return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT;
    }
}

/* premultiplied ARGB8888 wl_shm buffer of bw x bh holding the w x h
 * straight-alpha image at (ox, oy), transparent elsewhere (the pool is
 * released right away; the buffer keeps the memory alive) */
 struct wl_buffer *create_shm_argb_buffer(const uint32_t *argb, int w, int h, int pitch_px, int bw, int bh,
                                                int ox, int oy)
{
    if (!wl_data.shm) {
        return NULL;
    }
    size_t pixels, size;
    int pitch;
    if (bw <= 0 || bh <= 0 ||
        !SDL_size_mul_check_overflow((size_t)bw, (size_t)bh, &pixels) ||
        !SDL_size_mul_check_overflow(pixels, 4, &size) ||
        size > (size_t)INT_MAX ||
        !wayland_rgb_pitch(bw, &pitch)) {
        return NULL;
    }
    int fd = SDLOP_ShmCreate("sdlop-argb", size);
    if (fd < 0) {
        return NULL;
    }
    void *map = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (map == MAP_FAILED) {
        close(fd);
        return NULL;
    }
    uint32_t *pix = (uint32_t *)map; /* memfd pages start zeroed */
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            const uint32_t p = argb[(size_t)y * (size_t)pitch_px + (size_t)x];
            const uint32_t a = p >> 24;
            pix[(size_t)(y + oy) * (size_t)bw + (size_t)(x + ox)] =
                (a << 24) | ((((p >> 16) & 0xff) * a / 255) << 16) | ((((p >> 8) & 0xff) * a / 255) << 8) |
                ((p & 0xff) * a / 255);
        }
    }
    struct wl_shm_pool *pool = wl_shm_create_pool(wl_data.shm, fd, (int32_t)size);
    struct wl_buffer *buffer = wl_shm_pool_create_buffer(pool, 0, bw, bh, pitch, WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
    munmap(map, size);
    close(fd);
    return buffer;
}

static struct wl_buffer *create_shm_cursor_buffer(const uint32_t *argb, int w, int h, int pitch_px)
{
    return create_shm_argb_buffer(argb, w, h, pitch_px, w, h, 0, 0);
}

static bool builtin_arrow_pixels(uint32_t *pix)
{
    for (int y = 0; y < CURSOR_H; y++) {
        for (int x = 0; x < CURSOR_W; x++) {
            char c = arrow_rows[y][x];
            pix[y * CURSOR_W + x] = c == 'X' ? 0xFF000000u : c == 'x' ? 0xFFFFFFFFu : 0u;
        }
    }
    return true;
}

static struct sdlop_xcursor_theme *wayland_cursor_theme(void)
{
    if (!wl_data.cursor_theme_tried) {
        wl_data.cursor_theme_tried = true;
        int size = 24;
        const char *ss = getenv("XCURSOR_SIZE");
        if (ss) {
            long v = strtol(ss, NULL, 10);
            if (v >= 8 && v <= 256) {
                size = (int)v;
            }
        }
        wl_data.cursor_theme = sdlop_xcursor_theme_load(getenv("XCURSOR_THEME"), size);
    }
    return wl_data.cursor_theme;
}

/* surface: ARGB8888 custom cursor, else the system cursor system_id */
static WaylandCursor *make_cursor(const SDL_Surface *surface, int hot_x, int hot_y, SDL_SystemCursor system_id)
{
    WaylandCursor *wc = (WaylandCursor *)calloc(1, sizeof(*wc));
    if (!wc) {
        SDL_OutOfMemory();
        return NULL;
    }
    if (surface) {
        const SDL_Surface *s = surface;
        wc->buffer = create_shm_cursor_buffer((const uint32_t *)s->pixels, s->w, s->h, s->pitch / 4);
        wc->w = s->w;
        wc->h = s->h;
        wc->hot_x = hot_x;
        wc->hot_y = hot_y;
    } else if (wl_data.cursor_shape_manager) {
        /* stock: the compositor draws system cursors (theme, scale) */
        wc->shape = system_cursor_shape(system_id);
    } else {
        /* themed (CSS name, fallback, legacy X name - like SDL3's
         * wayland-cursor path); the built-in arrow when nothing matches */
        struct sdlop_xcursor_theme *theme = wayland_cursor_theme();
        if (theme) {
            const char *fallback = NULL;
            const char *names[3] = { SDLOP_GetCSSCursorName(system_id, &fallback), NULL, NULL };
            names[1] = fallback;
            names[2] = system_id == SDL_SYSTEM_CURSOR_DEFAULT ? "left_ptr" : NULL;
            for (int i = 0; i < 3 && !wc->buffer; ++i) {
                struct sdlop_xcursor *xc = names[i] ? sdlop_xcursor_theme_get_cursor(theme, names[i]) : NULL;
                if (xc && xc->image_count > 0) {
                    const struct sdlop_xcursor_image *img = xc->images[0];
                    wc->buffer = create_shm_cursor_buffer((const uint32_t *)img->buffer, (int)img->width,
                                                          (int)img->height, (int)img->width);
                    wc->w = (int)img->width;
                    wc->h = (int)img->height;
                    wc->hot_x = (int)img->hotspot_x;
                    wc->hot_y = (int)img->hotspot_y;
                }
            }
        }
        if (!wc->buffer) {
            uint32_t pix[CURSOR_W * CURSOR_H];
            builtin_arrow_pixels(pix);
            wc->buffer = create_shm_cursor_buffer(pix, CURSOR_W, CURSOR_H, CURSOR_W);
            wc->w = CURSOR_W;
            wc->h = CURSOR_H;
            wc->hot_x = wc->hot_y = 0;
        }
    }
    if (!wc->buffer && !wc->shape) {
        free(wc);
        SDL_SetError("Couldn't create Wayland cursor buffer");
        return NULL;
    }
    return wc;
}

 void free_cursor_data(WaylandCursor *wc)
{
    if (wc) {
        if (wc->buffer) {
            wl_buffer_destroy(wc->buffer);
        }
        free(wc);
    }
}

 bool wayland_CreateCursor(SDLop_VideoDevice *device, SDL_Cursor *cursor)
{
    (void)device;
    WaylandCursor *wc = make_cursor(cursor->surface, cursor->hot_x, cursor->hot_y, cursor->system_id);
    if (!wc) {
        return false;
    }
    cursor->internal = wc;
    return true;
}

/* resize cursors shown over SDL_HITTEST_RESIZE_* areas (stock) */
WaylandCursor *hit_test_cursors[SDL_HITTEST_RESIZE_LEFT + 1];

static WaylandCursor *hit_test_cursor(int result)
{
    static const SDL_SystemCursor ids[] = {
        SDL_SYSTEM_CURSOR_NW_RESIZE, SDL_SYSTEM_CURSOR_N_RESIZE, SDL_SYSTEM_CURSOR_NE_RESIZE,
        SDL_SYSTEM_CURSOR_E_RESIZE,  SDL_SYSTEM_CURSOR_SE_RESIZE, SDL_SYSTEM_CURSOR_S_RESIZE,
        SDL_SYSTEM_CURSOR_SW_RESIZE, SDL_SYSTEM_CURSOR_W_RESIZE
    };
    if (result < SDL_HITTEST_RESIZE_TOPLEFT || result > SDL_HITTEST_RESIZE_LEFT) {
        return NULL;
    }
    if (!hit_test_cursors[result]) {
        hit_test_cursors[result] = make_cursor(NULL, 0, 0, ids[result - SDL_HITTEST_RESIZE_TOPLEFT]);
    }
    return hit_test_cursors[result];
}

 void wayland_FreeCursor(SDLop_VideoDevice *device, SDL_Cursor *cursor)
{
    (void)device;
    WaylandCursor *wc = (WaylandCursor *)cursor->internal;
    if (wc) {
        if (wc->buffer && wl_data.display) {
            wl_buffer_destroy(wc->buffer);
        }
        free(wc);
        cursor->internal = NULL;
    }
}

/* show SDL's current cursor (NULL = hidden) on the focused surface */
 void apply_cursor(uint32_t serial)
{
    if (!wl_data.pointer || !wl_data.pointer_focus) {
        return;
    }
    SDL_Cursor *cursor = SDLOP_GetCurrentCursor();
    WaylandCursor *wc = cursor ? (WaylandCursor *)cursor->internal : NULL;
    const WaylandWindowData *fd = (const WaylandWindowData *)wl_data.pointer_focus->driverdata;
    if (wc && fd && wl_data.pointer_focus->hit_test) {
        WaylandCursor *edge = hit_test_cursor(fd->hit_test_result);
        if (edge) {
            wc = edge;
        }
    }
    if (!wc || (!wc->buffer && !wc->shape) ||
        (wl_data.locked_pointer && wl_data.relative_lock_window == wl_data.pointer_focus)) {
        wl_pointer_set_cursor(wl_data.pointer, serial, NULL, 0, 0);
        return;
    }
    if (wc->shape) {
        if (!wl_data.cursor_shape_device && wl_data.cursor_shape_manager) {
            wl_data.cursor_shape_device =
                wp_cursor_shape_manager_v1_get_pointer(wl_data.cursor_shape_manager, wl_data.pointer);
        }
        if (wl_data.cursor_shape_device) {
            wp_cursor_shape_device_v1_set_shape(wl_data.cursor_shape_device, serial, wc->shape);
        }
        return;
    }
    if (!cursor_surface && wl_data.compositor) {
        cursor_surface = wl_compositor_create_surface(wl_data.compositor);
    }
    if (!cursor_surface) {
        return;
    }
    wl_surface_attach(cursor_surface, wc->buffer, 0, 0);
    wl_surface_damage_buffer(cursor_surface, 0, 0, wc->w, wc->h);
    wl_surface_commit(cursor_surface);
    wl_pointer_set_cursor(wl_data.pointer, serial, cursor_surface, wc->hot_x, wc->hot_y);
}

 bool wayland_ShowCursor(SDLop_VideoDevice *device, SDL_Cursor *cursor)
{
    (void)device;
    (void)cursor; /* == SDLOP_GetCurrentCursor() */
    apply_cursor(wl_data.pointer_serial);
    if (wl_data.display) {
        wl_display_flush(wl_data.display);
    }
    return true;
}

 void wayland_cursor_quit(void)
{
    if (cursor_surface) {
        wl_surface_destroy(cursor_surface);
        cursor_surface = NULL;
    }
    if (wl_data.cursor_theme) {
        sdlop_xcursor_theme_destroy(wl_data.cursor_theme);
        wl_data.cursor_theme = NULL;
    }
    wl_data.cursor_theme_tried = false;
}

 SDL_Window *window_from_surface(struct wl_surface *surface)
{
    for (SDL_Window *w = sdlop.windows; w; w = w->next) {
        WaylandWindowData *wd = (WaylandWindowData *)w->driverdata;
        if (wd && wd->surface == surface) {
            return w;
        }
    }
    return NULL;
}

SDL_Window *SDLOP_Wayland_WindowFromSurface(struct wl_surface *surface)
{
    return window_from_surface(surface);
}

struct wp_cursor_shape_manager_v1 *SDLOP_Wayland_GetCursorShapeManager(void)
{
    return wl_data.cursor_shape_manager;
}

/* SDL_SetWindowHitTest (stock): evaluated on pointer motion while no
 * button is held; resize areas show resize cursors */
 void wayland_update_hit_test(SDL_Window *window, float x, float y)
{
    WaylandWindowData *wd = (WaylandWindowData *)window->driverdata;
    if (!wd || !window->hit_test || SDL_GetMouseState(NULL, NULL) != 0) {
        return;
    }
    const SDL_Point p = { (int)SDL_floorf(x), (int)SDL_floorf(y) };
    const int rc = (int)window->hit_test(window, &p, window->hit_test_data);
    if (rc != wd->hit_test_result) {
        wd->hit_test_result = rc;
        apply_cursor(wl_data.pointer_serial);
    }
}

/* a left press on a draggable / resize area starts the compositor's
 * interactive move / resize instead of reaching the app (stock) */
static bool process_hit_test(SDL_Window *window, uint32_t serial)
{
    static const uint32_t edges[] = {
        XDG_TOPLEVEL_RESIZE_EDGE_TOP_LEFT,     XDG_TOPLEVEL_RESIZE_EDGE_TOP,    XDG_TOPLEVEL_RESIZE_EDGE_TOP_RIGHT,
        XDG_TOPLEVEL_RESIZE_EDGE_RIGHT,        XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM_RIGHT, XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM,
        XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM_LEFT,  XDG_TOPLEVEL_RESIZE_EDGE_LEFT
    };
    WaylandWindowData *wd = (WaylandWindowData *)window->driverdata;
    if (!wd || !window->hit_test || !wd->toplevel || !wl_data.seat || wl_data.locked_pointer) {
        return false;
    }
    if (wd->hit_test_result == SDL_HITTEST_DRAGGABLE) {
        xdg_toplevel_move(wd->toplevel, wl_data.seat, serial);
    } else if (wd->hit_test_result >= SDL_HITTEST_RESIZE_TOPLEFT && wd->hit_test_result <= SDL_HITTEST_RESIZE_LEFT) {
        xdg_toplevel_resize(wd->toplevel, wl_data.seat, serial, edges[wd->hit_test_result - SDL_HITTEST_RESIZE_TOPLEFT]);
    } else {
        return false;
    }
    wl_display_flush(wl_data.display);
    return true;
}

static void pointer_enter(void *data, struct wl_pointer *pointer, uint32_t serial, struct wl_surface *surface, wl_fixed_t surface_x, wl_fixed_t surface_y)
{
    WaylandDeviceData *d = (WaylandDeviceData *)data;
    SDL_Window *window = window_from_surface(surface);
    if (!window) {
        return;
    }
    d->pointer_serial = serial;
    d->axis_x_acc = d->axis_y_acc = 0.0f; /* drop a half-accumulated frame */
    d->pointer_focus = window;
    sdlop.mouse_focus = window;
    window->flags |= SDL_WINDOW_MOUSE_FOCUS;
    sdlop.mouse_has_position = false; /* stock: the enter's own motion carries no delta */
    SDLOP_SendWindowEvent(window, SDL_EVENT_WINDOW_MOUSE_ENTER, 0, 0);
    if (SDLOP_RawInputIsSource()) {
        /* evdev sends motion; the enter position only anchors it */
        sdlop.mouse_x = (float)wl_fixed_to_double(surface_x);
        sdlop.mouse_y = (float)wl_fixed_to_double(surface_y);
        sdlop.mouse_has_position = true;
    } else {
        /* stock delivers the enter position through the motion path (a
           movement event with zero delta); a confine warp may arrive with no
           following motion, so the enter coordinates are the position. */
        SDLOP_SendMouseMotion((float)wl_fixed_to_double(surface_x),
                              (float)wl_fixed_to_double(surface_y), 0.0f, 0.0f,
                              SDLOP_MonotonicNS());
    }

    if (sdlop.relative_mode_window == window) {
        if (!wl_data.locked_pointer) {
            wayland_arm_pointer_lock(window); /* re-arm after policy unlock */
        } else {
            wl_pointer_set_cursor(pointer, serial, NULL, 0, 0); /* hide */
        }
    } else {
        WaylandWindowData *wd = (WaylandWindowData *)window->driverdata;
        if (wd) {
            wd->hit_test_result = SDL_HITTEST_NORMAL;
        }
        wayland_update_hit_test(window, (float)wl_fixed_to_double(surface_x), (float)wl_fixed_to_double(surface_y));
        apply_cursor(serial);
    }
}

/* ---- touchpad pinch: SDL_EVENT_PINCH_* (stock handle_pinch_*) ---- */

static void pinch_begin(void *data, struct zwp_pointer_gesture_pinch_v1 *pinch, uint32_t serial, uint32_t time,
                        struct wl_surface *surface, uint32_t fingers)
{
    (void)data;
    (void)pinch;
    (void)serial;
    (void)time;
    (void)fingers;
    SDL_Window *window = surface ? window_from_surface(surface) : NULL;
    if (window) {
        wl_data.pinch_focus = window;
        SDLOP_SendPinch(SDL_EVENT_PINCH_BEGIN, 0, window, 0.0f);
    }
}

static void pinch_update(void *data, struct zwp_pointer_gesture_pinch_v1 *pinch, uint32_t time, wl_fixed_t dx,
                         wl_fixed_t dy, wl_fixed_t scale, wl_fixed_t rotation)
{
    (void)data;
    (void)pinch;
    (void)time;
    (void)dx;
    (void)dy;
    (void)rotation;
    if (wl_data.pinch_focus) {
        SDLOP_SendPinch(SDL_EVENT_PINCH_UPDATE, 0, wl_data.pinch_focus, (float)wl_fixed_to_double(scale));
    }
}

static void pinch_end(void *data, struct zwp_pointer_gesture_pinch_v1 *pinch, uint32_t serial, uint32_t time,
                      int32_t cancelled)
{
    (void)data;
    (void)pinch;
    (void)serial;
    (void)time;
    (void)cancelled;
    if (wl_data.pinch_focus) {
        SDLOP_SendPinch(SDL_EVENT_PINCH_END, 0, wl_data.pinch_focus, 0.0f);
        wl_data.pinch_focus = NULL;
    }
}

static const struct zwp_pointer_gesture_pinch_v1_listener pinch_listener = {
    pinch_begin,
    pinch_update,
    pinch_end,
};

/* once both the gestures global and the pointer exist (either can come first) */
 void ensure_pinch_gesture(void)
{
    if (wl_data.pointer_gestures && wl_data.pointer && !wl_data.gesture_pinch) {
        wl_data.gesture_pinch = zwp_pointer_gestures_v1_get_pinch_gesture(wl_data.pointer_gestures, wl_data.pointer);
        zwp_pointer_gesture_pinch_v1_add_listener(wl_data.gesture_pinch, &pinch_listener, NULL);
    }
}

 void destroy_pinch_gesture(void)
{
    if (wl_data.pinch_focus) {
        SDLOP_SendPinch(SDL_EVENT_PINCH_END, 0, wl_data.pinch_focus, 0.0f); /* stock: end active gestures */
        wl_data.pinch_focus = NULL;
    }
    if (wl_data.gesture_pinch) {
        if (zwp_pointer_gesture_pinch_v1_get_version(wl_data.gesture_pinch) >=
            ZWP_POINTER_GESTURE_PINCH_V1_DESTROY_SINCE_VERSION) {
            zwp_pointer_gesture_pinch_v1_destroy(wl_data.gesture_pinch);
        } else {
            wl_proxy_destroy((struct wl_proxy *)wl_data.gesture_pinch);
        }
        wl_data.gesture_pinch = NULL;
    }
}

static void pointer_leave(void *data, struct wl_pointer *pointer, uint32_t serial, struct wl_surface *surface)
{
    WaylandDeviceData *d = (WaylandDeviceData *)data;
    (void)pointer;
    (void)serial;
    (void)surface;
    SDL_Window *window = d->pointer_focus;
    d->pointer_focus = NULL;
    SDLOP_RawInputResetPointerFrame();
    d->axis_x_acc = d->axis_y_acc = 0.0f; /* drop a half-accumulated frame */
    sdlop.mouse_has_position = false;
    if (sdlop.mouse_focus == window) {
        sdlop.mouse_focus = NULL;
    }
    if (window) {
        window->flags &= ~SDL_WINDOW_MOUSE_FOCUS;
        SDLOP_SendWindowEvent(window, SDL_EVENT_WINDOW_MOUSE_LEAVE, 0, 0);
    }
}

static void pointer_motion(void *data, struct wl_pointer *pointer, uint32_t time, wl_fixed_t surface_x, wl_fixed_t surface_y)
{
    WaylandDeviceData *d = (WaylandDeviceData *)data;
    (void)pointer;
    (void)time;
    SDL_Window *window = d->pointer_focus;
    if (!window) {
        return;
    }
    float x = (float)wl_fixed_to_double(surface_x);
    float y = (float)wl_fixed_to_double(surface_y);
    wayland_update_hit_test(window, x, y);

    if (SDLOP_RawInputIsSource()) {
        if (sdlop.relative_mode_window == window) {
            return; /* relative mode: evdev owns motion entirely */
        }
        /* re-anchor accumulated position to compositor truth (no event:
         * evdev already emitted the low-latency motion event) */
        sdlop.mouse_x = x;
        sdlop.mouse_y = y;
        sdlop.mouse_has_position = true;
        return;
    }
    SDLOP_SendMouseMotion(x, y, 0.0f, 0.0f, SDLOP_MonotonicNS()); /* core derives deltas from clamped positions (stock) */
}

static Uint8 wl_button_to_sdl(uint32_t button)
{
    switch (button) {
    case BTN_LEFT:   return SDL_BUTTON_LEFT;
    case BTN_RIGHT:  return SDL_BUTTON_RIGHT;
    case BTN_MIDDLE: return SDL_BUTTON_MIDDLE;
    case BTN_SIDE:   return SDL_BUTTON_X1;
    case BTN_EXTRA:  return SDL_BUTTON_X2;
    case BTN_BACK:   return SDL_BUTTON_X1;
    case BTN_FORWARD:return SDL_BUTTON_X2;
    default:         return 0;
    }
}

static void pointer_button(void *data, struct wl_pointer *pointer, uint32_t serial, uint32_t time, uint32_t button, uint32_t state)
{
    (void)data;
    (void)pointer;
    (void)time;
    if (state == WL_POINTER_BUTTON_STATE_PRESSED) {
        wl_data.input_serial = serial; /* implicit grab serial (popups, menus, move) */
    }
    Uint8 btn = wl_button_to_sdl(button);
    if (btn == SDL_BUTTON_LEFT && state == WL_POINTER_BUTTON_STATE_PRESSED && wl_data.pointer_focus &&
        process_hit_test(wl_data.pointer_focus, serial)) {
        return; /* not passed on to the app (stock) */
    }
    if (SDLOP_RawInputIsSource()) {
        return; /* evdev owns buttons */
    }
    if (btn) {
        SDLOP_SendMouseButton(state == WL_POINTER_BUTTON_STATE_PRESSED, btn, SDLOP_NO_POS, SDLOP_NO_POS, SDLOP_MonotonicNS());
    }
}

enum
{
    AXIS_CONTINUOUS = 0,
    AXIS_DISCRETE,
    AXIS_VALUE120
};

/* one axis contribution; vertical is negated (Wayland: positive = down,
 * SDL: positive = away from the user) */
static void pointer_axis_common(WaylandDeviceData *d, Uint8 type, uint32_t axis, double value)
{
    if (SDLOP_RawInputIsSource()) {
        return;
    }
    const bool vertical = axis == WL_POINTER_AXIS_VERTICAL_SCROLL;
    if (!vertical && axis != WL_POINTER_AXIS_HORIZONTAL_SCROLL) {
        return;
    }
    float *acc = vertical ? &d->axis_y_acc : &d->axis_x_acc;
    Uint8 *kind = vertical ? &d->axis_y_type : &d->axis_x_type;
    const float v = (float)(vertical ? -value : value);
    switch (type) {
    case AXIS_VALUE120: /* may come several times per frame: accumulate */
        if (*kind != AXIS_VALUE120) {
            *kind = AXIS_VALUE120;
            *acc = 0.0f;
        }
        *acc += v;
        break;
    case AXIS_DISCRETE:
        if (*kind != AXIS_DISCRETE) {
            *kind = AXIS_DISCRETE;
            *acc = v;
        }
        break;
    default: /* only without steps in this frame */
        if (*kind == AXIS_CONTINUOUS) {
            *acc = v;
        }
        break;
    }
}

 void flush_pointer_frame(WaylandDeviceData *d);
 bool pointer_has_frames(const WaylandDeviceData *d);

static void pointer_axis(void *data, struct wl_pointer *pointer, uint32_t time, uint32_t axis, wl_fixed_t value)
{
    (void)pointer;
    (void)time;
    WaylandDeviceData *d = (WaylandDeviceData *)data;
    pointer_axis_common(d, AXIS_CONTINUOUS, axis, wl_fixed_to_double(value));
    if (!pointer_has_frames(d)) {
        flush_pointer_frame(d);
    }
}

static float axis_units(float acc, Uint8 type)
{
    switch (type) {
    case AXIS_VALUE120:
        return acc / 120.0f;
    case AXIS_DISCRETE:
        return acc;
    default:
        return acc / 10.0f; /* weston/sway/libinput: 10 units per detent-ish */
    }
}

/* deliver what a wl_pointer frame accumulated */
 void flush_pointer_frame(WaylandDeviceData *d)
{
    if (d->axis_x_acc != 0.0f || d->axis_y_acc != 0.0f) { /* accumulators stay empty under raw input */
        SDLOP_SendMouseWheelDirection(axis_units(d->axis_x_acc, d->axis_x_type), axis_units(d->axis_y_acc, d->axis_y_type),
                                      d->axis_direction, SDLOP_MonotonicNS());
    }
    d->axis_x_acc = d->axis_y_acc = 0.0f;
    d->axis_x_type = d->axis_y_type = AXIS_CONTINUOUS;
    d->axis_direction = SDL_MOUSEWHEEL_NORMAL;
    /* relative mouse mode: flush accumulated relative-pointer motion
     * (skipped when the raw evdev worker owns the mouse) */
    if (d->relative_pointer && (d->rel_x_acc != 0.0f || d->rel_y_acc != 0.0f)) {
        if (!SDLOP_RawInputIsSource()) {
            SDLOP_SendMouseMotion(SDLOP_NO_POS, SDLOP_NO_POS, d->rel_x_acc, d->rel_y_acc, SDLOP_MonotonicNS());
        }
        d->rel_x_acc = d->rel_y_acc = 0.0f;
    }
}

static void pointer_frame(void *data, struct wl_pointer *pointer)
{
    (void)pointer;
    flush_pointer_frame((WaylandDeviceData *)data);
}

/* wl_pointer before v5 has no frame event: every event is a frame */
 bool pointer_has_frames(const WaylandDeviceData *d)
{
    return d->pointer && wl_pointer_get_version(d->pointer) >= WL_POINTER_FRAME_SINCE_VERSION;
}

static void pointer_axis_source(void *data, struct wl_pointer *pointer, uint32_t axis_source)
{
    (void)data;
    (void)pointer;
    (void)axis_source;
}

static void pointer_axis_stop(void *data, struct wl_pointer *pointer, uint32_t time, uint32_t axis)
{
    (void)data;
    (void)pointer;
    (void)time;
    (void)axis;
}

static void pointer_axis_discrete(void *data, struct wl_pointer *pointer, uint32_t axis, int32_t discrete)
{
    (void)pointer;
    pointer_axis_common((WaylandDeviceData *)data, AXIS_DISCRETE, axis, (double)discrete);
}

static void pointer_axis_value120(void *data, struct wl_pointer *pointer, uint32_t axis, int32_t value120)
{
    (void)pointer;
    pointer_axis_common((WaylandDeviceData *)data, AXIS_VALUE120, axis, (double)value120);
}

static void pointer_axis_relative_direction(void *data, struct wl_pointer *pointer, uint32_t axis, uint32_t direction)
{
    WaylandDeviceData *d = (WaylandDeviceData *)data;
    (void)pointer;
    (void)axis;
    d->axis_direction =
        direction == WL_POINTER_AXIS_RELATIVE_DIRECTION_INVERTED ? SDL_MOUSEWHEEL_FLIPPED : SDL_MOUSEWHEEL_NORMAL;
}

 const struct wl_pointer_listener pointer_listener = {
    pointer_enter,
    pointer_leave,
    pointer_motion,
    pointer_button,
    pointer_axis,
    pointer_frame,
    pointer_axis_source,
    pointer_axis_stop,
    pointer_axis_discrete,
    pointer_axis_value120,
    pointer_axis_relative_direction,
#ifdef WL_POINTER_WARP_SINCE_VERSION
    NULL, /* warp (newer wayland headers): the seat is bound at v9 at most, never sent */
#endif
};
