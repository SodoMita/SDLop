/*
  SDLop - Windows window procedure, split from sdlop_windows.c (SDL3 layout).

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/

#include "internal/sdlop_internal.h"
#include "internal/sdlop_win32_keymap.h"

#ifdef _WIN32

#include "sdlop_windows.h"

#include <windowsx.h>
#include <imm.h>
#include <shellapi.h>

/* ------------------------------------------------------------------ */
/* Window procedure                                                    */
/* ------------------------------------------------------------------ */

 void update_metrics(SDL_Window *window)
{
    SDLop_Win32WindowData *data = (SDLop_Win32WindowData *)window->driverdata;
    if (!data || !data->hwnd) {
        return;
    }
    RECT rc;
    if (GetClientRect(data->hwnd, &rc)) {
        const int w = rc.right - rc.left;
        const int h = rc.bottom - rc.top;
        if (w != window->w || h != window->h) {
            window->w = w;
            window->h = h;
            SDLOP_SendWindowEvent(window, SDL_EVENT_WINDOW_RESIZED, w, h);
            SDLOP_SendWindowEvent(window, SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED, w, h);
        }
    }
    POINT pt = { 0, 0 };
    if (ClientToScreen(data->hwnd, &pt)) {
        window->x = pt.x;
        window->y = pt.y;
    }
}

/* Drop the cursor clip, but only if we are the ones who set it: another
 * window (or another application) may own it right now. */
 void release_cursor_clip(SDLop_Win32WindowData *data)
{
    RECT current;
    if (GetClipCursor(&current) && EqualRect(&current, &data->cursor_clipped_rect)) {
        ClipCursor(NULL);
        SDL_zero(data->cursor_clipped_rect);
    }
}

/* Put the clip back after focus returns, for whichever mode wants one. */
static void restore_cursor_clip(SDL_Window *window)
{
    SDLop_Win32WindowData *data = (SDLop_Win32WindowData *)window->driverdata;
    if (!data || !data->hwnd) {
        return;
    }
    if (window->flags & SDL_WINDOW_MOUSE_RELATIVE_MODE) {
        RECT rc;
        GetClientRect(data->hwnd, &rc);
        MapWindowPoints(data->hwnd, NULL, (POINT *)&rc, 2);
        ClipCursor(&rc);
        /* Record it, or release_cursor_clip() compares against an all-zero
         * rect, never matches, and leaves the OS cursor trapped after focus
         * is lost. */
        data->cursor_clipped_rect = rc;
        SetCapture(data->hwnd);
    } else if (window->flags & SDL_WINDOW_MOUSE_GRABBED) {
        RECT rc;
        GetWindowRect(data->hwnd, &rc);
        ClipCursor(&rc);
        data->cursor_clipped_rect = rc;
        SetCapture(data->hwnd);
    } else if (window->mouse_rect.w > 0 && window->mouse_rect.h > 0) {
        RECT clip;
        clip.left = window->mouse_rect.x;
        clip.top = window->mouse_rect.y;
        clip.right = clip.left + window->mouse_rect.w;
        clip.bottom = clip.top + window->mouse_rect.h;
        MapWindowPoints(data->hwnd, NULL, (POINT *)&clip, 2);
        ClipCursor(&clip);
        data->cursor_clipped_rect = clip;
    }
}

 void set_focus(SDL_Window *window, bool focused)
{
    SDLop_Win32WindowData *data = (SDLop_Win32WindowData *)window->driverdata;
    if (focused) {
        if (sdlop.keyboard_focus != window) {
            sdlop.keyboard_focus = window;
            window->flags |= SDL_WINDOW_INPUT_FOCUS;
            SDLOP_SendWindowEvent(window, SDL_EVENT_WINDOW_FOCUS_GAINED, 0, 0);
            /* SDL3 re-confines on activation: Alt-Tab back into a grabbed or
             * relative-mode game and the cursor is captured again. */
            restore_cursor_clip(window);
        }
    } else if (sdlop.keyboard_focus == window) {
        sdlop.keyboard_focus = NULL;
        window->flags &= ~SDL_WINDOW_INPUT_FOCUS;
        SDLOP_SendWindowEvent(window, SDL_EVENT_WINDOW_FOCUS_LOST, 0, 0);
        /* Keys/buttons released while another window has focus never reach
         * us; without this resync they stay stuck down forever. SDL3's
         * WIN_UpdateFocus does the same reset. */
        SDL_ResetKeyboard();
        for (Uint8 btn = 1; btn <= SDL_BUTTON_X2; btn++) {
            if (sdlop.mouse_buttons & SDL_BUTTON_MASK(btn)) {
                SDLOP_SendMouseButton(false, btn, SDLOP_NO_POS, SDLOP_NO_POS, 0);
            }
        }
        /* Never leave the pointer trapped in an inactive window (SDL3 does
         * the same in WIN_UpdateFocus). */
        if (data) {
            release_cursor_clip(data);
        }
    }
}

 void set_mouse_focus(SDL_Window *window, bool focused)
{
    if (focused) {
        if (sdlop.mouse_focus != window) {
            sdlop.mouse_focus = window;
            window->flags |= SDL_WINDOW_MOUSE_FOCUS;
            SDLOP_SendWindowEvent(window, SDL_EVENT_WINDOW_MOUSE_ENTER, 0, 0);
        }
    } else if (sdlop.mouse_focus == window) {
        sdlop.mouse_focus = NULL;
        window->flags &= ~SDL_WINDOW_MOUSE_FOCUS;
        SDLOP_SendWindowEvent(window, SDL_EVENT_WINDOW_MOUSE_LEAVE, 0, 0);
    }
}

/* SDL button numbering: 1 = left, 2 = middle, 3 = right (SDL3 order) */
static Uint8 mouse_button_from_msg(const MSG *msg)
{
    switch (msg->message) {
    case WM_LBUTTONDOWN:
    case WM_LBUTTONUP:
    case WM_LBUTTONDBLCLK:
        return SDL_BUTTON_LEFT;
    case WM_MBUTTONDOWN:
    case WM_MBUTTONUP:
    case WM_MBUTTONDBLCLK:
        return SDL_BUTTON_MIDDLE;
    case WM_RBUTTONDOWN:
    case WM_RBUTTONUP:
    case WM_RBUTTONDBLCLK:
        return SDL_BUTTON_RIGHT;
    case WM_XBUTTONDOWN:
    case WM_XBUTTONUP:
    case WM_XBUTTONDBLCLK:
        return (HIWORD(msg->wParam) == XBUTTON1) ? SDL_BUTTON_X1 : SDL_BUTTON_X2;
    default:
        return 0;
    }
}

static bool is_button_down_msg(const MSG *msg)
{
    switch (msg->message) {
    case WM_LBUTTONDOWN:
    case WM_MBUTTONDOWN:
    case WM_RBUTTONDOWN:
    case WM_XBUTTONDOWN:
        return true;
    default:
        return false;
    }
}

 void send_mouse_button(const MSG *msg)
{
    const Uint8 button = mouse_button_from_msg(msg);
    if (!button) {
        return;
    }
    const float x = (float)GET_X_LPARAM(msg->lParam);
    const float y = (float)GET_Y_LPARAM(msg->lParam);
    SDLOP_SendMouseButton(is_button_down_msg(msg), button, x, y, timestamp_from_msg());
}

 void send_mouse_motion(const MSG *msg, bool relative)
{
    if (relative) {
        RAWMOUSE *raw = NULL;
        /* WM_INPUT carries the raw packet in lParam */
        UINT size = 0;
        GetRawInputData((HRAWINPUT)msg->lParam, RID_INPUT, NULL, &size, sizeof(RAWINPUTHEADER));
        BYTE stackbuf[256];
        BYTE *buf = size <= sizeof(stackbuf) ? stackbuf : (BYTE *)SDL_malloc(size);
        if (buf && GetRawInputData((HRAWINPUT)msg->lParam, RID_INPUT, buf, &size, sizeof(RAWINPUTHEADER)) == size) {
            raw = &((RAWINPUT *)buf)->data.mouse;
            if ((raw->usFlags & MOUSE_MOVE_ABSOLUTE) == 0 && (raw->lLastX || raw->lLastY)) {
                const float xrel = (float)raw->lLastX;
                const float yrel = (float)raw->lLastY;
                SDLOP_SendMouseMotion(SDLOP_NO_POS, SDLOP_NO_POS, xrel, yrel, timestamp_from_msg());
            }
        }
        if (buf != stackbuf) {
            SDL_free(buf);
        }
        return;
    }
    SDLOP_SendMouseMotion((float)GET_X_LPARAM(msg->lParam), (float)GET_Y_LPARAM(msg->lParam),
                          0.0f, 0.0f, timestamp_from_msg());
}

 void handle_size(SDL_Window *window, WPARAM wparam)
{
    SDLop_Win32WindowData *data = (SDLop_Win32WindowData *)window->driverdata;
    SDLOP_MUTEX_LOCK(&data->surfacelock);
    update_metrics(window);
    /* the DIB belongs to the old size; SDL3 recreates it lazily */
    if (data->surface) {
        data->surface_dirty = true;
    }
    SDLOP_MUTEX_UNLOCK(&data->surfacelock);
    if (wparam == SIZE_MAXIMIZED && !(window->flags & SDL_WINDOW_MAXIMIZED)) {
        window->flags |= SDL_WINDOW_MAXIMIZED;
        SDLOP_SendWindowEvent(window, SDL_EVENT_WINDOW_MAXIMIZED, 0, 0);
    } else if (wparam == SIZE_MINIMIZED) {
        if (!(window->flags & SDL_WINDOW_MINIMIZED)) {
            window->flags |= SDL_WINDOW_MINIMIZED;
            SDLOP_SendWindowEvent(window, SDL_EVENT_WINDOW_MINIMIZED, 0, 0);
        }
    } else if (wparam == SIZE_RESTORED) {
        if (window->flags & (SDL_WINDOW_MAXIMIZED | SDL_WINDOW_MINIMIZED)) {
            window->flags &= ~(SDL_WINDOW_MAXIMIZED | SDL_WINDOW_MINIMIZED);
            SDLOP_SendWindowEvent(window, SDL_EVENT_WINDOW_RESTORED, 0, 0);
        }
    }
}

/* SDL_SetWindowAspectRatio() has no Win32 equivalent: WM_GETMINMAXINFO can
 * only express min/max tracking sizes, not a ratio, so the constraint is
 * applied while the user drags, in WM_SIZING. Only the client area counts,
 * so the frame is taken back out before the ratio is measured. */
 void win32_constrain_aspect(SDL_Window *window, RECT *rect)
{
    SDLop_Win32WindowData *data = (SDLop_Win32WindowData *)window->driverdata;
    if (!data || !data->hwnd) {
        return;
    }
    if (window->min_aspect <= 0.0f && window->max_aspect <= 0.0f) {
        return;
    }

    /* How much frame this window adds around a client area. AdjustWindowRectEx
     * on an empty rect returns the frame as negative left/top offsets. */
    RECT zero = { 0, 0, 0, 0 };
    SDLOP_Win32AdjustWindowRect(window, &zero);
    const int border_w = -zero.left + zero.right;
    const int border_h = -zero.top + zero.bottom;
    int cw = (rect->right - rect->left) - border_w;
    int ch = (rect->bottom - rect->top) - border_h;
    if (cw <= 0 || ch <= 0) {
        return;
    }

    const float aspect = (float)cw / (float)ch;
    if (window->min_aspect > 0.0f && aspect < window->min_aspect) {
        ch = (int)SDL_lroundf((float)cw / window->min_aspect);
    } else if (window->max_aspect > 0.0f && aspect > window->max_aspect) {
        cw = (int)SDL_lroundf((float)ch * window->max_aspect);
    } else {
        return;
    }

    /* the frame that client area needs, keeping the top-left corner */
    RECT want = { 0, 0, cw, ch };
    SDLOP_Win32AdjustWindowRect(window, &want);
    rect->right = rect->left + (want.right - want.left);
    rect->bottom = rect->top + (want.bottom - want.top);
}

/* SDL_SetWindowHitTest(): called from WM_NCHITTEST for every point the window
 * manager asks about. Returns false when the application has no opinion, so
 * the caller falls through to DefWindowProc (the frame's own hit testing). */
 bool win32_run_hit_test(SDL_Window *window, LPARAM lparam, LRESULT *result)
{
    SDL_Point point;
    POINT screen_point;
    SDL_HitTestResult rc;

    if (!window || !window->hit_test) {
        return false;
    }
    screen_point.x = GET_X_LPARAM(lparam);
    screen_point.y = GET_Y_LPARAM(lparam);
    if (!ScreenToClient(((SDLop_Win32WindowData *)window->driverdata)->hwnd, &screen_point)) {
        return false;
    }
    point.x = screen_point.x;
    point.y = screen_point.y;
    rc = window->hit_test(window, &point, window->hit_test_data);
    if (rc == SDL_HITTEST_NORMAL) {
        return false; /* nothing special: let DefWindowProc answer */
    }

    SDLOP_SendWindowEvent(window, SDL_EVENT_WINDOW_HIT_TEST, 0, 0);

    switch (rc) {
    case SDL_HITTEST_DRAGGABLE:
        /* If a button other than the left one is held, hand the point to the
         * client area or Windows swallows the press (SDL3 does the same). */
        {
            const bool any_pressed = (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0 ||
                                     (GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0 ||
                                     (GetAsyncKeyState(VK_MBUTTON) & 0x8000) != 0 ||
                                     (GetAsyncKeyState(VK_XBUTTON1) & 0x8000) != 0 ||
                                     (GetAsyncKeyState(VK_XBUTTON2) & 0x8000) != 0;
            const bool left_pressed = (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
            /* swap left/right when the user asked Windows to */
            const bool left = GetSystemMetrics(SM_SWAPBUTTON) ? !left_pressed : left_pressed;
            if (any_pressed && !left) {
                *result = HTCLIENT;
                return true;
            }
        }
        *result = HTCAPTION;
        return true;
    case SDL_HITTEST_RESIZE_TOPLEFT: *result = HTTOPLEFT; return true;
    case SDL_HITTEST_RESIZE_TOP: *result = HTTOP; return true;
    case SDL_HITTEST_RESIZE_TOPRIGHT: *result = HTTOPRIGHT; return true;
    case SDL_HITTEST_RESIZE_RIGHT: *result = HTRIGHT; return true;
    case SDL_HITTEST_RESIZE_BOTTOMRIGHT: *result = HTBOTTOMRIGHT; return true;
    case SDL_HITTEST_RESIZE_BOTTOM: *result = HTBOTTOM; return true;
    case SDL_HITTEST_RESIZE_BOTTOMLEFT: *result = HTBOTTOMLEFT; return true;
    case SDL_HITTEST_RESIZE_LEFT: *result = HTLEFT; return true;
    default: return false;
    }
}


#endif /* _WIN32 */
