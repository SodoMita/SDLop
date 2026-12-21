/*
  SDLop - Wayland touch (wl_touch), split from sdlop_wayland.c (SDL3 layout).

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
/* wl_touch                                                            */
/* ------------------------------------------------------------------ */

float wayland_output_scale(struct wl_output *output)
{
    for (int i = 0; i < wl_data.num_outputs; i++) {
        if (wl_data.outputs[i].output == output) {
            return (float)wl_data.outputs[i].scale;
        }
    }
    return 1.0f;
}

static void touch_finger_track(int32_t id, float *nx, float *ny, float *dx, float *dy, bool activate)
{
    for (int i = 0; i < (int)SDL_arraysize(wl_data.fingers); i++) {
        if (wl_data.fingers[i].active && wl_data.fingers[i].id == (Uint64)id) {
            *dx = *nx - wl_data.fingers[i].nx;
            *dy = *ny - wl_data.fingers[i].ny;
            wl_data.fingers[i].nx = *nx;
            wl_data.fingers[i].ny = *ny;
            if (!activate) {
                wl_data.fingers[i].active = false;
            }
            return;
        }
    }
    *dx = 0.0f;
    *dy = 0.0f;
    if (activate) {
        for (int i = 0; i < (int)SDL_arraysize(wl_data.fingers); i++) {
            if (!wl_data.fingers[i].active) {
                wl_data.fingers[i].active = true;
                wl_data.fingers[i].id = (Uint64)id;
                wl_data.fingers[i].nx = *nx;
                wl_data.fingers[i].ny = *ny;
                return;
            }
        }
    }
}

static void touch_down(void *data, struct wl_touch *touch, uint32_t serial, uint32_t time,
                       struct wl_surface *surface, int32_t id, wl_fixed_t x, wl_fixed_t y)
{
    WaylandDeviceData *d = (WaylandDeviceData *)data;
    (void)touch;
    (void)serial;
    (void)time;
    SDL_Window *window = window_from_surface(surface);
    if (!window || window->w <= 0 || window->h <= 0) {
        return;
    }
    float nx = (float)(wl_fixed_to_double(x) / window->w);
    float ny = (float)(wl_fixed_to_double(y) / window->h);
    if (nx < 0.0f) nx = 0.0f;
    if (nx > 1.0f) nx = 1.0f;
    if (ny < 0.0f) ny = 0.0f;
    if (ny > 1.0f) ny = 1.0f;
    float dx, dy;
    touch_finger_track(id, &nx, &ny, &dx, &dy, true);
    d->touch_focus = window;
    SDLOP_SendTouch(SDL_EVENT_FINGER_DOWN, (Uint64)(uintptr_t)d->seat, (Uint64)id,
                    nx, ny, 0.0f, 0.0f, 1.0f, window->id, SDLOP_MonotonicNS());
}

static void touch_up(void *data, struct wl_touch *touch, uint32_t serial, uint32_t time, int32_t id)
{
    WaylandDeviceData *d = (WaylandDeviceData *)data;
    (void)touch;
    (void)serial;
    (void)time;
    /* report the last known position */
    float nx = 0.0f, ny = 0.0f;
    for (int i = 0; i < (int)SDL_arraysize(d->fingers); i++) {
        if (d->fingers[i].active && d->fingers[i].id == (Uint64)id) {
            nx = d->fingers[i].nx;
            ny = d->fingers[i].ny;
            break;
        }
    }
    float dx, dy;
    touch_finger_track(id, &nx, &ny, &dx, &dy, false);
    SDL_WindowID wid = d->touch_focus ? d->touch_focus->id : 0;
    SDLOP_SendTouch(SDL_EVENT_FINGER_UP, (Uint64)(uintptr_t)d->seat, (Uint64)id,
                    nx, ny, 0.0f, 0.0f, 0.0f, wid, SDLOP_MonotonicNS());
}

static void touch_motion(void *data, struct wl_touch *touch, uint32_t time, int32_t id, wl_fixed_t x, wl_fixed_t y)
{
    WaylandDeviceData *d = (WaylandDeviceData *)data;
    (void)touch;
    (void)time;
    SDL_Window *window = d->touch_focus; /* surface of the active touch sequence */
    if (!window || window->w <= 0 || window->h <= 0) {
        return;
    }
    float nx = (float)(wl_fixed_to_double(x) / window->w);
    float ny = (float)(wl_fixed_to_double(y) / window->h);
    if (nx < 0.0f) nx = 0.0f;
    if (nx > 1.0f) nx = 1.0f;
    if (ny < 0.0f) ny = 0.0f;
    if (ny > 1.0f) ny = 1.0f;
    float dx, dy;
    touch_finger_track(id, &nx, &ny, &dx, &dy, true);
    SDLOP_SendTouch(SDL_EVENT_FINGER_MOTION, (Uint64)(uintptr_t)d->seat, (Uint64)id,
                    nx, ny, dx, dy, 1.0f, window->id, SDLOP_MonotonicNS());
}

static void touch_frame(void *data, struct wl_touch *touch)
{
    (void)data;
    (void)touch;
}

static void touch_cancel(void *data, struct wl_touch *touch)
{
    WaylandDeviceData *d = (WaylandDeviceData *)data;
    (void)touch;
    for (int i = 0; i < (int)SDL_arraysize(d->fingers); i++) {
        if (d->fingers[i].active) {
            d->fingers[i].active = false;
            SDLOP_SendTouch(SDL_EVENT_FINGER_CANCELED, (Uint64)(uintptr_t)d->seat, d->fingers[i].id,
                            d->fingers[i].nx, d->fingers[i].ny, 0.0f, 0.0f, 0.0f, 0, SDLOP_MonotonicNS());
        }
    }
}

static void touch_shape(void *data, struct wl_touch *touch, int32_t id, wl_fixed_t major, wl_fixed_t minor)
{
    (void)data; (void)touch; (void)id; (void)major; (void)minor;
}

static void touch_orientation(void *data, struct wl_touch *touch, int32_t id, wl_fixed_t orientation)
{
    (void)data; (void)touch; (void)id; (void)orientation;
}

 const struct wl_touch_listener touch_listener = {
    touch_down,
    touch_up,
    touch_motion,
    touch_frame,
    touch_cancel,
    touch_shape,
    touch_orientation,
};
