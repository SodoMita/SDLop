/* SDLop - Wayland outputs (wl_output, display scale), split from sdlop_wayland.c (SDL3 layout). Zlib license, see LICENSE. */

#include "internal/sdlop_internal.h"
#include "internal/scancode_evdev.h"
#include "sdlop_wayland_internal.h"
#include "sdlop_wayland_scroll.h"

/* dlopen-ed libwayland-client (SDL3-style); must precede every
 * *-client-protocol.h include (their inlines compile against the
 * SDLOP_WL_* pointers) */
#include "sdlop_wayland_dyn.h"
#include "../sdlop_egl_dyn.h"

#include "fractional-scale-v1-client-protocol.h"
#include "../sdlop_xcursor.h"


#include "xdg-shell-client-protocol.h"

/* ------------------------------------------------------------------ */
/* wl_output + per-surface output tracking (display scale)             */
/* ------------------------------------------------------------------ */

static void output_geometry(void *data, struct wl_output *output, int32_t x, int32_t y,
                            int32_t physical_width, int32_t physical_height, int32_t subpixel,
                            const char *make, const char *model, int32_t transform)
{
    WaylandDeviceData *d = (WaylandDeviceData *)data;
    (void)physical_width; (void)physical_height; (void)subpixel;
    (void)make; (void)model; (void)transform;
    for (int i = 0; i < d->num_outputs; i++) {
        if (d->outputs[i].output == output) {
            d->outputs[i].x = x;
            d->outputs[i].y = y;
            return;
        }
    }
}

#define WL_OUTPUT_MODE_CURRENT 0x1

static void output_mode(void *data, struct wl_output *output, uint32_t flags, int32_t width, int32_t height, int32_t refresh)
{
    WaylandDeviceData *d = (WaylandDeviceData *)data;
    (void)refresh;
    for (int i = 0; i < d->num_outputs; i++) {
        if (d->outputs[i].output == output) {
            if ((flags & WL_OUTPUT_MODE_CURRENT) || d->outputs[i].mode_w == 0) {
                d->outputs[i].mode_w = width;
                d->outputs[i].mode_h = height;
            }
            return;
        }
    }
}

static void output_scale(void *data, struct wl_output *output, int32_t factor)
{
    WaylandDeviceData *d = (WaylandDeviceData *)data;
    for (int i = 0; i < d->num_outputs; i++) {
        if (d->outputs[i].output == output) {
            d->outputs[i].scale = factor;
            return;
        }
    }
}

static void output_done(void *data, struct wl_output *output)
{
    WaylandDeviceData *d = (WaylandDeviceData *)data;
    /* register the core display as soon as the server told us everything */
    for (int i = 0; i < d->num_outputs; i++) {
        if (d->outputs[i].output == output && d->outputs[i].display_id == 0) {
            char name[64];
            if (d->outputs[i].name_str[0]) {
                snprintf(name, sizeof(name), "%s", d->outputs[i].name_str);
            } else {
                snprintf(name, sizeof(name), "wayland-%u", i + 1);
            }
            int w = d->outputs[i].mode_w > 0 ? d->outputs[i].mode_w : 1920;
            int h = d->outputs[i].mode_h > 0 ? d->outputs[i].mode_h : 1080;
            d->outputs[i].display_id =
                SDLOP_AddDisplay(name, w, h, 0, SDL_ORIENTATION_LANDSCAPE, NULL, sdlop.init_done);
            if (d->outputs[i].display_id != 0) {
                int idx = SDLOP_GetDisplayIndexById(d->outputs[i].display_id);
                if (idx >= 0 && d->outputs[i].scale > 0) {
                    sdlop.displays[idx].content_scale = (float)d->outputs[i].scale;
                }
            }
        }
    }
    /* an output scale change rescales windows on it (without a better
     * scale source) */
    for (SDL_Window *w = sdlop.windows; w; w = w->next) {
        wayland_window_update_output_scale(w);
    }
}

static void output_name(void *data, struct wl_output *output, const char *name)
{
    WaylandDeviceData *d = (WaylandDeviceData *)data;
    for (int i = 0; i < d->num_outputs; i++) {
        if (d->outputs[i].output == output && name) {
            snprintf(d->outputs[i].name_str, sizeof(d->outputs[i].name_str), "%s", name);
            return;
        }
    }
}

static void output_description(void *data, struct wl_output *output, const char *description)
{
    (void)data; (void)output; (void)description;
}

 const struct wl_output_listener wayland_output_listener = {
    output_geometry,
    output_mode,
    output_done,
    output_scale,
    output_name,
    output_description,
};

static void surface_enter(void *data, struct wl_surface *surface, struct wl_output *output)
{
    SDL_Window *window = (SDL_Window *)data;
    WaylandWindowData *wd = (WaylandWindowData *)window->driverdata;
    (void)surface;
    wd->output = output;
    bool known = false;
    for (int i = 0; i < wd->num_entered; i++) {
        known = known || wd->entered[i] == output;
    }
    if (!known && wd->num_entered < (int)SDL_arraysize(wd->entered)) {
        wd->entered[wd->num_entered++] = output;
    }
    wayland_window_update_output_scale(window);
}

 void wayland_GetWindowSizeInPixels(SDLop_VideoDevice *device, SDL_Window *window, int *w, int *h)
{
    (void)device;
    SDLOP_Wayland_GetWindowPixelSize(window, w, h);
}

/* text input: zwp_text_input_v3 (sdlop_wayland_textinput.c) */
 bool wayland_StartTextInput(SDLop_VideoDevice *device, SDL_Window *window, SDL_PropertiesID props)
{
    (void)device;
    (void)props; /* read from window->text_input_props */
    return SDLOP_Wayland_TextInput_Start(window);
}

 bool wayland_StopTextInput(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    return SDLOP_Wayland_TextInput_Stop(window);
}

 bool wayland_UpdateTextInputArea(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    return SDLOP_Wayland_TextInput_UpdateArea(window);
}

 bool wayland_ClearComposition(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    return SDLOP_Wayland_TextInput_ClearComposition(window);
}

 void wayland_window_forget_output(SDL_Window *window, struct wl_output *output)
{
    WaylandWindowData *wd = (WaylandWindowData *)window->driverdata;
    for (int i = 0; i < wd->num_entered; i++) {
        if (wd->entered[i] == output) {
            wd->entered[i] = wd->entered[--wd->num_entered];
            break;
        }
    }
    if (wd->output == output) {
        wd->output = wd->num_entered > 0 ? wd->entered[wd->num_entered - 1] : NULL;
    }
}

static void surface_leave(void *data, struct wl_surface *surface, struct wl_output *output)
{
    SDL_Window *window = (SDL_Window *)data;
    (void)surface;
    wayland_window_forget_output(window, output);
    /* the scale follows the remaining outputs; on none it stays until the
     * next enter (SDL3 behavior) */
    wayland_window_update_output_scale(window);
}

static void surface_preferred_buffer_scale(void *data, struct wl_surface *surface, int32_t factor)
{
    SDL_Window *window = (SDL_Window *)data;
    WaylandWindowData *wd = (WaylandWindowData *)window->driverdata;
    (void)surface;
    if (wd && !wd->fractional) { /* the fractional scale wins (stock) */
        wd->buffer_scale_received = true;
        wayland_window_set_scale_factor(window, (double)factor);
    }
}

static void fractional_preferred_scale(void *data, struct wp_fractional_scale_v1 *fractional, uint32_t scale)
{
    (void)fractional;
    wayland_window_set_scale_factor((SDL_Window *)data, (double)scale / 120.0);
}

 const struct wp_fractional_scale_v1_listener wayland_fractional_listener = {
    fractional_preferred_scale,
};

static void surface_preferred_buffer_transform(void *data, struct wl_surface *surface, uint32_t transform)
{
    (void)data; (void)surface; (void)transform;
}

 const struct wl_surface_listener wayland_surface_listener = {
    surface_enter,
    surface_leave,
    surface_preferred_buffer_scale,
    surface_preferred_buffer_transform,
};
