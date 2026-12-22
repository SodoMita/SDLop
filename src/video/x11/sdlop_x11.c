/*
  SDLop - X11 video driver (xcb, fully dlopen-ed).

  Ported from nyorain/swa's X11 backend (xcb event handling, EWMH window
  states, WM_DELETE_WINDOW/_NET_WM_PING, MIT-SHM buffer surfaces, XKB key
  handling with xkbcommon-sdlop_x11), with behavioural details taken from SDL3's
  X11 driver: the "legacy" fullscreen path for sessions without a window
  manager, _NET_WM_STATE -> window flag mapping, focus/crossing filters,
  StaticGravity positioning and Xft.dpi content scale.

  Differences to both: everything goes through xcb (no Xlib event queue, so
  the connection fd is an exact readiness signal for SDL_WaitEvent), and
  every library - libxcb included - is dlopen-ed, see sdlop_x11_dyn.h.

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/

#include "sdlop_x11_internal.h"
#include "internal/scancode_evdev.h"
#include "internal/sdlop_xkb_dyn.h"
#include "../sdlop_xcursor.h"


X11DeviceData sdlop_x11;

/* ------------------------------------------------------------------ */
/* small helpers                                                       */
/* ------------------------------------------------------------------ */

 X11WindowData *x11_wdata(SDL_Window *window)
{
    return window ? (X11WindowData *)window->driverdata : NULL;
}

 SDL_Window *x11_window_from_xid(xcb_window_t xid)
{
    for (SDL_Window *w = sdlop.windows; w; w = w->next) {
        X11WindowData *wd = x11_wdata(w);
        if (wd && wd->xid == xid) {
            return w;
        }
    }
    return NULL;
}

 void x11_flush(void)
{
    if (sdlop_x11.conn) {
        X11_xcb_flush(sdlop_x11.conn);
    }
}

/* cheap roundtrip: every request issued before has been processed */
 void x11_sync(void)
{
    free(X11_xcb_get_input_focus_reply(sdlop_x11.conn, X11_xcb_get_input_focus(sdlop_x11.conn), NULL));
}

 void x11_set_property(xcb_window_t w, xcb_atom_t prop, xcb_atom_t type, uint8_t format,
                         uint32_t count, const void *data)
{
    X11_xcb_change_property(sdlop_x11.conn, XCB_PROP_MODE_REPLACE, w, prop, type, format, count, data);
}

/* reads up to max_items 32-bit items; returns count, caller frees *out */
 int x11_get_property32(xcb_window_t w, xcb_atom_t prop, xcb_atom_t type, uint32_t max_items, uint32_t **out)
{
    *out = NULL;
    xcb_get_property_reply_t *r = X11_xcb_get_property_reply(
        sdlop_x11.conn, X11_xcb_get_property(sdlop_x11.conn, 0, w, prop, type, 0, max_items), NULL);
    if (!r) {
        return 0;
    }
    int n = 0;
    if (r->format == 32 && r->type != XCB_NONE) {
        n = X11_xcb_get_property_value_length(r) / 4;
        if (n > 0) {
            *out = (uint32_t *)malloc((size_t)n * 4);
            if (*out) {
                memcpy(*out, X11_xcb_get_property_value(r), (size_t)n * 4);
            } else {
                n = 0;
            }
        }
    }
    free(r);
    return n;
}

/* string-ish property, NUL terminated copy; returns length or -1 */
 int x11_get_property_bytes(xcb_window_t w, xcb_atom_t prop, xcb_atom_t type, char **out)
{
    *out = NULL;
    xcb_get_property_reply_t *r = X11_xcb_get_property_reply(
        sdlop_x11.conn, X11_xcb_get_property(sdlop_x11.conn, 0, w, prop, type, 0, 1u << 20), NULL);
    if (!r) {
        return -1;
    }
    int len = -1;
    if (r->format == 8 && r->type != XCB_NONE) {
        len = X11_xcb_get_property_value_length(r);
        *out = (char *)malloc((size_t)len + 1);
        if (*out) {
            memcpy(*out, X11_xcb_get_property_value(r), (size_t)len);
            (*out)[len] = '\0';
        } else {
            len = -1;
        }
    }
    free(r);
    return len;
}

 void x11_send_to_root(X11Event32 *ev)
{
    X11_xcb_send_event(sdlop_x11.conn, 0, sdlop_x11.root,
                       XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY | XCB_EVENT_MASK_SUBSTRUCTURE_REDIRECT,
                       ev->bytes);
}

 void x11_send_client_message(xcb_window_t w, xcb_atom_t type, uint32_t d0, uint32_t d1,
                                uint32_t d2, uint32_t d3, uint32_t d4)
{
    X11Event32 ev;
    memset(&ev, 0, sizeof(ev));
    ev.client.response_type = XCB_CLIENT_MESSAGE;
    ev.client.format = 32;
    ev.client.window = w;
    ev.client.type = type;
    ev.client.data.data32[0] = d0;
    ev.client.data.data32[1] = d1;
    ev.client.data.data32[2] = d2;
    ev.client.data.data32[3] = d3;
    ev.client.data.data32[4] = d4;
    x11_send_to_root(&ev);
}

/* EWMH: a compliant WM is running when _NET_SUPPORTING_WM_CHECK on the
 * root names a window that carries the same property pointing at itself.
 * Checked on demand: a WM can start or die at any time. */
 bool x11_wm_supports(xcb_atom_t feature)
{
    uint32_t *check = NULL;
    bool ok = false;
    if (x11_get_property32(sdlop_x11.root, sdlop_x11.atom._NET_SUPPORTING_WM_CHECK, XCB_ATOM_WINDOW, 1, &check) == 1) {
        uint32_t *self = NULL;
        if (x11_get_property32(check[0], sdlop_x11.atom._NET_SUPPORTING_WM_CHECK, XCB_ATOM_WINDOW, 1, &self) == 1 &&
            self[0] == check[0]) {
            ok = true;
        }
        free(self);
    }
    free(check);
    if (!ok || feature == XCB_NONE) {
        return ok;
    }
    uint32_t *atoms = NULL;
    int n = x11_get_property32(sdlop_x11.root, sdlop_x11.atom._NET_SUPPORTED, XCB_ATOM_ATOM, 4096, &atoms);
    ok = false;
    for (int i = 0; i < n; i++) {
        if (atoms[i] == feature) {
            ok = true;
            break;
        }
    }
    free(atoms);
    return ok;
}

 bool x11_wm_running(void)
{
    return x11_wm_supports(XCB_NONE);
}

/* ------------------------------------------------------------------ */
/* ICCCM / EWMH window properties                                      */
/* ------------------------------------------------------------------ */

 void x11_set_size_hints(SDL_Window *window, bool lock_size, bool position)
{
    X11WindowData *wd = x11_wdata(window);
    uint32_t h[18];
    memset(h, 0, sizeof(h));
    /* StaticGravity: positions refer to the client area, not the frame
     * (what SDL_SetWindowPosition means) */
    h[0] = X11_HINT_P_SIZE | X11_HINT_P_WIN_GRAVITY;
    h[3] = (uint32_t)window->w;
    h[4] = (uint32_t)window->h;
    if (position) {
        h[0] |= X11_HINT_US_POSITION | X11_HINT_P_POSITION;
        h[1] = (uint32_t)window->x;
        h[2] = (uint32_t)window->y;
    }
    if (lock_size) {
        h[0] |= X11_HINT_P_MIN_SIZE | X11_HINT_P_MAX_SIZE;
        h[5] = h[7] = (uint32_t)window->w;
        h[6] = h[8] = (uint32_t)window->h;
    } else if (!(window->flags & SDL_WINDOW_FULLSCREEN)) {
        /* SDL_SetWindowMinimumSize / MaximumSize / AspectRatio */
        if (window->min_w || window->min_h) {
            h[0] |= X11_HINT_P_MIN_SIZE;
            h[5] = (uint32_t)SDL_max(window->min_w, 1);
            h[6] = (uint32_t)SDL_max(window->min_h, 1);
        }
        if (window->max_w || window->max_h) {
            h[0] |= X11_HINT_P_MAX_SIZE;
            h[7] = window->max_w ? (uint32_t)window->max_w : 0x7fffu;
            h[8] = window->max_h ? (uint32_t)window->max_h : 0x7fffu;
        }
        if (window->min_aspect > 0.0f || window->max_aspect > 0.0f) {
            const float lo = window->min_aspect > 0.0f ? window->min_aspect : 1.0f / 10000.0f;
            const float hi = window->max_aspect > 0.0f ? window->max_aspect : 10000.0f;
            h[0] |= X11_HINT_P_ASPECT;
            h[11] = (uint32_t)SDL_lroundf(lo * 10000.0f);
            h[12] = 10000;
            h[13] = (uint32_t)SDL_lroundf(SDL_min(hi, 100000.0f) * 10000.0f);
            h[14] = 10000;
        }
    }
    h[17] = XCB_GRAVITY_STATIC;
    x11_set_property(wd->xid, XCB_ATOM_WM_NORMAL_HINTS, XCB_ATOM_WM_SIZE_HINTS, 32, 18, h);
}

 bool x11_size_locked(SDL_Window *window)
{
    X11WindowData *wd = x11_wdata(window);
    /* non-resizable windows are fixed-size, except while the WM or the
     * legacy path is making them fill a display */
    return !(window->flags & SDL_WINDOW_RESIZABLE) && !(window->flags & SDL_WINDOW_FULLSCREEN) &&
           !(wd && (wd->legacy_maximized || wd->legacy_fullscreen));
}

 void x11_set_title(SDL_Window *window)
{
    X11WindowData *wd = x11_wdata(window);
    const char *title = window->title ? window->title : "";
    uint32_t len = (uint32_t)strlen(title);
    bool ascii = true;
    for (uint32_t i = 0; i < len; i++) {
        if ((unsigned char)title[i] >= 0x80) {
            ascii = false;
            break;
        }
    }
    x11_set_property(wd->xid, sdlop_x11.atom._NET_WM_NAME, sdlop_x11.atom.UTF8_STRING, 8, len, title);
    x11_set_property(wd->xid, sdlop_x11.atom._NET_WM_ICON_NAME, sdlop_x11.atom.UTF8_STRING, 8, len, title);
    /* WM_NAME is Latin-1 by spec; UTF8_STRING is the de-facto extension */
    x11_set_property(wd->xid, XCB_ATOM_WM_NAME, ascii ? XCB_ATOM_STRING : sdlop_x11.atom.UTF8_STRING, 8, len, title);
    x11_set_property(wd->xid, XCB_ATOM_WM_ICON_NAME, ascii ? XCB_ATOM_STRING : sdlop_x11.atom.UTF8_STRING, 8, len, title);
}

/* ICCCM WM_HINTS: input model (SDL_WINDOW_NOT_FOCUSABLE) and urgency
 * (SDL_FlashWindow) */
 void x11_set_wm_hints_urgent(SDL_Window *window, bool urgent)
{
    X11WindowData *wd = x11_wdata(window);
    const bool focusable = !(window->flags & (SDL_WINDOW_NOT_FOCUSABLE | SDL_WINDOW_TOOLTIP));
    uint32_t wm_hints[9] = { X11_WMHINT_INPUT | X11_WMHINT_STATE, focusable ? 1u : 0u, X11_STATE_NORMAL, 0, 0, 0, 0, 0, 0 };
    if (urgent) {
        wm_hints[0] |= X11_WMHINT_URGENCY;
    }
    x11_set_property(wd->xid, XCB_ATOM_WM_HINTS, XCB_ATOM_WM_HINTS, 32, 9, wm_hints);
}

 void x11_set_wm_hints(SDL_Window *window)
{
    x11_set_wm_hints_urgent(window, false);
}

 void x11_set_motif_decorations(SDL_Window *window, bool decorated)
{
    X11WindowData *wd = x11_wdata(window);
    uint32_t hints[5] = { 2 /* MWM_HINTS_DECORATIONS */, 0, decorated ? 1u : 0u, 0, 0 };
    x11_set_property(wd->xid, sdlop_x11.atom._MOTIF_WM_HINTS, sdlop_x11.atom._MOTIF_WM_HINTS, 32, 5, hints);
}

/* _NET_WM_STATE as it should be on an unmapped window (the WM reads it at
 * map time; once mapped, changes go through client messages) */
 void x11_write_initial_net_wm_state(SDL_Window *window)
{
    X11WindowData *wd = x11_wdata(window);
    uint32_t atoms[8];
    uint32_t n = 0;
    if (window->flags & SDL_WINDOW_FULLSCREEN) {
        atoms[n++] = sdlop_x11.atom._NET_WM_STATE_FULLSCREEN;
    }
    if (window->flags & SDL_WINDOW_ALWAYS_ON_TOP) {
        atoms[n++] = sdlop_x11.atom._NET_WM_STATE_ABOVE;
    }
    if (window->flags & (SDL_WINDOW_UTILITY | SDL_WINDOW_TOOLTIP | SDL_WINDOW_POPUP_MENU)) {
        atoms[n++] = sdlop_x11.atom._NET_WM_STATE_SKIP_TASKBAR;
        atoms[n++] = sdlop_x11.atom._NET_WM_STATE_SKIP_PAGER;
    }
    if ((window->flags & SDL_WINDOW_MODAL) && window->parent) {
        atoms[n++] = sdlop_x11.atom._NET_WM_STATE_MODAL;
    }
    if (window->flags & SDL_WINDOW_MAXIMIZED) {
        atoms[n++] = sdlop_x11.atom._NET_WM_STATE_MAXIMIZED_VERT;
        atoms[n++] = sdlop_x11.atom._NET_WM_STATE_MAXIMIZED_HORZ;
    }
    if (n) {
        x11_set_property(wd->xid, sdlop_x11.atom._NET_WM_STATE, XCB_ATOM_ATOM, 32, n, atoms);
    } else {
        X11_xcb_delete_property(sdlop_x11.conn, wd->xid, sdlop_x11.atom._NET_WM_STATE);
    }
}

 void x11_request_net_wm_state(SDL_Window *window, bool add, xcb_atom_t a, xcb_atom_t b)
{
    X11WindowData *wd = x11_wdata(window);
    if (!wd->mapped) {
        x11_write_initial_net_wm_state(window);
        return;
    }
    x11_send_client_message(wd->xid, sdlop_x11.atom._NET_WM_STATE, add ? NET_WM_STATE_ADD : NET_WM_STATE_REMOVE,
                        a, b, 1 /* source: application */, 0);
}

 void x11_activate_window(SDL_Window *window)
{
    X11WindowData *wd = x11_wdata(window);
    if (!wd || !wd->mapped) {
        return;
    }
    if (x11_wm_supports(sdlop_x11.atom._NET_ACTIVE_WINDOW)) {
        x11_send_client_message(wd->xid, sdlop_x11.atom._NET_ACTIVE_WINDOW, 1 /* application */,
                            XCB_CURRENT_TIME, 0, 0, 0);
    } else {
        /* no WM: nobody else hands out focus */
        X11_xcb_set_input_focus(sdlop_x11.conn, XCB_INPUT_FOCUS_PARENT, wd->xid, XCB_CURRENT_TIME);
    }
}

/* ------------------------------------------------------------------ */
/* reported window state                                               */
/* ------------------------------------------------------------------ */

 void x11_report_fullscreen(SDL_Window *window, bool on)
{
    X11WindowData *wd = x11_wdata(window);
    if (on) {
        window->flags |= SDL_WINDOW_FULLSCREEN;
    } else {
        window->flags &= ~SDL_WINDOW_FULLSCREEN;
    }
    if (wd->rep_fullscreen != on) {
        wd->rep_fullscreen = on;
        SDLOP_SendWindowEvent(window, on ? SDL_EVENT_WINDOW_ENTER_FULLSCREEN : SDL_EVENT_WINDOW_LEAVE_FULLSCREEN, 0, 0);
    }
}

 void x11_report_maximized(SDL_Window *window, bool on)
{
    X11WindowData *wd = x11_wdata(window);
    if (on) {
        window->flags |= SDL_WINDOW_MAXIMIZED;
    } else {
        window->flags &= ~SDL_WINDOW_MAXIMIZED;
    }
    if (wd->rep_maximized != on) {
        wd->rep_maximized = on;
        SDLOP_SendWindowEvent(window, on ? SDL_EVENT_WINDOW_MAXIMIZED : SDL_EVENT_WINDOW_RESTORED, 0, 0);
    }
}

 void x11_report_minimized(SDL_Window *window, bool on)
{
    X11WindowData *wd = x11_wdata(window);
    if (on) {
        window->flags |= SDL_WINDOW_MINIMIZED;
    } else {
        window->flags &= ~SDL_WINDOW_MINIMIZED;
    }
    if (wd->rep_minimized != on) {
        wd->rep_minimized = on;
        SDLOP_SendWindowEvent(window, on ? SDL_EVENT_WINDOW_MINIMIZED : SDL_EVENT_WINDOW_RESTORED, 0, 0);
    }
}

/* _NET_WM_STATE / WM_STATE changed: act on observed transitions only, so a
 * request whose confirmation is still in flight is never "undone" by an
 * unrelated property update (SDL3 X11_GetNetWMState semantics) */
 void x11_refresh_wm_state(SDL_Window *window)
{
    X11WindowData *wd = x11_wdata(window);
    bool fullscreen = false, max_v = false, max_h = false, hidden = false;
    uint32_t *atoms = NULL;
    int n = x11_get_property32(wd->xid, sdlop_x11.atom._NET_WM_STATE, XCB_ATOM_ATOM, 64, &atoms);
    for (int i = 0; i < n; i++) {
        if (atoms[i] == sdlop_x11.atom._NET_WM_STATE_FULLSCREEN) {
            fullscreen = true;
        } else if (atoms[i] == sdlop_x11.atom._NET_WM_STATE_MAXIMIZED_VERT) {
            max_v = true;
        } else if (atoms[i] == sdlop_x11.atom._NET_WM_STATE_MAXIMIZED_HORZ) {
            max_h = true;
        } else if (atoms[i] == sdlop_x11.atom._NET_WM_STATE_HIDDEN) {
            hidden = true;
        }
    }
    free(atoms);
    uint32_t *state = NULL;
    if (x11_get_property32(wd->xid, sdlop_x11.atom.WM_STATE, sdlop_x11.atom.WM_STATE, 2, &state) >= 1 &&
        state[0] == X11_STATE_ICONIC) {
        hidden = true;
    }
    free(state);

    if (wd->legacy_fullscreen || wd->legacy_maximized) {
        return; /* emulated state, no WM opinion to follow */
    }
    bool maximized = max_v && max_h;
    if (fullscreen != wd->obs_fullscreen) {
        wd->obs_fullscreen = fullscreen;
        x11_report_fullscreen(window, fullscreen);
    }
    /* while fullscreen, keep the pre-fullscreen maximized state (SDL3) */
    if (maximized != wd->obs_maximized && !fullscreen) {
        wd->obs_maximized = maximized;
        x11_report_maximized(window, maximized);
    }
    if (hidden != wd->obs_iconic) {
        wd->obs_iconic = hidden;
        x11_report_minimized(window, hidden);
    }
}

/* ------------------------------------------------------------------ */
/* software framebuffer (MIT-SHM, xcb_put_image fallback)              */
/* ------------------------------------------------------------------ */

 void x11_fb_free(X11WindowData *wd)
{
    if (!wd->pixels) {
        return;
    }
    if (wd->fb_shm) {
        X11_xcb_shm_detach(sdlop_x11.conn, wd->shm_seg);
        x11_sync(); /* the server must let go before we unmap */
        shmdt(wd->pixels);
    } else {
        free(wd->pixels);
    }
    wd->pixels = NULL;
    wd->fb_shm = false;
    wd->fb_w = wd->fb_h = 0;
    wd->fb_cap = 0;
}

 void x11_fb_fill_clear(SDL_Window *window)
{
    X11WindowData *wd = x11_wdata(window);
    uint32_t color = ((uint32_t)window->clear_r << 16) | ((uint32_t)window->clear_g << 8) | window->clear_b;
    if (wd->depth == 32) {
        /* SDL_WINDOW_TRANSPARENT: fully transparent unless a colour was set */
        color = wd->clear_explicit ? (color | 0xff000000u) : 0;
    }
    size_t n = (size_t)wd->fb_w * (size_t)wd->fb_h;
    for (size_t i = 0; i < n; i++) {
        wd->pixels[i] = color;
    }
}

/* the software framebuffer at w x h, cleared. Memory is kept when the new
 * size fits (new memory, with 25% headroom, only for growth beyond it or
 * after shrinking to less than a quarter), so resizing costs no SHM
 * attach/detach round trips most of the time. An existing window surface
 * is pointed at the result in place. */
static bool fb_alloc(SDL_Window *window, int w, int h)
{
    X11WindowData *wd = x11_wdata(window);
    if (wd->pixels && wd->fb_w == w && wd->fb_h == h) {
        return true;
    }
    size_t need, size;
    if (!SDL_size_mul_check_overflow((size_t)w, (size_t)h, &need) ||
        !SDL_size_mul_check_overflow(need, 4, &need) ||
        !SDL_size_add_check_overflow(need, need / 4, &size)) {
        return SDL_SetError("SDLop x11: framebuffer size overflow");
    }
    if (wd->pixels && wd->fb_cap >= need && wd->fb_cap / 4 <= need) {
        wd->fb_w = w;
        wd->fb_h = h;
        x11_fb_fill_clear(window);
        if (window->surface) {
            SDLOP_SetSurfacePixels(window->surface, wd->pixels, w, h, w * 4);
        }
        return true;
    }
    x11_fb_free(wd);

    if (sdlop_x11.has_shm) {
        int shmid = shmget(IPC_PRIVATE, size, IPC_CREAT | 0600);
        if (shmid >= 0) {
            void *addr = shmat(shmid, NULL, 0);
            if (addr != (void *)-1) {
                xcb_shm_seg_t seg = X11_xcb_generate_id(sdlop_x11.conn);
                xcb_generic_error_t *err =
                    X11_xcb_request_check(sdlop_x11.conn, X11_xcb_shm_attach_checked(sdlop_x11.conn, seg, (uint32_t)shmid, 0));
                if (!err) {
                    wd->pixels = (uint32_t *)addr;
                    wd->fb_shm = true;
                    wd->shm_seg = seg;
                } else {
                    /* e.g. remote display: SHM can never work, stop trying */
                    free(err);
                    shmdt(addr);
                    sdlop_x11.has_shm = false;
                    SDL_LogInfo(SDL_LOG_CATEGORY_VIDEO, "SDLop x11: MIT-SHM attach failed, using xcb_put_image");
                }
            }
            /* segment lives on until the last detach */
            shmctl(shmid, IPC_RMID, NULL);
        } else {
            sdlop_x11.has_shm = false;
        }
    }
    if (!wd->pixels) {
        wd->pixels = (uint32_t *)malloc(size);
        if (!wd->pixels) {
            return SDL_OutOfMemory();
        }
    }
    wd->fb_w = w;
    wd->fb_h = h;
    wd->fb_cap = size;
    x11_fb_fill_clear(window);

    /* SDLop: an existing window surface stays valid across resizes */
    if (window->surface) {
        SDLOP_SetSurfacePixels(window->surface, wd->pixels, w, h, w * 4);
    }
    return true;
}

 void x11_fb_put(X11WindowData *wd, int x, int y, int w, int h)
{
    if (x < 0) {
        w += x;
        x = 0;
    }
    if (y < 0) {
        h += y;
        y = 0;
    }
    if (x + w > wd->fb_w) {
        w = wd->fb_w - x;
    }
    if (y + h > wd->fb_h) {
        h = wd->fb_h - y;
    }
    if (w <= 0 || h <= 0) {
        return;
    }
    if (wd->fb_shm) {
        X11_xcb_shm_put_image(sdlop_x11.conn, wd->xid, wd->gc, (uint16_t)wd->fb_w, (uint16_t)wd->fb_h,
                              (int16_t)x, (int16_t)y, (uint16_t)w, (uint16_t)h, (int16_t)x, (int16_t)y,
                              wd->depth, XCB_IMAGE_FORMAT_Z_PIXMAP, 0, wd->shm_seg, 0);
        return;
    }
    /* full-width row bands that fit the maximum request size */
    size_t stride = (size_t)wd->fb_w * 4;
    int rows = (int)((sdlop_x11.max_request_bytes - 64) / stride);
    if (rows < 1) {
        rows = 1;
    }
    for (int row = y; row < y + h; row += rows) {
        int n = SDL_min(rows, y + h - row);
        X11_xcb_put_image(sdlop_x11.conn, XCB_IMAGE_FORMAT_Z_PIXMAP, wd->xid, wd->gc, (uint16_t)wd->fb_w,
                          (uint16_t)n, 0, (int16_t)row, 0, wd->depth, (uint32_t)(stride * (size_t)n),
                          (const uint8_t *)(wd->pixels + (size_t)row * (size_t)wd->fb_w));
    }
}

/* _NET_WM_SYNC_REQUEST: after the first frame drawn for the configure
 * that followed the request, set the counter to the requested value so
 * the WM knows the client caught up (stock X11_HandlePresent) */
void SDLOP_X11_HandlePresent(SDL_Window *window)
{
    X11WindowData *wd = x11_wdata(window);
    if (!wd || !wd->sync_counter || wd->sync_state != SYNC_CONFIGURED) {
        return;
    }
    X11_xcb_sync_set_counter(sdlop_x11.conn, wd->sync_counter, wd->sync_value);
    wd->sync_state = SYNC_IDLE;
    x11_flush();
}

 void x11_fb_present(SDL_Window *window, const SDL_Rect *rects, int numrects)
{
    X11WindowData *wd = x11_wdata(window);
    if (!wd->pixels || wd->gl_active) {
        return;
    }
    if (rects && numrects > 0) {
        for (int i = 0; i < numrects; i++) {
            x11_fb_put(wd, rects[i].x, rects[i].y, rects[i].w, rects[i].h);
        }
    } else {
        x11_fb_put(wd, 0, 0, wd->fb_w, wd->fb_h);
    }
    SDLOP_X11_HandlePresent(window);
    if (wd->fb_shm) {
        /* the server reads SHM asynchronously; don't let the app scribble
         * over pixels that are still being copied (SDL3 does XSync too) */
        x11_sync();
    } else {
        x11_flush();
    }
}

 bool x11_CreateWindowFramebuffer(SDLop_VideoDevice *device, SDL_Window *window, SDL_Surface **surface)
{
    (void)device;
    X11WindowData *wd = x11_wdata(window);
    if (!wd) {
        return SDL_SetError("Invalid window");
    }
    if (!sdlop_x11.fb_format_ok) {
        return SDL_SetError("X11 visual is not 24-bit TrueColor XRGB; no window surface");
    }
    if (!fb_alloc(window, window->w, window->h)) {
        return false;
    }
    /* ARGB visual: the compositor takes the alpha channel (premultiplied) */
    const SDL_PixelFormat fmt = wd->depth == 32 ? SDL_PIXELFORMAT_ARGB8888 : SDL_PIXELFORMAT_XRGB8888;
    SDL_Surface *s = SDL_CreateSurfaceFrom(wd->fb_w, wd->fb_h, fmt, wd->pixels, wd->fb_w * 4);
    if (!s) {
        return false;
    }
    *surface = s;
    return true;
}

 bool x11_ResizeWindowFramebuffer(SDLop_VideoDevice *device, SDL_Window *window, SDL_Surface *surface)
{
    (void)device;
    (void)surface; /* == window->surface, updated by fb_alloc */
    X11WindowData *wd = x11_wdata(window);
    if (!wd || !wd->pixels || window->w <= 0 || window->h <= 0 ||
        (wd->fb_w == window->w && wd->fb_h == window->h)) {
        return true;
    }
    return fb_alloc(window, window->w, window->h);
}

 bool x11_UpdateWindowFramebuffer(SDLop_VideoDevice *device, SDL_Window *window, const SDL_Rect *rects, int numrects)
{
    (void)device;
    X11WindowData *wd = x11_wdata(window);
    if (!wd || !wd->pixels || wd->gl_active) {
        return SDL_SetError("Window surface is not presentable");
    }
    x11_fb_present(window, rects, numrects);
    return true;
}

 void x11_DestroyWindowFramebuffer(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    /* the surface wraps wd->pixels; those stay until resize/destroy */
    if (window->surface) {
        SDL_DestroySurface(window->surface);
        window->surface = NULL;
    }
}

/* ------------------------------------------------------------------ */
/* accessors for the GL / Vulkan modules                               */
/* ------------------------------------------------------------------ */

xcb_connection_t *SDLOP_X11_GetConnection(void)
{
    return sdlop_x11.conn;
}

xcb_window_t SDLOP_X11_GetRoot(void)
{
    return sdlop_x11.root;
}

int SDLOP_X11_GetScreenNumber(void)
{
    return sdlop_x11.screen_num;
}

xcb_visualid_t SDLOP_X11_GetVisual(void)
{
    return sdlop_x11.visual;
}

SDL_Window *SDLOP_X11_WindowFromXID(xcb_window_t xid)
{
    return x11_window_from_xid(xid);
}

xcb_window_t SDLOP_X11_GetWindowXID(SDL_Window *window)
{
    X11WindowData *wd = x11_wdata(window);
    return wd ? wd->xid : XCB_WINDOW_NONE;
}

xcb_visualid_t SDLOP_X11_GetWindowVisual(SDL_Window *window)
{
    X11WindowData *wd = x11_wdata(window);
    return (wd && wd->visual) ? wd->visual : sdlop_x11.visual;
}

bool SDLOP_X11_IsCompatibleVisual(xcb_visualid_t visual)
{
    if (visual == sdlop_x11.visual) {
        return true;
    }
    if (!sdlop_x11.screen || visual == 0) {
        return false;
    }
    xcb_depth_iterator_t di = X11_xcb_screen_allowed_depths_iterator(sdlop_x11.screen);
    for (; di.rem; X11_xcb_depth_next(&di)) {
        if (di.data->depth != sdlop_x11.depth) {
            continue;
        }
        xcb_visualtype_iterator_t vi = X11_xcb_depth_visuals_iterator(di.data);
        for (; vi.rem; X11_xcb_visualtype_next(&vi)) {
            if (vi.data->visual_id == visual) {
                return vi.data->_class == XCB_VISUAL_CLASS_TRUE_COLOR;
            }
        }
    }
    return false;
}

bool SDLOP_X11_IsARGBVisual(xcb_visualid_t visual)
{
    if (!sdlop_x11.screen || visual == 0 || !sdlop_x11.argb_visual) {
        return false;
    }
    if (visual == sdlop_x11.argb_visual) {
        return true;
    }
    xcb_depth_iterator_t di = X11_xcb_screen_allowed_depths_iterator(sdlop_x11.screen);
    for (; di.rem; X11_xcb_depth_next(&di)) {
        if (di.data->depth != 32) {
            continue;
        }
        xcb_visualtype_iterator_t vi = X11_xcb_depth_visuals_iterator(di.data);
        for (; vi.rem; X11_xcb_visualtype_next(&vi)) {
            if (vi.data->visual_id == visual) {
                return vi.data->_class == XCB_VISUAL_CLASS_TRUE_COLOR && vi.data->red_mask == 0xff0000 &&
                       vi.data->green_mask == 0x00ff00 && vi.data->blue_mask == 0x0000ff;
            }
        }
    }
    return false;
}

void SDLOP_X11_SetGLActive(SDL_Window *window, bool active)
{
    X11WindowData *wd = x11_wdata(window);
    if (wd) {
        wd->gl_active = active;
    }
}

void **SDLOP_X11_GetGLSurfaceSlot(SDL_Window *window)
{
    X11WindowData *wd = x11_wdata(window);
    return wd ? &wd->egl_surface : NULL;
}

/* ------------------------------------------------------------------ */
/* focus / pointer                                                     */
/* ------------------------------------------------------------------ */

 void x11_set_keyboard_focus(SDL_Window *window)
{
    if (sdlop.keyboard_focus == window) {
        return;
    }
    if (sdlop.keyboard_focus) {
        sdlop.keyboard_focus->flags &= ~SDL_WINDOW_INPUT_FOCUS;
        SDLOP_SendWindowEvent(sdlop.keyboard_focus, SDL_EVENT_WINDOW_FOCUS_LOST, 0, 0);
        sdlop.keyboard_focus = NULL;
        SDL_ResetKeyboard();
    }
    if (window) {
        sdlop.keyboard_focus = window;
        window->flags |= SDL_WINDOW_INPUT_FOCUS;
        SDLOP_SendWindowEvent(window, SDL_EVENT_WINDOW_FOCUS_GAINED, 0, 0);
    }
    SDLOP_X11_XIM_Update();
}

 bool x11_grab_pointer(SDL_Window *window)
{
    X11WindowData *wd = x11_wdata(window);
    if (!wd->mapped) {
        return false;
    }
    xcb_grab_pointer_reply_t *r = X11_xcb_grab_pointer_reply(
        sdlop_x11.conn,
        /* Grab on the root (confined to our window), not on the window
         * itself: the X server delivers XI 2.1+ raw events twice to a
         * client that holds a core grab on a non-root window (once through
         * the root selection, once through the grab). owner_events=1 keeps
         * normal delivery to our own windows. */
        X11_xcb_grab_pointer(sdlop_x11.conn, 1, sdlop_x11.root,
                             XCB_EVENT_MASK_BUTTON_PRESS | XCB_EVENT_MASK_BUTTON_RELEASE |
                                 XCB_EVENT_MASK_POINTER_MOTION | XCB_EVENT_MASK_ENTER_WINDOW |
                                 XCB_EVENT_MASK_LEAVE_WINDOW,
                             XCB_GRAB_MODE_ASYNC, XCB_GRAB_MODE_ASYNC, wd->xid /* confine_to */, sdlop_x11.blank_cursor,
                             XCB_CURRENT_TIME),
        NULL);
    bool ok = r && r->status == XCB_GRAB_STATUS_SUCCESS;
    free(r);
    sdlop_x11.pointer_grabbed = ok;
    wd->want_grab = !ok;
    return ok;
}

 void x11_select_raw_motion(bool on)
{
    struct {
        xcb_input_event_mask_t head;
        uint32_t mask;
    } em;
    em.head.deviceid = X11_XI_ALL_MASTER_DEVICES;
    em.head.mask_len = 1;
    em.mask = on ? XCB_INPUT_XI_EVENT_MASK_RAW_MOTION : 0;
    free(X11_xcb_request_check(sdlop_x11.conn, X11_xcb_input_xi_select_events_checked(sdlop_x11.conn, sdlop_x11.root, 1, &em.head)));
}

/* XI 2.4 gesture events (wire numbers: older xcb-proto lacks them) */
#define X11_XI_GESTURE_PINCH_BEGIN 27
#define X11_XI_GESTURE_PINCH_UPDATE 28
#define X11_XI_GESTURE_PINCH_END 29
#define X11_XI_MASK_GESTURE_PINCH ((1u << 27) | (1u << 28) | (1u << 29))

static bool select_master_events(xcb_window_t xid, uint32_t mask)
{
    struct {
        xcb_input_event_mask_t head;
        uint32_t mask;
    } em;
    em.head.deviceid = X11_XI_ALL_MASTER_DEVICES;
    em.head.mask_len = 1;
    em.mask = mask;
    xcb_generic_error_t *err =
        X11_xcb_request_check(sdlop_x11.conn, X11_xcb_input_xi_select_events_checked(sdlop_x11.conn, xid, 1, &em.head));
    free(err);
    return err == NULL;
}

/* XI2.2 multitouch on our windows (SDL3 xinput2_select_touch). With a
 * touch selection the server stops emulating the pointer for these
 * sequences; the core synthesizes the SDL_TOUCH_MOUSEID mouse instead.
 * XI 2.4 touchpad pinches go in the same per-window master mask. */
 void x11_select_touch(xcb_window_t xid)
{
    if (!sdlop_x11.has_xi2) {
        return;
    }
    const uint32_t touch = SDLOP_HintFlag("SDLOP_X11_NO_TOUCH", false)
                               ? 0
                               : (XCB_INPUT_XI_EVENT_MASK_TOUCH_BEGIN | XCB_INPUT_XI_EVENT_MASK_TOUCH_UPDATE |
                                  XCB_INPUT_XI_EVENT_MASK_TOUCH_END);
    const uint32_t gesture =
        sdlop_x11.has_xi24 && !SDLOP_HintFlag("SDLOP_X11_NO_GESTURES", false) ? X11_XI_MASK_GESTURE_PINCH : 0;
    if (!(touch | gesture)) {
        return;
    }
    /* BadAccess if another client holds the touch (or gesture) selection:
     * then try them one by one; pointer emulation keeps working anyway */
    if (!select_master_events(xid, touch | gesture) && touch && gesture) {
        if (!select_master_events(xid, gesture)) {
            select_master_events(xid, touch);
        }
    }
}

/* XI 2.4 pinch (stock: scale passed through, it's relative to the start) */
static void handle_pinch(const xcb_ge_generic_event_t *ge)
{
    const uint8_t *b = (const uint8_t *)ge;
    const size_t size = 36 + (size_t)ge->length * 4; /* + xcb's full_sequence */
    if (size < 72) {
        return;
    }
    xcb_window_t event_win;
    int32_t scale_fp;
    memcpy(&event_win, b + 24, 4);
    memcpy(&scale_fp, b + 68, 4); /* wire offset 64, after full_sequence */
    SDL_Window *window = x11_window_from_xid(event_win);
    if (!window) {
        return;
    }
    if (ge->event_type == X11_XI_GESTURE_PINCH_BEGIN) {
        SDLOP_SendPinch(SDL_EVENT_PINCH_BEGIN, 0, window, 0.0f);
    } else if (ge->event_type == X11_XI_GESTURE_PINCH_UPDATE) {
        SDLOP_SendPinch(SDL_EVENT_PINCH_UPDATE, 0, window, (float)scale_fp / 65536.0f);
    } else {
        SDLOP_SendPinch(SDL_EVENT_PINCH_END, 0, window, 0.0f);
    }
}

 void x11_warp_to_center(SDL_Window *window)
{
    X11WindowData *wd = x11_wdata(window);
    sdlop_x11.warp_cx = window->w / 2;
    sdlop_x11.warp_cy = window->h / 2;
    X11_xcb_warp_pointer(sdlop_x11.conn, XCB_WINDOW_NONE, wd->xid, 0, 0, 0, 0, (int16_t)sdlop_x11.warp_cx, (int16_t)sdlop_x11.warp_cy);
}

 void x11_handle_motion(xcb_motion_notify_event_t *mev)
{
    SDL_Window *window = x11_window_from_xid(mev->event);
    if (!window || SDLOP_X11_Pen_FilterCore(mev->time)) {
        return;
    }
    Uint64 ts = SDLOP_MonotonicNS();
    if (sdlop_x11.relative_window == window) {
        if (sdlop_x11.warp_relative) {
            int dx = mev->event_x - sdlop_x11.warp_cx;
            int dy = mev->event_y - sdlop_x11.warp_cy;
            if (dx || dy) {
                if (!SDLOP_RawInputIsSource()) { /* else evdev sends the deltas */
                    SDLOP_SendMouseMotion(SDLOP_NO_POS, SDLOP_NO_POS, (float)dx, (float)dy, ts);
                }
                x11_warp_to_center(window); /* still keep the hidden pointer inside */
            }
        }
        return; /* XInput2 raw motion carries relative input */
    }
    if (sdlop.mouse_focus != window) {
        /* motion without a preceding EnterNotify (e.g. after an ungrab) */
        sdlop.mouse_focus = window;
        window->flags |= SDL_WINDOW_MOUSE_FOCUS;
        SDLOP_SendWindowEvent(window, SDL_EVENT_WINDOW_MOUSE_ENTER, 0, 0);
    }
    x11_update_hit_test(window, mev->event_x, mev->event_y, false);
    if (SDLOP_RawInputIsSource()) {
        /* evdev sends the motion; the server's pointer only re-anchors the
           absolute position evdev's relative deltas are added to */
        sdlop.mouse_x = mev->event_x;
        sdlop.mouse_y = mev->event_y;
        sdlop.mouse_has_position = true;
        return;
    }
    if ((window->flags & SDL_WINDOW_INPUT_FOCUS) && !SDL_RectEmpty(&window->mouse_rect) &&
        !(window->flags & SDL_WINDOW_MOUSE_CAPTURE)) {
        /* SDL_SetWindowMouseRect: XFixes barriers fence the pointer in;
         * without them (or before they are up) warp it back */
        const SDL_Rect *r = &window->mouse_rect;
        int cx = SDL_clamp((int)mev->event_x, r->x, r->x + r->w - 1);
        int cy = SDL_clamp((int)mev->event_y, r->y, r->y + r->h - 1);
        if (cx != mev->event_x || cy != mev->event_y) {
            X11_xcb_warp_pointer(sdlop_x11.conn, XCB_WINDOW_NONE, mev->event, 0, 0, 0, 0, (int16_t)cx, (int16_t)cy);
        }
    }
    SDLOP_SendMouseMotion((float)mev->event_x, (float)mev->event_y, 0.0f, 0.0f, ts);
}

 void x11_handle_button(xcb_button_press_event_t *bev, bool down)
{
    SDL_Window *window = x11_window_from_xid(bev->event);
    if (!window || SDLOP_X11_Pen_FilterCore(bev->time)) {
        return;
    }
    Uint64 ts = SDLOP_MonotonicNS();
    const bool raw_source = SDLOP_RawInputIsSource(); /* evdev sends buttons and wheel */
    /* core protocol wheel: 4/5 vertical, 6/7 horizontal (press only) */
    if (bev->detail >= 4 && bev->detail <= 7) {
        if (down && !raw_source) {
            float x = 0.0f, y = 0.0f;
            switch (bev->detail) {
            case 4: y = 1.0f; break;
            case 5: y = -1.0f; break;
            case 6: x = -1.0f; break;
            default: x = 1.0f; break;
            }
            SDLOP_SendMouseWheel(x, y, ts);
        }
        return;
    }
    Uint8 button;
    switch (bev->detail) {
    case 1: button = SDL_BUTTON_LEFT; break;
    case 2: button = SDL_BUTTON_MIDDLE; break;
    case 3: button = SDL_BUTTON_RIGHT; break;
    default: button = (Uint8)(bev->detail - 8 + SDL_BUTTON_X1); break; /* 8, 9 -> X1, X2 */
    }
    if (down && sdlop_x11.relative_window == window && sdlop_x11.pointer_grabbed == false && x11_wdata(window)->want_grab) {
        x11_grab_pointer(window);
    }
    if (down && button == SDL_BUTTON_LEFT && sdlop_x11.relative_window != window &&
        x11_trigger_hit_test(window, bev->root_x, bev->root_y)) {
        return; /* not passed on to the app (stock) */
    }
    if (raw_source) {
        return;
    }
    SDLOP_SendMouseButton(down, button, SDLOP_NO_POS, SDLOP_NO_POS, ts);
}

static double fp3232(xcb_input_fp3232_t v)
{
    return (double)v.integral + (double)v.frac / 4294967296.0;
}

static float fp1616(xcb_input_fp1616_t v)
{
    return (float)v / 65536.0f;
}

static int touch_slot(uint16_t source, uint32_t detail)
{
    for (int i = 0; i < (int)SDL_arraysize(sdlop_x11.fingers); i++) {
        if (sdlop_x11.fingers[i].active && sdlop_x11.fingers[i].source == source && sdlop_x11.fingers[i].detail == detail) {
            return i;
        }
    }
    return -1;
}

static void handle_touch(xcb_input_touch_begin_event_t *te)
{
    int slot = touch_slot(te->sourceid, te->detail);
    SDL_Window *window;
    if (te->event_type == XCB_INPUT_TOUCH_BEGIN) {
        window = x11_window_from_xid(te->event);
        if (!window || slot >= 0) {
            return;
        }
        for (int i = 0; i < (int)SDL_arraysize(sdlop_x11.fingers); i++) {
            if (!sdlop_x11.fingers[i].active) {
                slot = i;
                break;
            }
        }
        if (slot < 0) {
            return; /* more simultaneous touches than we track */
        }
    } else {
        if (slot < 0) {
            return; /* began before the window existed / slot overflow */
        }
        window = sdlop_x11.fingers[slot].window;
    }
    if (window->w <= 0 || window->h <= 0) {
        return;
    }
    /* SDL3 X11: event-window pixel coordinates normalized by the window
     * size, clamped to 0..1 */
    float nx = SDL_max(0.0f, SDL_min(fp1616(te->event_x) / (float)window->w, 1.0f));
    float ny = SDL_max(0.0f, SDL_min(fp1616(te->event_y) / (float)window->h, 1.0f));
    SDL_TouchID touch = (SDL_TouchID)te->sourceid;
    SDL_FingerID finger = (SDL_FingerID)te->detail;
    Uint64 now = SDLOP_MonotonicNS();
    switch (te->event_type) {
    case XCB_INPUT_TOUCH_BEGIN:
        sdlop_x11.fingers[slot].active = true;
        sdlop_x11.fingers[slot].source = te->sourceid;
        sdlop_x11.fingers[slot].detail = te->detail;
        sdlop_x11.fingers[slot].window = window;
        sdlop_x11.fingers[slot].nx = nx;
        sdlop_x11.fingers[slot].ny = ny;
        SDLOP_SendTouch(SDL_EVENT_FINGER_DOWN, touch, finger, nx, ny, 0.0f, 0.0f, 1.0f, window->id, now);
        break;
    case XCB_INPUT_TOUCH_UPDATE: {
        float dx = nx - sdlop_x11.fingers[slot].nx;
        float dy = ny - sdlop_x11.fingers[slot].ny;
        if (dx == 0.0f && dy == 0.0f) {
            break;
        }
        sdlop_x11.fingers[slot].nx = nx;
        sdlop_x11.fingers[slot].ny = ny;
        SDLOP_SendTouch(SDL_EVENT_FINGER_MOTION, touch, finger, nx, ny, dx, dy, 1.0f, window->id, now);
        break;
    }
    case XCB_INPUT_TOUCH_END:
        sdlop_x11.fingers[slot].active = false;
        SDLOP_SendTouch(SDL_EVENT_FINGER_UP, touch, finger, nx, ny, 0.0f, 0.0f, 0.0f, window->id, now);
        break;
    default:
        break;
    }
}

/* window going away mid-sequence: its fingers are canceled */
 void x11_cancel_touches(SDL_Window *window)
{
    for (int i = 0; i < (int)SDL_arraysize(sdlop_x11.fingers); i++) {
        if (sdlop_x11.fingers[i].active && (!window || sdlop_x11.fingers[i].window == window)) {
            sdlop_x11.fingers[i].active = false;
            SDLOP_SendTouch(SDL_EVENT_FINGER_CANCELED, sdlop_x11.fingers[i].source, sdlop_x11.fingers[i].detail,
                            sdlop_x11.fingers[i].nx, sdlop_x11.fingers[i].ny, 0.0f, 0.0f, 0.0f, sdlop_x11.fingers[i].window->id,
                            SDLOP_MonotonicNS());
        }
    }
}

 void x11_handle_xi_event(xcb_ge_generic_event_t *ge, size_t size)
{
    if (ge->event_type == XCB_INPUT_TOUCH_BEGIN || ge->event_type == XCB_INPUT_TOUCH_UPDATE ||
        ge->event_type == XCB_INPUT_TOUCH_END) {
        handle_touch((xcb_input_touch_begin_event_t *)ge);
        return;
    }
    if (SDLOP_X11_Pen_HandleEvent(ge)) {
        return;
    }
    if (ge->event_type >= X11_XI_GESTURE_PINCH_BEGIN && ge->event_type <= X11_XI_GESTURE_PINCH_END) {
        handle_pinch(ge);
        return;
    }
    if (ge->event_type != XCB_INPUT_RAW_MOTION || !sdlop_x11.relative_window) {
        return;
    }
    /* only while the relative window has the input */
    if (sdlop.keyboard_focus != sdlop_x11.relative_window && !sdlop_x11.pointer_grabbed) {
        return;
    }
    xcb_input_raw_button_press_event_t *raw = (xcb_input_raw_button_press_event_t *)ge;
    if (size < sizeof(*raw)) {
        return; /* truncated event: no valuator fields to read */
    }
    if (SDLOP_X11_Pen_IsPenDevice(raw->sourceid)) {
        return; /* pens are absolute: no relative motion (stock) */
    }
    const uint32_t *mask = X11_xcb_input_raw_button_press_valuator_mask(raw);
    const size_t mask_off = (size_t)((const uint8_t *)mask - (const uint8_t *)raw);
    const size_t masks = (size_t)raw->valuators_len * sizeof(*mask);
    if (mask_off > size || masks > size - mask_off) {
        return; /* valuator mask does not fit in the event */
    }
    const xcb_input_fp3232_t *values = X11_xcb_input_raw_button_press_axisvalues_raw(raw);
    const size_t values_off = (size_t)((const uint8_t *)values - (const uint8_t *)raw);
    double dx = 0.0, dy = 0.0;
    int vi = 0;
    for (int axis = 0; axis < raw->valuators_len * 32 && axis < 16; axis++) {
        if (mask[axis / 32] & (1u << (axis % 32))) {
            if (values_off > size || (size - values_off) / sizeof(*values) <= (size_t)vi) {
                break; /* truncated axis values */
            }
            if (axis == 0) {
                dx = fp3232(values[vi]);
            } else if (axis == 1) {
                dy = fp3232(values[vi]);
            }
            vi++;
        }
    }
    if ((dx != 0.0 || dy != 0.0) && !SDLOP_RawInputIsSource()) {
        SDLOP_SendMouseMotion(SDLOP_NO_POS, SDLOP_NO_POS, (float)dx, (float)dy, SDLOP_MonotonicNS());
    }
}

/* ------------------------------------------------------------------ */
/* init / quit                                                         */
/* ------------------------------------------------------------------ */

static Uint32 x11_device_next_id(void)
{
    static Uint32 next_id = 0;
    return ++next_id;
}

/* the visual compositors treat as translucent: depth 32, TrueColor, the
 * remaining 8 bits alpha; needs a 32 bpp pixmap format for depth 32 */
static void find_argb_visual(bool order_ok)
{
    sdlop_x11.argb_visual = 0;
    const xcb_setup_t *setup = X11_xcb_get_setup(sdlop_x11.conn);
    const xcb_format_t *fmts = X11_xcb_setup_pixmap_formats(setup);
    bool bpp32 = false;
    for (int i = 0; i < X11_xcb_setup_pixmap_formats_length(setup); i++) {
        bpp32 = bpp32 || (fmts[i].depth == 32 && fmts[i].bits_per_pixel == 32);
    }
    if (!bpp32 || !order_ok) {
        return;
    }
    xcb_depth_iterator_t di = X11_xcb_screen_allowed_depths_iterator(sdlop_x11.screen);
    for (; di.rem && !sdlop_x11.argb_visual; X11_xcb_depth_next(&di)) {
        if (di.data->depth != 32) {
            continue;
        }
        xcb_visualtype_iterator_t vi = X11_xcb_depth_visuals_iterator(di.data);
        for (; vi.rem; X11_xcb_visualtype_next(&vi)) {
            if (vi.data->_class == XCB_VISUAL_CLASS_TRUE_COLOR && vi.data->red_mask == 0xff0000 &&
                vi.data->green_mask == 0x00ff00 && vi.data->blue_mask == 0x0000ff) {
                sdlop_x11.argb_visual = vi.data->visual_id;
                break;
            }
        }
    }
}

static bool find_visual_format(void)
{
    sdlop_x11.visual = sdlop_x11.screen->root_visual;
    sdlop_x11.depth = sdlop_x11.screen->root_depth;
    xcb_depth_iterator_t di = X11_xcb_screen_allowed_depths_iterator(sdlop_x11.screen);
    for (; di.rem; X11_xcb_depth_next(&di)) {
        xcb_visualtype_iterator_t vi = X11_xcb_depth_visuals_iterator(di.data);
        for (; vi.rem; X11_xcb_visualtype_next(&vi)) {
            if (vi.data->visual_id != sdlop_x11.visual) {
                continue;
            }
            bool truecolor = vi.data->_class == XCB_VISUAL_CLASS_TRUE_COLOR;
            bool xrgb = vi.data->red_mask == 0xff0000 && vi.data->green_mask == 0x00ff00 &&
                        vi.data->blue_mask == 0x0000ff;
            bool bpp32 = false;
            const xcb_setup_t *setup = X11_xcb_get_setup(sdlop_x11.conn);
            xcb_format_t *fmts = X11_xcb_setup_pixmap_formats(setup);
            int nf = X11_xcb_setup_pixmap_formats_length(setup);
            for (int i = 0; i < nf; i++) {
                if (fmts[i].depth == sdlop_x11.depth && fmts[i].bits_per_pixel == 32) {
                    bpp32 = true;
                }
            }
            const uint16_t one = 1;
            bool little = *(const uint8_t *)&one == 1;
            bool order_ok = (setup->image_byte_order == XCB_IMAGE_ORDER_LSB_FIRST) == little;
            sdlop_x11.fb_format_ok = truecolor && xrgb && bpp32 && order_ok && (sdlop_x11.depth == 24 || sdlop_x11.depth == 32);
            find_argb_visual(order_ok);
            return true;
        }
    }
    return false;
}

static bool x11_intern_atoms(void)
{
    static const char *const names[] = {
#define X11_ATOM_NAME(name) #name,
        X11_ATOM_LIST(X11_ATOM_NAME)
#undef X11_ATOM_NAME
    };
    enum { N = (int)SDL_arraysize(names) };
    xcb_intern_atom_cookie_t cookies[N];
    for (int i = 0; i < N; i++) {
        cookies[i] = X11_xcb_intern_atom(sdlop_x11.conn, 0, (uint16_t)strlen(names[i]), names[i]);
    }
    xcb_atom_t *dst = (xcb_atom_t *)&sdlop_x11.atom;
    bool ok = true;
    for (int i = 0; i < N; i++) {
        xcb_intern_atom_reply_t *r = X11_xcb_intern_atom_reply(sdlop_x11.conn, cookies[i], NULL);
        if (r) {
            dst[i] = r->atom;
            free(r);
        } else {
            ok = false;
        }
    }
    return ok;
}

 void x11_Quit(SDLop_VideoDevice *device);

 bool x11_Init(SDLop_VideoDevice *device)
{
    memset(&sdlop_x11, 0, sizeof(sdlop_x11));
    const char *display_name = getenv("DISPLAY");
    if ((!display_name || !*display_name) && !SDL_GetHint(SDL_HINT_VIDEO_DRIVER)) {
        /* probing: no X session */
        return SDL_SetError("DISPLAY not set");
    }
    if (!SDLOP_X11_LoadSymbols()) {
        return false;
    }
    sdlop_x11.conn = X11_xcb_connect(NULL, &sdlop_x11.screen_num);
    if (!sdlop_x11.conn || X11_xcb_connection_has_error(sdlop_x11.conn)) {
        if (sdlop_x11.conn) {
            X11_xcb_disconnect(sdlop_x11.conn);
            sdlop_x11.conn = NULL;
        }
        SDLOP_X11_UnloadSymbols();
        return SDL_SetError("Could not connect to X display %s", display_name ? display_name : "(null)");
    }
    const xcb_setup_t *setup = X11_xcb_get_setup(sdlop_x11.conn);
    xcb_screen_iterator_t si = X11_xcb_setup_roots_iterator(setup);
    for (int i = 0; si.rem && i < sdlop_x11.screen_num; i++) {
        X11_xcb_screen_next(&si);
    }
    if (!si.rem) {
        x11_Quit(device);
        return SDL_SetError("X screen %d does not exist", sdlop_x11.screen_num);
    }
    sdlop_x11.screen = si.data;
    sdlop_x11.root = sdlop_x11.screen->root;
    find_visual_format();
    sdlop_x11.max_request_bytes = X11_xcb_get_maximum_request_length(sdlop_x11.conn) * 4u;
    if (sdlop_x11.max_request_bytes < 4096) {
        sdlop_x11.max_request_bytes = 4096;
    }
    if (!x11_intern_atoms()) {
        x11_Quit(device);
        return SDL_SetError("Could not intern X11 atoms");
    }
    /* ICC Profiles in X Specification: the root's _ICC_PROFILE (screen 0)
     * or _ICC_PROFILE_<n> */
    {
        char icc[32];
        if (sdlop_x11.screen_num > 0) {
            snprintf(icc, sizeof(icc), "_ICC_PROFILE_%d", sdlop_x11.screen_num);
        } else {
            snprintf(icc, sizeof(icc), "_ICC_PROFILE");
        }
        xcb_intern_atom_reply_t *r = X11_xcb_intern_atom_reply(
            sdlop_x11.conn, X11_xcb_intern_atom(sdlop_x11.conn, 0, (uint16_t)strlen(icc), icc), NULL);
        sdlop_x11.icc_atom = r ? r->atom : XCB_NONE;
        free(r);
    }

    /* MIT-SHM (env SDLOP_X11_NO_SHM=1 or SDLOP_LIB_XCB_SHM=none disables) */
    if (SDLOP_X11_HAVE(SHM) && !SDLOP_HintFlag("SDLOP_X11_NO_SHM", false)) {
        const xcb_query_extension_reply_t *ext = X11_xcb_get_extension_data(sdlop_x11.conn, X11_xcb_shm_id);
        if (ext && ext->present) {
            xcb_shm_query_version_reply_t *v =
                X11_xcb_shm_query_version_reply(sdlop_x11.conn, X11_xcb_shm_query_version(sdlop_x11.conn), NULL);
            sdlop_x11.has_shm = v != NULL;
            free(v);
        }
    }

    /* SYNC >= 3.0 for _NET_WM_SYNC_REQUEST counters */
    if (SDLOP_X11_HAVE(SYNC)) {
        const xcb_query_extension_reply_t *ext = X11_xcb_get_extension_data(sdlop_x11.conn, X11_xcb_sync_id);
        if (ext && ext->present) {
            xcb_sync_initialize_reply_t *v =
                X11_xcb_sync_initialize_reply(sdlop_x11.conn, X11_xcb_sync_initialize(sdlop_x11.conn, 3, 1), NULL);
            sdlop_x11.has_sync = v && v->major_version >= 3;
            free(v);
        }
    }

    /* SHAPE >= 1.1 for input shapes (SDL_SetWindowShape, tooltips) */
    if (SDLOP_X11_HAVE(SHAPE)) {
        const xcb_query_extension_reply_t *ext = X11_xcb_get_extension_data(sdlop_x11.conn, X11_xcb_shape_id);
        if (ext && ext->present) {
            xcb_shape_query_version_reply_t *v =
                X11_xcb_shape_query_version_reply(sdlop_x11.conn, X11_xcb_shape_query_version(sdlop_x11.conn), NULL);
            sdlop_x11.has_shape = v && (v->major_version > 1 || (v->major_version == 1 && v->minor_version >= 1));
            free(v);
        }
    }

    /* XInput2 >= 2.2 for raw motion (relative mouse), touch and pens;
     * 2.4 adds touchpad gestures (the server answers with what it has) */
    if (SDLOP_X11_HAVE(XINPUT)) {
        const xcb_query_extension_reply_t *ext = X11_xcb_get_extension_data(sdlop_x11.conn, X11_xcb_input_id);
        if (ext && ext->present) {
            xcb_input_xi_query_version_reply_t *v = X11_xcb_input_xi_query_version_reply(
                sdlop_x11.conn, X11_xcb_input_xi_query_version(sdlop_x11.conn, 2, 4), NULL);
            if (v && (v->major_version > 2 || (v->major_version == 2 && v->minor_version >= 2))) {
                sdlop_x11.has_xi2 = true;
                sdlop_x11.has_xi24 = v->major_version > 2 || v->minor_version >= 4;
                sdlop_x11.xi_opcode = ext->major_opcode;
            }
            free(v);
        }
    }

    if (sdlop_x11.has_xi2) {
        SDLOP_X11_Pen_Init(sdlop_x11.xi_opcode);
    }
    x11_init_xkb();
    x11_load_keymap();
    x11_sync_repeat_info();
    x11_init_randr();
    /* root: RESOURCE_MANAGER changes (Xft.dpi) and XSETTINGS MANAGER
     * announcements (sent with StructureNotify) */
    uint32_t root_mask = XCB_EVENT_MASK_PROPERTY_CHANGE | XCB_EVENT_MASK_STRUCTURE_NOTIFY;
    X11_xcb_change_window_attributes(sdlop_x11.conn, sdlop_x11.root, XCB_CW_EVENT_MASK, &root_mask);
    SDLOP_X11_XSettings_Init();
    x11_update_displays(false);

    /* invisible cursor for relative mode: 1x1 empty bitmap */
    xcb_pixmap_t pm = X11_xcb_generate_id(sdlop_x11.conn);
    X11_xcb_create_pixmap(sdlop_x11.conn, 1, pm, sdlop_x11.root, 1, 1);
    sdlop_x11.blank_cursor = X11_xcb_generate_id(sdlop_x11.conn);
    X11_xcb_create_cursor(sdlop_x11.conn, sdlop_x11.blank_cursor, pm, pm, 0, 0, 0, 0, 0, 0, 0, 0);
    X11_xcb_free_pixmap(sdlop_x11.conn, pm);

    sdlop_x11.keyboard_id = x11_device_next_id();
    SDLOP_AddKeyboard(sdlop_x11.keyboard_id, NULL);
    sdlop_x11.mouse_id = x11_device_next_id();
    SDLOP_AddMouse(sdlop_x11.mouse_id, NULL);

    SDLOP_X11_Clipboard_Init();
    SDLOP_X11_DnD_Init();
    /* pointer barriers for SDL_SetWindowMouseRect: XFixes 5 */
    sdlop_x11.has_barriers = false;
    if (SDLOP_X11_HAVE(XFIXES)) {
        const xcb_query_extension_reply_t *ext = X11_xcb_get_extension_data(sdlop_x11.conn, X11_xcb_xfixes_id);
        if (ext && ext->present) {
            xcb_xfixes_query_version_reply_t *v = X11_xcb_xfixes_query_version_reply(
                sdlop_x11.conn, X11_xcb_xfixes_query_version(sdlop_x11.conn, 5, 0), NULL);
            sdlop_x11.has_barriers = v && v->major_version >= 5;
            free(v);
        }
    }

    x11_flush();
    SDL_LogInfo(SDL_LOG_CATEGORY_VIDEO,
                "SDLop x11: %s, %d display(s), shm=%d xkb=%d%s xi2=%d randr=%d%s scale=%g",
                display_name ? display_name : "(default)", sdlop_x11.num_monitors, sdlop_x11.has_shm, sdlop_x11.has_xkb,
                sdlop_x11.detectable_repeat ? "(detectable-repeat)" : "", sdlop_x11.has_xi2, sdlop_x11.has_randr,
                sdlop_x11.randr_monitors ? "(1.5)" : "", sdlop_x11.content_scale);
    return true;
}

 void x11_Quit(SDLop_VideoDevice *device)
{
    (void)device;
    x11_destroy_barriers();
    SDLOP_X11_GL_Quit(); /* also releases libEGL */
    for (int i = 0; i < sdlop_x11.num_monitors; i++) {
        SDLOP_DelDisplay(sdlop_x11.monitors[i].display_id, false);
    }
    sdlop_x11.num_monitors = 0;
    SDLOP_X11_Clipboard_Quit();
    SDLOP_X11_DnD_Quit();
    SDLOP_X11_XSettings_Quit();
    SDLOP_X11_XIM_Quit();
    SDLOP_X11_Pen_Quit();
    free(sdlop_x11.peeked);
    sdlop_x11.peeked = NULL;
    if (sdlop_x11.conn) {
        if (sdlop_x11.blank_cursor) {
            X11_xcb_free_cursor(sdlop_x11.conn, sdlop_x11.blank_cursor);
        }
        for (size_t i = 0; i < SDL_arraysize(sdlop_x11.hit_test_cursors); i++) {
            if (sdlop_x11.hit_test_cursors[i]) {
                X11_xcb_free_cursor(sdlop_x11.conn, sdlop_x11.hit_test_cursors[i]);
            }
        }
        if (sdlop_x11.cursor_theme) {
            sdlop_xcursor_theme_destroy(sdlop_x11.cursor_theme);
        }
        X11_xcb_flush(sdlop_x11.conn);
        X11_xcb_disconnect(sdlop_x11.conn);
    }
    memset(&sdlop_x11, 0, sizeof(sdlop_x11));
    SDLOP_X11_UnloadSymbols();
}
