/*
  SDLop - Wayland seat + registry, split from sdlop_wayland.c (SDL3 layout).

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
/* wl_seat                                                             */
/* ------------------------------------------------------------------ */

/* stock SDL3 reports seat device hotplug as KEYBOARD/MOUSE_ADDED|REMOVED */
static Uint32 sdlop_device_next_id(void)
{
    static Uint32 next_id = 0;
    return ++next_id;
}

static void send_keyboard_device_event(bool added, SDL_KeyboardID which)
{
    if (added) {
        SDLOP_AddKeyboard(which, "Keyboard");
    } else {
        SDLOP_RemoveKeyboard(which, true);
    }
}

static void send_mouse_device_event(bool added, SDL_MouseID which)
{
    if (added) {
        SDLOP_AddMouse(which, "Mouse");
    } else {
        SDLOP_RemoveMouse(which, true);
    }
}

static void seat_capabilities(void *data, struct wl_seat *seat, uint32_t caps)
{
    WaylandDeviceData *d = (WaylandDeviceData *)data;

    if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !d->keyboard) {
        d->keyboard = wl_seat_get_keyboard(seat);
        wl_keyboard_add_listener(d->keyboard, &keyboard_listener, d);
        d->keyboard_id = sdlop_device_next_id();
        send_keyboard_device_event(true, d->keyboard_id);
    } else if (!(caps & WL_SEAT_CAPABILITY_KEYBOARD) && d->keyboard) {
        wl_keyboard_destroy(d->keyboard);
        d->keyboard = NULL;
        send_keyboard_device_event(false, d->keyboard_id);
        d->keyboard_id = 0;
    }
    if ((caps & WL_SEAT_CAPABILITY_POINTER) && !d->pointer) {
        d->pointer = wl_seat_get_pointer(seat);
        wl_pointer_add_listener(d->pointer, &pointer_listener, d);
        ensure_pinch_gesture();
        d->pointer_id = sdlop_device_next_id();
        send_mouse_device_event(true, d->pointer_id);
    } else if (!(caps & WL_SEAT_CAPABILITY_POINTER) && d->pointer) {
        destroy_pinch_gesture();
        if (d->cursor_shape_device) {
            wp_cursor_shape_device_v1_destroy(d->cursor_shape_device);
            d->cursor_shape_device = NULL;
        }
        wl_pointer_destroy(d->pointer);
        d->pointer = NULL;
        d->axis_x_acc = d->axis_y_acc = 0.0f; /* drop a half-accumulated frame */
        send_mouse_device_event(false, d->pointer_id);
        d->pointer_id = 0;
    }
    if ((caps & WL_SEAT_CAPABILITY_TOUCH) && !d->touch) {
        d->touch = wl_seat_get_touch(seat);
        wl_touch_add_listener(d->touch, &touch_listener, d);
    } else if (!(caps & WL_SEAT_CAPABILITY_TOUCH) && d->touch) {
        wl_touch_destroy(d->touch);
        d->touch = NULL;
    }
}

static void seat_name(void *data, struct wl_seat *seat, const char *name)
{
    (void)data;
    (void)seat;
    (void)name;
}

static const struct wl_seat_listener seat_listener = {
    seat_capabilities,
    seat_name,
};

/* ------------------------------------------------------------------ */
/* registry                                                            */
/* ------------------------------------------------------------------ */

static void registry_global(void *data, struct wl_registry *registry, uint32_t name, const char *interface, uint32_t version)
{
    WaylandDeviceData *d = (WaylandDeviceData *)data;

    if (strcmp(interface, wl_compositor_interface.name) == 0) {
        /* v6: wl_surface.preferred_buffer_scale (v5 only forbids attach
         * offsets, which SDLop never uses) */
        const uint32_t max_version = (uint32_t)wl_compositor_interface.version < 6 ? (uint32_t)wl_compositor_interface.version : 6;
        d->compositor_version = version < max_version ? version : max_version;
        d->compositor = wl_registry_bind(registry, name, &wl_compositor_interface, d->compositor_version);
    } else if (strcmp(interface, wl_shm_interface.name) == 0) {
        d->shm = wl_registry_bind(registry, name, &wl_shm_interface, 1);
    } else if (strcmp(interface, xdg_wm_base_interface.name) == 0) {
        d->wm_base = wl_registry_bind(registry, name, &xdg_wm_base_interface, version < 2 ? version : 2);
        xdg_wm_base_add_listener(d->wm_base, &wm_base_listener, d);
    } else if (strcmp(interface, wl_seat_interface.name) == 0 && !d->seat) {
        d->seat_version = version < 9 ? version : 9;
        d->seat = wl_registry_bind(registry, name, &wl_seat_interface, d->seat_version);
        wl_seat_add_listener(d->seat, &seat_listener, d);
        SDLOP_Wayland_Clipboard_SeatAdded(d->seat);
        SDLOP_Wayland_TextInput_SeatAdded(d->seat);
        SDLOP_Wayland_Tablet_SeatAdded(d->seat);
    } else if (strcmp(interface, wl_output_interface.name) == 0 && d->num_outputs < SDLOP_MAX_OUTPUTS) {
        struct wl_output *o = wl_registry_bind(registry, name, &wl_output_interface, version < 4 ? version : 4);
        d->outputs[d->num_outputs].output = o;
        d->outputs[d->num_outputs].name = name;
        d->outputs[d->num_outputs].scale = 1;
        d->num_outputs++;
        wl_output_add_listener(o, &output_listener, d);
    } else if (strcmp(interface, zwp_pointer_constraints_v1_interface.name) == 0 && !d->pointer_constraints) {
        d->pointer_constraints = wl_registry_bind(registry, name, &zwp_pointer_constraints_v1_interface, 1);
    } else if (strcmp(interface, zwp_relative_pointer_manager_v1_interface.name) == 0 && !d->relative_manager) {
        d->relative_manager = wl_registry_bind(registry, name, &zwp_relative_pointer_manager_v1_interface, 1);
    } else if (strcmp(interface, wp_cursor_shape_manager_v1_interface.name) == 0 && !d->cursor_shape_manager &&
               !SDLOP_HintFlag(SDLOP_HINT_WAYLAND_NO_CURSOR_SHAPE, false)) {
        d->cursor_shape_manager = wl_registry_bind(registry, name, &wp_cursor_shape_manager_v1_interface, 1);
    } else if (strcmp(interface, xdg_toplevel_icon_manager_v1_interface.name) == 0 && !d->toplevel_icon_manager) {
        /* icon_size preferences are ignored (stock) */
        d->toplevel_icon_manager = wl_registry_bind(registry, name, &xdg_toplevel_icon_manager_v1_interface, 1);
    } else if (strcmp(interface, zxdg_exporter_v2_interface.name) == 0 && !d->exporter) {
        d->exporter = wl_registry_bind(registry, name, &zxdg_exporter_v2_interface, 1);
    } else if (strcmp(interface, wp_pointer_warp_v1_interface.name) == 0 && !d->pointer_warp) {
        d->pointer_warp = wl_registry_bind(registry, name, &wp_pointer_warp_v1_interface, 1);
    } else if (strcmp(interface, zwp_pointer_gestures_v1_interface.name) == 0 && !d->pointer_gestures &&
               !SDLOP_HintFlag(SDLOP_HINT_WAYLAND_NO_POINTER_GESTURES, false)) {
        d->pointer_gestures =
            wl_registry_bind(registry, name, &zwp_pointer_gestures_v1_interface, version < 3 ? version : 3);
        ensure_pinch_gesture();
    } else if (strcmp(interface, wp_alpha_modifier_v1_interface.name) == 0 && !d->alpha_modifier) {
        d->alpha_modifier = wl_registry_bind(registry, name, &wp_alpha_modifier_v1_interface, 1);
    } else if (strcmp(interface, xdg_wm_dialog_v1_interface.name) == 0 && !d->wm_dialog) {
        d->wm_dialog = wl_registry_bind(registry, name, &xdg_wm_dialog_v1_interface, 1);
    } else if (strcmp(interface, "zwp_linux_dmabuf_v1") == 0) {
        d->has_dmabuf = true;
    } else if (strcmp(interface, "wl_drm") == 0) {
        d->has_wl_drm = true;
    } else if (strcmp(interface, zxdg_decoration_manager_v1_interface.name) == 0 && !d->decoration_manager) {
        d->decoration_manager = wl_registry_bind(registry, name, &zxdg_decoration_manager_v1_interface, 1);
    } else if (strcmp(interface, zwp_idle_inhibit_manager_v1_interface.name) == 0 && !d->idle_inhibit_manager) {
        d->idle_inhibit_manager = wl_registry_bind(registry, name, &zwp_idle_inhibit_manager_v1_interface, 1);
    } else if (strcmp(interface, zwp_keyboard_shortcuts_inhibit_manager_v1_interface.name) == 0 &&
               !d->shortcuts_inhibit_manager) {
        d->shortcuts_inhibit_manager =
            wl_registry_bind(registry, name, &zwp_keyboard_shortcuts_inhibit_manager_v1_interface, 1);
    } else if (strcmp(interface, xdg_activation_v1_interface.name) == 0 && !d->activation) {
        d->activation = wl_registry_bind(registry, name, &xdg_activation_v1_interface, 1);
    } else if (strcmp(interface, wp_viewporter_interface.name) == 0 && !d->viewporter &&
               !SDLOP_HintFlag(SDLOP_HINT_WAYLAND_NO_VIEWPORTER, false)) {
        d->viewporter = wl_registry_bind(registry, name, &wp_viewporter_interface, 1);
    } else if (strcmp(interface, wp_fractional_scale_manager_v1_interface.name) == 0 && !d->fractional_manager &&
               !SDLOP_HintFlag(SDLOP_HINT_WAYLAND_NO_FRACTIONAL_SCALE, false)) {
        d->fractional_manager = wl_registry_bind(registry, name, &wp_fractional_scale_manager_v1_interface, 1);
    } else {
        if (!SDLOP_Wayland_TextInput_Global(registry, name, interface, version) &&
            !SDLOP_Wayland_Tablet_Global(registry, name, interface, version)) {
            SDLOP_Wayland_Clipboard_Global(registry, name, interface, version);
        }
    }
}

static void registry_global_remove(void *data, struct wl_registry *registry, uint32_t name)
{
    WaylandDeviceData *d = (WaylandDeviceData *)data;
    (void)registry;

    for (int i = 0; i < d->num_outputs; i++) {
        if (d->outputs[i].name != name) {
            continue;
        }
        /* drop window references to the dying output first */
        for (SDL_Window *w = sdlop.windows; w; w = w->next) {
            if (w->driverdata) {
                window_forget_output(w, d->outputs[i].output); /* scale kept until re-enter */
            }
        }
        if (d->outputs[i].display_id) {
            SDLOP_DelDisplay(d->outputs[i].display_id, sdlop.init_done);
        }
        wl_output_destroy(d->outputs[i].output);
        /* compact the list */
        for (int j = i; j < d->num_outputs - 1; j++) {
            d->outputs[j] = d->outputs[j + 1];
        }
        d->num_outputs--;
        return;
    }
}

 const struct wl_registry_listener registry_listener = {
    registry_global,
    registry_global_remove,
};
