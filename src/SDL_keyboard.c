/*
  SDLop - keyboard handling + xkbcommon integration.

  Keys arrive as SDL scancodes (converted from evdev raw codes or Wayland
  key events). This file maintains the key state array, modifier state,
  key repeat emulation, and xkb-based layout translation (keycode + text).

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/

#include "internal/sdlop_keyboard_internal.h"

#if !defined(_MSC_VER) /* MSVC has no <strings.h>; the build force-includes sdlop_msvc_compat.h */
#include <strings.h>
#endif
#include "internal/scancode_evdev.h"
#ifndef _WIN32
#include "internal/sdlop_xkb_dyn.h"
#if SDLOP_HAVE_XKBCOMMON
#define SDLOP_USE_XKB 1
#else
#define SDLOP_USE_XKB 0
#endif
#else
#include "internal/sdlop_win32_keymap.h"
#define SDLOP_USE_XKB 0
#endif

/* ------------------------------------------------------------------ */
/* scancode -> evdev reverse table (built once)                        */
/* ------------------------------------------------------------------ */

#ifndef _WIN32
/* Windows has no evdev codes: the driver resolves VKs through the Win32
 * keymap, so the reverse table and the text filter below are POSIX-only. */
static Uint16 scancode_to_evdev[SDL_SCANCODE_COUNT];
static bool tables_ready;

static void build_tables(void)
{
    for (int i = 0; i <= SDLOP_EVDEV_KEY_MAX; i++) {
        Uint16 sc = sdlop_evdev_to_scancode[i];
        if (sc > 0 && sc < SDL_SCANCODE_COUNT && scancode_to_evdev[sc] == 0) {
            scancode_to_evdev[sc] = (Uint16)i;
        }
    }
    tables_ready = true;
}

 Uint16 sdlop_evdev_from_scancode(SDL_Scancode sc)
{
    if (!tables_ready) {
        build_tables();
    }
    if (sc >= 0 && sc < SDL_SCANCODE_COUNT) {
        return scancode_to_evdev[sc];
    }
    return 0;
}
#endif /* !_WIN32 */

/* ------------------------------------------------------------------ */
/* Modifier L/R tracking                                               */
/* ------------------------------------------------------------------ */

static SDL_Keymod modifier_bit_for(SDL_Scancode sc)
{
    switch (sc) {
    case SDL_SCANCODE_LSHIFT: return SDL_KMOD_LSHIFT;
    case SDL_SCANCODE_RSHIFT: return SDL_KMOD_RSHIFT;
    case SDL_SCANCODE_LCTRL:  return SDL_KMOD_LCTRL;
    case SDL_SCANCODE_RCTRL:  return SDL_KMOD_RCTRL;
    case SDL_SCANCODE_LALT:   return SDL_KMOD_LALT;
    case SDL_SCANCODE_RALT:   return SDL_KMOD_RALT;
    case SDL_SCANCODE_LGUI:   return SDL_KMOD_LGUI;
    case SDL_SCANCODE_RGUI:   return SDL_KMOD_RGUI;
    default: return SDL_KMOD_NONE;
    }
}

/* ------------------------------------------------------------------ */
/* Key events                                                          */
/* ------------------------------------------------------------------ */

#ifndef _WIN32
/* X11 keysym of a key for an input method: from the live xkb state, or for
 * the built-in US table the Latin-1 keysym (equal to the character) plus the
 * function keys input methods act on */
static Uint32 ime_keysym(Uint16 rawcode, SDL_Scancode sc)
{
#if SDLOP_USE_XKB
    if (SDLOP_xkb_st) {
        return SDLOP_XKB_xkb_state_key_get_one_sym(SDLOP_xkb_st, (xkb_keycode_t)rawcode + 8);
    }
#else
    (void)rawcode;
#endif
    const SDL_Keycode k = SDLOP_default_key_from_scancode(sc, sdlop.modstate);
    if (k >= 0x20 && k < 0x7f) {
        return (Uint32)k;
    }
    switch (sc) {
    case SDL_SCANCODE_RETURN:    return 0xff0d;
    case SDL_SCANCODE_KP_ENTER:  return 0xff8d;
    case SDL_SCANCODE_BACKSPACE: return 0xff08;
    case SDL_SCANCODE_TAB:       return 0xff09;
    case SDL_SCANCODE_ESCAPE:    return 0xff1b;
    case SDL_SCANCODE_DELETE:    return 0xffff;
    case SDL_SCANCODE_HOME:      return 0xff50;
    case SDL_SCANCODE_LEFT:      return 0xff51;
    case SDL_SCANCODE_UP:        return 0xff52;
    case SDL_SCANCODE_RIGHT:     return 0xff53;
    case SDL_SCANCODE_DOWN:      return 0xff54;
    case SDL_SCANCODE_PAGEUP:    return 0xff55;
    case SDL_SCANCODE_PAGEDOWN:  return 0xff56;
    case SDL_SCANCODE_END:       return 0xff57;
    case SDL_SCANCODE_LSHIFT:    return 0xffe1;
    case SDL_SCANCODE_RSHIFT:    return 0xffe2;
    case SDL_SCANCODE_LCTRL:     return 0xffe3;
    case SDL_SCANCODE_RCTRL:     return 0xffe4;
    case SDL_SCANCODE_CAPSLOCK:  return 0xffe5;
    case SDL_SCANCODE_LALT:      return 0xffe9;
    case SDL_SCANCODE_RALT:      return 0xffea;
    case SDL_SCANCODE_LGUI:      return 0xffeb;
    case SDL_SCANCODE_RGUI:      return 0xffec;
    default:
        if (sc >= SDL_SCANCODE_F1 && sc <= SDL_SCANCODE_F12) {
            return 0xffbe + (Uint32)(sc - SDL_SCANCODE_F1);
        }
        return 0;
    }
}
#endif /* !_WIN32 */

void SDLOP_SendKeyboardKey(bool down, bool repeat, SDL_Scancode scancode, Uint16 rawcode, Uint64 timestamp_ns)
{
    if (scancode == SDL_SCANCODE_UNKNOWN || scancode >= SDL_SCANCODE_COUNT) {
        return;
    }

    /* Translation can emit a layout-change, key, and text event. Preflight
     * that maximum sequence so ordinary queue pressure drops it together. */
    bool previous_suppression = sdlop.suppress_input_events;
    if (SDLOP_IsMainThread() && SDLOP_EventQueueFree() < 3) {
        sdlop.suppress_input_events = true;
    }

#ifdef _WIN32
    Uint16 xkb_raw = rawcode; /* (VK << 8) | scan, from the driver */
#else
    Uint16 xkb_raw = rawcode ? rawcode : sdlop_evdev_from_scancode(scancode);
#endif
    SDL_Keymod mod = sdlop.modstate;
    SDL_Keymod modbit = modifier_bit_for(scancode);

    if (down) {
        sdlop.keystate[scancode] = true;
        if (modbit) {
            mod |= modbit;
        }
    } else {
        sdlop.keystate[scancode] = false;
        if (modbit) {
            mod &= ~modbit;
        }
    }
    sdlop.modstate = mod;

    /* keep the live xkb state in sync (raw evdev path has no other way to
     * track modifiers/locks; wayland additionally receives absolute masks
     * from the compositor, which simply re-assert this state). Repeats are
     * already reflected in the state from the initial press. */
#if !SDLOP_USE_XKB
    /* No xkb state: toggle the locks here - unless the driver already reports
     * the absolute lock state with every key event. */
    if (down && !repeat && !sdlop.locks_from_driver) {
#else
    if (!SDLOP_xkb_st && down && !repeat && !sdlop.locks_from_driver) {
        /* no xkb state to track the locks: toggle them here */
#endif
        if (scancode == SDL_SCANCODE_CAPSLOCK) {
            mod ^= SDL_KMOD_CAPS;
        } else if (scancode == SDL_SCANCODE_NUMLOCKCLEAR) {
            mod ^= SDL_KMOD_NUM;
        } else if (scancode == SDL_SCANCODE_SCROLLLOCK) {
            mod ^= SDL_KMOD_SCROLL;
        }
        sdlop.modstate = mod;
    }
#if SDLOP_USE_XKB
    if (SDLOP_xkb_st && xkb_raw && !repeat) {
        SDLOP_XKB_xkb_state_update_key(SDLOP_xkb_st, (xkb_keycode_t)xkb_raw + 8,
                                       down ? XKB_KEY_DOWN : XKB_KEY_UP);
        sdlop_sync_mods_from_xkb();
        SDLOP_check_layout_change();
        mod = sdlop.modstate;
    }
#else
    (void)xkb_raw;
#endif

    /* a client-side input method sees the key first (stock: SDL_IME_ProcessKeyEvent);
     * bypass when text input is off so game key paths pay zero IME overhead */
    bool ime_handled = false;
#ifndef _WIN32
    if (sdlop.ime_process_key && xkb_raw && sdlop.keyboard_focus && sdlop.keyboard_focus->text_input_active) {
        ime_handled = sdlop.ime_process_key(ime_keysym(xkb_raw, scancode), (Uint32)xkb_raw + 8, down);
    }
#endif

    /* resolve keycode (+ text, only needed for key presses) */
    bool key_repeats = false;
    char text[64];
    text[0] = '\0';
    SDL_Keycode key = SDLOP_KeyboardTranslateKey(xkb_raw, down, ime_handled ? NULL : text,
                                                 ime_handled ? 0 : sizeof(text), &key_repeats);

    SDL_Event event;
    SDL_zero(event);
    event.key.type = down ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP;
    event.key.timestamp = timestamp_ns ? SDLOP_MonoToSDLTicks(timestamp_ns) : SDL_GetTicksNS();
    event.key.windowID = SDLOP_FocusWindowID();
    event.key.which = 0;
    event.key.scancode = scancode;
    event.key.key = key;
    event.key.mod = mod;
    event.key.raw = rawcode;
    event.key.down = down;
    event.key.repeat = repeat;
    SDLOP_PushInputEvent(&event);

    if (down && text[0]) {
        SDLOP_SendKeyboardText(text, timestamp_ns);
    }

    /* key repeat management (raw path has no server-generated repeats) */
    if (down && !repeat) {
        if (key_repeats && !sdlop.repeat_disabled) {
            sdlop.repeat_scancode = scancode;
            sdlop.repeat_rawcode = rawcode;
            sdlop.repeat_active = true;
            sdlop.repeat_next_ns = SDLOP_MonotonicNS() + (Uint64)sdlop.repeat_delay_ms * 1000000ull;
        }
    } else if (!down && scancode == sdlop.repeat_scancode) {
        sdlop.repeat_active = false;
    }
    sdlop.suppress_input_events = previous_suppression;
}

/* Generate due repeats. Called from PumpEvents. */
void SDLOP_KeyboardProcessRepeats(void)
{
    if (!sdlop.repeat_active) {
        return;
    }
    if (sdlop.repeat_disabled || !sdlop.keyboard_focus || sdlop.keyboard_grabbed_elsewhere ||
        !SDLOP_RawInputKeyboardAllowed()) {
        sdlop.repeat_active = false; /* cancel, never replay a grab/VT backlog */
        return;
    }
    Uint64 now = SDLOP_MonotonicNS();
    Uint64 interval_ns = (Uint64)sdlop.repeat_interval_ms * 1000000ull;
    if (!interval_ns) {
        sdlop.repeat_active = false;
        return;
    }
    if ((Sint64)(now - sdlop.repeat_next_ns) < 0) {
        return;
    }
    /* Never accumulate a repeat backlog. If input traffic filled the queue,
     * skip this deadline and start a fresh interval; otherwise emit at most
     * one repeat per pump, timestamped when it is actually delivered. */
    sdlop.repeat_next_ns = now + interval_ns;
    if (SDLOP_EventQueueFree() < 3) {
        return;
    }
    SDLOP_SendKeyboardKey(true, true, sdlop.repeat_scancode, sdlop.repeat_rawcode, now);
}

/* ------------------------------------------------------------------ */
/* Public keyboard API                                                 */
/* ------------------------------------------------------------------ */

const bool *SDL_GetKeyboardState(int *numkeys)
{
    if (numkeys) {
        *numkeys = SDL_SCANCODE_COUNT;
    }
    return sdlop.keystate;
}

void SDL_ResetKeyboard(void)
{
    for (int i = 0; i < SDL_SCANCODE_COUNT; i++) {
        if (sdlop.keystate[i]) {
#ifdef _WIN32
            /* A key-up still needs the driver's (VK << 8) | scan rawcode or
             * the translator cannot name the key. There is no VK on focus
             * loss, so supply the scan code alone; the translator falls back
             * to the scancode for the keycode. */
            const Uint16 scan = SDLOP_Win32ScanFromScancode((SDL_Scancode)i);
            SDLOP_SendKeyboardKey(false, false, (SDL_Scancode)i,
                                  SDLOP_WIN32_RAWCODE(0, scan), 0);
#else
            SDLOP_SendKeyboardKey(false, false, (SDL_Scancode)i, sdlop_evdev_from_scancode((SDL_Scancode)i), 0);
#endif
        }
    }
    sdlop.repeat_active = false;
    SDLOP_KeyboardClearComposition(); /* focus loss abandons a pending dead key */
}

SDL_Keymod SDL_GetModState(void)
{
    return sdlop.modstate;
}

void SDL_SetModState(SDL_Keymod modstate)
{
    sdlop.modstate = modstate;
}

SDL_Window *SDL_GetKeyboardFocus(void)
{
    return sdlop.keyboard_focus;
}

SDL_Keycode SDL_GetKeyFromScancode(SDL_Scancode scancode, SDL_Keymod modstate, bool key_event)
{
    /* SDL3 semantics:
     *  - key_event = true: the keycode a key event would carry - modifiers
     *    are ignored (letters stay lowercase, shift+2 is '2');
     *  - key_event = false: the passed modifiers select the shift level
     *    (shift/caps, AltGr = SDL_KMOD_MODE, SDL_KMOD_LEVEL5). */
    if (scancode <= SDL_SCANCODE_UNKNOWN || scancode >= SDL_SCANCODE_COUNT) {
        return SDLK_UNKNOWN;
    }
#ifdef _WIN32
    /* The current keyboard layout decides what a physical key produces; the
     * scancode table alone is a US answer. Key events ignore modifiers (SDL3
     * keeps .key at the unshifted key) for fast unmodified lookup; outside an
     * event, modstate selects the layout level (Shift/Caps/AltGr). Everything
     * the layout does not type (F-keys, navigation, modifiers) falls through
     * to the scancode table. */
    {
        const Uint32 c = key_event
            ? SDLOP_Win32LayoutCharForScancode(scancode, false)
            : SDLOP_Win32LayoutCharForScancodeMods(scancode, modstate);
        if (c) {
            /* The layout's character wins over the US scancode answer; a key
             * with no shifted entry uses its unshifted one. */
            return (SDL_Keycode)c;
        }
        return SDLOP_default_key_from_scancode(scancode, key_event ? SDL_KMOD_NONE : modstate);
    }
#elif !SDLOP_USE_XKB
    /* No layout keymap to consult: SDL3's built-in table is the default
     * mapping for a US layout, and key events ignore modifiers. */
    return SDLOP_default_key_from_scancode(scancode, key_event ? SDL_KMOD_NONE : modstate);
#else
    if (key_event) {
        return SDLOP_event_keycode(scancode);
    }
    return SDLOP_layout_keycode(scancode, modstate);
#endif
}

/* SDL_GetKeyName: a keycode is the unshifted key, its name the letter
 * printed on it - usually the shifted capital (SDL3: shift lookup on the
 * current keymap, accepted only if it case-folds back to the key; Latin-1
 * symbols 0x80-0xBF, x and / are never shifted) */
SDL_Keycode SDLOP_KeyboardKeyNameCapital(SDL_Keycode key)
{
#if !SDLOP_USE_XKB
#ifdef _WIN32
    if ((key >= 'a' && key <= 'z') || (key > 0xBF && key != 0xD7 && key != 0xF7)) {
        SDL_Keymod mod = SDL_KMOD_NONE;
        const SDL_Scancode sc = SDLOP_Win32ScancodeForLayoutChar(key, &mod);
        if (sc != SDL_SCANCODE_UNKNOWN && !(mod & SDL_KMOD_SHIFT)) {
            const Uint32 capital = SDLOP_Win32LayoutCharForScancodeMods(sc, SDL_KMOD_SHIFT | (mod & SDL_KMOD_MODE));
            if (capital && capital != (Uint32)key) {
                return (SDL_Keycode)capital;
            }
        }
    }
#endif
    return (key >= 'a' && key <= 'z') ? key - ('a' - 'A') : key;
#else
    if (!((key >= 'a' && key <= 'z') || (key > 0xBF && key != 0xD7 && key != 0xF7))) {
        return key;
    }
    SDL_Scancode sc;
    SDL_Keymod mod;
    const bool layout_keymap = SDLOP_keymap && (SDLOP_layout_flags & LAYOUT_LATIN_LETTERS) && !(SDLOP_layout_flags & LAYOUT_THAI);
    if (!layout_keymap || !SDLOP_revtab_get(key, &sc, &mod)) {
        /* default (US) keymap */
        return (key >= 'a' && key <= 'z') ? key - 'a' + 'A' : key;
    }
    if (mod & (SDL_KMOD_SHIFT | SDL_KMOD_LEVEL5)) {
        return key;
    }
    Uint16 evdev = sdlop_evdev_from_scancode(sc);
    xkb_keysym_t base = SDLOP_layout_keysym(evdev, mod & SDL_KMOD_MODE);
    xkb_keysym_t shifted = SDLOP_layout_keysym(evdev, SDL_KMOD_SHIFT | (mod & SDL_KMOD_MODE));
    SDL_Keycode capital = SDLOP_keycode_from_sym(shifted, sc);
    if (capital == key || capital == SDLK_UNKNOWN || (capital & (SDLK_SCANCODE_MASK | SDLK_EXTENDED_MASK))) {
        return key;
    }
    if (SDLOP_XKB_xkb_keysym_to_lower) {
        return SDLOP_XKB_xkb_keysym_to_lower(shifted) == base ? capital : key;
    }
    return (key >= 'a' && key <= 'z' && capital == key - 'a' + 'A') ? capital : key;
#endif
}

SDL_Scancode SDL_GetScancodeFromKey(SDL_Keycode key, SDL_Keymod *modstate)
{
    if (modstate) {
        *modstate = SDL_KMOD_NONE;
    }
    if (key & SDLK_SCANCODE_MASK) {
        return (SDL_Scancode)(key & ~SDLK_SCANCODE_MASK);
    }
    switch (key) {
    case SDLK_RETURN:    return SDL_SCANCODE_RETURN;
    case SDLK_ESCAPE:    return SDL_SCANCODE_ESCAPE;
    case SDLK_BACKSPACE: return SDL_SCANCODE_BACKSPACE;
    case SDLK_TAB:       return SDL_SCANCODE_TAB;
    case SDLK_DELETE:    return SDL_SCANCODE_DELETE;
    default: break;
    }
    /* printable: the active layout, least-modified level first (SDL3
     * searches keyboard->keymap, then the default keymap) */
    SDL_Scancode sc;
    SDL_Keymod found_mod;
#if SDLOP_USE_XKB
    if (SDLOP_keymap && SDLOP_revtab_get(key, &sc, &found_mod)) {
        if (modstate) {
            *modstate = found_mod;
        }
        return sc;
    }
#elif defined(_WIN32)
    sc = SDLOP_Win32ScancodeForLayoutChar(key, &found_mod);
    if (sc != SDL_SCANCODE_UNKNOWN) {
        if (modstate) {
            *modstate = found_mod;
        }
        return sc;
    }
#else
    (void)sc;
    (void)found_mod;
#endif
    /* not on the active layout (or no keymap): SDL3's default US table,
     * unshifted first, then shifted ('A' -> A + shift, '@' -> 2 + shift).
     * The ISO-only keys are skipped so '~'/'<' resolve to the US keys. */
    for (int pass = 0; pass < 2; pass++) {
        const SDL_Keymod m = pass ? SDL_KMOD_SHIFT : SDL_KMOD_NONE;
        for (int i = SDL_SCANCODE_A; i < SDL_SCANCODE_CAPSLOCK; i++) {
            if (i == SDL_SCANCODE_NONUSHASH) {
                continue;
            }
            if (SDLOP_default_key_from_scancode((SDL_Scancode)i, m) == key) {
                if (modstate) {
                    *modstate = m;
                }
                return (SDL_Scancode)i;
            }
        }
    }
    return SDL_SCANCODE_UNKNOWN;
}

void SDLOP_KeyboardQuit(void)
{
#if SDLOP_USE_XKB
    if (SDLOP_compose_st) {
        SDLOP_XKB_xkb_compose_state_unref(SDLOP_compose_st);
        SDLOP_compose_st = NULL;
    }
    if (SDLOP_compose_table) {
        SDLOP_XKB_xkb_compose_table_unref(SDLOP_compose_table);
        SDLOP_compose_table = NULL;
    }
    SDLOP_compose_tried = false;
    SDLOP_cur_layout = 0;
    SDLOP_layout_flags = 0;
    memset(SDLOP_revtab, 0, sizeof(SDLOP_revtab));
    if (SDLOP_xkb_st) {
        SDLOP_XKB_xkb_state_unref(SDLOP_xkb_st);
        SDLOP_xkb_st = NULL;
    }
    if (SDLOP_xkb_st_clean) {
        SDLOP_XKB_xkb_state_unref(SDLOP_xkb_st_clean);
        SDLOP_xkb_st_clean = NULL;
    }
    if (SDLOP_keymap) {
        SDLOP_XKB_xkb_keymap_unref(SDLOP_keymap);
        SDLOP_keymap = NULL;
    }
    if (SDLOP_xkb_ctx) {
        SDLOP_XKB_xkb_context_unref(SDLOP_xkb_ctx);
        SDLOP_xkb_ctx = NULL;
    }
#endif /* SDLOP_USE_XKB */
    sdlop.repeat_active = false;
}
