/*
  SDLop - Windows (Win32) video driver.

  One HWND per window. Messages arrive through the thread that created the
  window (Win32 requires that), so SDLop pumps them on the main thread and
  translates them into SDL events through the same internal injectors the
  other drivers use (SDLOP_SendWindowEvent, SDLOP_SendKeyboardKey, ...).

  Software rendering (SDL_GetWindowSurface) is a top-down 32-bit DIB section
  blitted with StretchDIBits/BitBlt; the GL and Vulkan halves live in
  sdlop_windows_gl.c and sdlop_windows_vulkan.c.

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
/* Globals                                                             */
/* ------------------------------------------------------------------ */

SDLop_Win32State sdlop_win32;

/* Taskbar button created message (Application User Model IDs) */
 UINT WM_TASKBARBUTTONCREATED;


/* ------------------------------------------------------------------ */
/* Helpers                                                             */
/* ------------------------------------------------------------------ */

Uint64 SDLOP_Win32Timestamp(void)
{
    /* SDL timestamps count from SDL_Init; SDLOP_MonoToSDLTicks does that. */
    return SDLOP_MonoToSDLTicks(SDLOP_MonotonicNS());
}

 SDL_Window *window_from_hwnd(HWND hwnd)
{
    if (!hwnd) {
        return NULL;
    }
    return (SDL_Window *)GetPropW(hwnd, L"SDLopWindow");
}

bool SDLOP_Win32GetClientRectInPixels(SDL_Window *window, RECT *rc)
{
    if (!window || !window->driverdata) {
        return false;
    }
    HWND hwnd = ((SDLop_Win32WindowData *)window->driverdata)->hwnd;
    if (!hwnd || !GetClientRect(hwnd, rc)) {
        return false;
    }
    return true;
}

/* With per-monitor DPI awareness GetClientRect() is already in physical
 * pixels, so use it instead of scaling the logical size by a display's
 * density (which is wrong on a mixed-DPI monitor). */
static void win32_GetWindowSizeInPixels(SDLop_VideoDevice *device, SDL_Window *window, int *w, int *h)
{
    (void)device;
    RECT rc;
    if (SDLOP_Win32GetClientRectInPixels(window, &rc) && rc.right > 0 && rc.bottom > 0) {
        *w = (int)rc.right;
        *h = (int)rc.bottom;
    } else if (window) {
        *w = window->w;
        *h = window->h;
    } else {
        *w = *h = 0;
    }
}

/* The DPI whose border metrics apply to this window. SDL3 asks Win32 for the
 * window's own DPI (AdjustWindowRectExForDpi) because the frame grows with the
 * monitor's scale; the non-DPI AdjustWindowRectEx uses the system DPI and is
 * wrong on any other monitor. */
static UINT win32_frame_dpi(SDL_Window *window)
{
    SDLop_Win32WindowData *data = window ? (SDLop_Win32WindowData *)window->driverdata : NULL;
    UINT dpi = 0;
    if (data && data->hwnd) {
        dpi = SDLOP_GetDpiForWindow(data->hwnd);
    }
    if (!dpi) {
        dpi = SDLOP_GetDpiForSystem();
    }
    return dpi ? dpi : USER_DEFAULT_SCREEN_DPI;
}

/* Grow a client rect into the window rect that has that client area. The style
 * must be the one the window will actually have: sizing with a hardcoded
 * WS_OVERLAPPEDWINDOW gives a window whose client area is short by the
 * difference between the thin and thick frames (2x1 px, and taller still on
 * scaled monitors). SDL3 passes the real style in the same way. */
 void win32_adjust_window_rect_for_style(SDL_Window *window, DWORD style, DWORD exstyle, RECT *rc)
{
    /* Borderless and popup windows have no non-client area to account for. */
    if ((window->flags & SDL_WINDOW_BORDERLESS) ||
        (window->flags & (SDL_WINDOW_POPUP_MENU | SDL_WINDOW_TOOLTIP))) {
        return;
    }
    if (!SDLOP_AdjustWindowRectExForDpi(rc, style, FALSE, exstyle, win32_frame_dpi(window))) {
        AdjustWindowRectEx(rc, style, FALSE, exstyle);
    }
}

void SDLOP_Win32AdjustWindowRect(SDL_Window *window, RECT *rc)
{
    SDLop_Win32WindowData *data = window ? (SDLop_Win32WindowData *)window->driverdata : NULL;
    HWND hwnd = data ? data->hwnd : NULL;
    DWORD style = 0, exstyle = 0;
    if (hwnd) {
        style = (DWORD)GetWindowLongPtrW(hwnd, GWL_STYLE);
        exstyle = (DWORD)GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    } else {
        /* No HWND yet: the style this window is about to be created with. */
        style = WS_OVERLAPPEDWINDOW;
        exstyle = 0;
    }
    win32_adjust_window_rect_for_style(window, style, exstyle, rc);
}

/* Convert a Win32 message time (ms since boot) to an SDL timestamp. Both are
 * monotonic, so a difference of two GetMessageTime() values is the same
 * interval as the QPC clock; anchor it at the current time. */
 Uint64 timestamp_from_msg(void)
{
    /* Messages are handled immediately; a small skew is invisible and keeps
     * this from needing a boot-time epoch. */
    return SDLOP_Win32Timestamp();
}

/* ------------------------------------------------------------------ */
/* Driver init / quit                                                  */
/* ------------------------------------------------------------------ */

static bool win32_register_class(void)
{
    if (sdlop_win32.class_registered) {
        return true;
    }
    WNDCLASSEXW wc;
    SDL_zero(wc);
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW | CS_OWNDC;
    wc.lpfnWndProc = window_proc;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.hbrBackground = NULL; /* WM_ERASEBKGND paints the clear colour */
    wc.lpszClassName = SDLOP_WIN32_CLASS;
    if (!RegisterClassExW(&wc)) {
        return SDL_SetError("RegisterClassExW() failed: %lu", (unsigned long)GetLastError());
    }
    sdlop_win32.class_registered = true;
    return true;
}

/* SDL3 reports the desktop mode twice: the logical size (what the application
 * draws in) and the pixel size. On a scaled display they differ, and the ratio
 * is what SDL_GetWindowSizeInPixels() and SDL_GetWindowPixelDensity() use.
 * Win32 hands us both: dmPels* is the physical size, and the primary monitor's
 * logical size is the one GetSystemMetrics() reports with DPI awareness on. */
static UINT win32_system_dpi(void)
{
    const UINT dpi = SDLOP_GetDpiForSystem();
    return dpi ? dpi : USER_DEFAULT_SCREEN_DPI;
}

/* Pixel density for one monitor: physical pixels per logical unit. Per-monitor
 * DPI is what SDL3 exposes, with the system DPI as the Win7 fallback. */
#ifndef MDT_EFFECTIVE_DPI
#define MDT_EFFECTIVE_DPI 0
#endif
static float win32_monitor_pixel_density(const DEVMODEW *dm)
{
    UINT dpi = 0, dpi_x = 0, dpi_y = 0;
    const POINT pt = {
        dm->dmPosition.x + (LONG)dm->dmPelsWidth / 2,
        dm->dmPosition.y + (LONG)dm->dmPelsHeight / 2
    };
    const HMONITOR monitor = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
    if (SDLOP_GetDpiForMonitor(monitor, MDT_EFFECTIVE_DPI, &dpi_x, &dpi_y) && dpi_x) {
        dpi = dpi_x;
    } else {
        dpi = win32_system_dpi();
    }
    return (float)dpi / (float)USER_DEFAULT_SCREEN_DPI;
}

static void win32_add_displays(SDLop_VideoDevice *device)
{
    (void)device;
    if (sdlop.num_displays > 0) {
        return;
    }
    /* One SDL display per monitor, in EnumDisplayMonitors order. */
    sdlop_win32.monitor_count = GetSystemMetrics(SM_CMONITORS);
    if (sdlop_win32.monitor_count <= 0) {
        sdlop_win32.monitor_count = 1;
    }
    sdlop_win32.monitors = (SDLop_Win32Monitor *)SDL_calloc((size_t)sdlop_win32.monitor_count, sizeof(SDLop_Win32Monitor));
    if (!sdlop_win32.monitors) {
        return;
    }
    /* primary first so displays[0] is the desktop mode */
    int idx = 0;
    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; i < sdlop_win32.monitor_count && idx < sdlop_win32.monitor_count; i++) {
            DISPLAY_DEVICEW dd;
            SDL_zero(dd);
            dd.cb = sizeof(dd);
            if (!EnumDisplayDevicesW(NULL, (DWORD)i, &dd, 0)) {
                continue;
            }
            const bool primary = (dd.StateFlags & DISPLAY_DEVICE_PRIMARY_DEVICE) != 0;
            if ((pass == 0) != primary) {
                continue;
            }
            DEVMODEW dm;
            SDL_zero(dm);
            dm.dmSize = sizeof(dm);
            if (!EnumDisplaySettingsW(dd.DeviceName, ENUM_CURRENT_SETTINGS, &dm)) {
                continue;
            }
            SDLop_Win32Monitor *mon = &sdlop_win32.monitors[idx];
            SDL_wcslcpy(mon->device, dd.DeviceName, SDL_arraysize(mon->device));
            mon->rect.left = dm.dmPosition.x;
            mon->rect.top = dm.dmPosition.y;
            mon->rect.right = dm.dmPosition.x + (LONG)dm.dmPelsWidth;
            mon->rect.bottom = dm.dmPosition.y + (LONG)dm.dmPelsHeight;
            mon->refresh_hz = dm.dmDisplayFrequency > 1 ? (int)dm.dmDisplayFrequency : 60;
            char name[128];
            SDL_snprintf(name, sizeof(name), "\\\\.\\DISPLAY%d", idx + 1);
            /* AddDisplay takes the logical (DPI-independent) size; the
             * driver's GetWindowSizeInPixels applies the density. */
            const float density = win32_monitor_pixel_density(&dm);
            const int logical_w = (int)SDL_lroundf((float)dm.dmPelsWidth / density);
            const int logical_h = (int)SDL_lroundf((float)dm.dmPelsHeight / density);
            SDL_DisplayID id = SDLOP_AddDisplay(name,
                                                logical_w, logical_h,
                                                mon->refresh_hz * 1000,
                                                dm.dmPelsWidth >= dm.dmPelsHeight ? SDL_ORIENTATION_LANDSCAPE : SDL_ORIENTATION_PORTRAIT,
                                                NULL, sdlop.init_done);
            SDLOP_SetDisplayPixelDensity(id, density);
            mon->displayID = id;
            /* Expose every mode the monitor reports, not just the desktop
             * one: SDL_GetFullscreenDisplayModes() and exclusive fullscreen
             * need the real list. SDLOP_AddFullscreenDisplayMode dedupes the
             * desktop mode that SDLOP_AddDisplay already registered. */
            for (DWORD m = 0; ; m++) {
                DEVMODEW mode;
                SDL_zero(mode);
                mode.dmSize = sizeof(mode);
                if (!EnumDisplaySettingsW(dd.DeviceName, m, &mode)) {
                    break;
                }
                if (!mode.dmPelsWidth || !mode.dmPelsHeight) {
                    continue;
                }
                SDL_DisplayMode sm;
                SDL_zero(sm);
                sm.w = (int)mode.dmPelsWidth;
                sm.h = (int)mode.dmPelsHeight;
                sm.pixel_density = density;
                sm.refresh_rate = mode.dmDisplayFrequency > 1 ? (float)mode.dmDisplayFrequency : 0.0f;
                SDLOP_AddFullscreenDisplayMode(id, &sm);
            }
            idx++;
        }
    }
    sdlop_win32.monitor_count = idx;
}

/* Clipboard sequence number as of the last pump; see win32_check_clipboard_update. */
static DWORD win32_clipboard_sequence;

/* SDL3 declares the process DPI awareness from SDL_HINT_WINDOWS_DPI_AWARENESS,
 * defaulting to per-monitor-v2. That is what makes a window's client size
 * follow the monitor it is on instead of being bitmap-stretched when it is
 * dragged to a display with a different scale. SetProcessDPIAware() alone is
 * the Vista-era "system" level, which pins everything to the primary monitor's
 * scale. The hint must be read before the first window exists, and the level
 * cannot be changed afterwards. */
static void win32_declare_dpi_awareness(void)
{
    const char *hint = SDL_GetHint("SDL_WINDOWS_DPI_AWARENESS");
    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    /* The pointer typedef is what _WIN32_WINNT gates; spelling it out keeps
     * this compiling against older SDKs without a cast-function-type warning. */
    typedef BOOL (WINAPI * PFN_setcontext)(DPI_AWARENESS_CONTEXT);
    PFN_setcontext set_context = NULL;
    if (user32) {
        set_context = (PFN_setcontext)(void (*)(void))GetProcAddress(user32, "SetProcessDpiAwarenessContext");
    }

    if (hint && SDL_strcmp(hint, "unaware") == 0) {
        if (set_context) {
            set_context(DPI_AWARENESS_CONTEXT_UNAWARE);
        }
        return;
    }
    if (hint && SDL_strcmp(hint, "system") == 0) {
        if (set_context && set_context(DPI_AWARENESS_CONTEXT_SYSTEM_AWARE)) {
            return;
        }
        SetProcessDPIAware();
        return;
    }
    if (hint && SDL_strcmp(hint, "permonitor") == 0) {
        if (set_context && set_context(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE)) {
            return;
        }
        return; /* asked for v1; do not silently upgrade to v2 */
    }
    /* default, and "permonitorv2" */
    if (set_context && set_context(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2)) {
        return;
    }
    /* Pre-1607 Windows: the best that is available there. */
    SetProcessDPIAware();
}

static bool win32_Init(SDLop_VideoDevice *device)
{
    SDL_zero(sdlop_win32);
    WM_TASKBARBUTTONCREATED = RegisterWindowMessageW(L"TaskbarButtonCreated");
    win32_declare_dpi_awareness();
    if (!win32_register_class()) {
        return false;
    }
    win32_add_displays(device);
    /* the character each key produces depends on the layout installed now */
    SDLOP_Win32UpdateKeyboardLayout();
    sdlop_win32.window_count = 0;
    /* Baseline for external clipboard change detection: anything that changes
     * this number afterwards belongs to another application. */
    win32_clipboard_sequence = GetClipboardSequenceNumber();

    /* Raw keyboard input is opt-in, like SDL3: the hint defaults to off. The
     * callbacks keep it in sync if the application sets the hint later. */
    sdlop_win32.raw_keyboard_enabled = SDLOP_GetStringBoolean(SDL_GetHint(SDL_HINT_WINDOWS_RAW_KEYBOARD), false);
    sdlop_win32.raw_keyboard_nohotkeys = SDLOP_GetStringBoolean(SDL_GetHint(SDL_HINT_WINDOWS_RAW_KEYBOARD_EXCLUDE_HOTKEYS), false);
    sdlop_win32.raw_keyboard_inputsink = SDLOP_GetStringBoolean(SDL_GetHint(SDL_HINT_WINDOWS_RAW_KEYBOARD_INPUTSINK), false);
    SDL_AddHintCallback(SDL_HINT_WINDOWS_RAW_KEYBOARD, win32_raw_keyboard_hint_changed, device);
    SDL_AddHintCallback(SDL_HINT_WINDOWS_RAW_KEYBOARD_EXCLUDE_HOTKEYS, win32_raw_keyboard_nohotkeys_hint_changed, device);
    SDL_AddHintCallback(SDL_HINT_WINDOWS_RAW_KEYBOARD_INPUTSINK, win32_raw_keyboard_inputsink_hint_changed, device);
    win32_register_raw_keyboard();
    return true;
}

static void win32_Quit(SDLop_VideoDevice *device)
{
    SDL_RemoveHintCallback(SDL_HINT_WINDOWS_RAW_KEYBOARD, win32_raw_keyboard_hint_changed, device);
    SDL_RemoveHintCallback(SDL_HINT_WINDOWS_RAW_KEYBOARD_EXCLUDE_HOTKEYS, win32_raw_keyboard_nohotkeys_hint_changed, device);
    SDL_RemoveHintCallback(SDL_HINT_WINDOWS_RAW_KEYBOARD_INPUTSINK, win32_raw_keyboard_inputsink_hint_changed, device);
    /* Leave no process-global registration behind for the next SDL_Init(). */
    sdlop_win32.raw_keyboard_enabled = false;
    win32_register_raw_keyboard();
    /* the GL bootstrap window belongs to the class unregistered just below,
     * so it has to go first */
    SDLOP_Win32GLQuit();
    if (sdlop_win32.class_registered) {
        UnregisterClassW(SDLOP_WIN32_CLASS, GetModuleHandleW(NULL));
        sdlop_win32.class_registered = false;
    }
    SDL_free(sdlop_win32.monitors);
    sdlop_win32.monitors = NULL;
    sdlop_win32.monitor_count = 0;
    while (sdlop.num_displays > 0) {
        SDLOP_DelDisplay(sdlop.displays[sdlop.num_displays - 1].id, false);
    }
}

/* ------------------------------------------------------------------ */
/* Event pump                                                          */
/* ------------------------------------------------------------------ */

/* Win32 raises no event when another application changes the clipboard, so
 * SDL3 compares the clipboard sequence number after each pump and reports a
 * non-owner update when it moves. Without this SDL_GetClipboardText silently
 * keeps returning the old string after a copy made in another program. */
static UINT win32_clipboard_format_png(void);   /* defined with the clipboard code */
static bool win32_open_clipboard(void);         /* ditto */

static void win32_check_clipboard_update(void)
{
    const DWORD count = GetClipboardSequenceNumber();
    char **mime_types = NULL;
    size_t num = 0;
    size_t capacity = 0;
    bool has_png = false;
    bool has_text = false;

    if (count == win32_clipboard_sequence) {
        return;
    }
    win32_clipboard_sequence = count;
    if (!count) {
        return; /* the clipboard was emptied and has no owner */
    }
    if (!SDL_EventEnabled(SDL_EVENT_CLIPBOARD_UPDATE)) {
        return; /* nobody is listening; do not pay for the format scan */
    }

    if (IsClipboardFormatAvailable(CF_UNICODETEXT) || IsClipboardFormatAvailable(CF_TEXT)) {
        has_text = true;
    }
    if (win32_clipboard_format_png() && IsClipboardFormatAvailable(win32_clipboard_format_png())) {
        has_png = true;
    }
    if (!has_text && !has_png) {
        return;
    }
    capacity = (has_text ? 1 : 0) + (has_png ? 1 : 0);
    mime_types = (char **)SDL_calloc(capacity + 1, sizeof(char *));
    if (!mime_types) {
        return;
    }
    if (has_text) {
        mime_types[num] = SDL_strdup("text/plain;charset=utf-8");
        if (mime_types[num]) {
            num++;
        }
    }
    if (has_png) {
        mime_types[num] = SDL_strdup("image/png");
        if (mime_types[num]) {
            num++;
        }
    }
    if (num) {
        /* owner = false: another application owns the clipboard now, so the
         * app's own offer callback is released and these types are what
         * reading will produce. */
        mime_types[num] = NULL;
        SDLOP_SendClipboardUpdate(false, mime_types, num);
    } else {
        SDL_free(mime_types);
        mime_types = NULL;
    }
    /* SDLOP_SendClipboardUpdate keeps the array on the false path; freeing it
     * here would leave the event pointing at freed memory. */
}

static void win32_PumpEvents(SDLop_VideoDevice *device, int timeout_ms)
{
    (void)device;
    MSG msg;
    win32_check_clipboard_update();
    if (timeout_ms < 0) {
        while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        return;
    }
    /* Blocking wait: SDL_WaitEvent semantics. MsgWaitForMultipleObjects
     * wakes on input *and* on messages posted to this thread. */
    const DWORD start = GetTickCount();
    for (;;) {
        while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (timeout_ms == 0) {
            return;
        }
        DWORD wait = timeout_ms < 0 ? 0 : (DWORD)timeout_ms;
        if (timeout_ms > 0) {
            const DWORD elapsed = GetTickCount() - start;
            if (elapsed >= (DWORD)timeout_ms) {
                return;
            }
            wait = (DWORD)timeout_ms - elapsed;
        }
        MsgWaitForMultipleObjects(0, NULL, FALSE, wait, QS_ALLINPUT);
        if (timeout_ms > 0 && (GetTickCount() - start) >= (DWORD)timeout_ms) {
            return;
        }
        if (timeout_ms < 0) {
            continue; /* SDL_WaitEvent: block forever for the next message */
        }
        return;
    }
}

static int win32_GetEventFD(SDLop_VideoDevice *device)
{
    (void)device;
    return -1; /* no pollable fd: Win32 messages are pumped, not polled */
}

/* ------------------------------------------------------------------ */
/* Device table                                                        */
/* ------------------------------------------------------------------ */


/* ---- Clipboard ----------------------------------------------------------
 *
 * Win32 keeps the clipboard itself: an app hands over a block of memory per
 * format and the system shares it, so there is nothing to render later. Real
 * SDL3 does the same and notes that delayed rendering buys nothing for text
 * and images (both are requested immediately). Accessibility formats such as
 * text/html are converted to CF_HTML, the way CF_HTML-aware apps expect.
 *
 * Formats SDLop does not implement here fall back to the in-process clipboard,
 * which is the generic behaviour when these hooks are NULL.
 */

/* Formats a caller should see as text when reading the clipboard. */
static bool win32_is_text_mime_type(const char *mime_type)
{
    /* SDL3 uses the same prefix test (SDL_IsTextMimeType). */
    return SDL_strncmp(mime_type, "text", 4) == 0;
}

/* Any window of ours will do as the clipboard owner; NULL is also valid (the
 * clipboard is then owned by the task), so this never fails the operation. */
static HWND win32_clipboard_window(void)
{
    SDL_Window *window = sdlop.keyboard_focus;
    if (!window) {
        window = sdlop.windows;
    }
    if (window && window->driverdata) {
        return ((SDLop_Win32WindowData *)window->driverdata)->hwnd;
    }
    return NULL;
}

/* The clipboard is a shared resource: another process may hold it open, so
 * retry briefly instead of failing outright (as SDL3 does). */
static bool win32_open_clipboard(void)
{
    HWND owner = win32_clipboard_window();
    int attempt;

    for (attempt = 0; attempt < 3; ++attempt) {
        if (OpenClipboard(owner)) {
            return true;
        }
        SDL_Delay(10);
    }
    return SDL_SetError("Couldn't open clipboard");
}

static UINT win32_clipboard_format_png(void)
{
    static UINT format;
    if (!format) {
        format = RegisterClipboardFormatW(L"PNG");
    }
    return format;
}

static bool win32_set_clipboard_text(const char *mime_type)
{
    size_t size = 0;
    wchar_t *wide;
    HGLOBAL memory;
    int length;
    bool result = false;

    /* One fetch: SDLOP_GetInternalClipboardData runs the application's data
     * callback, and asking twice for the size and then the bytes called it
     * twice for a single copy. */
    void *utf8 = SDLOP_GetInternalClipboardData(mime_type, &size);
    if (!utf8) {
        return true; /* the app offered no text under this type */
    }
    if (!size) {
        SDL_free(utf8);
        return true;
    }

    length = MultiByteToWideChar(CP_UTF8, 0, (const char *)utf8, (int)size, NULL, 0);
    if (length > 0) {
        memory = GlobalAlloc(GMEM_MOVEABLE, ((SIZE_T)length + 1) * sizeof(wchar_t));
        if (memory) {
            wide = (wchar_t *)GlobalLock(memory);
            if (wide) {
                MultiByteToWideChar(CP_UTF8, 0, (const char *)utf8, (int)size, wide, length);
                wide[length] = L'\0';
                GlobalUnlock(memory);
                if (SetClipboardData(CF_UNICODETEXT, memory)) {
                    result = true; /* the system owns the block now */
                } else {
                    GlobalFree(memory);
                    SDL_SetError("Couldn't set clipboard data");
                }
            } else {
                GlobalFree(memory);
                SDL_SetError("Couldn't lock clipboard memory");
            }
        } else {
            SDL_SetError("Couldn't allocate clipboard memory");
        }
    }
    SDL_free(utf8);
    return result;
}

/* text/html is exposed to Windows apps as CF_HTML: a header of byte offsets,
 * then the markup. The offsets are ten-digit fixed width fields, so they can be
 * patched after the header is laid out. They are located by name rather than by
 * hardcoded positions -- an earlier version used positions I had counted by
 * hand, and every one was wrong, which overwrote "StartHTML" with digits. */
static void win32_patch_offset(char *buffer, const char *field, size_t value)
{
    char *at = SDL_strstr(buffer, field);
    if (at) {
        char digits[16];
        SDL_snprintf(digits, sizeof(digits), "%010lu", (unsigned long)value);
        SDL_memcpy(at + SDL_strlen(field), digits, 10);
    }
}

static bool win32_set_clipboard_html(const char *mime_type)
{
    static const char header[] =
        "Version:0.9\r\n"
        "StartHTML:" "0000000000" "\r\n"
        "EndHTML:" "0000000000" "\r\n"
        "StartFragment:" "0000000000" "\r\n"
        "EndFragment:" "0000000000" "\r\n";
    static const char open_marker[] = "<!--StartFragment-->";
    static const char close_marker[] = "<!--EndFragment-->";
    size_t size = 0;
    void *html;
    char *buffer;
    HGLOBAL memory = NULL;
    const size_t header_len = sizeof(header) - 1;
    const size_t open_len = sizeof(open_marker) - 1;
    const size_t close_len = sizeof(close_marker) - 1;
    const size_t fragment_start = header_len + open_len;
    size_t total;
    UINT format;
    bool result = false;

    html = SDLOP_GetInternalClipboardData(mime_type, &size);
    if (!html) {
        return true; /* the app offered no HTML under this type */
    }
    if (!size) {
        SDL_free(html);
        return true;
    }
    total = header_len + open_len + size + close_len;

    buffer = (char *)SDL_malloc(total);
    if (!buffer) {
        SDL_free(html);
        return SDL_SetError("Out of memory");
    }
    SDL_memcpy(buffer, header, header_len);
    SDL_memcpy(buffer + header_len, open_marker, open_len);
    SDL_memcpy(buffer + fragment_start, html, size);
    SDL_memcpy(buffer + fragment_start + size, close_marker, close_len);
    SDL_free(html);

    /* StartHTML is the offset of the HTML *context*, not of the "Version:"
     * header: the spec starts it at "<html>" (or at the fragment when that is
     * omitted, as here), and readers that take 0 literally try to parse the
     * Version/StartHTML lines as markup. */
    win32_patch_offset(buffer, "StartHTML:", fragment_start);
    win32_patch_offset(buffer, "EndHTML:", total);
    win32_patch_offset(buffer, "StartFragment:", fragment_start);
    win32_patch_offset(buffer, "EndFragment:", fragment_start + size);

    memory = GlobalAlloc(GMEM_MOVEABLE, total);
    if (memory) {
        void *locked = GlobalLock(memory);
        if (locked) {
            SDL_memcpy(locked, buffer, total);
            GlobalUnlock(memory);
            format = RegisterClipboardFormatW(L"HTML Format");
            if (format && SetClipboardData(format, memory)) {
                result = true;
                SDL_free(buffer);
                return result;
            }
            GlobalFree(memory);
        } else {
            GlobalFree(memory);
        }
    } else {
        SDL_SetError("Out of memory");
    }
    SDL_free(buffer);
    if (!result) {
        /* A FALSE return with no error set leaves callers with a stale
         * SDL_GetError() from something unrelated. */
        SDL_SetError("Couldn't set clipboard data");
    }
    return result;
}

static bool win32_set_clipboard_image(const char *mime_type)
{
    size_t size = 0;
    void *data;
    HGLOBAL memory;
    bool result = false;

    data = SDLOP_GetInternalClipboardData(mime_type, &size);
    if (!data) {
        return true;
    }
    if (!size) {
        SDL_free(data);
        return true;
    }

    memory = GlobalAlloc(GMEM_MOVEABLE, size);
    if (memory) {
        void *locked = GlobalLock(memory);
        if (locked) {
            SDL_memcpy(locked, data, size);
            GlobalUnlock(memory);
            if (SetClipboardData(win32_clipboard_format_png(), memory)) {
                result = true;
            } else {
                GlobalFree(memory);
            }
        } else {
            GlobalFree(memory);
        }
    }
    SDL_free(data);
    return result;
}

static bool win32_SetClipboardData(SDLop_VideoDevice *device)
{
    const char *const *mime_types = NULL;
    size_t count = 0;
    size_t i;
    bool result = true;

    (void)device;
    mime_types = SDLOP_GetClipboardOfferMimeTypes(&count);
    if (!win32_open_clipboard()) {
        return false;
    }
    EmptyClipboard();
    for (i = 0; i < count; ++i) {
        const char *mime_type = mime_types[i];
        if (win32_is_text_mime_type(mime_type)) {
            /* Windows has one text flavour; offer the first text type only,
             * as SDL3 does. */
            if (!win32_set_clipboard_text(mime_type)) {
                result = false;
            }
            break;
        }
    }
    for (i = 0; i < count; ++i) {
        const char *mime_type = mime_types[i];
        if (SDL_strcmp(mime_type, "text/html") == 0) {
            if (!win32_set_clipboard_html(mime_type)) {
                result = false;
            }
        } else if (SDL_strcmp(mime_type, "image/png") == 0) {
            if (!win32_set_clipboard_image(mime_type)) {
                result = false;
            }
        }
    }
    CloseClipboard();
    /* Own change: adopt the new sequence number, or the next SDL_PumpEvents
     * sees a foreign sequence, concludes the clipboard changed hands and
     * cancels the application's own offer (cleanup callback, MIME data freed,
     * plus a spurious CLIPBOARD_UPDATE with owner == false). */
    win32_clipboard_sequence = GetClipboardSequenceNumber();
    return result;
}

/* CF_UNICODETEXT is an HGLOBAL owned by another process. -1 makes
 * WideCharToMultiByte scan for a NUL, so first bound that scan with
 * GlobalSize() (dropping an odd trailing byte that is not a wchar_t). */
static char *win32_clipboard_text_from_unicode(HANDLE handle)
{
    const size_t chars = (size_t)GlobalSize(handle) / sizeof(wchar_t);
    const wchar_t *wide = (const wchar_t *)GlobalLock(handle);
    char *utf8 = NULL;
    size_t len;

    if (!wide) {
        return NULL;
    }
    for (len = 0; len < chars && wide[len]; ++len) {
        /* require a terminator inside the block before using cb = -1 */
    }
    if (len < chars) {
        const int bytes = WideCharToMultiByte(CP_UTF8, 0, wide, -1, NULL, 0, NULL, NULL);
        if (bytes > 0) {
            utf8 = (char *)SDL_malloc((size_t)bytes);
            if (utf8) {
                WideCharToMultiByte(CP_UTF8, 0, wide, -1, utf8, bytes, NULL, NULL);
            }
        }
    }
    GlobalUnlock(handle);
    return utf8;
}

/* CF_TEXT is the ANSI flavour. Wine and Windows both still expose it, and an
 * app that only understands CF_TEXT has nothing otherwise. */
static char *win32_clipboard_text_from_ansi(HANDLE handle)
{
    const size_t available = (size_t)GlobalSize(handle);
    const char *ansi = (const char *)GlobalLock(handle);
    char *utf8 = NULL;

    if (ansi) {
        /* MultiByteToWideChar takes an int count, so refuse a block that
         * cannot be described by one. */
        if (available <= 0x7FFFFFFFu) {
            size_t len = 0;

            /* Bound the conversion by GlobalSize(): cb = -1 on a foreign
             * HGLOBAL can walk past its end if the other app omitted NUL. */
            while (len < available && ansi[len]) {
                len++;
            }
            if (len < available) {
                const int needed = MultiByteToWideChar(CP_ACP, 0, ansi, (int)len, NULL, 0);
                if (needed > 0) {
                    wchar_t *wide = (wchar_t *)SDL_malloc(((size_t)needed + 1) * sizeof(wchar_t));
                    if (wide && MultiByteToWideChar(CP_ACP, 0, ansi, (int)len, wide, needed) == needed) {
                        wide[needed] = 0; /* -1 now stops inside our own buffer */
                        const int bytes = WideCharToMultiByte(CP_UTF8, 0, wide, -1, NULL, 0, NULL, NULL);
                        if (bytes > 0) {
                            utf8 = (char *)SDL_malloc((size_t)bytes);
                            if (utf8) {
                                WideCharToMultiByte(CP_UTF8, 0, wide, -1, utf8, bytes, NULL, NULL);
                            }
                        }
                    }
                    SDL_free(wide);
                }
            }
        }
        GlobalUnlock(handle);
    }
    return utf8;
}

static void *win32_GetClipboardData(SDLop_VideoDevice *device, const char *mime_type, size_t *size)
{
    void *data = NULL;

    (void)device;
    *size = 0;
    if (win32_is_text_mime_type(mime_type)) {
        if (IsClipboardFormatAvailable(CF_UNICODETEXT)) {
            if (win32_open_clipboard()) {
                HANDLE handle = GetClipboardData(CF_UNICODETEXT);
                if (handle) {
                    char *utf8 = win32_clipboard_text_from_unicode(handle);
                    if (utf8) {
                        *size = SDL_strlen(utf8);
                        data = utf8;
                    }
                }
                CloseClipboard();
            }
        } else if (IsClipboardFormatAvailable(CF_TEXT)) {
            if (win32_open_clipboard()) {
                HANDLE handle = GetClipboardData(CF_TEXT);
                if (handle) {
                    char *utf8 = win32_clipboard_text_from_ansi(handle);
                    if (utf8) {
                        *size = SDL_strlen(utf8);
                        data = utf8;
                    }
                }
                CloseClipboard();
            }
        }
        return data;
    }
    if (SDL_strcmp(mime_type, "image/png") == 0) {
        const UINT format = win32_clipboard_format_png();
        if (format && IsClipboardFormatAvailable(format) && win32_open_clipboard()) {
            HANDLE handle = GetClipboardData(format);
            if (handle) {
                const size_t bytes = (size_t)GlobalSize(handle);
                const void *locked = GlobalLock(handle);
                if (locked) {
                    data = SDL_malloc(bytes);
                    if (data) {
                        SDL_memcpy(data, locked, bytes);
                        *size = bytes;
                    }
                    GlobalUnlock(handle);
                }
            }
            CloseClipboard();
        }
        return data;
    }
    return SDLOP_GetInternalClipboardData(mime_type, size);
}

static bool win32_HasClipboardData(SDLop_VideoDevice *device, const char *mime_type)
{
    (void)device;
    if (win32_is_text_mime_type(mime_type)) {
        return (IsClipboardFormatAvailable(CF_UNICODETEXT) ||
                IsClipboardFormatAvailable(CF_TEXT)) ? true : false;
    }
    if (SDL_strcmp(mime_type, "image/png") == 0) {
        const UINT format = win32_clipboard_format_png();
        return (format && IsClipboardFormatAvailable(format)) ? true : false;
    }
    return SDLOP_HasInternalClipboardData(mime_type);
}

SDLop_VideoDevice SDLop_windows_device = {
    .name = "windows",
    /* Popup windows are implemented here (window_style_for gives tooltips and
     * popup menus their own styles, and their placement is computed against the
     * parent), but the flag was never set, so SDL_CreatePopupWindow rejected
     * every one of them with "That operation is not supported". Win32 input is
     * not window_system_input: the window message loop is the source. */
    .supports_popups = true,
    .Init = win32_Init,
    .Quit = win32_Quit,
    .CreateWindow = win32_CreateWindow,
    .DestroyWindow = win32_DestroyWindow,
    .ShowWindow = win32_ShowWindow,
    .HideWindow = win32_HideWindow,
    .SetWindowTitle = win32_SetWindowTitle,
    .SetWindowSize = win32_SetWindowSize,
    .SetWindowPosition = win32_SetWindowPosition,
    .MinimizeWindow = win32_MinimizeWindow,
    .MaximizeWindow = win32_MaximizeWindow,
    .RestoreWindow = win32_RestoreWindow,
    .SetWindowFullscreen = win32_SetWindowFullscreen,
    .SetDisplayMode = win32_SetDisplayMode,
    .RaiseWindow = win32_RaiseWindow,
    .SetWindowClearColor = win32_SetWindowClearColor,
    .SetWindowRelativeMouseMode = win32_SetWindowRelativeMouseMode,
    .PumpEvents = win32_PumpEvents,
    .GetEventFD = win32_GetEventFD,
    .CreateWindowFramebuffer = win32_CreateWindowFramebuffer,
    .UpdateWindowFramebuffer = win32_UpdateWindowFramebuffer,
    .DestroyWindowFramebuffer = win32_DestroyWindowFramebuffer,

    /* OpenGL and Vulkan live in their own files */
    .GL_CreateContext = SDLOP_Win32GLCreateContext,
    .GL_MakeCurrent = SDLOP_Win32GLMakeCurrent,
    .GL_SwapBuffers = SDLOP_Win32GLSwapBuffers,
    .GL_DeleteContext = SDLOP_Win32GLDeleteContext,
    .GL_GetProcAddress = SDLOP_Win32GLGetProcAddress,
    .GL_SetSwapInterval = SDLOP_Win32GLSetSwapInterval,
    .GL_GetSwapInterval = SDLOP_Win32GLGetSwapInterval,
    .Vulkan_CreateSurface = SDLOP_Win32VulkanCreateSurface,
    .Vulkan_GetInstanceExtensions = SDLOP_Win32VulkanGetInstanceExtensions,
    .Vulkan_GetPresentationSupport = SDLOP_Win32VulkanGetPresentationSupport,
    .SetClipboardData = win32_SetClipboardData,
    .GetClipboardData = win32_GetClipboardData,
    .HasClipboardData = win32_HasClipboardData,

    .SetWindowMinimumSize = win32_SetWindowMinimumSize,
    .SetWindowMaximumSize = win32_SetWindowMaximumSize,
    .GetWindowBordersSize = win32_GetWindowBordersSize,
    .SetWindowOpacity = win32_SetWindowOpacity,
    .SetWindowAlwaysOnTop = win32_SetWindowAlwaysOnTop,
    .SetWindowBordered = win32_SetWindowBordered,
    .SetWindowResizable = win32_SetWindowResizable,
    .SetWindowIcon = win32_SetWindowIcon,
    .SetWindowMouseGrab = win32_SetWindowMouseGrab,
    .SetWindowKeyboardGrab = win32_SetWindowKeyboardGrab,
    .SetWindowMouseRect = win32_SetWindowMouseRect,
    .CreateCursor = win32_CreateCursor,
    .FreeCursor = win32_FreeCursor,
    .ShowCursor = win32_ShowCursor,
    .SuspendScreenSaver = win32_SuspendScreenSaver,
    .CaptureMouse = win32_CaptureMouse,
    .SetWindowHitTest = win32_SetWindowHitTest,
    .UpdateWindowShape = win32_UpdateWindowShape,
    .StartTextInput = win32_StartTextInput,
    .StopTextInput = win32_StopTextInput,
    .UpdateTextInputArea = win32_UpdateTextInputArea,
    .ClearComposition = win32_ClearComposition,
    .ResizeWindowFramebuffer = win32_ResizeWindowFramebuffer,
    .GetWindowICCProfile = win32_GetWindowICCProfile,
    .GetWindowSizeInPixels = win32_GetWindowSizeInPixels,
    .ShowWindowSystemMenu = win32_ShowWindowSystemMenu,
    .SetWindowAspectRatio = win32_SetWindowAspectRatio,
    .WarpMouse = win32_WarpMouse,
    .WarpMouseGlobal = win32_WarpMouseGlobal,
    .GetGlobalMouseState = win32_GetGlobalMouseState,
    .FlashWindow = win32_FlashWindow,
    /* No .SyncWindow: window state on Win32 is applied synchronously by
     * SetWindowPos/ShowWindow, and the core returns true when a driver does
     * not implement it. A first attempt implemented it as "false while the
     * window has queued messages", which made SDL_SyncWindow() report failure
     * for any unrelated pending message -- an ordinary WM_NULL was enough. */
    .AcceptDragAndDrop = win32_AcceptDragAndDrop,
    .SetWindowFocusable = win32_SetWindowFocusable,
    .SetWindowParent = win32_SetWindowParent,
    .SetWindowModal = win32_SetWindowModal,
    .GetSystemTheme = win32_GetSystemTheme,
};

#endif /* _WIN32 */
