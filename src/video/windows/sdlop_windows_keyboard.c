/*
  SDLop - Windows keyboard (key translation + raw keyboard input), split from sdlop_windows.c (SDL3 layout).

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
/* Key translation                                                     */
/* ------------------------------------------------------------------ */

/* Win32 virtual-key + scancode -> SDL. Windows scancodes are the same set
 * SDL exposes as SDL_Scancode values for the main keyboard block, which is
 * why SDL3 can use them almost directly: the differences are the extended
 * keys and the multimedia/pause family. */
/* Resolve a WM_KEY* message to an SDL_Scancode plus the scan code to pack
 * into the rawcode. The translation itself lives in SDL_win32_keymap.c so the
 * scancode table sits with the rest of the Windows key mapping and can be
 * tested headless. */
static SDL_Scancode scancode_from_msg(const MSG *msg, Uint16 *rawcode)
{
    const Uint16 keyflags = HIWORD(msg->lParam);
    Uint16 scan_code = LOBYTE(keyflags);

    /* The On-Screen Keyboard can send the break code, with bit 7 set. */
    scan_code &= (Uint16)~0x80;

    if (scan_code != 0) {
        if ((keyflags & KF_EXTENDED) == KF_EXTENDED) {
            scan_code = MAKEWORD(scan_code, 0xe0);
        } else if (scan_code == 0x45) {
            /* Pause reports 0x45; its real code is E0 46 */
            scan_code = 0xe046;
        }
    } else {
        /* Some keys (multimedia, etc.) arrive without a scan code. */
        scan_code = LOWORD(MapVirtualKeyW((UINT)LOWORD(msg->wParam), MAPVK_VK_TO_VSC_EX));
        if (scan_code == 0xe11d) {
            /* Pause reports E1 1D; use the Win32 Pause code */
            scan_code = 0xe046;
        }
    }

    if (rawcode) {
        *rawcode = scan_code;
    }
    return SDLOP_Win32ScancodeFromScan(scan_code);
}


/* Translate the character a WM_CHAR/WM_UNICHAR produced. WM_CHAR gives UTF-16
 * code units; WM_UNICHAR gives a code point. */
static void send_text_from_msg(const MSG *msg)
{
    wchar_t utf16[2];
    char utf8[8];
    if (msg->message == WM_UNICHAR) {
        const Uint32 cp = (Uint32)msg->wParam;
        if (cp == UNICODE_NOCHAR) {
            return;
        }
        if (cp < 0xD800 || cp > 0xDFFF) {
            /* encode by hand: no SDL_iconv dependency in the driver */
            if (cp < 0x80) {
                utf8[0] = (char)cp;
                utf8[1] = 0;
                SDLOP_SendKeyboardText(utf8, SDLOP_Win32Timestamp());
            } else if (cp < 0x800) {
                utf8[0] = (char)(0xC0 | (cp >> 6));
                utf8[1] = (char)(0x80 | (cp & 0x3F));
                utf8[2] = 0;
                SDLOP_SendKeyboardText(utf8, SDLOP_Win32Timestamp());
            } else if (cp < 0x10000) {
                utf8[0] = (char)(0xE0 | (cp >> 12));
                utf8[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
                utf8[2] = (char)(0x80 | (cp & 0x3F));
                utf8[3] = 0;
                SDLOP_SendKeyboardText(utf8, SDLOP_Win32Timestamp());
            } else {
                utf8[0] = (char)(0xF0 | (cp >> 18));
                utf8[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
                utf8[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
                utf8[3] = (char)(0x80 | (cp & 0x3F));
                utf8[4] = 0;
                SDLOP_SendKeyboardText(utf8, SDLOP_Win32Timestamp());
            }
        }
        return;
    }
    /* WM_CHAR: a UTF-16 code unit; surrogate pairs arrive as two messages */
    const Uint32 ch = (Uint32)msg->wParam;
    if (ch >= 0xD800 && ch <= 0xDBFF) {
        /* high surrogate: combine with the next WM_CHAR */
        const MSG *next = NULL;
        MSG peek;
        if (PeekMessageW(&peek, msg->hwnd, WM_CHAR, WM_CHAR, PM_NOREMOVE) && peek.wParam >= 0xDC00 && peek.wParam <= 0xDFFF) {
            next = &peek;
        }
        if (!next) {
            return; /* lone surrogate: drop */
        }
        GetMessageW(&peek, msg->hwnd, WM_CHAR, WM_CHAR); /* consume it */
        utf16[0] = (wchar_t)ch;
        utf16[1] = (wchar_t)peek.wParam;
        const int n = WideCharToMultiByte(CP_UTF8, 0, utf16, 2, utf8, (int)sizeof(utf8) - 1, NULL, NULL);
        if (n > 0) {
            utf8[n] = 0;
            SDLOP_SendKeyboardText(utf8, SDLOP_Win32Timestamp());
        }
        return;
    }
    if (ch >= 0xDC00 && ch <= 0xDFFF) {
        return; /* lone low surrogate */
    }
    utf16[0] = (wchar_t)ch;
    const int n = WideCharToMultiByte(CP_UTF8, 0, utf16, 1, utf8, (int)sizeof(utf8) - 1, NULL, NULL);
    if (n > 0) {
        utf8[n] = 0;
        SDLOP_SendKeyboardText(utf8, SDLOP_Win32Timestamp());
    }
}

/* ------------------------------------------------------------------ */
/* Raw keyboard input (SDL_HINT_WINDOWS_RAW_KEYBOARD)                  */
/*                                                                     */
/* Win32 delivers raw keyboard packets to the window with keyboard     */
/* focus, as RIM_TYPEKEYBOARD WM_INPUT messages carrying the hardware  */
/* make code and the E0/E1 prefix bits. That is the only way to tell   */
/* left and right Shift/Ctrl/Alt apart by hardware scan code, and it   */
/* is what SDL3 registers when the hint is on.                         */
/*                                                                     */
/* Registration is process-global: the hwndTarget is NULL, so packets */
/* follow keyboard focus rather than one window. RIDEV_REMOVE is the   */
/* documented way to deregister, and it is only issued when something  */
/* is actually registered -- removing a registration that does not     */
/* exist is not harmless.                                              */
/* ------------------------------------------------------------------ */

static void win32_handle_raw_keyboard(const RAWKEYBOARD *raw, Uint64 ts);

/* Does the raw path own keyboard events right now?
 *
 * Both raw keyboard paths (SDL_HINT_WINDOWS_RAW_KEYBOARD and the raw input
 * worker) publish keys, and WM_KEYDOWN publishes the same keys again. Exactly
 * one of the two may deliver, or every release arrives twice -- measured:
 * "UP Left Shift UP Left Shift" before this predicate existed.
 *
 * While text input is active the IME owns the keyboard: the raw path stands
 * down for presses, so WM_KEY* is the one that must deliver. Both places ask
 * this function so they cannot disagree -- an earlier version had the two
 * conditions written separately and keys disappeared entirely.
 *
 * (Defined after the driver's own window_proc needs it, so it lives here as a
 * forward-declared helper next to the raw keyboard code.) */
static bool win32_raw_keyboard_owns_keys(void)
{
    if (!(SDLOP_RawInputIsSource() || sdlop_win32.raw_keyboard_registered)) {
        return false;
    }
    if (sdlop.keyboard_focus && sdlop.keyboard_focus->text_input_active) {
        return false;
    }
    return true;
}

/* RIDEV_INPUTSINK requires a real hwndTarget -- the API rejects NULL with
 * ERROR_INVALID_PARAMETER, for the mouse as well as the keyboard. Background
 * input therefore needs a window of its own, and a message-only window is the
 * right one: it never shows, never takes focus. */
static LRESULT CALLBACK win32_raw_input_proc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam)
{
    if (msg == WM_INPUT) {
        RAWINPUT packet;
        UINT size = sizeof(packet);
        if (GetRawInputData((HRAWINPUT)lparam, RID_INPUT, &packet, &size, sizeof(RAWINPUTHEADER)) != (UINT)-1) {
            if (packet.header.dwType == RIM_TYPEKEYBOARD) {
                win32_handle_raw_keyboard(&packet.data.keyboard, SDLOP_Win32Timestamp());
            }
        }
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wparam, lparam);
}

static HWND win32_raw_input_window(void)
{
    HWND hwnd;
    WNDCLASSW wc;

    if (sdlop_win32.raw_input_hwnd) {
        return sdlop_win32.raw_input_hwnd;
    }
    SDL_zero(wc);
    wc.lpfnWndProc = win32_raw_input_proc;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.lpszClassName = L"SDLopRawInput";
    if (!RegisterClassW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        return NULL;
    }
    hwnd = CreateWindowExW(0, L"SDLopRawInput", NULL, 0, 0, 0, 0, 0,
                           HWND_MESSAGE, NULL, GetModuleHandleW(NULL), NULL);
    if (hwnd) {
        sdlop_win32.raw_input_hwnd = hwnd;
    }
    return hwnd;
}

static void win32_destroy_raw_input_window(void)
{
    if (sdlop_win32.raw_input_hwnd) {
        DestroyWindow(sdlop_win32.raw_input_hwnd);
        sdlop_win32.raw_input_hwnd = NULL;
        UnregisterClassW(L"SDLopRawInput", GetModuleHandleW(NULL));
    }
}

/* The raw input worker (src/internal/sdlop_rawinput_win32.c) registers the
 * same Generic Desktop / Keyboard usage and all of its packets already reach
 * the raw rings and callbacks. Windows keeps exactly one registration per
 * usage, so the two features cannot both own it:
 *
 *   - worker on  -> the worker owns the registration; the hint-driven
 *                   keyboard events would be a duplicate source, so they stop
 *   - worker off -> the hint-driven registration is restored as the app asked
 *
 * Measured before this rule existed: registering the worker's sink silently
 * replaced the hint's registration, and a single later RIDEV_REMOVE then
 * wiped both, leaving no keyboard raw input at all. */
 void win32_register_raw_keyboard(void)
{

    RAWINPUTDEVICE rid;
    DWORD flags = 0;
    HWND target = NULL;

    if (SDLOP_RawInputIsSource()) {
        /* The worker owns the registration; remember what the hint wanted so
         * it can be reinstated when the worker stops. */
        if (sdlop_win32.raw_keyboard_registered) {
            SDL_zero(rid);
            rid.usUsagePage = 0x01;
            rid.usUsage = 0x06;
            rid.dwFlags = RIDEV_REMOVE;
            rid.hwndTarget = NULL; /* RIDEV_REMOVE requires NULL */
            RegisterRawInputDevices(&rid, 1, sizeof(rid));
            sdlop_win32.prev_keyboard_registered = true;
            sdlop_win32.raw_keyboard_registered = false;
            sdlop_win32.raw_keyboard_target = NULL;
        }
        return;
    }
    if (sdlop_win32.prev_keyboard_registered) {
        /* The worker has stopped: put the hint's registration back. */
        sdlop_win32.prev_keyboard_registered = false;
    }

    if (!sdlop_win32.raw_keyboard_enabled) {
        if (sdlop_win32.raw_keyboard_registered) {
            SDL_zero(rid);
            rid.usUsagePage = 0x01; /* generic desktop */
            rid.usUsage = 0x06;     /* keyboard */
            /* RIDEV_REMOVE requires hwndTarget == NULL: the device is
             * identified by usage page and usage alone. Passing the target
             * back fails with ERROR_INVALID_PARAMETER and leaves the
             * registration in place. */
            rid.dwFlags = RIDEV_REMOVE;
            rid.hwndTarget = NULL;
            RegisterRawInputDevices(&rid, 1, sizeof(rid));
            sdlop_win32.raw_keyboard_registered = false;
            sdlop_win32.raw_keyboard_target = NULL;
        }
        /* The sink window exists only to receive background input. */
        win32_destroy_raw_input_window();
        sdlop_win32.pending_e1_sequence = false;
        return;
    }

    if (sdlop_win32.raw_keyboard_nohotkeys) {
        flags |= RIDEV_NOHOTKEYS;
    }
    if (sdlop_win32.raw_keyboard_inputsink) {
        /* NULL is not allowed with INPUTSINK, so background delivery goes to
         * the message-only window instead of following keyboard focus. */
        flags |= RIDEV_INPUTSINK;
        target = win32_raw_input_window();
        if (!target) {
            return; /* cannot deliver in the background; stay unregistered */
        }
    }

    /* Nothing to do if the same registration is already in place. Without
     * this, re-setting an unrelated hint would drop the OS device list. */
    if (sdlop_win32.raw_keyboard_registered && flags == sdlop_win32.raw_keyboard_flags &&
        target == sdlop_win32.raw_keyboard_target) {
        return;
    }

    /* Deregister the old target first: the flags are read from the batch, and
     * re-adding the same usage under a different target would otherwise leave
     * both registrations alive. */
    if (sdlop_win32.raw_keyboard_registered) {
        SDL_zero(rid);
        rid.usUsagePage = 0x01;
        rid.usUsage = 0x06;
        rid.dwFlags = RIDEV_REMOVE;
        rid.hwndTarget = NULL; /* required by RIDEV_REMOVE */
        RegisterRawInputDevices(&rid, 1, sizeof(rid));
        sdlop_win32.raw_keyboard_registered = false;
        sdlop_win32.raw_keyboard_target = NULL;
    }

    SDL_zero(rid);
    rid.usUsagePage = 0x01;
    rid.usUsage = 0x06;
    rid.dwFlags = flags;
    rid.hwndTarget = target;
    if (RegisterRawInputDevices(&rid, 1, sizeof(rid))) {
        sdlop_win32.raw_keyboard_registered = true;
        sdlop_win32.raw_keyboard_flags = flags;
        sdlop_win32.raw_keyboard_target = target;
    } else {
        /* Registration failed: do not keep a sink window around for it. */
        sdlop_win32.raw_keyboard_registered = false;
        sdlop_win32.raw_keyboard_target = NULL;
        win32_destroy_raw_input_window();
    }
}

static void win32_update_raw_keyboard_flags(void)
{
    win32_register_raw_keyboard();
}

 void SDLCALL win32_raw_keyboard_hint_changed(void *userdata, const char *name, const char *old_value, const char *new_value)
{
    (void)userdata;
    (void)name;
    (void)old_value;
    sdlop_win32.raw_keyboard_enabled = SDLOP_GetStringBoolean(new_value, false);
    win32_update_raw_keyboard_flags();
}

 void SDLCALL win32_raw_keyboard_nohotkeys_hint_changed(void *userdata, const char *name, const char *old_value, const char *new_value)
{
    (void)userdata;
    (void)name;
    (void)old_value;
    sdlop_win32.raw_keyboard_nohotkeys = SDLOP_GetStringBoolean(new_value, false);
    win32_update_raw_keyboard_flags();
}

 void SDLCALL win32_raw_keyboard_inputsink_hint_changed(void *userdata, const char *name, const char *old_value, const char *new_value)
{
    (void)userdata;
    (void)name;
    (void)old_value;
    sdlop_win32.raw_keyboard_inputsink = SDLOP_GetStringBoolean(new_value, false);
    win32_update_raw_keyboard_flags();
}

/* One RIM_TYPEKEYBOARD packet. Mirrors WIN_HandleRawKeyboardInput(). */
static void win32_handle_raw_keyboard(const RAWKEYBOARD *raw, Uint64 ts)
{
    USHORT rawcode;
    SDL_Scancode code;
    bool down;

    if (!sdlop_win32.raw_keyboard_enabled) {
        return;
    }

    if (raw->Flags & RI_KEY_E1) {
        /* First key of a Ctrl+{key} sequence: remember it and wait. */
        sdlop_win32.pending_e1_sequence = true;
        return;
    }
    if ((raw->Flags & RI_KEY_E0) && raw->MakeCode == 0x2A) {
        /* 0xE02A make-code prefix carries no key of its own. */
        return;
    }

    {
        USHORT make = raw->MakeCode;
        if (!make && raw->VKey) {
            make = LOWORD(MapVirtualKeyW(raw->VKey, MAPVK_VK_TO_VSC_EX));
        }
        if (!make) {
            return;
        }
        rawcode = make;
    }

    switch (raw->Message) {
    case WM_KEYDOWN:
    case WM_SYSKEYDOWN:
        down = true;
        break;
    case WM_KEYUP:
    case WM_SYSKEYUP:
        down = false;
        break;
    default:
        down = (raw->Flags & RI_KEY_BREAK) == 0;
        break;
    }

    if (sdlop_win32.pending_e1_sequence) {
        sdlop_win32.pending_e1_sequence = false;
        if ((rawcode & 0xFF) == 0x45) {
            code = SDL_SCANCODE_PAUSE; /* Ctrl+NumLock */
        } else {
            code = SDL_SCANCODE_UNKNOWN; /* Ctrl+ScrollLock == Break */
        }
    } else {
        /* SDLOP_Win32ScancodeFromScan() indexes two 128-entry banks, with bit
         * 7 selecting the extended one. This is NOT "0xE000 | make": the
         * table is indexed by the low byte plus the E0 prefix bit. */
        code = SDLOP_Win32ScancodeFromScan((Uint16)((raw->Flags & RI_KEY_E0) ? (rawcode | 0xE000) : rawcode));
    }

    if (!win32_raw_keyboard_owns_keys()) {
        return; /* WM_KEY* delivers these instead */
    }
    if (down) {
        SDL_Window *focus = sdlop.keyboard_focus;
        /* With RIDEV_INPUTSINK the packets arrive unfocused on purpose; without
         * it, only deliver while one of our windows has the keyboard. */
        if (!sdlop_win32.raw_keyboard_inputsink && !focus) {
            return;
        }
    }

    if (code == SDL_SCANCODE_UNKNOWN) {
        return;
    }
    SDLOP_SendKeyboardKey(down, false, code, (Uint16)SDLOP_WIN32_RAWCODE(raw->VKey, rawcode & 0xFF), ts);
}

/* Keep SDL_GetWindowDisplayScale() honest: the core reads window->display_scale
 * and the other backends set it from their compositor's scale. Win32 gives us
 * the window's own DPI (it follows the monitor the window is on), so the scale
 * is dpi/96 -- which is what SDL3 ends up at through pixel density. */
void win32_update_display_scale(SDL_Window *window, Uint32 dpi)
{
    SDLop_Win32WindowData *data = (SDLop_Win32WindowData *)window->driverdata;
    if (!data || !dpi) {
        return;
    }
    data->dpi = dpi;
    const float scale = (float)dpi / (float)USER_DEFAULT_SCREEN_DPI;
    if (window->display_scale != scale) {
        window->display_scale = scale;
        SDLOP_SendWindowEvent(window, SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED, 0, 0);
    }
}

 LRESULT CALLBACK window_proc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam)
{
    SDL_Window *window = window_from_hwnd(hwnd);
    MSG m;
    m.hwnd = hwnd;
    m.message = msg;
    m.wParam = wparam;
    m.lParam = lparam;
    m.time = GetMessageTime();

    switch (msg) {
    case WM_CLOSE:
        if (window) {
            SDLOP_SendWindowEvent(window, SDL_EVENT_WINDOW_CLOSE_REQUESTED, 0, 0);
        }
        return 0;

    case WM_DESTROY:
        /* Only drop the focus this window actually holds: a child destroyed
         * through its parent raises WM_DESTROY too, and clearing blindly would
         * take the focus away from an unrelated window. */
        if (window) {
            if (sdlop.keyboard_focus == window) {
                sdlop.keyboard_focus = NULL;
            }
            if (sdlop.mouse_focus == window) {
                sdlop.mouse_focus = NULL;
            }
        }
        SetPropW(hwnd, L"SDLopWindow", NULL);
        return 0;

    case WM_KEYDOWN:
    case WM_KEYUP:
    case WM_SYSKEYDOWN:
    case WM_SYSKEYUP:
        if (window) {
            Uint16 scan_code = 0;
            const SDL_Scancode sc = scancode_from_msg(&m, &scan_code);
            const bool down = (msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN);
            /* The same physical key arrives here *and* as a raw packet when
             * either raw keyboard path is on (SDL_HINT_WINDOWS_RAW_KEYBOARD,
             * or the raw input worker). Delivering both sent every release
             * twice -- measured: "UP Left Shift UP Left Shift". The raw path
             * owns the keys in that case, as it does for the mouse. */
            if (win32_raw_keyboard_owns_keys()) {
                /* System keys still need DefWindowProc (menu activation,
                 * Alt+F4), which the fall-through below handles. */
                if (msg != WM_SYSKEYDOWN && msg != WM_SYSKEYUP) {
                    return 0;
                }
                break;
            }
            if (sc != SDL_SCANCODE_UNKNOWN) {
                /* the rawcode packs the virtual-key code (high byte) with the
                 * hardware scancode (low byte); the core needs the VK to
                 * translate the key. The scan code comes from the same helper
                 * so an injected key without one still resolves. */
                const Uint16 raw = SDLOP_WIN32_RAWCODE(wparam, scan_code & 0xFF);
                const Uint64 ts = SDLOP_Win32Timestamp();
                const bool repeat = (lparam & (1 << 30)) != 0;
                SDLOP_SendKeyboardKey(down, repeat, sc, raw, ts);
            }
        }
        /* System keys still need DefWindowProc (menu activation, Alt+F4) */
        if (msg == WM_SYSKEYDOWN || msg == WM_SYSKEYUP) {
            break;
        }
        return 0;

    case WM_CHAR:
    case WM_UNICHAR:
        if (window) {
            send_text_from_msg(&m);
            return 0;
        }
        return 0;

    case WM_MOUSEMOVE:
        if (window) {
            /* Win32 only posts WM_MOUSELEAVE for a window that asked for it,
             * and the request lapses after each leave. Without this the
             * WM_MOUSELEAVE handler below could never run, so
             * SDL_EVENT_WINDOW_MOUSE_LEAVE was never sent and the driver went
             * on believing the pointer was inside a window it had left. */
            if (!(window->flags & SDL_WINDOW_MOUSE_FOCUS) ||
                !(((SDLop_Win32WindowData *)window->driverdata)->mouse_leave_armed)) {
                TRACKMOUSEEVENT tme;
                SDL_zero(tme);
                tme.cbSize = sizeof(tme);
                tme.dwFlags = TME_LEAVE;
                tme.hwndTrack = hwnd;
                if (TrackMouseEvent(&tme)) {
                    ((SDLop_Win32WindowData *)window->driverdata)->mouse_leave_armed = true;
                }
            }
            if (!(window->flags & SDL_WINDOW_MOUSE_FOCUS)) {
                set_mouse_focus(window, true);
            }
            /* With the raw input worker running it is the single source of
             * pointer events (SDLOP_RAW_INPUT=1); letting this through too
             * would deliver every movement twice. SDLop takes the same
             * position on Linux: either the raw path supplies input or the
             * window system does, never both. */
            if (!SDLOP_RawInputIsSource()) {
                send_mouse_motion(&m, false);
            }
        }
        return 0;
    case WM_LBUTTONDOWN:
    case WM_LBUTTONUP:
    case WM_LBUTTONDBLCLK:
    case WM_MBUTTONDOWN:
    case WM_MBUTTONUP:
    case WM_MBUTTONDBLCLK:
    case WM_RBUTTONDOWN:
    case WM_RBUTTONUP:
    case WM_RBUTTONDBLCLK:
    case WM_XBUTTONDOWN:
    case WM_XBUTTONUP:
    case WM_XBUTTONDBLCLK:
        if (window) {
            /* Focus only on a press: doing it on the button-up too steals focus
             * from whatever the user clicked into during the drag, and a
             * not-focusable or tooltip window must never take it at all. */
            const bool is_press = (msg == WM_LBUTTONDOWN || msg == WM_RBUTTONDOWN ||
                                   msg == WM_MBUTTONDOWN || msg == WM_XBUTTONDOWN);
            if (is_press && !(window->flags & (SDL_WINDOW_NOT_FOCUSABLE | SDL_WINDOW_TOOLTIP))) {
                SetFocus(hwnd);
            }
            if (!SDLOP_RawInputIsSource()) {
                send_mouse_button(&m);
            }
            if (msg == WM_XBUTTONUP || msg == WM_XBUTTONDOWN || msg == WM_XBUTTONDBLCLK) {
                return TRUE; /* XBUTTON results must be returned */
            }
        }
        return 0;

    case WM_MOUSEWHEEL:
    case WM_MOUSEHWHEEL: {
        /* same single-source rule as motion and buttons */
        if (window && !SDLOP_RawInputIsSource()) {
            const short delta = GET_WHEEL_DELTA_WPARAM(wparam);
            /* SDL units are "lines" (+away from the user); one notch is
             * WHEEL_DELTA and maps to 1.0 */
            const float amount = (float)delta / (float)WHEEL_DELTA;
            if (msg == WM_MOUSEWHEEL) {
                SDLOP_SendMouseWheel(0.0f, amount, timestamp_from_msg());
            } else {
                SDLOP_SendMouseWheel(-amount, 0.0f, timestamp_from_msg());
            }
        }
        return 0;
    }

    case WM_MOUSELEAVE:
        if (window) {
            /* the request covers one leave; re-arm on the next move */
            ((SDLop_Win32WindowData *)window->driverdata)->mouse_leave_armed = false;
            set_mouse_focus(window, false);
        }
        return 0;

    case WM_SETFOCUS:
        if (window) {
            set_focus(window, true);
        }
        return 0;
    case WM_KILLFOCUS:
        if (window) {
            set_focus(window, false);
        }
        return 0;

    case WM_PAINT:
        if (window) {
            PAINTSTRUCT paint;
            BeginPaint(hwnd, &paint);
            SDLOP_SendWindowEvent(window, SDL_EVENT_WINDOW_EXPOSED, 0, 0);
            EndPaint(hwnd, &paint);
            return 0;
        }
        break;

    case WM_DROPFILES:
        if (window) {
            HDROP drop = (HDROP)wparam;
            UINT count = DragQueryFileW(drop, 0xFFFFFFFFu, NULL, 0);
            for (UINT i = 0; i < count; i++) {
                UINT len = DragQueryFileW(drop, i, NULL, 0);
                if (len && len < 0x10000) {
                    wchar_t *wide = (wchar_t *)SDL_malloc(((size_t)len + 1) * sizeof(wchar_t));
                    if (wide) {
                        if (DragQueryFileW(drop, i, wide, len + 1) == len) {
                            const int bytes = WideCharToMultiByte(CP_UTF8, 0, wide, -1, NULL, 0, NULL, NULL);
                            if (bytes > 0) {
                                char *file = (char *)SDL_malloc((size_t)bytes);
                                if (file && WideCharToMultiByte(CP_UTF8, 0, wide, -1, file, bytes, NULL, NULL) == bytes) {
                                    SDLOP_SendDropFile(window, NULL, file);
                                }
                                SDL_free(file);
                            }
                        }
                        SDL_free(wide);
                    }
                }
            }
            SDLOP_SendDropComplete(window);
            DragFinish(drop);
            return 0;
        }
        /* The HDROP belongs to the shell even when we have no window for it:
         * release it before DefWindowProcW sees the message. */
        DragFinish((HDROP)wparam);
        break;

    case WM_SIZE:
        if (window) {
            handle_size(window, wparam);
        }
        return 0;

    case WM_MOVE:
        if (window) {
            /* lparam is the frame origin; SDL's coordinates start at the client
             * area, which is what SDL_GetWindowPosition() reports (SDL3 derives
             * it with ClientToScreen for the same reason). */
            POINT client = { 0, 0 };
            if (!ClientToScreen(hwnd, &client)) {
                client.x = (int)(short)LOWORD(lparam);
                client.y = (int)(short)HIWORD(lparam);
            }
            if (client.x != window->x || client.y != window->y) {
                window->x = client.x;
                window->y = client.y;
                SDLOP_SendWindowEvent(window, SDL_EVENT_WINDOW_MOVED, client.x, client.y);
            }
        }
        return 0;

    case WM_GETMINMAXINFO: {
        SDLop_Win32WindowData *data = window ? (SDLop_Win32WindowData *)window->driverdata : NULL;
        if (data && (data->has_minimum_size || data->has_maximum_size)) {
            MINMAXINFO *mmi = (MINMAXINFO *)lparam;
            RECT rc = { 0, 0, 0, 0 };
            if (data->has_minimum_size) {
                rc.right = data->minimum_w;
                rc.bottom = data->minimum_h;
                SDLOP_Win32AdjustWindowRect(window, &rc);
                mmi->ptMinTrackSize.x = rc.right - rc.left;
                mmi->ptMinTrackSize.y = rc.bottom - rc.top;
            }
            if (data->has_maximum_size) {
                rc.right = data->maximum_w;
                rc.bottom = data->maximum_h;
                SDLOP_Win32AdjustWindowRect(window, &rc);
                mmi->ptMaxTrackSize.x = rc.right - rc.left;
                mmi->ptMaxTrackSize.y = rc.bottom - rc.top;
            }
            return 0;
        }
        break;
    }

    case WM_NCHITTEST:
        /* tooltips must stay click-through, before any application hit test */
        if (window && (window->flags & SDL_WINDOW_TOOLTIP)) {
            return HTTRANSPARENT;
        }
        {
            LRESULT hit;
            if (win32_run_hit_test(window, lparam, &hit)) {
                return hit;
            }
        }
        break;

    case WM_SIZING:
        if (window) {
            win32_constrain_aspect(window, (RECT *)lparam);
            return TRUE;
        }
        break;

    case WM_SYSCOMMAND:
        if ((wparam & 0xFFF0) == SC_KEYMENU && window) {
            /* Alt press alone: swallow, or the app loses focus to the menu */
            return 0;
        }
        if ((wparam & 0xFFF0) == SC_CLOSE && window) {
            /* handled by WM_CLOSE */
        }
        break;

    case WM_ERASEBKGND:
        /* the software path paints every pixel; erasing just flickers */
        if (window) {
            SDLop_Win32WindowData *data = (SDLop_Win32WindowData *)window->driverdata;
            if (data && data->surface) {
                return 1;
            }
            const Uint8 r = window->clear_r, g = window->clear_g, b = window->clear_b;
            HDC hdc = (HDC)wparam;
            RECT rc;
            if (GetClientRect(hwnd, &rc)) {
                HBRUSH brush = CreateSolidBrush(RGB(r, g, b));
                if (brush) {
                    FillRect(hdc, &rc, brush);
                    DeleteObject(brush);
                }
                return 1;
            }
        }
        break;

    case WM_SETCURSOR:
        if (LOWORD(lparam) == HTCLIENT) {
            SDL_Cursor *cursor = SDLOP_GetCurrentCursor();
            if (cursor && cursor->internal) {
                SetCursor((HCURSOR)cursor->internal);
            } else {
                SetCursor(NULL); /* hidden, or a cursor with no image */
            }
            return TRUE;
        }
        break;

    case WM_DISPLAYCHANGE:
        if (window) {
            update_metrics(window);
        }
        return 0;

    case WM_DPICHANGED:
        if (window) {
            const UINT dpi = HIWORD(wparam);
            const RECT *suggest = (const RECT *)lparam;
            SetWindowPos(hwnd, NULL, suggest->left, suggest->top,
                         suggest->right - suggest->left, suggest->bottom - suggest->top,
                         SWP_NOZORDER | SWP_NOACTIVATE);
            win32_update_display_scale(window, dpi);
        }
        return 0;

    case WM_IME_STARTCOMPOSITION:
    case WM_IME_COMPOSITION:
    case WM_IME_ENDCOMPOSITION:
    case WM_IME_NOTIFY:
        /* Handled or not, these must not reach DefWindowProcW: it consumes the
         * composition itself, which showed up as every composition event
         * arriving twice (4 editing events for 2 messages). An IME message we
         * do not act on is simply one we ignore. */
        SDLOP_Win32IMEHandleMessage(window, m.message, m.wParam, m.lParam);
        return 0;

    case WM_INPUTLANGCHANGE:
        /* The user switched keyboard layout (Alt+Shift, the language bar, a
         * remote session). Every keycode SDL reports from here on depends on
         * it, so the character table has to be rebuilt; stock SDL3 does the
         * same in its WM_INPUTLANGCHANGE handler (WIN_UpdateKeymap(true)).
         * SDL_EVENT_KEYMAP_CHANGED tells the application, which is what SDL3
         * sends for this so that cached SDL_GetKeyName results can be
         * refreshed. */
        SDLOP_Win32UpdateKeyboardLayout();
        if (window) {
            SDL_Event event;
            SDL_zero(event);
            event.type = SDL_EVENT_KEYMAP_CHANGED;
            event.common.timestamp = SDLOP_Win32Timestamp();
            SDL_PushEvent(&event);
        }
        return 1;

    case WM_INPUT:
    {
        /* One WM_INPUT carries one packet; its header says which kind. The
         * mouse path only matters in relative mode, but keyboard packets must
         * be answered whenever the hint turned them on. */
        RAWINPUT packet;
        UINT size = sizeof(packet);
        /* The worker may have stopped since the last pump (SDL_SetHint or a
         * window teardown). Restore whatever registration the app asked for
         * before handling packets, so raw keyboard input is never silently
         * lost when the two features hand the registration over. */
        if (sdlop_win32.prev_keyboard_registered && !SDLOP_RawInputIsSource()) {
            win32_register_raw_keyboard();
        }
        if (GetRawInputData((HRAWINPUT)m.lParam, RID_INPUT, &packet, &size, sizeof(RAWINPUTHEADER)) != (UINT)-1) {
            if (packet.header.dwType == RIM_TYPEKEYBOARD) {
                win32_handle_raw_keyboard(&packet.data.keyboard, SDLOP_Win32Timestamp());
                return 0;
            }
            if (packet.header.dwType == RIM_TYPEMOUSE && window && sdlop_win32.want_relative_mouse) {
                send_mouse_motion(&m, true);
                return 0;
            }
        }
        break;
    }

    default:
        if (msg == WM_TASKBARBUTTONCREATED) {
            return 0;
        }
        break;
    }
    return DefWindowProcW(hwnd, msg, wparam, lparam);
}


#endif /* _WIN32 */
