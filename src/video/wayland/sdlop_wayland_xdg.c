/* SDLop - Wayland xdg-shell listeners (xdg_wm_base ping, frame
   callbacks, xdg_surface/xdg_toplevel configure handling), split
   from sdlop_wayland.c (SDL3 layout: SDL_waylandwindow.c listeners).
   Zlib license, see LICENSE. */

#include "internal/sdlop_internal.h"
#include "sdlop_wayland_internal.h"

/* dlopen-ed libwayland-client (SDL3-style); must precede every
 * *-client-protocol.h include (their inlines compile against the
 * SDLOP_WL_* pointers) */
#include "sdlop_wayland_dyn.h"

#include "xdg-shell-client-protocol.h"

/* wayland-protocols < 1.32 (Debian 12, Ubuntu 22.04) predates the
 * xdg_toplevel "suspended" state; the value is fixed by the protocol */
#ifndef XDG_TOPLEVEL_STATE_SUSPENDED_SINCE_VERSION
#define XDG_TOPLEVEL_STATE_SUSPENDED 9
#endif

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

void wayland_window_cancel_frame(WaylandWindowData *wd)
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

const struct xdg_surface_listener wayland_xsurface_listener = {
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

const struct xdg_toplevel_listener wayland_toplevel_listener = {
    toplevel_configure,
    toplevel_close,
    toplevel_bounds,
    toplevel_caps,
};

