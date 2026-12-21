/*
  SDLop - X11 event dispatch (events), split from sdlop_x11.c
  (SDL3 layout: src/video/x11/SDL_x11event.c).

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/

#include "sdlop_x11_internal.h"
#include "internal/scancode_evdev.h"
#include "internal/sdlop_xkb_dyn.h"
#include "../sdlop_xcursor.h"

#include <errno.h>
#include <poll.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ipc.h>
#include <sys/shm.h>
#include <unistd.h>


/* ------------------------------------------------------------------ */
/* event dispatch                                                      */
/* ------------------------------------------------------------------ */

static void handle_configure(SDL_Window *window, xcb_configure_notify_event_t *ce, bool synthetic)
{
    X11WindowData *wd = wdata(window);
    if (wd->sync_state == SYNC_REQUESTED) {
        wd->sync_state = SYNC_CONFIGURED;
    }
    int x = ce->x, y = ce->y;
    if (!synthetic && wd->parent != x11.root) {
        /* real events are relative to the WM frame; synthetic ones (sent
         * by the WM, ICCCM 4.1.5) already carry root coordinates */
        xcb_translate_coordinates_reply_t *tr = X11_xcb_translate_coordinates_reply(
            x11.conn, X11_xcb_translate_coordinates(x11.conn, wd->xid, x11.root, 0, 0), NULL);
        if (tr) {
            x = tr->dst_x;
            y = tr->dst_y;
            free(tr);
        }
    }
    /* compare against both the last confirmed geometry and the app's view
     * (window->w/h already hold a pending SDL_SetWindowSize request) */
    bool size_changed = ce->width != wd->cfg_w || ce->height != wd->cfg_h ||
                        ce->width != window->w || ce->height != window->h;
    bool pos_changed = x != wd->cfg_x || y != wd->cfg_y || x != window->x || y != window->y;
    wd->cfg_x = x;
    wd->cfg_y = y;
    wd->cfg_w = ce->width;
    wd->cfg_h = ce->height;
    wd->cfg_known = true;

    if (size_changed && ce->width > 0 && ce->height > 0) {
        window->w = ce->width;
        window->h = ce->height;
        /* no reallocation here: the window surface follows the size at the
         * next SDL_GetWindowSurface / SDL_UpdateWindowSurface
         * (x11_ResizeWindowFramebuffer), once per burst of ConfigureNotify */
        SDLOP_SendWindowEvent(window, SDL_EVENT_WINDOW_RESIZED, window->w, window->h);
        SDLOP_SendWindowEvent(window, SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED, window->w, window->h);
        SDLOP_SendWindowEvent(window, SDL_EVENT_WINDOW_SAFE_AREA_CHANGED, 0, 0);
    }
    if (pos_changed) {
        window->x = x;
        window->y = y;
        SDLOP_SendWindowEvent(window, SDL_EVENT_WINDOW_MOVED, x, y);
    }
}

static void handle_client_message(SDL_Window *window, xcb_client_message_event_t *cm)
{
    if (cm->type != x11.atom.WM_PROTOCOLS) {
        return;
    }
    xcb_atom_t proto = cm->data.data32[0];
    if (proto == x11.atom.WM_DELETE_WINDOW) {
        SDLOP_SendWindowEvent(window, SDL_EVENT_WINDOW_CLOSE_REQUESTED, 0, 0);
    } else if (proto == x11.atom._NET_WM_SYNC_REQUEST) {
        /* data: protocol, timestamp, value low, value high */
        X11WindowData *wd = wdata(window);
        if (wd && wd->sync_counter) {
            wd->sync_value.lo = cm->data.data32[2];
            wd->sync_value.hi = (int32_t)cm->data.data32[3];
            wd->sync_state = SYNC_REQUESTED;
        }
    } else if (proto == x11.atom._NET_WM_PING) {
        /* EWMH: answer by bouncing the message to the root */
        X11Event32 reply;
        memset(&reply, 0, sizeof(reply));
        reply.client = *cm;
        reply.client.response_type = XCB_CLIENT_MESSAGE;
        reply.client.window = x11.root;
        send_to_root(&reply);
        x11_flush();
    }
}

 void x11_dispatch(xcb_generic_event_t *ev)
{
    uint8_t type = ev->response_type & 0x7f;
    bool synthetic = (ev->response_type & 0x80) != 0;

    if (type == 0) {
        xcb_generic_error_t *err = (xcb_generic_error_t *)ev;
        SDL_LogDebug(SDL_LOG_CATEGORY_VIDEO, "SDLop x11: X error %d (request %d.%d)", err->error_code,
                     err->major_code, err->minor_code);
        return;
    }
    if (x11.has_xkb && type == x11.xkb_event_base) {
        handle_xkb_event(ev);
        return;
    }
    if (SDLOP_X11_Clipboard_HandleEvent(ev) || SDLOP_X11_DnD_HandleEvent(ev)) {
        return;
    }
    bool settings_changed = false;
    if (SDLOP_X11_XSettings_HandleEvent(ev, &settings_changed)) {
        if (settings_changed) {
            x11.displays_dirty = true; /* the content scale may follow them */
        }
        return;
    }
    if (x11.has_randr && (type == x11.randr_event_base + XCB_RANDR_SCREEN_CHANGE_NOTIFY ||
                          type == x11.randr_event_base + XCB_RANDR_NOTIFY)) {
        x11.displays_dirty = true;
        return;
    }

    switch (type) {
    case XCB_KEY_PRESS:
    case XCB_KEY_RELEASE:
        handle_key((xcb_key_press_event_t *)ev, type == XCB_KEY_PRESS, false);
        break;
    case XCB_BUTTON_PRESS:
    case XCB_BUTTON_RELEASE:
        handle_button((xcb_button_press_event_t *)ev, type == XCB_BUTTON_PRESS);
        break;
    case XCB_MOTION_NOTIFY:
        handle_motion((xcb_motion_notify_event_t *)ev);
        break;
    case XCB_ENTER_NOTIFY: {
        xcb_enter_notify_event_t *en = (xcb_enter_notify_event_t *)ev;
        SDL_Window *window = window_from_xid(en->event);
        if (window && en->mode == XCB_NOTIFY_MODE_UNGRAB) {
            sdlop.pointer_grabbed_elsewhere = false; /* someone's pointer grab ended */
        }
        if (!window || (en->mode == XCB_NOTIFY_MODE_GRAB && sdlop.mouse_focus == window)) {
            break;
        }
        x11.pointer_focus = window;
        if (sdlop.mouse_focus != window) {
            sdlop.mouse_focus = window;
            window->flags |= SDL_WINDOW_MOUSE_FOCUS;
            sdlop.mouse_has_position = false;
            SDLOP_SendWindowEvent(window, SDL_EVENT_WINDOW_MOUSE_ENTER, 0, 0);
        }
        if (x11.relative_window != window) {
            update_hit_test(window, en->event_x, en->event_y, false);
        }
        if (x11.relative_window == window) {
            /* relative mode: no absolute position */
        } else if (SDLOP_RawInputIsSource()) {
            sdlop.mouse_x = en->event_x; /* anchor only; evdev sends motion */
            sdlop.mouse_y = en->event_y;
            sdlop.mouse_has_position = true;
        } else {
            SDLOP_SendMouseMotion((float)en->event_x, (float)en->event_y, 0.0f, 0.0f, SDLOP_MonotonicNS());
        }
        break;
    }
    case XCB_LEAVE_NOTIFY: {
        xcb_leave_notify_event_t *lv = (xcb_leave_notify_event_t *)ev;
        SDL_Window *window = window_from_xid(lv->event);
        if (window && lv->mode == XCB_NOTIFY_MODE_GRAB && !x11.pointer_grabbed && !x11.confine_window) {
            /* another client (WM move/menu, ...) grabbed the pointer: the
               server sends us nothing until it ends, nor may raw input */
            sdlop.pointer_grabbed_elsewhere = true;
            SDLOP_RawInputResetPointerFrame();
        }
        /* grabs (WM moves, our relative grab) and moves into child
         * windows are not real leaves (SDL3 filter) */
        if (!window || lv->mode == XCB_NOTIFY_MODE_GRAB || lv->mode == XCB_NOTIFY_MODE_UNGRAB ||
            lv->detail == XCB_NOTIFY_DETAIL_INFERIOR || x11.relative_window == window) {
            break;
        }
        if (x11.pointer_focus == window) {
            x11.pointer_focus = NULL;
        }
        if (sdlop.mouse_focus == window) {
            window->flags &= ~SDL_WINDOW_MOUSE_FOCUS;
            sdlop.mouse_focus = NULL;
            SDLOP_RawInputResetPointerFrame();
            SDLOP_SendWindowEvent(window, SDL_EVENT_WINDOW_MOUSE_LEAVE, 0, 0);
        }
        break;
    }
    case XCB_FOCUS_IN:
    case XCB_FOCUS_OUT: {
        xcb_focus_in_event_t *fe = (xcb_focus_in_event_t *)ev;
        SDL_Window *window = window_from_xid(fe->event);
        if (window && fe->mode == XCB_NOTIFY_MODE_GRAB) {
            /* FocusOut(Grab): someone else's keyboard grab (screen locker,
               WM switcher) - key events go there, raw ones must too.
               FocusIn(Grab): the grab is on one of our windows (ours). */
            sdlop.keyboard_grabbed_elsewhere = (type == XCB_FOCUS_OUT) && !x11.keyboard_grab_window;
            if (sdlop.keyboard_grabbed_elsewhere) { sdlop.repeat_active = false; }
        } else if (window && fe->mode == XCB_NOTIFY_MODE_UNGRAB) {
            sdlop.keyboard_grabbed_elsewhere = false;
        } else if (window && type == XCB_FOCUS_IN) {
            sdlop.keyboard_grabbed_elsewhere = false;
        }
        if (!window || fe->mode == XCB_NOTIFY_MODE_GRAB || fe->mode == XCB_NOTIFY_MODE_UNGRAB ||
            fe->detail == XCB_NOTIFY_DETAIL_INFERIOR || fe->detail == XCB_NOTIFY_DETAIL_POINTER) {
            break;
        }
        if (type == XCB_FOCUS_IN) {
            set_keyboard_focus(window);
            x11_sync_xkb_state();
            X11WindowData *wd = wdata(window);
            if (x11.relative_window == window && !x11.pointer_grabbed && wd->want_grab) {
                grab_pointer(window);
            }
            if (wd->mouse_grab && x11.confine_window != window && x11.relative_window != window) {
                confine_pointer(window);
            }
            if (wd->keyboard_grab && x11.keyboard_grab_window != window) {
                grab_keyboard(window);
            }
            if (wd->pending_move) {
                wd->pending_move = false;
                send_moveresize(window, wd->pending_move_x, wd->pending_move_y, NET_WM_MOVERESIZE_MOVE);
            }
        } else if (sdlop.keyboard_focus == window) {
            set_keyboard_focus(NULL);
        }
        break;
    }
    case XCB_EXPOSE: {
        xcb_expose_event_t *ex = (xcb_expose_event_t *)ev;
        SDL_Window *window = window_from_xid(ex->window);
        if (!window) {
            break;
        }
        X11WindowData *wd = wdata(window);
        if (wd->pixels && !wd->gl_active) {
            fb_put(wd, ex->x, ex->y, ex->width, ex->height);
        }
        if (ex->count == 0) {
            if (wd->pixels && !wd->gl_active) {
                x11_flush();
            }
            SDLOP_SendWindowEvent(window, SDL_EVENT_WINDOW_EXPOSED, 0, 0);
        }
        break;
    }
    case XCB_CONFIGURE_NOTIFY: {
        xcb_configure_notify_event_t *ce = (xcb_configure_notify_event_t *)ev;
        SDL_Window *window = window_from_xid(ce->window);
        if (window && ce->event == ce->window) {
            handle_configure(window, ce, synthetic);
        }
        break;
    }
    case XCB_REPARENT_NOTIFY: {
        xcb_reparent_notify_event_t *rp = (xcb_reparent_notify_event_t *)ev;
        SDL_Window *window = window_from_xid(rp->window);
        if (window) {
            wdata(window)->parent = rp->parent;
        }
        break;
    }
    case XCB_MAP_NOTIFY: {
        xcb_map_notify_event_t *mn = (xcb_map_notify_event_t *)ev;
        SDL_Window *window = window_from_xid(mn->window);
        if (window && mn->event == mn->window) {
            wdata(window)->mapped = true;
        }
        break;
    }
    case XCB_UNMAP_NOTIFY: {
        xcb_unmap_notify_event_t *un = (xcb_unmap_notify_event_t *)ev;
        SDL_Window *window = window_from_xid(un->window);
        if (window && un->event == un->window && !synthetic) {
            wdata(window)->mapped = false;
            if (x11.relative_window == window && x11.pointer_grabbed) {
                x11.pointer_grabbed = false; /* the server released it */
                wdata(window)->want_grab = true;
            }
        }
        break;
    }
    case XCB_PROPERTY_NOTIFY: {
        xcb_property_notify_event_t *pn = (xcb_property_notify_event_t *)ev;
        if (pn->window == x11.root) {
            if (pn->atom == x11.atom.RESOURCE_MANAGER) {
                x11.displays_dirty = true; /* Xft.dpi may have changed */
            } else if (pn->atom == x11.icc_atom && x11.icc_atom) {
                /* all windows live on this screen */
                for (SDL_Window *w = sdlop.windows; w; w = w->next) {
                    if (wdata(w)) {
                        SDLOP_SendWindowEvent(w, SDL_EVENT_WINDOW_ICCPROF_CHANGED, 0, 0);
                    }
                }
            }
            break;
        }
        SDL_Window *window = window_from_xid(pn->window);
        if (window && (pn->atom == x11.atom._NET_WM_STATE || pn->atom == x11.atom.WM_STATE)) {
            refresh_wm_state(window);
        }
        break;
    }
    case XCB_CLIENT_MESSAGE: {
        xcb_client_message_event_t *cm = (xcb_client_message_event_t *)ev;
        SDL_Window *window = window_from_xid(cm->window);
        if (window) {
            handle_client_message(window, cm);
        }
        break;
    }
    case XCB_MAPPING_NOTIFY:
        if (!x11.has_xkb) {
            x11.keymap_dirty = true; /* core keyboard mapping changed */
        }
        break;
    case XCB_GE_GENERIC: {
        xcb_ge_generic_event_t *ge = (xcb_ge_generic_event_t *)ev;
        if (x11.has_xi2 && ge->extension == x11.xi_opcode) {
            const size_t size = 36 + (size_t)ge->length * 4; /* + xcb's full_sequence */
            handle_xi_event(ge, size);
        }
        break;
    }
    default:
        break;
    }
}

 void x11_PumpEvents(SDLop_VideoDevice *device, int timeout_ms)
{
    (void)device;
    if (!x11.conn || x11.dead) {
        return;
    }
    X11_xcb_flush(x11.conn);

    if (timeout_ms > 0 && !x11.peeked) {
        /* only sleep when xcb has nothing queued: replies read by earlier
         * roundtrips may have pulled events off the socket already */
        x11.peeked = X11_xcb_poll_for_queued_event(x11.conn);
        if (!x11.peeked) {
            struct pollfd pfd[2] = { { X11_xcb_get_file_descriptor(x11.conn), POLLIN, 0 },
                                     { SDLOP_X11_XIM_GetFD(), POLLIN, 0 } };
            poll(pfd, pfd[1].fd >= 0 ? 2 : 1, timeout_ms);
        }
    }

    /* drain completely: xcb_poll_for_event reads the socket and returns
     * queued events first, so nothing is left behind the fd */
    for (;;) {
        xcb_generic_event_t *ev = x11.peeked;
        x11.peeked = NULL;
        if (!ev) {
            ev = X11_xcb_poll_for_event(x11.conn);
        }
        if (!ev) {
            break;
        }
        x11_dispatch(ev);
        free(ev);
    }

    if (X11_xcb_connection_has_error(x11.conn)) {
        /* X server went away (SDL3 would exit from the IO error handler) */
        x11.dead = true;
        SDL_SetError("X11 connection lost");
        SDLOP_SendQuitEvent();
        return;
    }
    SDLOP_X11_XIM_Pump(); /* input method replies: commits, preedit, keys handed back */
    if (x11.keymap_dirty) {
        x11.keymap_dirty = false;
        x11_load_keymap();
    }
    if (x11.displays_dirty) {
        x11.displays_dirty = false;
        x11_update_displays(true);
    }
    x11_update_barriers(); /* focus, mapping, geometry may have moved */
    if (sdlop.suspend_screensaver) {
        /* SDL3 X11: XResetScreenSaver every 30 s while inhibited */
        Uint64 now = SDLOP_MonotonicNS();
        if (now - x11.screensaver_reset_ns >= 30ull * 1000000000ull) {
            x11.screensaver_reset_ns = now;
            X11_xcb_force_screen_saver(x11.conn, XCB_SCREEN_SAVER_RESET);
        }
    }
    X11_xcb_flush(x11.conn);
    SDLOP_KeyboardProcessRepeats();
}

/* text input: XIM (sdlop_x11_xim.c) */
static bool x11_StartTextInput(SDLop_VideoDevice *device, SDL_Window *window, SDL_PropertiesID props)
{
    (void)device;
    (void)props;
    return SDLOP_X11_XIM_Start(window);
}

static bool x11_StopTextInput(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    return SDLOP_X11_XIM_Stop(window);
}

static bool x11_UpdateTextInputArea(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    return SDLOP_X11_XIM_UpdateArea(window);
}

static bool x11_ClearComposition(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    return SDLOP_X11_XIM_ClearComposition(window);
}

static int x11_GetEventFD(SDLop_VideoDevice *device)
{
    (void)device;
    if (!x11.conn || x11.dead) {
        return -1;
    }
    return X11_xcb_get_file_descriptor(x11.conn);
}

SDLop_VideoDevice SDLop_x11_device = {
    "x11",
    x11_Init,
    x11_Quit,
    x11_CreateWindow,
    x11_DestroyWindow,
    x11_ShowWindow,
    x11_HideWindow,
    x11_SetWindowTitle,
    x11_SetWindowSize,
    x11_SetWindowPosition,
    x11_MinimizeWindow,
    x11_MaximizeWindow,
    x11_RestoreWindow,
    x11_SetWindowFullscreen,
    x11_RaiseWindow,
    x11_SetWindowClearColor,
    x11_SetWindowRelativeMouseMode,
    x11_PumpEvents,
    x11_GetEventFD,

    /* software surface: MIT-SHM, xcb_put_image fallback */
    x11_CreateWindowFramebuffer,
    x11_UpdateWindowFramebuffer,
    x11_DestroyWindowFramebuffer,

    /* OpenGL via EGL (EGL_PLATFORM_XCB_EXT, EGL_PLATFORM_X11_EXT fallback) */
    SDLOP_X11_GL_CreateContext,
    SDLOP_X11_GL_MakeCurrent,
    SDLOP_X11_GL_SwapBuffers,
    SDLOP_X11_GL_DeleteContext,
    SDLOP_X11_GL_GetProcAddress,
    SDLOP_X11_GL_SetSwapInterval,
    SDLOP_X11_GL_GetSwapInterval,
    .GL_GetAttribute = NULL,

    /* Vulkan (VK_KHR_xcb_surface) */
    SDLOP_X11_Vulkan_CreateSurface,
    SDLOP_X11_Vulkan_GetInstanceExtensions,

    /* optional hooks */
    .Vulkan_GetPresentationSupport = SDLOP_X11_Vulkan_GetPresentationSupport,
    .supports_popups = true,
    .window_system_input = true,
    .EGL_GetDisplay = SDLOP_X11_EGL_GetDisplay,
    .EGL_GetConfig = SDLOP_X11_EGL_GetConfig,
    .EGL_GetWindowSurface = SDLOP_X11_EGL_GetWindowSurface,
    .SetWindowMinimumSize = x11_UpdateSizeHints,
    .SetWindowMaximumSize = x11_UpdateSizeHints,
    .SetWindowAspectRatio = x11_UpdateSizeHints,
    .GetWindowBordersSize = x11_GetWindowBordersSize,
    .SetWindowOpacity = x11_SetWindowOpacity,
    .SetWindowParent = x11_SetWindowParent,
    .SetWindowHitTest = x11_SetWindowHitTest,
    .ShowWindowSystemMenu = x11_ShowWindowSystemMenu,
    .UpdateWindowShape = x11_UpdateWindowShape,
    .GetWindowICCProfile = x11_GetWindowICCProfile,
    .SetDisplayMode = x11_SetDisplayMode,
    .SetWindowModal = x11_SetWindowModal,
    .SetWindowBordered = x11_SetWindowBordered,
    .SetWindowResizable = x11_SetWindowResizable,
    .SetWindowAlwaysOnTop = x11_SetWindowAlwaysOnTop,
    .SetWindowIcon = x11_SetWindowIcon,
    .SetWindowMouseGrab = x11_SetWindowMouseGrab,
    .SetWindowKeyboardGrab = x11_SetWindowKeyboardGrab,
    .SetWindowMouseRect = x11_SetWindowMouseRect,
    .FlashWindow = x11_FlashWindow,
    .SyncWindow = x11_SyncWindow,
    .SetWindowFocusable = x11_SetWindowFocusable,
    .SuspendScreenSaver = x11_SuspendScreenSaver,
    .CreateCursor = x11_CreateCursor,
    .FreeCursor = x11_FreeCursor,
    .ShowCursor = x11_ShowCursor,
    .WarpMouse = x11_WarpMouse,
    .WarpMouseGlobal = x11_WarpMouseGlobal,
    .CaptureMouse = x11_CaptureMouse,
    .GetGlobalMouseState = x11_GetGlobalMouseState,
    .SetClipboardData = SDLOP_X11_SetClipboardData,
    .GetClipboardData = SDLOP_X11_GetClipboardData,
    .HasClipboardData = SDLOP_X11_HasClipboardData,
    .GetTextMimeTypes = SDLOP_X11_GetTextMimeTypes,
    .SetPrimarySelectionText = SDLOP_X11_SetPrimarySelectionText,
    .GetPrimarySelectionText = SDLOP_X11_GetPrimarySelectionText,
    .HasPrimarySelectionText = SDLOP_X11_HasPrimarySelectionText,
    .AcceptDragAndDrop = SDLOP_X11_AcceptDragAndDrop,
    .StartTextInput = x11_StartTextInput,
    .StopTextInput = x11_StopTextInput,
    .UpdateTextInputArea = x11_UpdateTextInputArea,
    .ResizeWindowFramebuffer = x11_ResizeWindowFramebuffer,
    .ClearComposition = x11_ClearComposition,
};
