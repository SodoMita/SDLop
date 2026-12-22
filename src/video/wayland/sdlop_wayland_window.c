/* SDLop - Wayland window management (SDL 3.4 window functions + relative mouse mode), split from sdlop_wayland.c (SDL3 layout). Zlib license, see LICENSE. */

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
#include "pointer-warp-v1-client-protocol.h"
#include "../sdlop_xcursor.h"


#include "xdg-shell-client-protocol.h"

/* ------------------------------------------------------------------ */
/* SDL 3.4 window management                                           */
/* ------------------------------------------------------------------ */

static void commit_if_configured(SDL_Window *window)
{
    WaylandWindowData *wd = (WaylandWindowData *)window->driverdata;
    if (wd && wd->configured) {
        wl_surface_commit(wd->surface);
    }
    wl_display_flush(wayland_data.display);
}

static void wayland_UpdateSizeLimits(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    wayland_apply_size_limits(window);
    commit_if_configured(window);
}

static void wayland_SetWindowResizable(SDLop_VideoDevice *device, SDL_Window *window, bool resizable)
{
    (void)resizable; /* window->flags already updated */
    wayland_UpdateSizeLimits(device, window);
}

static bool wayland_SetWindowParent(SDLop_VideoDevice *device, SDL_Window *window, SDL_Window *parent)
{
    (void)device;
    WaylandWindowData *wd = (WaylandWindowData *)window->driverdata;
    WaylandWindowData *pd = parent ? (WaylandWindowData *)parent->driverdata : NULL;
    if (wd && wd->toplevel) {
        xdg_toplevel_set_parent(wd->toplevel, pd ? pd->toplevel : NULL);
        wl_display_flush(wayland_data.display);
    }
    return true;
}

static void wayland_SetWindowBordered(SDLop_VideoDevice *device, SDL_Window *window, bool bordered)
{
    (void)device;
    WaylandWindowData *wd = (WaylandWindowData *)window->driverdata;
    if (wd && wd->decoration) {
        /* SDLop draws no client-side decorations: client-side = none */
        zxdg_toplevel_decoration_v1_set_mode(wd->decoration, bordered ? ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE
                                                                      : ZXDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE);
        commit_if_configured(window);
    }
}

static void update_confinement(SDL_Window *window)
{
    WaylandWindowData *wd = (WaylandWindowData *)window->driverdata;
    if (wayland_data.confine_window == window) {
        zwp_confined_pointer_v1_destroy(wayland_data.confined_pointer);
        wayland_data.confined_pointer = NULL;
        wayland_data.confine_window = NULL;
    }
    const bool want = (window->flags & SDL_WINDOW_INPUT_FOCUS) &&
                      ((window->flags & SDL_WINDOW_MOUSE_GRABBED) || !SDL_RectEmpty(&window->mouse_rect));
    if (!want || !wd || !wayland_data.pointer || !wayland_data.pointer_constraints || wayland_data.relative_lock_window == window) {
        return;
    }
    if (wayland_data.confined_pointer) {
        /* another window held it */
        zwp_confined_pointer_v1_destroy(wayland_data.confined_pointer);
        wayland_data.confined_pointer = NULL;
    }
    struct wl_region *region = NULL;
    if (!SDL_RectEmpty(&window->mouse_rect)) {
        region = wl_compositor_create_region(wayland_data.compositor);
        wl_region_add(region, window->mouse_rect.x, window->mouse_rect.y, window->mouse_rect.w, window->mouse_rect.h);
    }
    wayland_data.confined_pointer = zwp_pointer_constraints_v1_confine_pointer(
        wayland_data.pointer_constraints, wd->surface, wayland_data.pointer, region, ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_PERSISTENT);
    wayland_data.confine_window = window;
    if (region) {
        wl_region_destroy(region);
    }
    wl_display_flush(wayland_data.display);
}

/* Pointer warps (stock): wp_pointer_warp_v1, else the pointer-constraints
 * trick - a oneshot lock with a cursor position hint, released at once
 * (only one constraint per surface: a confinement is lifted meanwhile).
 * Either way only the window with the pointer focus can warp, and the
 * compositor sends no motion for it. */
static bool warp_pointer(SDL_Window *window, float x, float y)
{
    WaylandWindowData *wd = (WaylandWindowData *)window->driverdata;
    if (!wd || !wayland_data.pointer || wayland_data.pointer_focus != window) {
        return false;
    }
    if (wayland_data.pointer_warp) {
        /* a position outside the surface is a protocol error */
        const double cx = SDL_clamp((double)x, 0.0, (double)window->w);
        const double cy = SDL_clamp((double)y, 0.0, (double)window->h);
        wp_pointer_warp_v1_warp_pointer(wayland_data.pointer_warp, wd->surface, wayland_data.pointer, wl_fixed_from_double(cx),
                                        wl_fixed_from_double(cy), wayland_data.pointer_serial);
    } else if (wayland_data.pointer_constraints && !wayland_data.locked_pointer) {
        const bool reconfine = wayland_data.confined_pointer != NULL;
        if (reconfine) {
            zwp_confined_pointer_v1_destroy(wayland_data.confined_pointer);
            wayland_data.confined_pointer = NULL;
        }
        SDL_Window *confined = wayland_data.confine_window;
        wayland_data.confine_window = NULL;
        struct zwp_locked_pointer_v1 *lock = zwp_pointer_constraints_v1_lock_pointer(
            wayland_data.pointer_constraints, wd->surface, wayland_data.pointer, NULL, ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_ONESHOT);
        zwp_locked_pointer_v1_set_cursor_position_hint(lock, wl_fixed_from_double(x), wl_fixed_from_double(y));
        wl_surface_commit(wd->surface); /* the hint is double-buffered */
        zwp_locked_pointer_v1_destroy(lock);
        if (reconfine && confined) {
            update_confinement(confined);
        }
    } else {
        return false;
    }
    wl_display_flush(wayland_data.display);
    return true;
}

static bool wayland_WarpMouse(SDLop_VideoDevice *device, SDL_Window *window, float x, float y)
{
    (void)device;
    warp_pointer(window, x, y);
    return false; /* no motion from the compositor: the core synthesises it (stock) */
}

static bool wayland_WarpMouseGlobal(SDLop_VideoDevice *device, float x, float y)
{
    (void)device;
    /* A compositor without either protocol cannot move the pointer at all, so
     * saying "done" would be a lie the caller cannot see through (stock SDL3
     * returns the same error). Both weston and sway advertise pointer
     * constraints, so this only triggers on a bare compositor. */
    if (!wayland_data.pointer_warp && !wayland_data.pointer_constraints) {
        return SDL_SetError("wayland: mouse warp failed; compositor lacks support for the required "
                            "wp_pointer_warp_v1 or zwp_pointer_confinement_v1 protocol");
    }
    /* only within the window that has the pointer (stock) */
    SDL_Window *window = wayland_data.pointer_focus;
    if (!window) {
        return true;
    }
    SDL_Rect bounds = { 0, 0, 0, 0 };
    SDL_GetDisplayBounds(SDL_GetDisplayForWindow(window), &bounds);
    const float lx = x - (float)(bounds.x + window->x), ly = y - (float)(bounds.y + window->y);
    if (lx >= 0.0f && ly >= 0.0f && lx < (float)window->w && ly < (float)window->h && warp_pointer(window, lx, ly)) {
        SDLOP_SendMouseMotion(lx, ly, 0.0f, 0.0f, 0);
    }
    return true;
}

static bool wayland_SetWindowHitTest(SDLop_VideoDevice *device, SDL_Window *window, bool enabled)
{
    (void)device;
    WaylandWindowData *wd = (WaylandWindowData *)window->driverdata;
    if (wd) {
        wd->hit_test_result = SDL_HITTEST_NORMAL;
        if (enabled && wayland_data.pointer_focus == window) {
            wayland_update_hit_test(window, sdlop.mouse_x, sdlop.mouse_y);
        }
        if (wayland_data.pointer_focus == window) {
            wayland_apply_cursor(wayland_data.pointer_serial);
            wl_display_flush(wayland_data.display);
        }
    }
    return true;
}

/* the compositor's window menu, for the latest button press (stock) */
static void wayland_ShowWindowSystemMenu(SDLop_VideoDevice *device, SDL_Window *window, int x, int y)
{
    (void)device;
    WaylandWindowData *wd = (WaylandWindowData *)window->driverdata;
    if (wd && wd->toplevel && wayland_data.seat && wayland_data.input_serial) {
        xdg_toplevel_show_window_menu(wd->toplevel, wayland_data.seat, wayland_data.input_serial, x, y);
        wl_display_flush(wayland_data.display);
    }
}

static bool wayland_SetWindowMouseGrab(SDLop_VideoDevice *device, SDL_Window *window, bool grabbed)
{
    (void)device;
    (void)grabbed; /* derived from the window flags, like the mouse rect */
    if (!wayland_data.pointer_constraints) {
        return SDL_SetError("Wayland compositor lacks pointer-constraints support");
    }
    update_confinement(window);
    return true;
}

static bool wayland_SetWindowMouseRect(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    if (!wayland_data.pointer_constraints) {
        return SDL_SetError("Wayland compositor lacks pointer-constraints support");
    }
    update_confinement(window);
    return true;
}

static bool wayland_SetWindowKeyboardGrab(SDLop_VideoDevice *device, SDL_Window *window, bool grabbed)
{
    (void)device;
    WaylandWindowData *wd = (WaylandWindowData *)window->driverdata;
    if (!wayland_data.shortcuts_inhibit_manager || !wayland_data.seat) {
        return SDL_SetError("Wayland compositor lacks keyboard-shortcuts-inhibit support");
    }
    if (grabbed && !wd->shortcuts_inhibitor) {
        wd->shortcuts_inhibitor = zwp_keyboard_shortcuts_inhibit_manager_v1_inhibit_shortcuts(
            wayland_data.shortcuts_inhibit_manager, wd->surface, wayland_data.seat);
    } else if (!grabbed && wd->shortcuts_inhibitor) {
        zwp_keyboard_shortcuts_inhibitor_v1_destroy(wd->shortcuts_inhibitor);
        wd->shortcuts_inhibitor = NULL;
    }
    wl_display_flush(wayland_data.display);
    return true;
}

static bool wayland_SuspendScreenSaver(SDLop_VideoDevice *device)
{
    (void)device;
    if (!wayland_data.idle_inhibit_manager) {
        return SDL_Unsupported();
    }
    for (SDL_Window *w = sdlop.windows; w; w = w->next) {
        WaylandWindowData *wd = (WaylandWindowData *)w->driverdata;
        if (!wd) {
            continue;
        }
        if (sdlop.suspend_screensaver && !wd->idle_inhibitor) {
            wd->idle_inhibitor = zwp_idle_inhibit_manager_v1_create_inhibitor(wayland_data.idle_inhibit_manager, wd->surface);
        } else if (!sdlop.suspend_screensaver && wd->idle_inhibitor) {
            zwp_idle_inhibitor_v1_destroy(wd->idle_inhibitor);
            wd->idle_inhibitor = NULL;
        }
    }
    wl_display_flush(wayland_data.display);
    return true;
}

static bool wayland_FlashWindow(SDLop_VideoDevice *device, SDL_Window *window, SDL_FlashOperation operation)
{
    (void)device;
    /* SDL3: xdg-activation is the attention request on Wayland; there is
     * nothing to cancel */
    if (operation != SDL_FLASH_CANCEL) {
        wayland_request_activation(window);
    }
    return true;
}

static bool wayland_SyncWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    (void)window;
    if (wayland_data.display) {
        wl_display_roundtrip(wayland_data.display);
        wl_display_dispatch_pending(wayland_data.display);
    }
    return true;
}

/* ------------------------------------------------------------------ */
/* relative mouse mode via zwp_pointer_constraints + relative_pointer  */
/* ------------------------------------------------------------------ */

static void relative_pointer_motion(void *data, struct zwp_relative_pointer_v1 *rp,
                                    uint32_t utime_hi, uint32_t utime_lo,
                                    wl_fixed_t dx, wl_fixed_t dy,
                                    wl_fixed_t dx_unaccel, wl_fixed_t dy_unaccel)
{
    (void)data;
    (void)rp;
    (void)utime_hi;
    (void)utime_lo;
    (void)dx;
    (void)dy;
    /* accumulated and flushed on the wl_pointer frame; unaccelerated
     * deltas match SDL3's wayland behavior */
    wayland_data.rel_x_acc += (float)wl_fixed_to_double(dx_unaccel);
    wayland_data.rel_y_acc += (float)wl_fixed_to_double(dy_unaccel);
    if (!wayland_pointer_has_frames(&wayland_data)) {
        wayland_flush_pointer_frame(&wayland_data); /* no frame will follow */
    }
}

static const struct zwp_relative_pointer_v1_listener relative_pointer_listener = {
    relative_pointer_motion,
};

static void locked_pointer_locked(void *data, struct zwp_locked_pointer_v1 *lp)
{
    (void)data;
    (void)lp;
    wl_pointer_set_cursor(wayland_data.pointer, 0, NULL, 0, 0); /* hide */
}

static void locked_pointer_unlocked(void *data, struct zwp_locked_pointer_v1 *lp)
{
    (void)data;
    (void)lp;
    /* compositor released the lock (e.g. policy); relative motion stops.
     * The lock is re-armed on the next pointer enter while mode is on. */
    if (wayland_data.locked_pointer) {
        zwp_locked_pointer_v1_destroy(wayland_data.locked_pointer);
        wayland_data.locked_pointer = NULL;
    }
}

static const struct zwp_locked_pointer_v1_listener locked_pointer_listener = {
    locked_pointer_locked,
    locked_pointer_unlocked,
};

void wayland_release_pointer_lock(void)
{
    if (wayland_data.locked_pointer) {
        zwp_locked_pointer_v1_destroy(wayland_data.locked_pointer);
        wayland_data.locked_pointer = NULL;
    }
    if (wayland_data.relative_pointer) {
        zwp_relative_pointer_v1_destroy(wayland_data.relative_pointer);
        wayland_data.relative_pointer = NULL;
    }
    wayland_data.rel_x_acc = wayland_data.rel_y_acc = 0.0f;
}

bool wayland_arm_pointer_lock(SDL_Window *window)
{
    WaylandWindowData *wd = (WaylandWindowData *)window->driverdata;
    if (!wd) {
        return SDL_SetError("Invalid window");
    }
    if (!wayland_data.pointer) {
        return SDL_SetError("No wl_pointer (compositor seat has no pointer capability)");
    }
    if (!wayland_data.relative_manager || !wayland_data.pointer_constraints) {
        return SDL_SetError("Wayland compositor lacks pointer-constraints/relative-pointer support");
    }
    wayland_release_pointer_lock();
    if (wayland_data.confined_pointer) {
        /* one constraint per surface: the lock replaces the confinement
         * (SDLOP_UpdateWindowGrab re-confines once relative mode ends) */
        zwp_confined_pointer_v1_destroy(wayland_data.confined_pointer);
        wayland_data.confined_pointer = NULL;
        wayland_data.confine_window = NULL;
    }

    wayland_data.relative_pointer =
        zwp_relative_pointer_manager_v1_get_relative_pointer(wayland_data.relative_manager, wayland_data.pointer);
    zwp_relative_pointer_v1_add_listener(wayland_data.relative_pointer, &relative_pointer_listener, &wayland_data);

    wayland_data.locked_pointer = zwp_pointer_constraints_v1_lock_pointer(
        wayland_data.pointer_constraints, wd->surface, wayland_data.pointer, NULL,
        ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_PERSISTENT);
    zwp_locked_pointer_v1_add_listener(wayland_data.locked_pointer, &locked_pointer_listener, &wayland_data);
    wl_display_flush(wayland_data.display);
    wayland_data.relative_lock_window = window;
    return true;
}

static bool wayland_SetWindowRelativeMouseMode(SDLop_VideoDevice *device, SDL_Window *window, bool enabled)
{
    (void)device;
    if (enabled) {
        return wayland_arm_pointer_lock(window);
    }
    if (wayland_data.relative_lock_window == window) {
        wayland_release_pointer_lock();
        wayland_data.relative_lock_window = NULL;
        /* restore the visible cursor */
        if (wayland_data.pointer && wayland_data.pointer_focus == window) {
            wayland_apply_cursor(wayland_data.pointer_serial);
        }
    }
    return true;
}

static void wayland_PumpEvents(SDLop_VideoDevice *device, int timeout_ms)
{
    (void)device;
    struct wl_display *display = wayland_data.display;
    if (!display) {
        return;
    }

    while (wl_display_prepare_read(display) != 0) {
        wl_display_dispatch_pending(display);
    }
    wl_display_flush(display);

    struct pollfd pfd = { wl_display_get_fd(display), POLLIN, 0 };
    int ret = poll(&pfd, 1, timeout_ms < 0 ? 0 : timeout_ms);
    if (ret > 0 && (pfd.revents & POLLIN)) {
        wl_display_read_events(display);
    } else {
        wl_display_cancel_read(display);
    }
    wl_display_dispatch_pending(display);

    for (SDL_Window *w = sdlop.windows; w; w = w->next) {
        wayland_window_check_resize_stall(w);
    }
    SDLOP_KeyboardProcessRepeats();
}

static int wayland_GetEventFD(SDLop_VideoDevice *device)
{
    (void)device;
    return wayland_data.display ? wl_display_get_fd(wayland_data.display) : -1;
}

SDLop_VideoDevice SDLop_wayland_device = {
    "wayland",
    wayland_Init,
    wayland_Quit,
    wayland_CreateWindow,
    wayland_DestroyWindow,
    wayland_ShowWindow,
    wayland_HideWindow,
    wayland_SetWindowTitle,
    wayland_SetWindowSize,
    wayland_SetWindowPosition,
    wayland_MinimizeWindow,
    wayland_MaximizeWindow,
    wayland_RestoreWindow,
    wayland_SetWindowFullscreen,
    wayland_RaiseWindow,
    wayland_SetWindowClearColor,
    wayland_SetWindowRelativeMouseMode,
    wayland_PumpEvents,
    wayland_GetEventFD,

    /* software surface */
    wayland_CreateWindowFramebuffer,
    wayland_UpdateWindowFramebuffer,
    wayland_DestroyWindowFramebuffer,

    /* OpenGL (EGL, llvmpipe) - implemented in sdlop_wayland_gl.c */
    SDLOP_Wayland_GL_CreateContext,
    SDLOP_Wayland_GL_MakeCurrent,
    SDLOP_Wayland_GL_SwapBuffers,
    SDLOP_Wayland_GL_DeleteContext,
    SDLOP_Wayland_GL_GetProcAddressThunk,
    SDLOP_Wayland_GL_SetSwapInterval,
    SDLOP_Wayland_GL_GetSwapInterval,
    .GL_GetAttribute = NULL,

    /* Vulkan (lavapipe) - implemented in sdlop_wayland_vulkan.c */
    SDLOP_Wayland_Vulkan_CreateSurface,
    NULL, /* Vulkan_GetInstanceExtensions: default (VK_KHR_surface + VK_KHR_wayland_surface) */

    /* optional hooks */
    .Vulkan_GetPresentationSupport = SDLOP_Wayland_Vulkan_GetPresentationSupport,
    .supports_popups = true,
    .window_system_input = true,
    .EGL_GetDisplay = SDLOP_Wayland_EGL_GetDisplay,
    .EGL_GetConfig = SDLOP_Wayland_EGL_GetConfig,
    .EGL_GetWindowSurface = SDLOP_Wayland_EGL_GetWindowSurface,
    .SetWindowMinimumSize = wayland_UpdateSizeLimits,
    .SetWindowMaximumSize = wayland_UpdateSizeLimits,
    .SetWindowParent = wayland_SetWindowParent,
    .SetWindowModal = wayland_SetWindowModal,
    .WarpMouse = wayland_WarpMouse,
    .SetWindowHitTest = wayland_SetWindowHitTest,
    .ShowWindowSystemMenu = wayland_ShowWindowSystemMenu,
    .WarpMouseGlobal = wayland_WarpMouseGlobal,
    .SetWindowBordered = wayland_SetWindowBordered,
    .SetWindowResizable = wayland_SetWindowResizable,
    .SetWindowMouseGrab = wayland_SetWindowMouseGrab,
    .SetWindowKeyboardGrab = wayland_SetWindowKeyboardGrab,
    .SetWindowMouseRect = wayland_SetWindowMouseRect,
    .FlashWindow = wayland_FlashWindow,
    .SyncWindow = wayland_SyncWindow,
    .SuspendScreenSaver = wayland_SuspendScreenSaver,
    .CreateCursor = wayland_CreateCursor,
    .FreeCursor = wayland_FreeCursor,
    .ShowCursor = wayland_ShowCursor,
};
