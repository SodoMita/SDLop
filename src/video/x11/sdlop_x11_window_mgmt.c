/* SDLop - X11 window management (SDL 3.4 vtable entries: size hints,
   resizable/bordered/opacity/icon, grabs, pointer barriers, flash,
   focusable, screensaver), split from sdlop_x11_window.c
   (SDL3 layout: SDL_x11window.c). Zlib license, see LICENSE. */

#include "sdlop_x11_internal.h"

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
        const SDL_Rect wr = wd->cfg_known ? x11_current_rect(w) : (SDL_Rect){ w->x, w->y, w->w, w->h };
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
