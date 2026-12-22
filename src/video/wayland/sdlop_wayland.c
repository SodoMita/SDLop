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

WaylandDeviceData wayland_data;

/* ------------------------------------------------------------------ */
/* internals shared with the GL/Vulkan modules                         */
/* ------------------------------------------------------------------ */

uint32_t SDLOP_Wayland_GetSelectionSerial(void)
{
    /* set_selection wants the serial of a recent input event; compositors
     * accept the keyboard focus serial too */
    return wayland_data.input_serial ? wayland_data.input_serial : wayland_data.keyboard_serial;
}

struct wl_display *SDLOP_Wayland_GetDisplay(void)
{
    return wayland_data.display;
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
            wayland_surface_set_buffer_geometry(window, wd, pw, ph);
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
    return wayland_data.has_dmabuf || wayland_data.has_wl_drm;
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
    wayland_shm_set_size(wd, w, h);
    if (pixels_out) {
        WaylandShmBuffer *b = wd->offload_buf;
        if (!b) {
            b = wayland_shm_acquire(wd);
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
    wayland_shm_commit(wd, b, NULL, 0);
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

 const struct xdg_wm_base_listener wayland_wm_base_listener = {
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
        wayland_window_update_pixel_size(window, true);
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
                wl_display_flush(wayland_data.display);
                return;
            }
        }
    }
    wayland_window_commit(window);
}

/* a configure kept waiting by an interactive resize for too long */
 void wayland_window_check_resize_stall(SDL_Window *window)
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
    memset(&wayland_data, 0, sizeof(wayland_data));

    const char *display_name = getenv("WAYLAND_DISPLAY");
    if (!display_name && !SDL_GetHint(SDL_HINT_VIDEO_DRIVER)) {
        /* don't fail hard when probing: no wayland session */
        return SDL_SetError("WAYLAND_DISPLAY not set");
    }

    /* SDL3-style: libwayland-client is dlopen-ed, never linked */
    if (!SDLOP_Wayland_LoadSymbols()) {
        return false;
    }

    wayland_data.display = wl_display_connect(NULL);
    if (!wayland_data.display) {
        return SDL_SetError("Could not connect to Wayland display");
    }
    wayland_data.registry = wl_display_get_registry(wayland_data.display);
    wl_registry_add_listener(wayland_data.registry, &wayland_registry_listener, &wayland_data);
    if (wl_display_roundtrip(wayland_data.display) < 0) {
        SDLOP_Wayland_Clipboard_Quit();
        SDLOP_Wayland_TextInput_Quit();
        SDLOP_Wayland_Tablet_Quit();
        wl_display_disconnect(wayland_data.display);
        wayland_data.display = NULL;
        return SDL_SetError("Wayland registry roundtrip failed");
    }
    if (!wayland_data.compositor || !wayland_data.wm_base || !wayland_data.shm) {
        SDLOP_Wayland_Clipboard_Quit();
        SDLOP_Wayland_TextInput_Quit();
        SDLOP_Wayland_Tablet_Quit();
        wl_display_disconnect(wayland_data.display);
        wayland_data.display = NULL;
        return SDL_SetError("Wayland compositor missing required globals (wl_compositor/xdg_wm_base/wl_shm)");
    }
    /* second roundtrip so seat capabilities (keyboard/pointer) arrive */
    wl_display_roundtrip(wayland_data.display);
    wayland_data.shm_queue = wl_display_create_queue(wayland_data.display);
    if (!wayland_data.shm_queue) {
        wayland_Quit(device);
        return SDL_SetError("wl_display_create_queue failed");
    }

    /* system clipboard when the compositor has wl_data_device_manager;
     * otherwise the generic in-process clipboard (hooks left NULL) */
    const bool clip = SDLOP_Wayland_Clipboard_Available();
    const bool prim = SDLOP_Wayland_PrimarySelection_Available();
    device->GetWindowSizeInPixels = wayland_GetWindowSizeInPixels;
    device->SetWindowIcon = wayland_data.toplevel_icon_manager ? wayland_SetWindowIcon : NULL;
    device->SetWindowOpacity = wayland_data.alpha_modifier ? wayland_SetWindowOpacity : NULL;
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
    if (wayland_data.confined_pointer) {
        zwp_confined_pointer_v1_destroy(wayland_data.confined_pointer);
    }
    wayland_cursor_quit();
    if (wayland_data.decoration_manager) {
        zxdg_decoration_manager_v1_destroy(wayland_data.decoration_manager);
    }
    if (wayland_data.idle_inhibit_manager) {
        zwp_idle_inhibit_manager_v1_destroy(wayland_data.idle_inhibit_manager);
    }
    if (wayland_data.shortcuts_inhibit_manager) {
        zwp_keyboard_shortcuts_inhibit_manager_v1_destroy(wayland_data.shortcuts_inhibit_manager);
    }
    if (wayland_data.activation) {
        xdg_activation_v1_destroy(wayland_data.activation);
    }
    if (wayland_data.pointer_constraints) {
        zwp_pointer_constraints_v1_destroy(wayland_data.pointer_constraints);
    }
    if (wayland_data.relative_manager) {
        zwp_relative_pointer_manager_v1_destroy(wayland_data.relative_manager);
    }
    if (wayland_data.keyboard) {
        wl_keyboard_destroy(wayland_data.keyboard);
    }
    for (size_t i = 0; i < SDL_arraysize(wayland_hit_test_cursors); i++) {
        wayland_free_cursor_data(wayland_hit_test_cursors[i]);
        wayland_hit_test_cursors[i] = NULL;
    }
    if (wayland_data.cursor_shape_device) {
        wp_cursor_shape_device_v1_destroy(wayland_data.cursor_shape_device);
    }
    if (wayland_data.cursor_shape_manager) {
        wp_cursor_shape_manager_v1_destroy(wayland_data.cursor_shape_manager);
    }
    if (wayland_data.toplevel_icon_manager) {
        xdg_toplevel_icon_manager_v1_destroy(wayland_data.toplevel_icon_manager);
    }
    if (wayland_data.exporter) {
        zxdg_exporter_v2_destroy(wayland_data.exporter);
    }
    if (wayland_data.wm_dialog) {
        xdg_wm_dialog_v1_destroy(wayland_data.wm_dialog);
    }
    if (wayland_data.alpha_modifier) {
        wp_alpha_modifier_v1_destroy(wayland_data.alpha_modifier);
    }
    if (wayland_data.pointer_warp) {
        wp_pointer_warp_v1_destroy(wayland_data.pointer_warp);
    }
    wayland_destroy_pinch_gesture();
    if (wayland_data.pointer_gestures) {
        if (zwp_pointer_gestures_v1_get_version(wayland_data.pointer_gestures) >=
            ZWP_POINTER_GESTURES_V1_RELEASE_SINCE_VERSION) {
            zwp_pointer_gestures_v1_release(wayland_data.pointer_gestures);
        } else {
            zwp_pointer_gestures_v1_destroy(wayland_data.pointer_gestures);
        }
    }
    if (wayland_data.pointer) {
        wl_pointer_destroy(wayland_data.pointer);
    }
    for (int i = 0; i < wayland_data.num_outputs; i++) {
        if (wayland_data.outputs[i].display_id) {
            SDLOP_DelDisplay(wayland_data.outputs[i].display_id, false);
            wayland_data.outputs[i].display_id = 0;
        }
        wl_output_destroy(wayland_data.outputs[i].output);
        wayland_data.outputs[i].output = NULL;
    }
    wayland_data.num_outputs = 0;
    if (wayland_data.seat) {
        if (wayland_data.touch) {
            wl_touch_destroy(wayland_data.touch);
            wayland_data.touch = NULL;
        }
        wl_seat_destroy(wayland_data.seat);
        wayland_data.seat = NULL;
    }
    if (wayland_data.wm_base) {
        xdg_wm_base_destroy(wayland_data.wm_base);
    }
    if (wayland_data.fractional_manager) {
        wp_fractional_scale_manager_v1_destroy(wayland_data.fractional_manager);
    }
    if (wayland_data.viewporter) {
        wp_viewporter_destroy(wayland_data.viewporter);
    }
    if (wayland_data.shm_queue) {
        wl_event_queue_destroy(wayland_data.shm_queue);
    }
    if (wayland_data.shm) {
        wl_shm_destroy(wayland_data.shm);
    }
    if (wayland_data.compositor) {
        wl_compositor_destroy(wayland_data.compositor);
    }
    if (wayland_data.registry) {
        wl_registry_destroy(wayland_data.registry);
    }
    if (wayland_data.display) {
        wl_display_flush(wayland_data.display);
        wl_display_disconnect(wayland_data.display);
    }
    memset(&wayland_data, 0, sizeof(wayland_data));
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
 void wayland_apply_size_limits(SDL_Window *window)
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
    SDL_SetPointerProperty(props, SDL_PROP_WINDOW_WAYLAND_DISPLAY_POINTER, wd ? wayland_data.display : NULL);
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
    wd->icon = xdg_toplevel_icon_manager_v1_create_icon(wayland_data.toplevel_icon_manager);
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
            b = wayland_create_shm_argb_buffer((const uint32_t *)s->pixels, s->w, s->h, s->pitch / 4, size, size,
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
        xdg_toplevel_icon_manager_v1_set_icon(wayland_data.toplevel_icon_manager, wd->toplevel, wd->icon);
    }
    wl_display_flush(wayland_data.display);
    return true;
}

/* xdg_dialog_v1 (stock): modal state of a toplevel with a parent; without
 * the protocol the parent relation alone is all the compositor gets */
static void apply_modal(SDL_Window *window, bool modal)
{
    WaylandWindowData *wd = (WaylandWindowData *)window->driverdata;
    if (!wd || !wd->toplevel || !wayland_data.wm_dialog) {
        return;
    }
    if (modal) {
        if (!wd->dialog) {
            wd->dialog = xdg_wm_dialog_v1_get_xdg_dialog(wayland_data.wm_dialog, wd->toplevel);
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
    wl_display_flush(wayland_data.display);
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
        wd->alpha = wp_alpha_modifier_v1_get_surface(wayland_data.alpha_modifier, wd->surface);
    }
    wp_alpha_modifier_surface_v1_set_multiplier(wd->alpha, (uint32_t)((double)UINT32_MAX * (double)opacity));
    window->opacity = opacity; /* the region follows it now */
    wayland_window_update_opaque_region(window, wd);
    if (wd->configured) {
        if (wd->gl_active && !wd->gl_offload_active) {
            wl_surface_commit(wd->surface);
        } else {
            wayland_window_commit(window);
        }
    }
    wl_display_flush(wayland_data.display);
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
    struct xdg_positioner *pos = xdg_wm_base_create_positioner(wayland_data.wm_base);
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
        struct wl_region *empty = wl_compositor_create_region(wayland_data.compositor);
        wl_surface_set_input_region(wd->surface, empty);
        wl_region_destroy(empty);
    } else if (wayland_data.seat && wayland_data.input_serial && !(window->flags & SDL_WINDOW_NOT_FOCUSABLE)) {
        /* popup menus take the keyboard and are dismissed on outside clicks */
        xdg_popup_grab(wd->popup, wayland_data.seat, wayland_data.input_serial);
    }
    wl_surface_commit(wd->surface);
    return true;
}

static bool wayland_create_role_objects_raw(SDL_Window *window)
{
    WaylandWindowData *wd = (WaylandWindowData *)window->driverdata;
    wd->xsurface = xdg_wm_base_get_xdg_surface(wayland_data.wm_base, wd->surface);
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
        xdg_toplevel_icon_manager_v1_set_icon(wayland_data.toplevel_icon_manager, wd->toplevel, wd->icon);
    }
    if (wayland_data.decoration_manager) {
        wd->decoration = zxdg_decoration_manager_v1_get_toplevel_decoration(wayland_data.decoration_manager, wd->toplevel);
        zxdg_toplevel_decoration_v1_set_mode(wd->decoration, (window->flags & SDL_WINDOW_BORDERLESS)
                                                                 ? ZXDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE
                                                                 : ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
    }
    if (wayland_data.exporter) {
        wd->exported = zxdg_exporter_v2_export_toplevel(wayland_data.exporter, wd->surface);
        zxdg_exported_v2_add_listener(wd->exported, &exported_listener, window);
    }
    wayland_apply_size_limits(window);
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
    wd->surface = wl_compositor_create_surface(wayland_data.compositor);
    if (!wd->surface) {
        free(wd);
        return SDL_SetError("wl_compositor_create_surface failed");
    }
    wl_surface_add_listener(wd->surface, &wayland_surface_listener, window);
    wd->window = window;
    wd->dest_w = wd->dest_h = -1;
    wd->transparent = (window->flags & SDL_WINDOW_TRANSPARENT) != 0;
    window->driverdata = wd; /* wayland_window_clear_xrgb() needs it from here on */
    wayland_window_update_opaque_region(window, wd);
    if (wd->transparent && sdlop_glattrs.alpha_size == 0) {
        sdlop_glattrs.alpha_size = 8; /* an EGL config with alpha (stock) */
    }
    if (wayland_data.viewporter) {
        wd->viewport = wp_viewporter_get_viewport(wayland_data.viewporter, wd->surface);
    }
    /* fractional scales need the viewport (stock) */
    if (wayland_data.fractional_manager && wd->viewport) {
        wd->fractional = wp_fractional_scale_manager_v1_get_fractional_scale(wayland_data.fractional_manager, wd->surface);
        wp_fractional_scale_v1_add_listener(wd->fractional, &wayland_fractional_listener, window);
    }
    /* initial scale until the compositor tells (stock): the parent's for
     * popups, else the largest output scale */
    wd->scale_factor = 1.0;
    if (SDLOP_WINDOW_IS_POPUP(window) && window->parent && window->parent->driverdata) {
        wd->scale_factor = ((WaylandWindowData *)window->parent->driverdata)->scale_factor;
    } else {
        for (int i = 0; i < wayland_data.num_outputs; i++) {
            if (wayland_data.outputs[i].scale > wd->scale_factor) {
                wd->scale_factor = wayland_data.outputs[i].scale;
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
    if (sdlop.suspend_screensaver && wayland_data.idle_inhibit_manager) {
        wd->idle_inhibitor = zwp_idle_inhibit_manager_v1_create_inhibitor(wayland_data.idle_inhibit_manager, wd->surface);
    }
    wayland_update_window_props(window);
    wl_display_roundtrip(wayland_data.display);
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
    if (wayland_data.pointer_focus == window) {
        wayland_data.pointer_focus = NULL;
    }
    if (wayland_data.relative_lock_window == window) {
        wayland_release_pointer_lock();
        wayland_data.relative_lock_window = NULL;
    }
    if (wayland_data.confine_window == window) {
        zwp_confined_pointer_v1_destroy(wayland_data.confined_pointer);
        wayland_data.confined_pointer = NULL;
        wayland_data.confine_window = NULL;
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
    if (wayland_data.pinch_focus == window) {
        wayland_data.pinch_focus = NULL;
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
    wayland_window_destroy_buffers(wd);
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
            wl_display_flush(wayland_data.display);
        }
        return;
    }
    wayland_window_commit(window);
    wl_display_flush(wayland_data.display);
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
    wl_display_flush(wayland_data.display);
}

 bool wayland_SetWindowTitle(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    WaylandWindowData *wd = (WaylandWindowData *)window->driverdata;
    if (wd && wd->toplevel) {
        xdg_toplevel_set_title(wd->toplevel, window->title);
        wl_display_flush(wayland_data.display);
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
    wayland_window_resize_buffers(window, pw, ph);
    wayland_apply_size_limits(window);
    wayland_window_commit(window);
    wl_display_flush(wayland_data.display);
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
            wl_display_flush(wayland_data.display);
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
        wl_display_flush(wayland_data.display);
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
        wl_display_flush(wayland_data.display);
    }
}

 void wayland_RestoreWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    WaylandWindowData *wd = (WaylandWindowData *)window->driverdata;
    if (wd && wd->toplevel) {
        xdg_toplevel_unset_maximized(wd->toplevel);
        xdg_toplevel_unset_fullscreen(wd->toplevel);
        wl_display_flush(wayland_data.display);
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
    wl_display_flush(wayland_data.display);
    return true;
}

/* xdg-activation: ask the compositor to activate (raise / focus) a
 * surface; whether it complies is its policy (SDL3 does the same) */
static void activation_done(void *data, struct xdg_activation_token_v1 *token, const char *token_str)
{
    SDL_Window *window = (SDL_Window *)data;
    WaylandWindowData *wd = SDLOP_WindowValid(window) ? (WaylandWindowData *)window->driverdata : NULL;
    if (wd && wd->surface && wayland_data.activation) {
        xdg_activation_v1_activate(wayland_data.activation, token_str, wd->surface);
    }
    xdg_activation_token_v1_destroy(token);
}

static const struct xdg_activation_token_v1_listener activation_token_listener = {
    activation_done,
};

 void wayland_request_activation(SDL_Window *window)
{
    WaylandWindowData *wd = (WaylandWindowData *)window->driverdata;
    if (!wd || !wayland_data.activation) {
        return;
    }
    struct xdg_activation_token_v1 *token = xdg_activation_v1_get_activation_token(wayland_data.activation);
    xdg_activation_token_v1_add_listener(token, &activation_token_listener, window);
    if (wayland_data.seat && wayland_data.pointer_serial) {
        xdg_activation_token_v1_set_serial(token, wayland_data.pointer_serial, wayland_data.seat);
    }
    xdg_activation_token_v1_set_surface(token, wd->surface);
    xdg_activation_token_v1_commit(token);
    wl_display_flush(wayland_data.display);
}

 void wayland_RaiseWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    wayland_request_activation(window);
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
        wayland_fill_xrgb(wd->shadow, (size_t)wd->shadow_w * (size_t)wd->shadow_h, wayland_window_clear_xrgb(window));
        wayland_UpdateWindowFramebuffer(device, window, NULL, 0);
    } else if (!wd->front && !(window->flags & SDL_WINDOW_HIDDEN)) {
        /* still showing the clear colour: show the new one */
        wayland_window_commit(window);
    }
    wl_display_flush(wayland_data.display);
}
