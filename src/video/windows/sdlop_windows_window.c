/*
  SDLop - Windows window management, split from sdlop_windows.c (SDL3 layout).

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
/* Windows                                                             */
/* ------------------------------------------------------------------ */

static DWORD window_style_for(SDL_Window *window)
{
    DWORD style = WS_CLIPSIBLINGS | WS_CLIPCHILDREN;
    if (window->flags & SDL_WINDOW_BORDERLESS) {
        style |= WS_POPUP;
    } else {
        style |= WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
        if (window->flags & SDL_WINDOW_RESIZABLE) {
            style |= WS_THICKFRAME | WS_MAXIMIZEBOX;
        }
    }
    return style;
}

static DWORD window_exstyle_for(SDL_Window *window)
{
    DWORD exstyle = 0;
    if (window->flags & SDL_WINDOW_ALWAYS_ON_TOP) {
        exstyle |= WS_EX_TOPMOST;
    }
    if (window->flags & SDL_WINDOW_TOOLTIP) {
        exstyle |= WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT;
    } else if (window->flags & SDL_WINDOW_UTILITY) {
        exstyle |= WS_EX_TOOLWINDOW;
    }
    /* Layered windows are required for UpdateLayeredWindow(), which is how
     * SDL_WINDOW_TRANSPARENT gets real per-pixel alpha in the surface path. */
    if (window->flags & SDL_WINDOW_TRANSPARENT) {
        exstyle |= WS_EX_LAYERED;
    }
    return exstyle;
}

 bool win32_SetWindowFullscreen(SDLop_VideoDevice *device, SDL_Window *window);
 void win32_DestroyWindow(SDLop_VideoDevice *device, SDL_Window *window);

/* The title is UTF-8; Win32 wants UTF-16. */
static wchar_t *utf8_to_wide_alloc(const char *text)
{
    if (!text) {
        text = "";
    }
    const int len = MultiByteToWideChar(CP_UTF8, 0, text, -1, NULL, 0);
    if (len <= 0) {
        return NULL;
    }
    wchar_t *wide = (wchar_t *)SDL_malloc((size_t)len * sizeof(wchar_t));
    if (!wide) {
        return NULL;
    }
    MultiByteToWideChar(CP_UTF8, 0, text, -1, wide, len);
    return wide;
}


static void win32_AdjustWindowSize(SDL_Window *window, RECT *rc)
{
    SDLOP_Win32AdjustWindowRect(window, rc);
}

 bool win32_CreateWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    SDLop_Win32WindowData *data = (SDLop_Win32WindowData *)SDL_calloc(1, sizeof(*data));
    if (!data) {
        return SDL_OutOfMemory();
    }
    SDLOP_MUTEX_INIT_ONCE(&data->surfacelock);
    data->transparent = (window->flags & SDL_WINDOW_TRANSPARENT) != 0;
    window->driverdata = data;

    /* Size with the style this window is actually created with -- the frame
     * of a thin (non-resizable) window is smaller than a thick one, so using
     * anything else leaves the client area off by the difference. */
    DWORD style = window_style_for(window);
    DWORD exstyle = window_exstyle_for(window);
    RECT rc = { 0, 0, window->w, window->h };
    win32_adjust_window_rect_for_style(window, style, exstyle, &rc);

    const wchar_t *title_w = NULL;
    wchar_t *title_alloc = utf8_to_wide_alloc(window->title);
    title_w = title_alloc;

    if (window->flags & SDL_WINDOW_HIDDEN) {
        style &= ~WS_VISIBLE;
    }
    /* window->x/y are the client origin (WM_MOVE reports it that way), but
     * CreateWindowExW positions the frame: apply the same offset
     * win32_SetWindowPosition() does, or a window created at 100,100 has its
     * drawing area at the frame's client origin, not at 100,100. */
    HWND hwnd = CreateWindowExW(exstyle, SDLOP_WIN32_CLASS, title_w ? title_w : L"",
                                style,
                                window->x + (int)rc.left, window->y + (int)rc.top,
                                rc.right - rc.left, rc.bottom - rc.top,
                                NULL, NULL, GetModuleHandleW(NULL), NULL);
    SDL_free(title_alloc);
    if (!hwnd) {
        SDLOP_MUTEX_DESTROY(&data->surfacelock);
        SDL_free(data);
        window->driverdata = NULL;
        return SDL_SetError("CreateWindowExW() failed: %lu", (unsigned long)GetLastError());
    }
    data->hwnd = hwnd;
    SetPropW(hwnd, L"SDLopWindow", (HANDLE)window);
    sdlop_win32.window_count++;
    data->himc = ImmGetContext(hwnd);
    if (data->himc) {
        ImmReleaseContext(hwnd, data->himc);
        if (!window->text_input_active) {
            /* Match SDL3 IME_Init/IME_Disable: detach IME until SDL_StartTextInput() */
            ImmAssociateContext(hwnd, (HIMC)0);
        }
    }
    /* The class is registered with CS_OWNDC, so this HDC is private to the
     * window and valid until it is destroyed. It is what SDL_PROP_WINDOW_WIN32_
     * HDC_POINTER must publish: the old value was data->dc, the memory DC used
     * for the software framebuffer, which does not exist until the application
     * asks for a window surface (and is recreated on every resize). */
    data->hdc = GetDC(hwnd);

    /* SDL3 window properties. The X11 and Wayland drivers publish their
     * native handles this way, so applications (and SDL3's own tests) reach
     * the HWND/HDC/HINSTANCE through SDL_GetWindowProperties(); the Win32
     * driver published none of them, so the group was always empty. */
    if (!window->props) {
        window->props = SDL_CreateProperties();
    }
    if (window->props) {
        SDL_SetPointerProperty(window->props, SDL_PROP_WINDOW_WIN32_HWND_POINTER, (void *)hwnd);
        SDL_SetPointerProperty(window->props, SDL_PROP_WINDOW_WIN32_HDC_POINTER, (void *)data->hdc);
        SDL_SetPointerProperty(window->props, SDL_PROP_WINDOW_WIN32_INSTANCE_POINTER, (void *)GetModuleHandleW(NULL));
    }

    if (!(window->flags & SDL_WINDOW_HIDDEN)) {
        ShowWindow(hwnd, SW_SHOW);
        UpdateWindow(hwnd);
    }
    /* The window is on its monitor now, so its DPI is known. Without this the
     * scale stays at the 1.0 the core sets until the user drags the window to
     * a different monitor (WM_DPICHANGED), and every size in points on a
     * scaled display is reported unscaled. */
    win32_update_display_scale(window, SDLOP_GetDpiForWindow(hwnd));
    update_metrics(window);
    /* A window created with SDL_WINDOW_FULLSCREEN never goes through
     * SDL_SetWindowFullscreen() (the flag is already set), so apply the
     * borderless/monitor geometry here. */
    if ((window->flags & SDL_WINDOW_FULLSCREEN) && !win32_SetWindowFullscreen(device, window)) {
        win32_DestroyWindow(device, window);
        return false;
    }
    return true;
}

 void destroy_dib(SDLop_Win32WindowData *data)
{
    if (data->surface) {
        /* Created by SDL_CreateSurfaceFrom: SDL_DestroySurface frees the
         * wrapper and anything attached to it (props, palette). SDL_free only
         * released the struct and leaked those -- the other drivers do this. */
        SDL_DestroySurface(data->surface);
        data->surface = NULL;
    }
    if (data->dc) {
        DeleteDC(data->dc); /* first: a bitmap selected into a DC can't be deleted */
        data->dc = NULL;
    }
    if (data->bitmap) {
        DeleteObject(data->bitmap);
        data->bitmap = NULL;
    }
    data->surface_dirty = false;
}

void win32_DestroyWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    SDLop_Win32WindowData *data = (SDLop_Win32WindowData *)window->driverdata;
    if (!data) {
        return;
    }
    if (sdlop.keyboard_focus == window) {
        sdlop.keyboard_focus = NULL;
    }
    if (sdlop.mouse_focus == window) {
        sdlop.mouse_focus = NULL;
    }
    SDLOP_MUTEX_LOCK(&data->surfacelock);
    destroy_dib(data);
    SDLOP_MUTEX_UNLOCK(&data->surfacelock);
    if (data->hwnd) {
        if (data->hdc) {
            ReleaseDC(data->hwnd, data->hdc);
            data->hdc = NULL;
        }
        /* A grabbed/clipped window that is destroyed would otherwise leave the
         * OS cursor confined to a rect that no longer exists. */
        release_cursor_clip(data);
        if (data->icon) {
            DestroyIcon(data->icon);
            data->icon = NULL;
        }
        if (data->himc) {
            ImmAssociateContext(data->hwnd, data->himc);
            data->himc = NULL;
        }
        RemovePropW(data->hwnd, L"SDLopWindow");
        DestroyWindow(data->hwnd);
        data->hwnd = NULL;
        sdlop_win32.window_count--;
    }
    SDLOP_MUTEX_DESTROY(&data->surfacelock);
    SDL_free(data);
    window->driverdata = NULL;
}

 void win32_ShowWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    SDLop_Win32WindowData *data = (SDLop_Win32WindowData *)window->driverdata;
    window->flags &= ~SDL_WINDOW_HIDDEN;
    if (data && data->hwnd) {
        /* SDL3 only takes the foreground when the hint (default on) allows it,
         * so a window can be shown without yanking focus away from whatever the
         * user is typing into. WS_EX_NOACTIVATE windows always stay passive. */
        bool activate = SDLOP_GetStringBoolean(SDL_GetHint(SDL_HINT_WINDOW_ACTIVATE_WHEN_SHOWN), true);
        if ((DWORD)GetWindowLongPtrW(data->hwnd, GWL_EXSTYLE) & WS_EX_NOACTIVATE) {
            activate = false;
        }
        if (activate) {
            ShowWindow(data->hwnd, SW_SHOW);
            SetForegroundWindow(data->hwnd);
            SetFocus(data->hwnd);
        } else {
            /* SWP_SHOWWINDOW does not activate the window, unlike SW_SHOW. */
            SetWindowPos(data->hwnd, NULL, 0, 0, 0, 0,
                         SWP_SHOWWINDOW | SWP_NOACTIVATE | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER);
        }
    }
}

 void win32_HideWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    SDLop_Win32WindowData *data = (SDLop_Win32WindowData *)window->driverdata;
    window->flags |= SDL_WINDOW_HIDDEN;
    if (data && data->hwnd) {
        ShowWindow(data->hwnd, SW_HIDE);
    }
}

 bool win32_SetWindowTitle(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    SDLop_Win32WindowData *data = (SDLop_Win32WindowData *)window->driverdata;
    if (!data || !data->hwnd) {
        return true;
    }
    wchar_t *wide = utf8_to_wide_alloc(window->title);
    if (!wide) {
        return SDL_OutOfMemory();
    }
    SetWindowTextW(data->hwnd, wide);
    SDL_free(wide);
    return true;
}

/* Change the window style without moving the drawing area. SetWindowLong +
 * SWP_FRAMECHANGED alone makes Windows re-lay-out the frame around the old
 * window rect, so the client area grows or shrinks by the difference between
 * the old and new frames: a window toggled borderless grows by the whole title
 * bar, and the application's content jumps. Re-apply the window rect computed
 * from the client size it has now, keeping the client origin in place. */
static void win32_apply_style_keeping_client(SDL_Window *window, DWORD style, DWORD exstyle)
{
    SDLop_Win32WindowData *data = (SDLop_Win32WindowData *)window->driverdata;
    if (!data || !data->hwnd) {
        return;
    }
    POINT client_origin = { 0, 0 };
    const bool have_origin = ClientToScreen(data->hwnd, &client_origin) != 0;

    SetWindowLongPtrW(data->hwnd, GWL_EXSTYLE, (LONG_PTR)exstyle);
    SetWindowLongPtrW(data->hwnd, GWL_STYLE, (LONG_PTR)style);

    RECT rc = { 0, 0, window->w, window->h };
    win32_adjust_window_rect_for_style(window, style, exstyle, &rc);
    /* rc.left/rc.top are negative: how far the frame extends beyond the client
     * area. Placing the frame at client_origin + rc.left puts the client area
     * back where it was. */
    const int x = have_origin ? client_origin.x + (int)rc.left : window->x;
    const int y = have_origin ? client_origin.y + (int)rc.top : window->y;
    SetWindowPos(data->hwnd, NULL, x, y,
                 rc.right - rc.left, rc.bottom - rc.top,
                 SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
}

 bool win32_SetWindowSize(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    SDLop_Win32WindowData *data = (SDLop_Win32WindowData *)window->driverdata;
    if (data && data->hwnd) {
        RECT rc = { 0, 0, window->w, window->h };
        win32_AdjustWindowSize(window, &rc);
        SetWindowPos(data->hwnd, NULL, 0, 0, rc.right - rc.left, rc.bottom - rc.top,
                     SWP_NOZORDER | SWP_NOMOVE | SWP_NOACTIVATE);
    }
    /* the client rect is authoritative; report it back */
    update_metrics(window);
    return true;
}

 bool win32_SetWindowPosition(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    SDLop_Win32WindowData *data = (SDLop_Win32WindowData *)window->driverdata;
    if (data && data->hwnd) {
        /* SDL reports the position of the drawing area, not of the frame (WM_MOVE
         * reads it back with ClientToScreen). SetWindowPos places the frame, so
         * the border offset has to be applied or every set/get pair drifts by
         * the frame offset. rc.left/top are negative for a bordered window, so
         * adding them moves the frame up and left of the client area. */
        RECT rc = { 0, 0, 0, 0 };
        win32_AdjustWindowSize(window, &rc);
        SetWindowPos(data->hwnd, NULL, window->x + (int)rc.left, window->y + (int)rc.top, 0, 0,
                     SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    }
    SDLOP_SendWindowEvent(window, SDL_EVENT_WINDOW_MOVED, window->x, window->y);
    return true;
}

 void win32_MinimizeWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    SDLop_Win32WindowData *data = (SDLop_Win32WindowData *)window->driverdata;
    if (data && data->hwnd) {
        ShowWindow(data->hwnd, SW_MINIMIZE);
    }
}

 void win32_MaximizeWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    SDLop_Win32WindowData *data = (SDLop_Win32WindowData *)window->driverdata;
    if (data && data->hwnd) {
        ShowWindow(data->hwnd, SW_MAXIMIZE);
    }
}

 void win32_RestoreWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    SDLop_Win32WindowData *data = (SDLop_Win32WindowData *)window->driverdata;
    if (data && data->hwnd) {
        ShowWindow(data->hwnd, SW_RESTORE);
    }
}

static SDLop_Win32Monitor *win32_monitor_for_display(SDL_DisplayID id)
{
    for (int i = 0; i < sdlop_win32.monitor_count; i++) {
        if (sdlop_win32.monitors[i].displayID == id) {
            return &sdlop_win32.monitors[i];
        }
    }
    return NULL;
}

/* Real exclusive fullscreen: switch the requested monitor to the mode SDL
 * chose. Without this hook SDLop only covers the monitor with a borderless
 * window, which is not an exclusive mode and ignores SDL_SetWindowFullscreenMode. */
 bool win32_SetDisplayMode(SDLop_VideoDevice *device, SDLop_Display *display, const SDL_DisplayMode *mode)
{
    (void)device;
    if (!display || !mode || mode->w <= 0 || mode->h <= 0) {
        return SDL_SetError("Invalid display mode");
    }
    SDLop_Win32Monitor *mon = win32_monitor_for_display(display->id);
    if (!mon) {
        return SDL_SetError("Unknown display");
    }
    DEVMODEW dm;
    SDL_zero(dm);
    dm.dmSize = sizeof(dm);
    if (!EnumDisplaySettingsW(mon->device, ENUM_CURRENT_SETTINGS, &dm)) {
        return SDL_SetError("EnumDisplaySettingsW() failed: %lu", (unsigned long)GetLastError());
    }
    dm.dmPelsWidth = (DWORD)mode->w;
    dm.dmPelsHeight = (DWORD)mode->h;
    dm.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT;
    if (mode->refresh_rate > 0.0f) {
        dm.dmDisplayFrequency = (DWORD)SDL_lroundf(mode->refresh_rate);
        dm.dmFields |= DM_DISPLAYFREQUENCY;
    }
    const LONG result = ChangeDisplaySettingsExW(mon->device, &dm, NULL, CDS_FULLSCREEN, NULL);
    if (result != DISP_CHANGE_SUCCESSFUL) {
        return SDL_SetError("ChangeDisplaySettingsExW() failed: %ld", (long)result);
    }
    /* Keep our geometry in step so the fullscreen window is sized to the
     * mode we just switched to. */
    mon->rect.right = mon->rect.left + (LONG)mode->w;
    mon->rect.bottom = mon->rect.top + (LONG)mode->h;
    if (mode->refresh_rate > 0.0f) {
        mon->refresh_hz = (int)SDL_lroundf(mode->refresh_rate);
    }
    return true;
}

bool win32_SetWindowFullscreen(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    SDLop_Win32WindowData *data = (SDLop_Win32WindowData *)window->driverdata;
    if (!data || !data->hwnd) {
        return true;
    }
    const bool go_fullscreen = (window->flags & SDL_WINDOW_FULLSCREEN) != 0;
    if (go_fullscreen) {
        /* Remember what to restore to - but only on the windowed -> fullscreen
         * transition. SDL_SetWindowFullscreenMode() on a window that is
         * already fullscreen calls the driver again, and by then GetWindowRect
         * is the monitor rect and the style is WS_POPUP, so saving here every
         * time would record fullscreen as the windowed state and leaving
         * fullscreen would produce a borderless monitor-sized window. */
        if (!data->is_fullscreen) {
            GetWindowRect(data->hwnd, &data->windowed_rect);
            data->windowed_style = (DWORD)GetWindowLongPtrW(data->hwnd, GWL_STYLE);
            data->windowed_exstyle = (DWORD)GetWindowLongPtrW(data->hwnd, GWL_EXSTYLE);
            data->is_fullscreen = true;
        }
        /* An explicit fullscreen mode names the display it belongs to; the
         * core already honours it for the mode switch, so the window must
         * land on that monitor too. */
        HMONITOR monitor = NULL;
        if (window->has_fullscreen_mode && window->fullscreen_mode.displayID) {
            SDLop_Win32Monitor *mon = win32_monitor_for_display(window->fullscreen_mode.displayID);
            if (mon) {
                const POINT pt = { (mon->rect.left + mon->rect.right) / 2,
                                   (mon->rect.top + mon->rect.bottom) / 2 };
                monitor = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
            }
        }
        if (!monitor) {
            monitor = MonitorFromWindow(data->hwnd, MONITOR_DEFAULTTONEAREST);
        }
        MONITORINFO mi;
        SDL_zero(mi);
        mi.cbSize = sizeof(mi);
        if (GetMonitorInfoW(monitor, &mi)) {
            /* Only a window that asked to stay on top goes topmost. Forcing
             * HWND_TOPMOST here made every fullscreen window topmost, and the
             * Z-order boost is what SDL3 goes out of its way to avoid. */
            const HWND top = (window->flags & SDL_WINDOW_ALWAYS_ON_TOP) ? HWND_TOPMOST : HWND_NOTOPMOST;
            SetWindowLongPtrW(data->hwnd, GWL_STYLE,
                              WS_POPUP | WS_CLIPSIBLINGS | WS_CLIPCHILDREN | WS_VISIBLE);
            SetWindowLongPtrW(data->hwnd, GWL_EXSTYLE, data->windowed_exstyle & ~WS_EX_TOPMOST);
            SetWindowPos(data->hwnd, top, mi.rcMonitor.left, mi.rcMonitor.top,
                         mi.rcMonitor.right - mi.rcMonitor.left,
                         mi.rcMonitor.bottom - mi.rcMonitor.top,
                         SWP_NOCOPYBITS | SWP_SHOWWINDOW);
            SDLOP_SendWindowEvent(window, SDL_EVENT_WINDOW_ENTER_FULLSCREEN, 0, 0);
        }
    } else {
        data->is_fullscreen = false;
        SetWindowLongPtrW(data->hwnd, GWL_STYLE, (LONG_PTR)data->windowed_style);
        SetWindowLongPtrW(data->hwnd, GWL_EXSTYLE, (LONG_PTR)data->windowed_exstyle);
        const bool was_topmost = (data->windowed_exstyle & WS_EX_TOPMOST) != 0 &&
                                 (window->flags & SDL_WINDOW_ALWAYS_ON_TOP) != 0;
        SetWindowPos(data->hwnd, was_topmost ? HWND_TOPMOST : HWND_NOTOPMOST,
                     data->windowed_rect.left, data->windowed_rect.top,
                     data->windowed_rect.right - data->windowed_rect.left,
                     data->windowed_rect.bottom - data->windowed_rect.top,
                     SWP_NOCOPYBITS | SWP_SHOWWINDOW);
        SDLOP_SendWindowEvent(window, SDL_EVENT_WINDOW_LEAVE_FULLSCREEN, 0, 0);
    }
    update_metrics(window);
    return true;
}

 void win32_RaiseWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    SDLop_Win32WindowData *data = (SDLop_Win32WindowData *)window->driverdata;
    HWND hwnd = data ? data->hwnd : NULL;
    if (!hwnd) {
        return;
    }

    /* Windows refuses SetForegroundWindow() to a process the user is not
     * interacting with, so a plain call silently only reorders the window.
     * SDL3 attaches to the foreground thread's input queue to get the raise
     * through when SDL_HINT_FORCE_RAISEWINDOW asks for it. */
    const bool force = SDLOP_GetStringBoolean(SDL_GetHint(SDL_HINT_FORCE_RAISEWINDOW), false);
    const bool activate = SDLOP_GetStringBoolean(SDL_GetHint(SDL_HINT_WINDOW_ACTIVATE_WHEN_RAISED), true);
    DWORD my_thread = 0, prev_thread = 0;
    if (force) {
        HWND previous = GetForegroundWindow();
        my_thread = GetCurrentThreadId();
        prev_thread = GetWindowThreadProcessId(previous, NULL);
        ShowWindow(hwnd, SW_RESTORE);
        if (prev_thread && prev_thread != my_thread) {
            AttachThreadInput(prev_thread, my_thread, TRUE);
        }
    }

    if (activate) {
        SetForegroundWindow(hwnd);
        BringWindowToTop(hwnd);
    } else {
        SetWindowPos(hwnd, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }

    if (force) {
        if (prev_thread && prev_thread != my_thread) {
            AttachThreadInput(prev_thread, my_thread, FALSE);
        }
        SetFocus(hwnd);
        SetActiveWindow(hwnd);
    }
}

 void win32_SetWindowClearColor(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    SDLop_Win32WindowData *data = (SDLop_Win32WindowData *)window->driverdata;
    if (data && data->hwnd) {
        InvalidateRect(data->hwnd, NULL, FALSE);
    }
}

static void sdlop_relative_hide_cursor(bool hide);

 bool win32_SetWindowRelativeMouseMode(SDLop_VideoDevice *device, SDL_Window *window, bool enabled)
{
    (void)device;
    SDLop_Win32WindowData *data = window ? (SDLop_Win32WindowData *)window->driverdata : NULL;
    sdlop_win32.want_relative_mouse = enabled;
    /* Windows keeps ONE raw-input registration per usage per process, so this
     * must not fight the worker for it. win32_register_raw_keyboard() has the
     * same rule for the keyboard. When the worker is the source it owns both
     * registrations (RIDEV_INPUTSINK on its own hidden window) and already
     * delivers unaccelerated deltas, so leave them alone entirely: registering
     * here with hwndTarget=NULL would replace the worker's mouse registration
     * and RIDEV_REMOVE on the way out would delete it, after which
     * WM_MOUSEMOVE and the button messages are suppressed by
     * SDLOP_RawInputIsSource() and the pointer goes dead until restart. */
    if (!SDLOP_RawInputIsSource()) {
        RAWINPUTDEVICE rid;
        SDL_zero(rid);
        rid.usUsagePage = 0x01;
        rid.usUsage = 0x02;
        rid.dwFlags = enabled ? 0 : RIDEV_REMOVE;
        rid.hwndTarget = NULL;
        RegisterRawInputDevices(&rid, 1, sizeof(rid));
    }
    if (enabled) {
        if (data && data->hwnd) {
            RECT rc;
            GetClientRect(data->hwnd, &rc);
            MapWindowPoints(data->hwnd, NULL, (POINT *)&rc, 2);
            ClipCursor(&rc);
            data->cursor_clipped_rect = rc;
            SetCapture(data->hwnd);
        }
        sdlop_relative_hide_cursor(true);
    } else {
        if (data) {
            release_cursor_clip(data);
        }
        ReleaseCapture();
        sdlop_relative_hide_cursor(false);
    }
    return true;
}

/* ShowCursor() is a counter, not a flag: it has to be moved by the same
 * amount it was moved before, and only when the state really changes. */
static void sdlop_relative_hide_cursor(bool hide)
{
    static bool hidden;
    if (hide == hidden) {
        return;
    }
    ShowCursor(hide ? FALSE : TRUE);
    hidden = hide;
}

/* ------------------------------------------------------------------ */
/* Misc window management                                              */
/* ------------------------------------------------------------------ */

 void win32_SetWindowMinimumSize(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    SDLop_Win32WindowData *data = (SDLop_Win32WindowData *)window->driverdata;
    if (!data) {
        return;
    }
    data->has_minimum_size = window->min_w > 0 || window->min_h > 0;
    data->minimum_w = window->min_w;
    data->minimum_h = window->min_h;
    if (data->hwnd) {
        RECT rc = { 0, 0, data->minimum_w, data->minimum_h };
        SDLOP_Win32AdjustWindowRect(window, &rc);
        SetWindowPos(data->hwnd, NULL, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    }
}

 void win32_SetWindowMaximumSize(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    SDLop_Win32WindowData *data = (SDLop_Win32WindowData *)window->driverdata;
    if (!data) {
        return;
    }
    data->has_maximum_size = window->max_w > 0 || window->max_h > 0;
    data->maximum_w = window->max_w;
    data->maximum_h = window->max_h;
    if (data->hwnd) {
        SetWindowPos(data->hwnd, NULL, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    }
}

 bool win32_GetWindowBordersSize(SDLop_VideoDevice *device, SDL_Window *window, int *top, int *left, int *bottom, int *right)
{
    (void)device;
    SDLop_Win32WindowData *data = (SDLop_Win32WindowData *)window->driverdata;
    if (!data || !data->hwnd) {
        return SDL_SetError("Window has no HWND");
    }
    RECT rc;
    if (!GetWindowRect(data->hwnd, &rc)) {
        return SDL_SetError("GetWindowRect() failed");
    }
    /* Client rect in screen coordinates gives all four borders at once. */
    POINT client = { 0, 0 };
    if (!ClientToScreen(data->hwnd, &client)) {
        return SDL_SetError("ClientToScreen() failed");
    }
    RECT client_rect;
    if (!GetClientRect(data->hwnd, &client_rect)) {
        return SDL_SetError("GetClientRect() failed");
    }
    if (top) {
        *top = client.y - rc.top;
    }
    if (left) {
        *left = client.x - rc.left;
    }
    if (bottom) {
        *bottom = rc.bottom - (client.y + (client_rect.bottom - client_rect.top));
    }
    if (right) {
        *right = rc.right - (client.x + (client_rect.right - client_rect.left));
    }
    return true;
}

 bool win32_SetWindowOpacity(SDLop_VideoDevice *device, SDL_Window *window, float opacity)
{
    (void)device;
    SDLop_Win32WindowData *data = (SDLop_Win32WindowData *)window->driverdata;
    if (!data || !data->hwnd) {
        return SDL_SetError("Window has no HWND");
    }
    LONG_PTR exstyle = GetWindowLongPtrW(data->hwnd, GWL_EXSTYLE);
    const BYTE alpha = (BYTE)(255.0f * (opacity < 0.0f ? 0.0f : (opacity > 1.0f ? 1.0f : opacity)));
    if (alpha == 255) {
        SetWindowLongPtrW(data->hwnd, GWL_EXSTYLE, exstyle & ~WS_EX_LAYERED);
        return true;
    }
    SetWindowLongPtrW(data->hwnd, GWL_EXSTYLE, exstyle | WS_EX_LAYERED);
    if (!SetLayeredWindowAttributes(data->hwnd, 0, alpha, LWA_ALPHA)) {
        return SDL_SetError("SetLayeredWindowAttributes() failed");
    }
    return true;
}

 void win32_SetWindowAlwaysOnTop(SDLop_VideoDevice *device, SDL_Window *window, bool on_top)
{
    (void)device;
    SDLop_Win32WindowData *data = (SDLop_Win32WindowData *)window->driverdata;
    if (data && data->hwnd) {
        SetWindowPos(data->hwnd, on_top ? HWND_TOPMOST : HWND_NOTOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }
}

 void win32_SetWindowBordered(SDLop_VideoDevice *device, SDL_Window *window, bool bordered)
{
    (void)device;
    SDLop_Win32WindowData *data = (SDLop_Win32WindowData *)window->driverdata;
    if (!data || !data->hwnd) {
        return;
    }
    /* ``bordered`` is expressed through window->flags by the core, so the
     * style is recomputed from the flags -- same approach as SDL3, which
     * re-derives GetWindowStyle() rather than patching single bits. */
    if (bordered) {
        window->flags &= ~SDL_WINDOW_BORDERLESS;
    } else {
        window->flags |= SDL_WINDOW_BORDERLESS;
    }
    win32_apply_style_keeping_client(window, window_style_for(window), window_exstyle_for(window));
}

/* Nothing to install: WM_SIZING consults the ratio on every drag. Apply it to
 * the current size too, so a new constraint takes effect immediately. */
 void win32_SetWindowAspectRatio(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    SDLop_Win32WindowData *data = window ? (SDLop_Win32WindowData *)window->driverdata : NULL;
    RECT rc;
    if (!data || !data->hwnd || !GetWindowRect(data->hwnd, &rc)) {
        return;
    }
    RECT constrained = rc;
    win32_constrain_aspect(window, &constrained);
    /* Apply it: the constraint above only edits a local RECT, so without this
     * a new ratio took effect only the next time the user dragged the edge. */
    if (constrained.right != rc.right || constrained.bottom != rc.bottom) {
        SetWindowPos(data->hwnd, NULL, 0, 0,
                     constrained.right - constrained.left,
                     constrained.bottom - constrained.top,
                     SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
        update_metrics(window);
    }
}

 void win32_SetWindowResizable(SDLop_VideoDevice *device, SDL_Window *window, bool resizable)
{
    (void)device;
    (void)resizable; /* the style comes from window->flags, already updated */
    SDLop_Win32WindowData *data = (SDLop_Win32WindowData *)window->driverdata;
    if (!data || !data->hwnd) {
        return;
    }
    /* A thick frame is wider than a thin one, so this is a frame change like
     * any other: keep the drawing area and let the window rect follow. */
    const DWORD style = window_style_for(window);
    const DWORD exstyle = (DWORD)GetWindowLongPtrW(data->hwnd, GWL_EXSTYLE);
    win32_apply_style_keeping_client(window, style, exstyle);
}

/* Undocumented but the only way to show the system menu at a point; SDL3
 * defines it the same way. */
#ifndef WM_POPUPSYSTEMMENU
#define WM_POPUPSYSTEMMENU 0x313
#endif

/* SDL_ShowWindowSystemMenu(): the window menu at a client point. Win32 answers
 * WM_POPUPSYSTEMMENU by showing the system menu there (SDL3 does the same). */
 void win32_ShowWindowSystemMenu(SDLop_VideoDevice *device, SDL_Window *window, int x, int y)
{
    (void)device;
    SDLop_Win32WindowData *data = window ? (SDLop_Win32WindowData *)window->driverdata : NULL;
    POINT pt;
    if (!data || !data->hwnd) {
        return;
    }
    pt.x = x;
    pt.y = y;
    if (ClientToScreen(data->hwnd, &pt)) {
        SendMessageW(data->hwnd, WM_POPUPSYSTEMMENU, 0, MAKELPARAM(pt.x, pt.y));
    }
}

/* SDL_GetWindowICCProfile(): the monitor's ICC profile, as the raw file
 * bytes. Windows keeps the profile as a path (GDI "ICM profile" on the
 * display's device context), so the file is read here and the caller frees
 * the buffer. Returns NULL with an error when the monitor has no profile,
 * which is common -- a plain sRGB display often has none installed. */
 void *win32_GetWindowICCProfile(SDLop_VideoDevice *device, SDL_Window *window, size_t *size)
{
    SDLop_Win32WindowData *data = window ? (SDLop_Win32WindowData *)window->driverdata : NULL;
    wchar_t path[MAX_PATH];
    DWORD path_len = (DWORD)SDL_arraysize(path);
    HMONITOR hmon;
    MONITORINFOEXW mi;
    HDC hdc;
    FILE *file;
    void *contents = NULL;

    if (size) {
        *size = 0;
    }
    (void)device;
    if (!data || !data->hwnd) {
        SDL_SetError("no window");
        return NULL;
    }
    hmon = MonitorFromWindow(data->hwnd, MONITOR_DEFAULTTONEAREST);
    SDL_zero(mi);
    mi.cbSize = sizeof(mi);
    if (!hmon || !GetMonitorInfoW(hmon, (MONITORINFO *)&mi)) {
        SDL_SetError("could not find the window's monitor");
        return NULL;
    }

    hdc = CreateDCW(mi.szDevice, NULL, NULL, NULL);
    if (!hdc) {
        SDL_SetError("could not open the display device context");
        return NULL;
    }
    if (!GetICMProfileW(hdc, &path_len, path)) {
        DeleteDC(hdc);
        SDL_SetError("the monitor has no ICC profile");
        return NULL;
    }
    DeleteDC(hdc);

    file = _wfopen(path, L"rb");
    if (!file) {
        SDL_SetError("could not open the ICC profile file");
        return NULL;
    }
    if (fseek(file, 0, SEEK_END) == 0) {
        const long length = ftell(file);
        if (length > 0 && fseek(file, 0, SEEK_SET) == 0) {
            contents = SDL_malloc((size_t)length);
            if (contents && fread(contents, 1, (size_t)length, file) != (size_t)length) {
                SDL_free(contents);
                contents = NULL;
            }
            if (contents && size) {
                *size = (size_t)length;
            }
        }
    }
    fclose(file);
    if (!contents) {
        SDL_SetError("could not read the ICC profile file");
    }
    return contents;
}

/* SDL_SetTextInputArea(): tell the IME where the text cursor is, so the
 * composition window and the candidate list open next to it instead of in a
 * corner. Both are client coordinates. */
 bool win32_UpdateTextInputArea(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    SDLop_Win32WindowData *data = window ? (SDLop_Win32WindowData *)window->driverdata : NULL;
    HIMC himc;
    const SDL_Rect *rect;

    if (!data || !data->hwnd) {
        return true;
    }
    rect = &window->text_input_rect;
    if (rect->w <= 0 || rect->h <= 0) {
        return true; /* nothing to position against */
    }

    himc = ImmGetContext(data->hwnd);
    if (!himc) {
        return true; /* no IME on this window: not an error */
    }

    {
        COMPOSITIONFORM cof;
        CANDIDATEFORM caf;
        int font_height = rect->h;
        LOGFONTW font;

        if (ImmGetCompositionFontW(himc, &font) && font.lfHeight) {
            font_height = font.lfHeight;
        }

        SDL_zero(cof);
        cof.dwStyle = CFS_RECT;
        cof.ptCurrentPos.x = rect->x + window->text_input_cursor;
        cof.ptCurrentPos.y = rect->y + (rect->h - font_height) / 2;
        cof.rcArea.left = rect->x;
        cof.rcArea.right = rect->x + rect->w;
        cof.rcArea.top = rect->y;
        cof.rcArea.bottom = rect->y + rect->h;
        ImmSetCompositionWindow(himc, &cof);

        SDL_zero(caf);
        caf.dwIndex = 0;
        caf.dwStyle = CFS_EXCLUDE;
        caf.ptCurrentPos.x = rect->x + window->text_input_cursor;
        caf.ptCurrentPos.y = rect->y;
        caf.rcArea.left = rect->x;
        caf.rcArea.right = rect->x + rect->w;
        caf.rcArea.top = rect->y;
        caf.rcArea.bottom = rect->y + rect->h;
        ImmSetCandidateWindow(himc, &caf);
    }

    ImmReleaseContext(data->hwnd, himc);
    return true;
}

 bool win32_StartTextInput(SDLop_VideoDevice *device, SDL_Window *window, SDL_PropertiesID props)
{
    (void)props;
    SDLop_Win32WindowData *data = window ? (SDLop_Win32WindowData *)window->driverdata : NULL;
    if (!data || !data->hwnd) {
        return true;
    }
    if (data->himc) {
        ImmAssociateContext(data->hwnd, data->himc);
    }
    SDLOP_Win32IMEForgetWindow(data->hwnd);
    return win32_UpdateTextInputArea(device, window);
}

 bool win32_StopTextInput(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    SDLop_Win32WindowData *data = window ? (SDLop_Win32WindowData *)window->driverdata : NULL;
    if (!data || !data->hwnd) {
        return true;
    }
    SDLOP_Win32IMECancel(data->hwnd);
    if (data->himc) {
        ImmAssociateContext(data->hwnd, (HIMC)0);
    }
    return true;
}

 bool win32_ClearComposition(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    SDLop_Win32WindowData *data = window ? (SDLop_Win32WindowData *)window->driverdata : NULL;
    if (!data || !data->hwnd) {
        return true;
    }
    SDLOP_Win32IMECancel(data->hwnd);
    return true;
}

/* SDL_SetWindowShape(): SDL_WINDOW_TRANSPARENT windows. Win32 expresses a
 * non-rectangular window as a window region, so the alpha channel is turned
 * into one span per run of opaque pixels (the approach SDL3 takes in
 * SDL_windowsshape.c). A NULL shape puts the rectangular region back. */
static void win32_add_shape_span(HRGN *region, int x1, int y1, int x2, int y2)
{
    HRGN span = CreateRectRgn(x1, y1, x2, y2);
    if (!span) {
        return;
    }
    if (*region) {
        CombineRgn(*region, *region, span, RGN_OR);
        DeleteObject(span);
    } else {
        *region = span;
    }
}

static HRGN win32_region_from_shape(SDL_Surface *shape, int offset_x, int offset_y)
{
    HRGN region = NULL;
    for (int y = 0; y < shape->h; y++) {
        const Uint8 *row = (const Uint8 *)shape->pixels + (size_t)y * shape->pitch;
        int span_start = -1;
        for (int x = 0; x < shape->w; x++) {
            const Uint8 alpha = row[x * 4 + 3];
            if (alpha == SDL_ALPHA_TRANSPARENT) {
                if (span_start >= 0) {
                    win32_add_shape_span(&region, offset_x + span_start, offset_y + y,
                                         offset_x + x, offset_y + y + 1);
                    span_start = -1;
                }
            } else if (span_start < 0) {
                span_start = x;
            }
        }
        if (span_start >= 0) {
            win32_add_shape_span(&region, offset_x + span_start, offset_y + y,
                                 offset_x + shape->w, offset_y + y + 1);
        }
    }
    return region;
}

 bool win32_UpdateWindowShape(SDLop_VideoDevice *device, SDL_Window *window, SDL_Surface *shape)
{
    (void)device;
    SDLop_Win32WindowData *data = window ? (SDLop_Win32WindowData *)window->driverdata : NULL;
    HRGN region = NULL;

    if (!data || !data->hwnd) {
        return true;
    }

    if (shape) {
        /* The frame is drawn outside the client area, so shift the shape by
         * the frame size and add the frame itself back as four spans, or the
         * title bar and borders would be cut away with the shape. */
        RECT frame = { 0, 0, 0, 0 };
        const bool bordered = (window->flags & SDL_WINDOW_BORDERLESS) == 0;
        if (bordered) {
            SDLOP_Win32AdjustWindowRect(window, &frame);
        }
        const int ox = -frame.left;
        const int oy = -frame.top;

        region = win32_region_from_shape(shape, ox, oy);
        if (bordered) {
            const int full_w = ox + shape->w + frame.right;
            const int full_h = oy + shape->h + frame.bottom;
            win32_add_shape_span(&region, 0, 0, full_w + 1, oy + 1);                      /* top */
            win32_add_shape_span(&region, 0, oy, ox + 1, oy + shape->h + 1);              /* left */
            win32_add_shape_span(&region, ox + shape->w, oy, full_w + 1, oy + shape->h + 1); /* right */
            win32_add_shape_span(&region, 0, oy + shape->h, full_w + 1, full_h + 1);      /* bottom */
        }
    }

    /* SetWindowRgn takes ownership of the region on success */
    if (!SetWindowRgn(data->hwnd, region, TRUE)) {
        if (region) {
            DeleteObject(region);
        }
        return SDL_SetError("SetWindowRgn() failed");
    }
    return true;
}

/* SDL_SetWindowHitTest(): nothing to install up front, the callback is
 * consulted from WM_NCHITTEST whenever the window manager asks. */
 bool win32_SetWindowHitTest(SDLop_VideoDevice *device, SDL_Window *window, bool enabled)
{
    (void)device;
    (void)window;
    (void)enabled;
    return true;
}

/* SDL_CaptureMouse(): SDL_WINDOW_MOUSE_CAPTURE. SetCapture makes Win32 keep
 * sending mouse messages to this window after the pointer leaves it, which is
 * what "drag outside the window and keep tracking" needs. */
 bool win32_CaptureMouse(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    if (window) {
        SDLop_Win32WindowData *data = (SDLop_Win32WindowData *)window->driverdata;
        if (!data || !data->hwnd) {
            return false;
        }
        SetCapture(data->hwnd);
    } else if (GetCapture() != NULL) {
        ReleaseCapture();
    }
    return true;
}

/* Keep the display on while a window has focus, the way SDL3 does: Windows
 * has no screensaver API, SetThreadExecutionState is the documented way to
 * say "the user is here". Called again periodically, so re-assert it. */
 bool win32_SuspendScreenSaver(SDLop_VideoDevice *device)
{
    (void)device;
    if (!sdlop.suspend_screensaver) {
        /* SDL_DisableScreenSaver(): drop the request. Returning early here
         * left ES_DISPLAY_REQUIRED|ES_SYSTEM_REQUIRED in effect for the life
         * of the process, so the screen saver and display sleep never came
         * back after SDL_EnableScreenSaver(). */
        SetThreadExecutionState(ES_CONTINUOUS);
        return true;
    }
    if (!SetThreadExecutionState(ES_CONTINUOUS | ES_DISPLAY_REQUIRED | ES_SYSTEM_REQUIRED)) {
        return SDL_SetError("SetThreadExecutionState() failed");
    }
    return true;
}


#endif /* _WIN32 */
