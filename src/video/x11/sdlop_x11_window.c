/* SDLop - X11 windows, split from sdlop_x11.c (SDL3 layout: src/video/sdlop_x11/SDL_x11windows.c). Zlib license, see LICENSE. */

#include "sdlop_x11_internal.h"
#include "internal/scancode_evdev.h"
#include "internal/sdlop_xkb_dyn.h"
#include "../sdlop_xcursor.h"


/* ------------------------------------------------------------------ */
/* windows                                                             */
/* ------------------------------------------------------------------ */

 bool x11_CreateWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    X11WindowData *wd = (X11WindowData *)calloc(1, sizeof(*wd));
    if (!wd) {
        return SDL_OutOfMemory();
    }
    window->driverdata = wd;
    window->display_scale = sdlop_x11.content_scale;

    wd->xid = X11_xcb_generate_id(sdlop_x11.conn);
    wd->parent = sdlop_x11.root;
    uint32_t clear = ((uint32_t)window->clear_r << 16) | ((uint32_t)window->clear_g << 8) | window->clear_b;
    bool gpu = (window->flags & (SDL_WINDOW_OPENGL | SDL_WINDOW_VULKAN)) != 0;
    /* OpenGL windows take the X visual of the GLX framebuffer config that
     * matches the SDL_GL_* attributes, as in stock SDL3 (X11_GL_GetVisual):
     * the root visual is bound to one fixed config (typically RGBA8888 with
     * depth 24 / stencil 8), so keeping it would override the request. */
    wd->visual = sdlop_x11.visual;
    wd->depth = sdlop_x11.depth;
    const bool transparent = (window->flags & SDL_WINDOW_TRANSPARENT) && sdlop_x11.argb_visual;
    if (window->flags & SDL_WINDOW_OPENGL) {
        xcb_visualid_t gl_visual = SDLOP_X11_GL_ChooseWindowVisual(transparent);
        if (gl_visual && (SDLOP_X11_IsCompatibleVisual(gl_visual) ||
                          (transparent && SDLOP_X11_IsARGBVisual(gl_visual)))) {
            wd->visual = gl_visual;
        }
    }
    /* SDL_WINDOW_TRANSPARENT: an ARGB visual (software surfaces too, and
     * EGL, whose config follows the window's visual) */
    if (transparent && (wd->visual == sdlop_x11.visual || SDLOP_X11_IsARGBVisual(wd->visual))) {
        if (wd->visual == sdlop_x11.visual) {
            wd->visual = sdlop_x11.argb_visual;
        }
        wd->depth = 32;
    }
    /* a visual other than the parent's needs its own colormap (BadMatch) */
    if (wd->visual != sdlop_x11.visual) {
        wd->colormap = X11_xcb_generate_id(sdlop_x11.conn);
        X11_xcb_create_colormap(sdlop_x11.conn, XCB_COLORMAP_ALLOC_NONE, wd->colormap, sdlop_x11.root, wd->visual);
    }
    /* GPU windows get no background so resizes don't flash */
    uint32_t mask = (gpu ? XCB_CW_BACK_PIXMAP : XCB_CW_BACK_PIXEL) | XCB_CW_BORDER_PIXEL |
                    XCB_CW_BIT_GRAVITY | XCB_CW_EVENT_MASK | (wd->colormap ? XCB_CW_COLORMAP : 0);
    uint32_t values[5] = {
        gpu ? XCB_BACK_PIXMAP_NONE : (wd->depth == 32 ? 0 : clear),
        0,
        XCB_GRAVITY_NORTH_WEST,
        XCB_EVENT_MASK_EXPOSURE | XCB_EVENT_MASK_STRUCTURE_NOTIFY | XCB_EVENT_MASK_KEY_PRESS |
            XCB_EVENT_MASK_KEY_RELEASE | XCB_EVENT_MASK_BUTTON_PRESS | XCB_EVENT_MASK_BUTTON_RELEASE |
            XCB_EVENT_MASK_ENTER_WINDOW | XCB_EVENT_MASK_LEAVE_WINDOW | XCB_EVENT_MASK_POINTER_MOTION |
            XCB_EVENT_MASK_FOCUS_CHANGE | XCB_EVENT_MASK_PROPERTY_CHANGE,
        wd->colormap, /* value order follows the mask bits: COLORMAP is last */
    };
    xcb_generic_error_t *err = X11_xcb_request_check(
        sdlop_x11.conn, X11_xcb_create_window_checked(sdlop_x11.conn, wd->depth, wd->xid, sdlop_x11.root,
                                                (int16_t)window->x, (int16_t)window->y, (uint16_t)window->w,
                                                (uint16_t)window->h, 0, XCB_WINDOW_CLASS_INPUT_OUTPUT,
                                                wd->visual, mask, values));
    if (err) {
        int code = err->error_code;
        free(err);
        if (wd->colormap) {
            X11_xcb_free_colormap(sdlop_x11.conn, wd->colormap);
        }
        free(wd);
        window->driverdata = NULL;
        return SDL_SetError("xcb_create_window failed (X error %d)", code);
    }

    /* ICCCM / EWMH bookkeeping (swa: WM_PROTOCOLS + _NET_WM_PID) */
    xcb_atom_t protocols[3] = { sdlop_x11.atom.WM_DELETE_WINDOW, sdlop_x11.atom._NET_WM_PING, XCB_NONE };
    uint32_t nprotocols = 2;
    /* resize sync (opt-in as in stock; Vulkan presents bypass SDL) */
    if (sdlop_x11.has_sync && !(window->flags & SDL_WINDOW_VULKAN) &&
        SDL_GetHintBoolean(SDL_HINT_VIDEO_X11_ENABLE_XSYNC_EXT, false)) {
        xcb_sync_int64_t zero = { 0, 0 };
        wd->sync_counter = X11_xcb_generate_id(sdlop_x11.conn);
        X11_xcb_sync_create_counter(sdlop_x11.conn, wd->sync_counter, zero);
        x11_set_property(wd->xid, sdlop_x11.atom._NET_WM_SYNC_REQUEST_COUNTER, XCB_ATOM_CARDINAL, 32, 1, &wd->sync_counter);
        protocols[nprotocols++] = sdlop_x11.atom._NET_WM_SYNC_REQUEST;
    }
    x11_set_property(wd->xid, sdlop_x11.atom.WM_PROTOCOLS, XCB_ATOM_ATOM, 32, nprotocols, protocols);
    uint32_t pid = (uint32_t)getpid();
    x11_set_property(wd->xid, sdlop_x11.atom._NET_WM_PID, XCB_ATOM_CARDINAL, 32, 1, &pid);
    char host[256];
    if (gethostname(host, sizeof(host)) == 0) {
        host[sizeof(host) - 1] = '\0';
        x11_set_property(wd->xid, sdlop_x11.atom.WM_CLIENT_MACHINE, XCB_ATOM_STRING, 8, (uint32_t)strlen(host), host);
    }
    /* WM_CLASS = instance\0class\0 (SDL3: exe name, app id) */
    const char *app = SDLOP_GetAppID();
    const char *inst = SDLOP_GetExeName();
    if (!inst) {
        inst = app;
    }
    char wm_class[256];
    int cl = snprintf(wm_class, sizeof(wm_class) - 1, "%s%c%s", inst, '\0', app);
    if (cl > 0 && cl < (int)sizeof(wm_class) - 1) {
        x11_set_property(wd->xid, XCB_ATOM_WM_CLASS, XCB_ATOM_STRING, 8, (uint32_t)cl + 1, wm_class);
    }
    x11_set_wm_hints(window);
    xcb_atom_t type = sdlop_x11.atom._NET_WM_WINDOW_TYPE_NORMAL;
    if (window->flags & SDL_WINDOW_TOOLTIP) {
        type = sdlop_x11.atom._NET_WM_WINDOW_TYPE_TOOLTIP;
    } else if (window->flags & SDL_WINDOW_POPUP_MENU) {
        type = sdlop_x11.atom._NET_WM_WINDOW_TYPE_POPUP_MENU;
    } else if (window->flags & SDL_WINDOW_UTILITY) {
        type = sdlop_x11.atom._NET_WM_WINDOW_TYPE_UTILITY;
    } else if (window->flags & SDL_WINDOW_MODAL) {
        type = sdlop_x11.atom._NET_WM_WINDOW_TYPE_DIALOG;
    }
    x11_set_property(wd->xid, sdlop_x11.atom._NET_WM_WINDOW_TYPE, XCB_ATOM_ATOM, 32, 1, &type);
    if ((window->flags & SDL_WINDOW_TOOLTIP) && sdlop_x11.has_shape) {
        /* tooltips do not receive input (stock): empty input shape */
        X11_xcb_shape_rectangles(sdlop_x11.conn, XCB_SHAPE_SO_SET, XCB_SHAPE_SK_INPUT, XCB_CLIP_ORDERING_UNSORTED, wd->xid,
                                 0, 0, 0, NULL);
    }
    if (SDLOP_WINDOW_IS_POPUP(window)) {
        /* SDL3 X11: popups bypass the WM so they land exactly at the
         * requested offset and never steal the focus */
        uint32_t on = 1;
        X11_xcb_change_window_attributes(sdlop_x11.conn, wd->xid, XCB_CW_OVERRIDE_REDIRECT, &on);
    }
    if (window->parent && x11_wdata(window->parent)) {
        x11_set_property(wd->xid, XCB_ATOM_WM_TRANSIENT_FOR, XCB_ATOM_WINDOW, 32, 1, &x11_wdata(window->parent)->xid);
    }
    if (sdlop_x11.current_cursor) {
        X11_xcb_change_window_attributes(sdlop_x11.conn, wd->xid, XCB_CW_CURSOR, &sdlop_x11.current_cursor);
    }
    /* SDL3 window properties (no Xlib Display here: xcb connection only) */
    if (!window->props) {
        window->props = SDL_CreateProperties();
    }
    SDL_SetNumberProperty(window->props, SDL_PROP_WINDOW_X11_SCREEN_NUMBER, sdlop_x11.screen_num);
    SDL_SetNumberProperty(window->props, SDL_PROP_WINDOW_X11_WINDOW_NUMBER, (Sint64)wd->xid);
    x11_set_size_hints(window, x11_size_locked(window), false);
    x11_set_title(window);
    if (window->flags & SDL_WINDOW_BORDERLESS) {
        x11_set_motif_decorations(window, false);
    }
    x11_write_initial_net_wm_state(window);

    wd->gc = X11_xcb_generate_id(sdlop_x11.conn);
    uint32_t gcv = 0;
    X11_xcb_create_gc(sdlop_x11.conn, wd->gc, wd->xid, XCB_GC_GRAPHICS_EXPOSURES, &gcv);
    x11_select_touch(wd->xid);
    if (sdlop_x11.has_xi2) {
        SDLOP_X11_Pen_WindowCreated(wd->xid);
    }

    wd->cfg_x = window->x;
    wd->cfg_y = window->y;
    wd->cfg_w = window->w;
    wd->cfg_h = window->h;
    x11_flush();
    return true;
}

/* run the event loop until pred() holds or timeout_ms passes */
void SDLOP_X11_PumpUntil(bool (*pred)(void *), void *userdata, int timeout_ms)
{
    Uint64 deadline = SDLOP_MonotonicNS() + (Uint64)timeout_ms * 1000000ull;
    x11_flush();
    while (!pred(userdata) && !sdlop_x11.dead) {
        Uint64 now = SDLOP_MonotonicNS();
        if (now >= deadline) {
            break;
        }
        xcb_generic_event_t *ev = sdlop_x11.peeked;
        sdlop_x11.peeked = NULL;
        if (!ev) {
            ev = X11_xcb_poll_for_event(sdlop_x11.conn);
        }
        if (ev) {
            x11_dispatch(ev);
            free(ev);
            continue;
        }
        if (X11_xcb_connection_has_error(sdlop_x11.conn)) {
            break;
        }
        struct pollfd pfd = { X11_xcb_get_file_descriptor(sdlop_x11.conn), POLLIN, 0 };
        int ms = (int)((deadline - now) / 1000000ull) + 1;
        poll(&pfd, 1, ms);
    }
}

typedef struct WindowPred
{
    SDL_Window *window;
    bool (*pred)(SDL_Window *);
} WindowPred;

static bool window_pred(void *userdata)
{
    WindowPred *wp = (WindowPred *)userdata;
    return wp->pred(wp->window);
}

static void pump_until(SDL_Window *window, bool (*pred)(SDL_Window *), int timeout_ms)
{
    WindowPred wp = { window, pred };
    SDLOP_X11_PumpUntil(window_pred, &wp, timeout_ms);
}

static bool is_mapped(SDL_Window *window)
{
    X11WindowData *wd = x11_wdata(window);
    return !wd || wd->mapped;
}

static bool is_unmapped(SDL_Window *window)
{
    X11WindowData *wd = x11_wdata(window);
    return !wd || !wd->mapped;
}

static void legacy_set_fullscreen(SDL_Window *window, bool on);
static void legacy_set_maximized(SDL_Window *window, bool on);

 void x11_ShowWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    X11WindowData *wd = x11_wdata(window);
    if (!wd) {
        return;
    }
    x11_set_size_hints(window, x11_size_locked(window), true);
    x11_write_initial_net_wm_state(window);
    X11_xcb_map_window(sdlop_x11.conn, wd->xid);
    /* SDL3 waits for MapNotify so focus/grab requests that follow work */
    pump_until(window, is_mapped, 1000);
    if (!x11_wm_running()) {
        if ((window->flags & SDL_WINDOW_MAXIMIZED) && !wd->legacy_maximized) {
            legacy_set_maximized(window, true);
        }
        if ((window->flags & SDL_WINDOW_FULLSCREEN) && !wd->legacy_fullscreen) {
            legacy_set_fullscreen(window, true);
        }
    }
    if (!SDLOP_WINDOW_IS_POPUP(window) && !(window->flags & SDL_WINDOW_NOT_FOCUSABLE)) {
        x11_activate_window(window);
    }
    if (window->surface && wd->pixels) {
        x11_fb_present(window, NULL, 0);
    }
    x11_flush();
}

 void x11_HideWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    X11WindowData *wd = x11_wdata(window);
    if (!wd) {
        return;
    }
    if (sdlop_x11.relative_window == window && sdlop_x11.pointer_grabbed) {
        X11_xcb_ungrab_pointer(sdlop_x11.conn, XCB_CURRENT_TIME);
        sdlop_x11.pointer_grabbed = false;
        wd->want_grab = true;
    }
    X11_xcb_unmap_window(sdlop_x11.conn, wd->xid);
    /* ICCCM 4.1.4: withdraw with a synthetic UnmapNotify to the root, so
     * the WM also forgets iconified windows */
    X11Event32 ev;
    memset(&ev, 0, sizeof(ev));
    ev.unmap.response_type = XCB_UNMAP_NOTIFY;
    ev.unmap.event = sdlop_x11.root;
    ev.unmap.window = wd->xid;
    x11_send_to_root(&ev);
    if (wd->mapped) {
        pump_until(window, is_unmapped, 1000);
    }
    x11_flush();
}

 void x11_DestroyWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    X11WindowData *wd = x11_wdata(window);
    if (!wd) {
        return;
    }
    SDLOP_X11_DnD_WindowDestroyed(window);
    SDLOP_X11_XIM_WindowDestroyed(window);
    if (sdlop_x11.barrier_window == window) {
        x11_destroy_barriers(); /* they are tied to the window anyway */
    }
    if (sdlop_x11.relative_window == window) {
        if (sdlop_x11.pointer_grabbed) {
            X11_xcb_ungrab_pointer(sdlop_x11.conn, XCB_CURRENT_TIME);
            sdlop_x11.pointer_grabbed = false;
        }
        if (sdlop_x11.has_xi2 && !sdlop_x11.warp_relative) {
            x11_select_raw_motion(false);
        }
        sdlop_x11.relative_window = NULL;
    }
    if (sdlop_x11.pointer_focus == window) {
        sdlop_x11.pointer_focus = NULL;
    }
    if (sdlop_x11.confine_window == window || sdlop_x11.capture_window == window) {
        X11_xcb_ungrab_pointer(sdlop_x11.conn, XCB_CURRENT_TIME);
        sdlop_x11.confine_window = sdlop_x11.capture_window = NULL;
    }
    if (sdlop_x11.keyboard_grab_window == window) {
        X11_xcb_ungrab_keyboard(sdlop_x11.conn, XCB_CURRENT_TIME);
        sdlop_x11.keyboard_grab_window = NULL;
    }
    x11_cancel_touches(window);
    if (sdlop.mouse_focus == window) {
        sdlop.mouse_focus = NULL;
    }
    if (sdlop.keyboard_focus == window) {
        sdlop.keyboard_focus = NULL;
    }
    SDLOP_X11_GL_WindowDestroyed(window);
    if (window->surface) {
        SDL_DestroySurface(window->surface);
        window->surface = NULL;
    }
    x11_fb_free(wd);
    X11_xcb_free_gc(sdlop_x11.conn, wd->gc);
    if (wd->sync_counter) {
        X11_xcb_sync_destroy_counter(sdlop_x11.conn, wd->sync_counter);
    }
    X11_xcb_destroy_window(sdlop_x11.conn, wd->xid);
    if (wd->colormap) {
        X11_xcb_free_colormap(sdlop_x11.conn, wd->colormap);
    }
    x11_flush();
    free(wd);
    window->driverdata = NULL;
}

 bool x11_SetWindowTitle(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    if (x11_wdata(window)) {
        x11_set_title(window);
        x11_flush();
    }
    return true;
}

 bool x11_SetWindowSize(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    X11WindowData *wd = x11_wdata(window);
    if (!wd) {
        return SDL_SetError("Invalid window");
    }
    x11_set_size_hints(window, x11_size_locked(window), false);
    uint32_t v[2] = { (uint32_t)window->w, (uint32_t)window->h };
    X11_xcb_configure_window(sdlop_x11.conn, wd->xid, XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT, v);
    x11_flush();
    /* RESIZED follows from the ConfigureNotify (the WM may adjust) */
    return true;
}

 bool x11_SetWindowPosition(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    X11WindowData *wd = x11_wdata(window);
    if (!wd) {
        return SDL_SetError("Invalid window");
    }
    x11_set_size_hints(window, x11_size_locked(window), true);
    int32_t v[2] = { window->x, window->y };
    X11_xcb_configure_window(sdlop_x11.conn, wd->xid, XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y, v);
    x11_flush();
    return true;
}

static void move_resize(SDL_Window *window, const SDL_Rect *r, bool raise)
{
    X11WindowData *wd = x11_wdata(window);
    uint32_t v[5] = { (uint32_t)r->x, (uint32_t)r->y, (uint32_t)r->w, (uint32_t)r->h, XCB_STACK_MODE_ABOVE };
    uint16_t mask = XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y | XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT;
    if (raise) {
        mask |= XCB_CONFIG_WINDOW_STACK_MODE;
    }
    X11_xcb_configure_window(sdlop_x11.conn, wd->xid, mask, v);
}

static SDL_Rect current_rect(SDL_Window *window)
{
    X11WindowData *wd = x11_wdata(window);
    SDL_Rect r = { wd->cfg_x, wd->cfg_y, wd->cfg_w, wd->cfg_h };
    return r;
}

static bool display_rect(SDL_DisplayID id, SDL_Rect *out)
{
    if (id && SDLOP_GetDisplayBoundsById(id, out)) {
        return true;
    }
    return SDLOP_GetDisplayBoundsById(SDL_GetPrimaryDisplay(), out);
}

static SDL_DisplayID fullscreen_target(SDL_Window *window)
{
    if (window->has_fullscreen_mode && window->fullscreen_mode.displayID) {
        return window->fullscreen_mode.displayID;
    }
    SDL_Rect r = current_rect(window);
    SDL_DisplayID id = SDL_GetDisplayForRect(&r);
    return id ? id : SDL_GetPrimaryDisplay();
}

/* SDL3 X11_SetWindowFullscreenLegacy: no WM, so do the WM's job */
static void legacy_set_fullscreen(SDL_Window *window, bool on)
{
    X11WindowData *wd = x11_wdata(window);
    if (on) {
        SDL_Rect target;
        if (!display_rect(fullscreen_target(window), &target)) {
            return;
        }
        if (!wd->legacy_fullscreen && !wd->legacy_maximized) {
            wd->saved_rect = current_rect(window);
        }
        wd->legacy_fullscreen = true;
        x11_set_size_hints(window, false, true);
        move_resize(window, &target, true);
        x11_report_fullscreen(window, true);
    } else {
        if (!wd->legacy_fullscreen) {
            return;
        }
        wd->legacy_fullscreen = false;
        if (wd->legacy_maximized) {
            SDL_Rect target;
            if (display_rect(fullscreen_target(window), &target)) {
                move_resize(window, &target, false);
            }
        } else {
            window->w = wd->saved_rect.w;
            window->h = wd->saved_rect.h;
            x11_set_size_hints(window, x11_size_locked(window), true);
            move_resize(window, &wd->saved_rect, false);
        }
        x11_report_fullscreen(window, false);
    }
    x11_flush();
}

 void x11_MinimizeWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    X11WindowData *wd = x11_wdata(window);
    if (!wd) {
        return;
    }
    /* ICCCM 4.1.4: XIconifyWindow == WM_CHANGE_STATE(IconicState) */
    x11_send_client_message(wd->xid, sdlop_x11.atom.WM_CHANGE_STATE, X11_STATE_ICONIC, 0, 0, 0, 0);
    x11_flush();
    /* flagged right away like the Wayland driver; the WM confirms via
     * _NET_WM_STATE_HIDDEN / WM_STATE (deduplicated) */
    x11_report_minimized(window, true);
}

/* no WM: fill the display like a WM would (SDL3 has no such emulation;
 * without it SDL_MaximizeWindow would be a silent no-op on bare X) */
static void legacy_set_maximized(SDL_Window *window, bool on)
{
    X11WindowData *wd = x11_wdata(window);
    if (on == wd->legacy_maximized) {
        return;
    }
    if (on) {
        SDL_Rect target;
        if (!display_rect(fullscreen_target(window), &target)) {
            return;
        }
        if (!wd->legacy_fullscreen) {
            wd->saved_rect = current_rect(window);
            wd->legacy_maximized = true;
            x11_set_size_hints(window, false, true);
            move_resize(window, &target, false);
        }
        wd->legacy_maximized = true;
    } else {
        wd->legacy_maximized = false;
        if (!wd->legacy_fullscreen) {
            window->w = wd->saved_rect.w;
            window->h = wd->saved_rect.h;
            x11_set_size_hints(window, x11_size_locked(window), true);
            move_resize(window, &wd->saved_rect, false);
        }
    }
    x11_report_maximized(window, on);
    x11_flush();
}

 void x11_MaximizeWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    X11WindowData *wd = x11_wdata(window);
    if (!wd) {
        return;
    }
    if (!wd->mapped) {
        /* applied when the window is shown */
        window->flags |= SDL_WINDOW_MAXIMIZED;
        x11_write_initial_net_wm_state(window);
    } else if (!wd->legacy_maximized && x11_wm_supports(sdlop_x11.atom._NET_WM_STATE_MAXIMIZED_VERT)) {
        /* flags follow the WM's _NET_WM_STATE update */
        x11_request_net_wm_state(window, true, sdlop_x11.atom._NET_WM_STATE_MAXIMIZED_VERT,
                             sdlop_x11.atom._NET_WM_STATE_MAXIMIZED_HORZ);
    } else {
        legacy_set_maximized(window, true);
    }
    x11_flush();
}

 void x11_RestoreWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    X11WindowData *wd = x11_wdata(window);
    if (!wd) {
        return;
    }
    if (window->flags & SDL_WINDOW_MINIMIZED) {
        /* ICCCM: mapping an iconic window de-iconifies it */
        if (!(window->flags & SDL_WINDOW_HIDDEN)) {
            X11_xcb_map_window(sdlop_x11.conn, wd->xid);
            x11_activate_window(window);
        }
        x11_report_minimized(window, false);
        x11_flush();
        return;
    }
    if (wd->legacy_maximized) {
        legacy_set_maximized(window, false);
    } else if (!wd->mapped) {
        window->flags &= ~SDL_WINDOW_MAXIMIZED;
        x11_write_initial_net_wm_state(window);
    } else if (wd->rep_maximized || (window->flags & SDL_WINDOW_MAXIMIZED)) {
        x11_request_net_wm_state(window, false, sdlop_x11.atom._NET_WM_STATE_MAXIMIZED_VERT,
                             sdlop_x11.atom._NET_WM_STATE_MAXIMIZED_HORZ);
    }
    x11_flush();
}

 bool x11_SetWindowFullscreen(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    X11WindowData *wd = x11_wdata(window);
    if (!wd) {
        return SDL_SetError("Invalid window");
    }
    bool on = (window->flags & SDL_WINDOW_FULLSCREEN) != 0;
    if (!wd->mapped) {
        /* applied at map time (property for the WM, legacy otherwise) */
        x11_write_initial_net_wm_state(window);
        if (!on && wd->legacy_fullscreen) {
            legacy_set_fullscreen(window, false);
        }
        x11_flush();
        return true;
    }
    if (wd->legacy_fullscreen || !x11_wm_supports(sdlop_x11.atom._NET_WM_STATE_FULLSCREEN)) {
        legacy_set_fullscreen(window, on);
        return true;
    }
    /* Compiz & co refuse to fullscreen fixed-size windows (SDL3 note):
     * lift the min/max lock while fullscreen */
    x11_set_size_hints(window, x11_size_locked(window), false);
    if (on) {
        /* the WM fullscreens on the monitor the window is on: move first */
        SDL_Rect target, cur = current_rect(window);
        SDL_DisplayID want = fullscreen_target(window);
        if (display_rect(want, &target) && SDL_GetDisplayForRect(&cur) != want) {
            int32_t v[2] = { target.x, target.y };
            X11_xcb_configure_window(sdlop_x11.conn, wd->xid, XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y, v);
        }
    }
    x11_request_net_wm_state(window, on, sdlop_x11.atom._NET_WM_STATE_FULLSCREEN, XCB_NONE);
    x11_flush();
    return true;
}

 void x11_RaiseWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    X11WindowData *wd = x11_wdata(window);
    if (!wd) {
        return;
    }
    uint32_t v = XCB_STACK_MODE_ABOVE;
    X11_xcb_configure_window(sdlop_x11.conn, wd->xid, XCB_CONFIG_WINDOW_STACK_MODE, &v);
    x11_activate_window(window);
    x11_flush();
}

 void x11_SetWindowClearColor(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    X11WindowData *wd = x11_wdata(window);
    if (!wd) {
        return;
    }
    uint32_t color = ((uint32_t)window->clear_r << 16) | ((uint32_t)window->clear_g << 8) | window->clear_b;
    wd->clear_explicit = true;
    if (wd->depth == 32) {
        color |= 0xff000000u; /* ARGB visual: an explicit clear colour is opaque */
    }
    if (!(window->flags & (SDL_WINDOW_OPENGL | SDL_WINDOW_VULKAN))) {
        X11_xcb_change_window_attributes(sdlop_x11.conn, wd->xid, XCB_CW_BACK_PIXEL, &color);
    }
    if (wd->pixels) {
        x11_fb_fill_clear(window);
        x11_fb_present(window, NULL, 0);
    } else if (!wd->gl_active) {
        X11_xcb_clear_area(sdlop_x11.conn, 0, wd->xid, 0, 0, 0, 0);
    }
    x11_flush();
}

 bool x11_SetWindowRelativeMouseMode(SDLop_VideoDevice *device, SDL_Window *window, bool enabled)
{
    (void)device;
    X11WindowData *wd = x11_wdata(window);
    if (!wd) {
        return SDL_SetError("Invalid window");
    }
    if (enabled) {
        if (sdlop_x11.relative_window && sdlop_x11.relative_window != window) {
            x11_SetWindowRelativeMouseMode(device, sdlop_x11.relative_window, false);
        }
        sdlop_x11.relative_window = window;
        sdlop_x11.warp_relative = !sdlop_x11.has_xi2 || SDLOP_HintFlag("SDLOP_X11_RELATIVE_WARP", false);
        if (!sdlop_x11.warp_relative) {
            x11_select_raw_motion(true);
        }
        X11_xcb_change_window_attributes(sdlop_x11.conn, wd->xid, XCB_CW_CURSOR, &sdlop_x11.blank_cursor);
        sdlop_x11.confine_window = sdlop_x11.capture_window = NULL; /* replaced by this grab */
        x11_grab_pointer(window); /* retried on focus/click if the WM holds a grab */
        if (sdlop_x11.warp_relative) {
            x11_warp_to_center(window);
        }
        x11_flush();
        return true;
    }
    if (sdlop_x11.relative_window != window) {
        return true;
    }
    if (sdlop_x11.pointer_grabbed) {
        X11_xcb_ungrab_pointer(sdlop_x11.conn, XCB_CURRENT_TIME);
        sdlop_x11.pointer_grabbed = false;
    }
    if (!sdlop_x11.warp_relative) {
        x11_select_raw_motion(false);
    }
    wd->want_grab = false;
    sdlop_x11.relative_window = NULL;
    sdlop_x11.warp_relative = false;
    uint32_t cur = sdlop_x11.current_cursor == sdlop_x11.blank_cursor ? XCB_CURSOR_NONE : sdlop_x11.current_cursor;
    X11_xcb_change_window_attributes(sdlop_x11.conn, wd->xid, XCB_CW_CURSOR, &cur);
    /* SDL3: put the visible cursor back where the app thinks it is */
    if (sdlop.mouse_has_position && wd->mapped) {
        X11_xcb_warp_pointer(sdlop_x11.conn, XCB_WINDOW_NONE, wd->xid, 0, 0, 0, 0, (int16_t)sdlop.mouse_x,
                             (int16_t)sdlop.mouse_y);
    }
    x11_flush();
    return true;
}

/* ------------------------------------------------------------------ */
/* SDL 3.4 window management                                           */
/* ------------------------------------------------------------------ */

 void x11_UpdateSizeHints(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    if (!x11_wdata(window)) {
        return;
    }
    x11_set_size_hints(window, x11_size_locked(window), false);
    x11_flush();
}

 void x11_SetWindowResizable(SDLop_VideoDevice *device, SDL_Window *window, bool resizable)
{
    (void)resizable; /* window->flags already updated */
    x11_UpdateSizeHints(device, window);
}

 bool x11_GetWindowBordersSize(SDLop_VideoDevice *device, SDL_Window *window, int *top, int *left, int *bottom, int *right)
{
    (void)device;
    X11WindowData *wd = x11_wdata(window);
    uint32_t *ext = NULL;
    /* _NET_FRAME_EXTENTS: left, right, top, bottom */
    if (x11_get_property32(wd->xid, sdlop_x11.atom._NET_FRAME_EXTENTS, XCB_ATOM_CARDINAL, 4, &ext) == 4) {
        *left = (int)ext[0];
        *right = (int)ext[1];
        *top = (int)ext[2];
        *bottom = (int)ext[3];
    }
    free(ext);
    return true;
}

 bool x11_SetWindowOpacity(SDLop_VideoDevice *device, SDL_Window *window, float opacity)
{
    (void)device;
    X11WindowData *wd = x11_wdata(window);
    if (opacity >= 1.0f) {
        X11_xcb_delete_property(sdlop_x11.conn, wd->xid, sdlop_x11.atom._NET_WM_WINDOW_OPACITY);
    } else {
        uint32_t alpha = (uint32_t)((double)opacity * 0xFFFFFFFFu);
        x11_set_property(wd->xid, sdlop_x11.atom._NET_WM_WINDOW_OPACITY, XCB_ATOM_CARDINAL, 32, 1, &alpha);
    }
    x11_flush();
    return true;
}

 bool x11_SetWindowParent(SDLop_VideoDevice *device, SDL_Window *window, SDL_Window *parent)
{
    (void)device;
    X11WindowData *wd = x11_wdata(window);
    X11WindowData *pd = x11_wdata(parent);
    if (pd) {
        x11_set_property(wd->xid, XCB_ATOM_WM_TRANSIENT_FOR, XCB_ATOM_WINDOW, 32, 1, &pd->xid);
    } else {
        X11_xcb_delete_property(sdlop_x11.conn, wd->xid, XCB_ATOM_WM_TRANSIENT_FOR);
    }
    x11_flush();
    return true;
}

 bool x11_SetWindowModal(SDLop_VideoDevice *device, SDL_Window *window, bool modal)
{
    (void)device;
    X11WindowData *wd = x11_wdata(window);
    if (!wd) {
        return true;
    }
    X11WindowData *pd = modal ? x11_wdata(window->parent) : NULL;
    if (pd) {
        x11_set_property(wd->xid, XCB_ATOM_WM_TRANSIENT_FOR, XCB_ATOM_WINDOW, 32, 1, &pd->xid);
    }
    x11_request_net_wm_state(window, modal, sdlop_x11.atom._NET_WM_STATE_MODAL, 0);
    x11_flush();
    return true;
}

 void x11_SetWindowBordered(SDLop_VideoDevice *device, SDL_Window *window, bool bordered)
{
    (void)device;
    x11_set_motif_decorations(window, bordered);
    x11_flush();
}

 void x11_SetWindowAlwaysOnTop(SDLop_VideoDevice *device, SDL_Window *window, bool on_top)
{
    (void)device;
    x11_request_net_wm_state(window, on_top, sdlop_x11.atom._NET_WM_STATE_ABOVE, 0);
    x11_flush();
}

 bool x11_SetWindowIcon(SDLop_VideoDevice *device, SDL_Window *window, SDL_Surface *icon)
{
    (void)device;
    X11WindowData *wd = x11_wdata(window);
    /* _NET_WM_ICON: width, height, then non-premultiplied ARGB rows */
    const size_t count = 2 + (size_t)icon->w * (size_t)icon->h;
    if (count * 4 + 64 > sdlop_x11.max_request_bytes) {
        return SDL_SetError("Icon too large for the X server request size");
    }
    uint32_t *data = (uint32_t *)malloc(count * 4);
    if (!data) {
        return SDL_OutOfMemory();
    }
    data[0] = (uint32_t)icon->w;
    data[1] = (uint32_t)icon->h;
    for (int y = 0; y < icon->h; ++y) {
        memcpy(&data[2 + (size_t)y * (size_t)icon->w], (const Uint8 *)icon->pixels + (size_t)y * (size_t)icon->pitch,
               (size_t)icon->w * 4);
    }
    x11_set_property(wd->xid, sdlop_x11.atom._NET_WM_ICON, XCB_ATOM_CARDINAL, 32, (uint32_t)count, data);
    free(data);
    x11_flush();
    return true;
}

 bool x11_confine_pointer(SDL_Window *window)
{
    X11WindowData *wd = x11_wdata(window);
    if (!wd->mapped) {
        return false;
    }
    xcb_grab_pointer_reply_t *r = X11_xcb_grab_pointer_reply(
        sdlop_x11.conn,
        X11_xcb_grab_pointer(sdlop_x11.conn, 1, wd->xid,
                             XCB_EVENT_MASK_BUTTON_PRESS | XCB_EVENT_MASK_BUTTON_RELEASE |
                                 XCB_EVENT_MASK_POINTER_MOTION | XCB_EVENT_MASK_ENTER_WINDOW |
                                 XCB_EVENT_MASK_LEAVE_WINDOW,
                             XCB_GRAB_MODE_ASYNC, XCB_GRAB_MODE_ASYNC, wd->xid, XCB_CURSOR_NONE, XCB_CURRENT_TIME),
        NULL);
    bool ok = r && r->status == XCB_GRAB_STATUS_SUCCESS;
    free(r);
    if (ok) {
        sdlop_x11.confine_window = window;
        sdlop_x11.capture_window = NULL;
    }
    return ok;
}

 bool x11_SetWindowMouseGrab(SDLop_VideoDevice *device, SDL_Window *window, bool grabbed)
{
    (void)device;
    X11WindowData *wd = x11_wdata(window);
    if (!wd) {
        return true;
    }
    wd->mouse_grab = grabbed && (window->flags & SDL_WINDOW_MOUSE_GRABBED);
    if (sdlop_x11.relative_window == window) {
        return true; /* the relative-mode grab already confines */
    }
    if (wd->mouse_grab) {
        if (sdlop_x11.confine_window != window) {
            /* SDL3 retries for a moment: the WM may still hold its grab
             * right after mapping/focusing */
            for (int attempt = 0; attempt < 10 && !x11_confine_pointer(window); ++attempt) {
                SDL_Delay(10);
            }
        }
    } else if (sdlop_x11.confine_window == window) {
        X11_xcb_ungrab_pointer(sdlop_x11.conn, XCB_CURRENT_TIME);
        sdlop_x11.confine_window = NULL;
    }
    x11_flush();
    return true;
}

 bool x11_grab_keyboard(SDL_Window *window)
{
    X11WindowData *wd = x11_wdata(window);
    if (!wd->mapped) {
        return false;
    }
    xcb_grab_keyboard_reply_t *r = X11_xcb_grab_keyboard_reply(
        sdlop_x11.conn,
        X11_xcb_grab_keyboard(sdlop_x11.conn, 1, wd->xid, XCB_CURRENT_TIME, XCB_GRAB_MODE_ASYNC, XCB_GRAB_MODE_ASYNC),
        NULL);
    bool ok = r && r->status == XCB_GRAB_STATUS_SUCCESS;
    free(r);
    if (ok) {
        sdlop_x11.keyboard_grab_window = window;
    }
    return ok;
}

 bool x11_SetWindowKeyboardGrab(SDLop_VideoDevice *device, SDL_Window *window, bool grabbed)
{
    (void)device;
    X11WindowData *wd = x11_wdata(window);
    if (!wd) {
        return true;
    }
    wd->keyboard_grab = grabbed;
    if (grabbed) {
        if (sdlop_x11.keyboard_grab_window != window) {
            x11_grab_keyboard(window);
        }
    } else if (sdlop_x11.keyboard_grab_window == window) {
        X11_xcb_ungrab_keyboard(sdlop_x11.conn, XCB_CURRENT_TIME);
        sdlop_x11.keyboard_grab_window = NULL;
    }
    x11_flush();
    return true;
}

 void x11_destroy_barriers(void)
{
    for (int i = 0; i < 4; i++) {
        if (sdlop_x11.barriers[i]) {
            X11_xcb_xfixes_delete_pointer_barrier(sdlop_x11.conn, sdlop_x11.barriers[i]);
            sdlop_x11.barriers[i] = 0;
        }
    }
    sdlop_x11.barrier_window = NULL;
    memset(&sdlop_x11.barrier_rect, 0, sizeof(sdlop_x11.barrier_rect));
}

/* stock X11_ConfineCursorWithFlags, kept in step with focus, mapping,
 * geometry and capture: four barriers along the mouse rect's edges, each
 * spanning all displays so the pointer can't slip out at a corner. Called
 * after every event batch and on SDL_SetWindowMouseRect; idempotent. */
 void x11_update_barriers(void)
{
    if (!sdlop_x11.has_barriers) {
        return;
    }
    SDL_Window *want = NULL;
    SDL_Rect r = { 0, 0, 0, 0 };
    SDL_Window *w = sdlop.keyboard_focus;
    X11WindowData *wd = w ? x11_wdata(w) : NULL;
    if (wd && wd->mapped && !SDL_RectEmpty(&w->mouse_rect) &&
        !(w->flags & (SDL_WINDOW_MOUSE_CAPTURE | SDL_WINDOW_MINIMIZED | SDL_WINDOW_HIDDEN))) {
        const SDL_Rect wr = wd->cfg_known ? current_rect(w) : (SDL_Rect){ w->x, w->y, w->w, w->h };
        const SDL_Rect *mr = &w->mouse_rect;
        const int x1 = wr.x + SDL_max(mr->x, 0);
        const int y1 = wr.y + SDL_max(mr->y, 0);
        const int x2 = SDL_min(wr.x + mr->x + mr->w, wr.x + wr.w);
        const int y2 = SDL_min(wr.y + mr->y + mr->h, wr.y + wr.h);
        if (x2 > x1 && y2 > y1) {
            want = w;
            r = (SDL_Rect){ x1, y1, x2 - x1, y2 - y1 };
        }
    }
    if (want == sdlop_x11.barrier_window &&
        (!want || (r.x == sdlop_x11.barrier_rect.x && r.y == sdlop_x11.barrier_rect.y && r.w == sdlop_x11.barrier_rect.w &&
                   r.h == sdlop_x11.barrier_rect.h))) {
        return;
    }
    x11_destroy_barriers();
    if (want) {
        SDL_Rect span = { 0, 0, sdlop_x11.screen->width_in_pixels, sdlop_x11.screen->height_in_pixels };
        for (int i = 0; i < sdlop.num_displays; i++) {
            SDL_Rect u;
            SDL_GetRectUnion(&span, &sdlop.displays[i].bounds, &u);
            span = u;
        }
        const int sx1 = span.x, sy1 = span.y, sx2 = span.x + span.w, sy2 = span.y + span.h;
        const int x2 = r.x + r.w, y2 = r.y + r.h;
        const struct
        {
            int x1, y1, x2, y2;
            uint32_t dir;
        } b[4] = {
            /* the pointer may cross each line inwards only */
            { r.x, sy1, r.x, sy2, XCB_XFIXES_BARRIER_DIRECTIONS_POSITIVE_X },
            { x2, sy1, x2, sy2, XCB_XFIXES_BARRIER_DIRECTIONS_NEGATIVE_X },
            { sx1, r.y, sx2, r.y, XCB_XFIXES_BARRIER_DIRECTIONS_POSITIVE_Y },
            { sx1, y2, sx2, y2, XCB_XFIXES_BARRIER_DIRECTIONS_NEGATIVE_Y },
        };
        for (int i = 0; i < 4; i++) {
            sdlop_x11.barriers[i] = X11_xcb_generate_id(sdlop_x11.conn);
            X11_xcb_xfixes_create_pointer_barrier(sdlop_x11.conn, sdlop_x11.barriers[i], x11_wdata(want)->xid, (uint16_t)b[i].x1,
                                                  (uint16_t)b[i].y1, (uint16_t)b[i].x2, (uint16_t)b[i].y2,
                                                  b[i].dir, 0, NULL);
        }
        sdlop_x11.barrier_window = want;
        sdlop_x11.barrier_rect = r;
    }
    x11_flush();
}

 bool x11_SetWindowMouseRect(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    (void)window;
    /* x11_handle_motion warps back where barriers aren't available */
    x11_update_barriers();
    return true;
}

 bool x11_FlashWindow(SDLop_VideoDevice *device, SDL_Window *window, SDL_FlashOperation operation)
{
    (void)device;
    const bool on = operation != SDL_FLASH_CANCEL;
    x11_set_wm_hints_urgent(window, on);
    x11_request_net_wm_state(window, on, sdlop_x11.atom._NET_WM_STATE_DEMANDS_ATTENTION, 0);
    x11_flush();
    return true;
}

 bool x11_SetWindowFocusable(SDLop_VideoDevice *device, SDL_Window *window, bool focusable)
{
    (void)device;
    (void)focusable; /* window->flags already updated */
    x11_set_wm_hints(window);
    x11_flush();
    return true;
}

 bool x11_SyncWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)window;
    x11_flush();
    x11_sync();
    x11_PumpEvents(device, -1);
    return true;
}

 bool x11_SuspendScreenSaver(SDLop_VideoDevice *device)
{
    (void)device;
    if (sdlop.suspend_screensaver && sdlop_x11.conn) {
        sdlop_x11.screensaver_reset_ns = SDLOP_MonotonicNS();
        X11_xcb_force_screen_saver(sdlop_x11.conn, XCB_SCREEN_SAVER_RESET);
        x11_flush();
    }
    return true;
}
