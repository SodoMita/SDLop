/* SDLop - Wayland touch (wl_touch), split from sdlop_wayland.c (SDL3 layout). Zlib license, see LICENSE. */

#include "internal/sdlop_internal.h"
#include "internal/scancode_evdev.h"
#include "sdlop_wayland_internal.h"
#include "sdlop_wayland_scroll.h"

/* dlopen-ed libwayland-client (SDL3-style); must precede every
 * *-client-protocol.h include (their inlines compile against the
 * SDLOP_WL_* pointers) */
#include "sdlop_wayland_dyn.h"
#include "../sdlop_egl_dyn.h"

#include "../sdlop_xcursor.h"


#include "xdg-shell-client-protocol.h"

/* ------------------------------------------------------------------ */
/* wl_touch                                                            */
/* ------------------------------------------------------------------ */

float wayland_output_scale(struct wl_output *output)
{
    for (int i = 0; i < wayland_data.num_outputs; i++) {
        if (wayland_data.outputs[i].output == output) {
            return (float)wayland_data.outputs[i].scale;
        }
    }
    return 1.0f;
}

static void touch_finger_track(int32_t id, float *nx, float *ny, float *dx, float *dy, bool activate)
{
    for (int i = 0; i < (int)SDL_arraysize(wayland_data.fingers); i++) {
        if (wayland_data.fingers[i].active && wayland_data.fingers[i].id == (Uint64)id) {
            *dx = *nx - wayland_data.fingers[i].nx;
            *dy = *ny - wayland_data.fingers[i].ny;
            wayland_data.fingers[i].nx = *nx;
            wayland_data.fingers[i].ny = *ny;
            if (!activate) {
                wayland_data.fingers[i].active = false;
            }
            return;
        }
    }
    *dx = 0.0f;
    *dy = 0.0f;
    if (activate) {
        for (int i = 0; i < (int)SDL_arraysize(wayland_data.fingers); i++) {
            if (!wayland_data.fingers[i].active) {
                wayland_data.fingers[i].active = true;
                wayland_data.fingers[i].id = (Uint64)id;
                wayland_data.fingers[i].nx = *nx;
                wayland_data.fingers[i].ny = *ny;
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
    SDL_Window *window = wayland_window_from_surface(surface);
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

 const struct wl_touch_listener wayland_touch_listener = {
    touch_down,
    touch_up,
    touch_motion,
    touch_frame,
    touch_cancel,
    touch_shape,
    touch_orientation,
};
