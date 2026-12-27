/*
  SDLop - KolibriOS event pump.

  Polls SysFn10/11/23 (window events), SysFn2 (keyboard, raw scancode mode),
  SysFn37 (mouse) and SysFn17 (window buttons, incl. close). Keyboard keys go
  out as evdev rawcodes so SDLop's keyboard layout machinery translates them
  to keycodes and text exactly like the Linux drivers' input does.

  Scancode conventions from the KolibriOS SDL2 port (GSoC 2024): SysFn2 in
  scancode mode yields PC set 1 bytes with bit 7 set on release, extended
  keys prefixed by 0xE0 (and 0xE1 for the Pause sequence).

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/

#include "internal/sdlop_internal.h"
#include "internal/scancode_evdev.h"
#include "internal/sdlop_kolibri_syscalls.h"

#ifdef SDLOP_KOS

/* ------------------------------------------------------------------ */
/* PC set 1 scancode -> SDL_Scancode                                   */
/* ------------------------------------------------------------------ */

static const SDL_Scancode kos_scan_table[0x80] = {
    /* 0x00 */ SDL_SCANCODE_UNKNOWN,
    /* 0x01 */ SDL_SCANCODE_ESCAPE,
    /* 0x02 */ SDL_SCANCODE_1,
    /* 0x03 */ SDL_SCANCODE_2,
    /* 0x04 */ SDL_SCANCODE_3,
    /* 0x05 */ SDL_SCANCODE_4,
    /* 0x06 */ SDL_SCANCODE_5,
    /* 0x07 */ SDL_SCANCODE_6,
    /* 0x08 */ SDL_SCANCODE_7,
    /* 0x09 */ SDL_SCANCODE_8,
    /* 0x0A */ SDL_SCANCODE_9,
    /* 0x0B */ SDL_SCANCODE_0,
    /* 0x0C */ SDL_SCANCODE_MINUS,
    /* 0x0D */ SDL_SCANCODE_EQUALS,
    /* 0x0E */ SDL_SCANCODE_BACKSPACE,
    /* 0x0F */ SDL_SCANCODE_TAB,
    /* 0x10 */ SDL_SCANCODE_Q,
    /* 0x11 */ SDL_SCANCODE_W,
    /* 0x12 */ SDL_SCANCODE_E,
    /* 0x13 */ SDL_SCANCODE_R,
    /* 0x14 */ SDL_SCANCODE_T,
    /* 0x15 */ SDL_SCANCODE_Y,
    /* 0x16 */ SDL_SCANCODE_U,
    /* 0x17 */ SDL_SCANCODE_I,
    /* 0x18 */ SDL_SCANCODE_O,
    /* 0x19 */ SDL_SCANCODE_P,
    /* 0x1A */ SDL_SCANCODE_LEFTBRACKET,
    /* 0x1B */ SDL_SCANCODE_RIGHTBRACKET,
    /* 0x1C */ SDL_SCANCODE_RETURN,
    /* 0x1D */ SDL_SCANCODE_LCTRL,
    /* 0x1E */ SDL_SCANCODE_A,
    /* 0x1F */ SDL_SCANCODE_S,
    /* 0x20 */ SDL_SCANCODE_D,
    /* 0x21 */ SDL_SCANCODE_F,
    /* 0x22 */ SDL_SCANCODE_G,
    /* 0x23 */ SDL_SCANCODE_H,
    /* 0x24 */ SDL_SCANCODE_J,
    /* 0x25 */ SDL_SCANCODE_K,
    /* 0x26 */ SDL_SCANCODE_L,
    /* 0x27 */ SDL_SCANCODE_SEMICOLON,
    /* 0x28 */ SDL_SCANCODE_APOSTROPHE,
    /* 0x29 */ SDL_SCANCODE_GRAVE,
    /* 0x2A */ SDL_SCANCODE_LSHIFT,
    /* 0x2B */ SDL_SCANCODE_BACKSLASH,
    /* 0x2C */ SDL_SCANCODE_Z,
    /* 0x2D */ SDL_SCANCODE_X,
    /* 0x2E */ SDL_SCANCODE_C,
    /* 0x2F */ SDL_SCANCODE_V,
    /* 0x30 */ SDL_SCANCODE_B,
    /* 0x31 */ SDL_SCANCODE_N,
    /* 0x32 */ SDL_SCANCODE_M,
    /* 0x33 */ SDL_SCANCODE_COMMA,
    /* 0x34 */ SDL_SCANCODE_PERIOD,
    /* 0x35 */ SDL_SCANCODE_SLASH,
    /* 0x36 */ SDL_SCANCODE_RSHIFT,
    /* 0x37 */ SDL_SCANCODE_KP_MULTIPLY,
    /* 0x38 */ SDL_SCANCODE_LALT,
    /* 0x39 */ SDL_SCANCODE_SPACE,
    /* 0x3A */ SDL_SCANCODE_CAPSLOCK,
    /* 0x3B */ SDL_SCANCODE_F1,
    /* 0x3C */ SDL_SCANCODE_F2,
    /* 0x3D */ SDL_SCANCODE_F3,
    /* 0x3E */ SDL_SCANCODE_F4,
    /* 0x3F */ SDL_SCANCODE_F5,
    /* 0x40 */ SDL_SCANCODE_F6,
    /* 0x41 */ SDL_SCANCODE_F7,
    /* 0x42 */ SDL_SCANCODE_F8,
    /* 0x43 */ SDL_SCANCODE_F9,
    /* 0x44 */ SDL_SCANCODE_F10,
    /* 0x45 */ SDL_SCANCODE_NUMLOCKCLEAR,
    /* 0x46 */ SDL_SCANCODE_SCROLLLOCK,
    /* 0x47 */ SDL_SCANCODE_KP_7,
    /* 0x48 */ SDL_SCANCODE_KP_8,
    /* 0x49 */ SDL_SCANCODE_KP_9,
    /* 0x4A */ SDL_SCANCODE_KP_MINUS,
    /* 0x4B */ SDL_SCANCODE_KP_4,
    /* 0x4C */ SDL_SCANCODE_KP_5,
    /* 0x4D */ SDL_SCANCODE_KP_6,
    /* 0x4E */ SDL_SCANCODE_KP_PLUS,
    /* 0x4F */ SDL_SCANCODE_KP_1,
    /* 0x50 */ SDL_SCANCODE_KP_2,
    /* 0x51 */ SDL_SCANCODE_KP_3,
    /* 0x52 */ SDL_SCANCODE_KP_0,
    /* 0x53 */ SDL_SCANCODE_KP_PERIOD,
    /* 0x54-0x55 */ SDL_SCANCODE_UNKNOWN, SDL_SCANCODE_UNKNOWN,
    /* 0x56 */ SDL_SCANCODE_NONUSBACKSLASH,
    /* 0x57 */ SDL_SCANCODE_F11,
    /* 0x58 */ SDL_SCANCODE_F12,
    /* 0x59-0x7F: unused base codes */
    SDL_SCANCODE_UNKNOWN, SDL_SCANCODE_UNKNOWN, SDL_SCANCODE_UNKNOWN,
    SDL_SCANCODE_UNKNOWN, SDL_SCANCODE_UNKNOWN, SDL_SCANCODE_UNKNOWN,
    SDL_SCANCODE_UNKNOWN, SDL_SCANCODE_UNKNOWN, SDL_SCANCODE_UNKNOWN,
    SDL_SCANCODE_UNKNOWN, SDL_SCANCODE_UNKNOWN, SDL_SCANCODE_UNKNOWN,
    SDL_SCANCODE_UNKNOWN, SDL_SCANCODE_UNKNOWN, SDL_SCANCODE_UNKNOWN,
    SDL_SCANCODE_UNKNOWN, SDL_SCANCODE_UNKNOWN, SDL_SCANCODE_UNKNOWN,
    SDL_SCANCODE_UNKNOWN, SDL_SCANCODE_UNKNOWN, SDL_SCANCODE_UNKNOWN,
    SDL_SCANCODE_UNKNOWN, SDL_SCANCODE_UNKNOWN, SDL_SCANCODE_UNKNOWN,
    SDL_SCANCODE_UNKNOWN, SDL_SCANCODE_UNKNOWN, SDL_SCANCODE_UNKNOWN,
    SDL_SCANCODE_UNKNOWN, SDL_SCANCODE_UNKNOWN, SDL_SCANCODE_UNKNOWN,
    SDL_SCANCODE_UNKNOWN, SDL_SCANCODE_UNKNOWN, SDL_SCANCODE_UNKNOWN,
    SDL_SCANCODE_UNKNOWN, SDL_SCANCODE_UNKNOWN, SDL_SCANCODE_UNKNOWN,
    SDL_SCANCODE_UNKNOWN, SDL_SCANCODE_UNKNOWN, SDL_SCANCODE_UNKNOWN,
};

/* E0-prefixed codes */
static const SDL_Scancode kos_scan_e0[0x80] = {
    /* 0x1C */ SDL_SCANCODE_KP_ENTER,
    /* 0x1D */ SDL_SCANCODE_RCTRL,
    /* 0x35 */ SDL_SCANCODE_KP_DIVIDE,
    /* 0x37 */ SDL_SCANCODE_PRINTSCREEN,
    /* 0x38 */ SDL_SCANCODE_RALT,
    /* 0x47 */ SDL_SCANCODE_HOME,
    /* 0x48 */ SDL_SCANCODE_UP,
    /* 0x49 */ SDL_SCANCODE_PAGEUP,
    /* 0x4B */ SDL_SCANCODE_LEFT,
    /* 0x4D */ SDL_SCANCODE_RIGHT,
    /* 0x4F */ SDL_SCANCODE_END,
    /* 0x50 */ SDL_SCANCODE_DOWN,
    /* 0x51 */ SDL_SCANCODE_PAGEDOWN,
    /* 0x52 */ SDL_SCANCODE_INSERT,
    /* 0x53 */ SDL_SCANCODE_DELETE,
    /* 0x5B */ SDL_SCANCODE_LGUI,
    /* 0x5C */ SDL_SCANCODE_RGUI,
    /* 0x5D */ SDL_SCANCODE_APPLICATION,
};

static SDL_Scancode kos_scancode(int pc_scan, bool extended)
{
    if (pc_scan < 0 || pc_scan > 0x7F) {
        return SDL_SCANCODE_UNKNOWN;
    }
    if (extended) {
        return kos_scan_e0[pc_scan];
    }
    return kos_scan_table[pc_scan];
}

/* ------------------------------------------------------------------ */
/* keyboard                                                            */
/* ------------------------------------------------------------------ */

/* The push API's rawcode on POSIX is the Linux evdev key code (the keyboard
 * layout machinery translates keycodes and text from it). The KolibriOS port
 * yields PC set 1 scancodes, so build the scancode -> evdev direction by
 * inverting the generated table (first mapping wins, one pass at startup). */
static Uint16 kos_scancode_to_evdev[SDL_SCANCODE_COUNT];
static bool kos_reverse_ready;

static void kos_build_evdev_reverse(void)
{
    for (Uint32 ev = 0; ev <= SDLOP_EVDEV_KEY_MAX; ++ev) {
        const SDL_Scancode sc = (SDL_Scancode)sdlop_evdev_to_scancode[ev];
        if (sc != SDL_SCANCODE_UNKNOWN && sc < SDL_SCANCODE_COUNT &&
            kos_scancode_to_evdev[sc] == 0) {
            kos_scancode_to_evdev[sc] = (Uint16)ev;
        }
    }
    kos_reverse_ready = true;
}

static int kos_ext_prefix;   /* 0xE0/0xE1 seen, next byte is the code */
static int kos_pause_left;   /* remaining bytes of the Pause sequence */

static void kos_process_key(void)
{
    if (!kos_reverse_ready) {
        kos_build_evdev_reverse();
    }
    int sc;
    while ((sc = SDLOP_KOS_GetKey()) != 0) {
        if (kos_pause_left > 0) {
            kos_pause_left--;
            continue;
        }
        if (sc == 0xE0 || sc == 0xE1) {
            kos_ext_prefix = sc;
            continue;
        }
        const bool pressed = (sc & 0x80) == 0;
        const int code = sc & 0x7F;

        if (kos_ext_prefix == 0xE1) {
            /* Pause: E1 1D 45 E1 C5 - swallow the rest of the sequence,
             * report nothing (SDLop has no SDL_SCANCODE_PAUSE consumer that
             * needs the press/release pair from a 5-byte burst) */
            if (code == 0x1D) {
                kos_pause_left = 4;
            }
            kos_ext_prefix = 0;
            continue;
        }

        const SDL_Scancode sdl_sc = kos_scancode(code, kos_ext_prefix == 0xE0);
        kos_ext_prefix = 0;
        if (sdl_sc == SDL_SCANCODE_UNKNOWN) {
            continue;
        }
        /* evdev rawcode: SDLop's keyboard layout translates keycodes and
         * text from it, exactly as the Linux drivers' path does */
        SDLOP_SendKeyboardKey(pressed, false, sdl_sc,
                              kos_scancode_to_evdev[sdl_sc], 0);
    }
}

/* ------------------------------------------------------------------ */
/* mouse                                                               */
/* ------------------------------------------------------------------ */

static Uint32 kos_old_buttons;

static void kos_process_mouse(void)
{
    const SDLOP_KOS_Point pos = SDLOP_KOS_MouseWindowPos();
    const Uint32 buttons = SDLOP_KOS_MouseButtons();
    const Uint64 now = SDLOP_MonotonicNS();

    SDLOP_SendMouseMotion((float)pos.x, (float)pos.y, 0.0f, 0.0f, now);

    static const struct
    {
        Uint32 bit;
        Uint8 sdl_button;
    } map[] = {
        { SDLOP_KOS_MOUSE_L, SDL_BUTTON_LEFT },
        { SDLOP_KOS_MOUSE_R, SDL_BUTTON_RIGHT },
        { SDLOP_KOS_MOUSE_M, SDL_BUTTON_MIDDLE },
    };
    for (size_t i = 0; i < SDL_arraysize(map); ++i) {
        if ((buttons ^ kos_old_buttons) & map[i].bit) {
            SDLOP_SendMouseButton((buttons & map[i].bit) != 0,
                                  map[i].sdl_button,
                                  (float)pos.x, (float)pos.y, now);
        }
    }
    kos_old_buttons = buttons;
}

/* ------------------------------------------------------------------ */
/* window buttons (close)                                              */
/* ------------------------------------------------------------------ */

/* the video driver registers its one window here (CreateWindow) */
static SDL_Window *kos_one_window;

void SDLOP_KOS_SetPumpWindow(SDL_Window *window)
{
    kos_one_window = window;
}

static void kos_process_button(void)
{
    const int id = SDLOP_KOS_GetButton();
    if (id == 1 && kos_one_window) {
        SDLOP_SendWindowEvent(kos_one_window, SDL_EVENT_WINDOW_CLOSE_REQUESTED, 0, 0);
    }
}

/* ------------------------------------------------------------------ */
/* pump                                                                */
/* ------------------------------------------------------------------ */

/* The core calls PumpEvents(device, -1) from SDL_PumpEvents() as a
 * *non-blocking drain* (its own SDL_WaitEventTimeout() sleeps on the wake fd
 * and re-pumps), so -1 and 0 poll SysFn11 until the queue is empty; a
 * positive timeout waits that long (best effort - SysFn23 ticks are 1/100 s)
 * for events to arrive, the same contract the dummy driver implements. */
void SDLOP_KOLIBRI_PumpEvents(int timeout_ms)
{
    const Uint64 deadline = timeout_ms > 0 ? SDLOP_MonotonicNS() + (Uint64)timeout_ms * 1000000ull : 0;

    for (;;) {
        Uint32 ev = SDLOP_KOS_CheckEvent();
        if (!ev && deadline) {
            Sint64 left = (Sint64)(deadline - SDLOP_MonotonicNS());
            if (left <= 0) {
                break;
            }
            /* SysFn23 takes 1/100 s; round up so a 1 ms wait still sleeps */
            ev = SDLOP_KOS_WaitEventTimeout((int)((left + 9999999ll) / 10000000ll));
        }
        if (!ev) {
            break;
        }

        if (ev & 0x02) {
            kos_process_key();
        }
        if (ev & 0x04) {
            kos_process_button();
        }
        if (ev & 0x20) {
            kos_process_mouse();
        }
        if (ev & 0x01) {
            /* redraw: the kernel withholds events until the window is
             * re-defined, so this must run before anything else is polled */
            SDLOP_KOLIBRI_RepaintWindow();
        }
        /* 0x01 redraw: presentation happens through the window framebuffer */
        if (!deadline) {
            continue; /* drain: fetch the next event */
        }
        if (SDLOP_MonotonicNS() >= deadline) {
            break;
        }
    }
    SDLOP_KeyboardProcessRepeats();
}

#endif /* SDLOP_KOS */
