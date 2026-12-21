/* SDLop - keysym->keycode mapping (xkb, Win32 VK and evdev fallbacks).
   Split from SDL_keyboard.c at its section banners. */
#include "internal/sdlop_keyboard_internal.h"

/* ------------------------------------------------------------------ */
/* keysym -> SDL_Keycode                                               */
/* ------------------------------------------------------------------ */

#if SDLOP_USE_XKB
/* SDL3 SDL_GetKeyCodeFromKeySym: unicode for printable keysyms, the
 * spacing character for dead keys, a few extended keycodes, and
 * scancode-mask keycodes for everything else. Returns SDLK_UNKNOWN when the
 * keysym has no keycode of its own (the caller uses the scancode). */
static const Uint16 dead_key_symbols_fe50_fe6f[] = {
    0x0060, 0x00b4, 0x005e, 0x1fc0, 0x00af, 0x02d8, 0x02d9, 0x00a8, /* grave .. diaeresis */
    0x02da, 0x02dd, 0x02c7, 0x00b8, 0x02db, 0x037a, 0x309b, 0x309c, /* abovering .. semivoiced */
    0x0323, 0x0309, 0x031b, 0x002f, 0x02bc, 0x02bd, 0x02f5, 0x02f3, /* belowdot .. belowring */
    0x005f, 0x005e, 0x02f7, 0x032e, 0x0324, 0x0311, 0x0326, 0x00a4, /* belowmacron .. currency */
};
static const Uint16 dead_key_symbols_fe80_fe93[] = {
    0x0061, 0x0041, 0x0065, 0x0045, 0x0069, 0x0049, 0x006f, 0x004f, /* dead_a .. dead_O */
    0x0075, 0x0055, 0x0259, 0x018f, 0x0000, 0x0621, 0x0000, 0x0000, /* dead_u .. */
    0x005f, 0x02c8, 0x02cc, 0x002f,                                 /* lowline .. longsolidus */
};

SDL_Keycode keysym_to_keycode(xkb_keysym_t sym)
{
    if (sym == XKB_KEY_NoSymbol) {
        return SDLK_UNKNOWN;
    }
    /* Latin-1 range maps directly to the unicode value (SDL3 semantics:
     * base-layout letters are lowercase: SDLK_A == 'a') */
    if (sym >= 0x20 && sym < 0x100 && sym != 0x7f) {
        return (SDL_Keycode)sym; /* space (0x20) == SDLK_SPACE */
    }

    /* SDL3 gives these ASCII values rather than scancode-mask codes */
    if (sym == XKB_KEY_Return) {
        return SDLK_RETURN;
    }
    if (sym == XKB_KEY_Escape) {
        return SDLK_ESCAPE;
    }
    if (sym == XKB_KEY_BackSpace) {
        return SDLK_BACKSPACE;
    }
    if (sym == XKB_KEY_Tab || sym == XKB_KEY_KP_Tab) {
        return SDLK_TAB;
    }
    if (sym == XKB_KEY_Delete) {
        return SDLK_DELETE;
    }

    /* non-printable keys: scancode | SDLK_SCANCODE_MASK (SDL3 semantics) */
    static const struct { xkb_keysym_t sym; SDL_Scancode sc; } special[] = {
        { XKB_KEY_Escape, SDL_SCANCODE_ESCAPE },
        { XKB_KEY_Return, SDL_SCANCODE_RETURN },
        { XKB_KEY_KP_Enter, SDL_SCANCODE_KP_ENTER },
        { XKB_KEY_Tab, SDL_SCANCODE_TAB },
        { XKB_KEY_BackSpace, SDL_SCANCODE_BACKSPACE },
        { XKB_KEY_Delete, SDL_SCANCODE_DELETE },
        { XKB_KEY_Insert, SDL_SCANCODE_INSERT },
        { XKB_KEY_Home, SDL_SCANCODE_HOME },
        { XKB_KEY_End, SDL_SCANCODE_END },
        { XKB_KEY_Page_Up, SDL_SCANCODE_PAGEUP },
        { XKB_KEY_Page_Down, SDL_SCANCODE_PAGEDOWN },
        { XKB_KEY_Left, SDL_SCANCODE_LEFT },
        { XKB_KEY_Right, SDL_SCANCODE_RIGHT },
        { XKB_KEY_Up, SDL_SCANCODE_UP },
        { XKB_KEY_Down, SDL_SCANCODE_DOWN },
        { XKB_KEY_Caps_Lock, SDL_SCANCODE_CAPSLOCK },
        { XKB_KEY_Num_Lock, SDL_SCANCODE_NUMLOCKCLEAR },
        { XKB_KEY_Scroll_Lock, SDL_SCANCODE_SCROLLLOCK },
        { XKB_KEY_Print, SDL_SCANCODE_PRINTSCREEN },
        { XKB_KEY_Pause, SDL_SCANCODE_PAUSE },
        { XKB_KEY_Menu, SDL_SCANCODE_APPLICATION },
        { XKB_KEY_Shift_L, SDL_SCANCODE_LSHIFT },
        { XKB_KEY_Shift_R, SDL_SCANCODE_RSHIFT },
        { XKB_KEY_Control_L, SDL_SCANCODE_LCTRL },
        { XKB_KEY_Control_R, SDL_SCANCODE_RCTRL },
        { XKB_KEY_Alt_L, SDL_SCANCODE_LALT },
        { XKB_KEY_Alt_R, SDL_SCANCODE_RALT },
        { XKB_KEY_Super_L, SDL_SCANCODE_LGUI },
        { XKB_KEY_Super_R, SDL_SCANCODE_RGUI },
        { XKB_KEY_KP_Space, SDL_SCANCODE_SPACE },
        { XKB_KEY_KP_Tab, SDL_SCANCODE_TAB },
        { XKB_KEY_KP_Multiply, SDL_SCANCODE_KP_MULTIPLY },
        { XKB_KEY_KP_Add, SDL_SCANCODE_KP_PLUS },
        { XKB_KEY_KP_Subtract, SDL_SCANCODE_KP_MINUS },
        { XKB_KEY_KP_Decimal, SDL_SCANCODE_KP_PERIOD },
        { XKB_KEY_KP_Divide, SDL_SCANCODE_KP_DIVIDE },
        { XKB_KEY_KP_Equal, SDL_SCANCODE_KP_EQUALS },
        { XKB_KEY_KP_Separator, SDL_SCANCODE_KP_COMMA },
        { XKB_KEY_KP_0, SDL_SCANCODE_KP_0 },
        { XKB_KEY_KP_1, SDL_SCANCODE_KP_1 },
        { XKB_KEY_KP_2, SDL_SCANCODE_KP_2 },
        { XKB_KEY_KP_3, SDL_SCANCODE_KP_3 },
        { XKB_KEY_KP_4, SDL_SCANCODE_KP_4 },
        { XKB_KEY_KP_5, SDL_SCANCODE_KP_5 },
        { XKB_KEY_KP_6, SDL_SCANCODE_KP_6 },
        { XKB_KEY_KP_7, SDL_SCANCODE_KP_7 },
        { XKB_KEY_KP_8, SDL_SCANCODE_KP_8 },
        { XKB_KEY_KP_9, SDL_SCANCODE_KP_9 },
    };
    for (size_t i = 0; i < SDL_arraysize(special); i++) {
        if (special[i].sym == sym) {
            return SDL_SCANCODE_TO_KEYCODE(special[i].sc);
        }
    }
    /* F1..F24 are sequential in both xkb and SDL */
    if (sym >= XKB_KEY_F1 && sym <= XKB_KEY_F24) {
        return SDL_SCANCODE_TO_KEYCODE((SDL_Scancode)(SDL_SCANCODE_F1 + (sym - XKB_KEY_F1)));
    }
    /* remaining keypad keysyms keep their scancode keycode (SDL3's
     * keysym->UCS table has no keypad range) */
    if (sym >= XKB_KEY_KP_Space && sym <= XKB_KEY_KP_Equal) {
        return SDLK_UNKNOWN;
    }
    /* any other printable keysym: its unicode value (Cyrillic, Greek, ...) */
    uint32_t cp = SDLOP_XKB_xkb_keysym_to_utf32(sym);
    if (cp >= 0x20 && cp != 0x7f && !(cp >= 0x80 && cp < 0xa0)) {
        return (SDL_Keycode)cp;
    }
    if (sym >= 0xfe50 && sym <= 0xfe6f) {
        return dead_key_symbols_fe50_fe6f[sym - 0xfe50];
    }
    if (sym >= 0xfe80 && sym <= 0xfe93 && dead_key_symbols_fe80_fe93[sym - 0xfe80]) {
        return dead_key_symbols_fe80_fe93[sym - 0xfe80];
    }
    switch (sym) {
    case XKB_KEY_ISO_Level3_Shift: return SDLK_MODE;
    case XKB_KEY_ISO_Level5_Shift: return SDLK_LEVEL5_SHIFT;
    case XKB_KEY_ISO_Left_Tab:     return SDLK_LEFT_TAB;
    case XKB_KEY_Multi_key:        return SDLK_MULTI_KEY_COMPOSE;
    case XKB_KEY_Meta_L:           return SDLK_LMETA;
    case XKB_KEY_Meta_R:           return SDLK_RMETA;
    case XKB_KEY_Hyper_L:          return SDLK_LHYPER;
    case XKB_KEY_Hyper_R:          return SDLK_RHYPER;
    default: break;
    }
    return SDLK_UNKNOWN;
}

#endif /* SDLOP_USE_XKB (keysym mapping) */

#if !SDLOP_USE_XKB

/* Windows (and POSIX builds without xkbcommon) have no xkb keymap: Win32
 * resolves VKs via sdlop_win32_keymap.c, and POSIX falls back to the built-in
 * US table below. The stubs keep the internal contract intact. */

bool SDLOP_KeyboardSetKeymapString(const char *keymap_string, size_t length)
{
    (void)keymap_string; (void)length;
#ifdef _WIN32
    return true; /* the system provides key translation; nothing to install */
#else
    return SDL_SetError("xkbcommon support was not built in");
#endif
}

bool SDLOP_KeyboardSetDefaultKeymap(void)
{
#ifdef _WIN32
    return true;
#else
    return SDL_SetError("xkbcommon support was not built in");
#endif
}

void SDLOP_KeyboardUpdateXkbState(Uint32 depressed, Uint32 latched, Uint32 locked,
                                  Uint32 group, Uint32 keycode, Uint32 mods)
{
    (void)depressed; (void)latched; (void)locked;
    (void)group; (void)keycode; (void)mods;
}

void SDLOP_KeyboardUpdateXkbModifiers(Uint32 depressed, Uint32 latched, Uint32 locked)
{
    (void)depressed; (void)latched; (void)locked;
}

/* The callers in SDL_keynames.c/SDL_keyboard.c are platform-agnostic, so they
 * need this symbol on every build. On Win32 compose_reset() is the no-op
 * installed above (the system IME hands over finished text). */
void SDLOP_KeyboardClearComposition(void)
{
    compose_reset();
}

#endif /* !SDLOP_USE_XKB */


/* SDL3's built-in US layout (SDL_GetDefaultKeyFromScancode): used when no
 * xkb keymap is available (no libxkbcommon), and as the Windows mapping, so
 * keycodes stay meaningful everywhere */
SDL_Keycode default_key_from_scancode(SDL_Scancode sc, SDL_Keymod mod)
{
    const bool shift = (mod & SDL_KMOD_SHIFT) != 0;
    const bool caps = (mod & SDL_KMOD_CAPS) != 0;
    if (sc >= SDL_SCANCODE_A && sc <= SDL_SCANCODE_Z) {
        return (SDL_Keycode)((shift != caps ? 'A' : 'a') + (sc - SDL_SCANCODE_A));
    }
    if (sc >= SDL_SCANCODE_1 && sc <= SDL_SCANCODE_0) {
        static const char base[] = "1234567890", shifted[] = "!@#$%^&*()";
        return (SDL_Keycode)(shift ? shifted : base)[sc - SDL_SCANCODE_1];
    }
    static const struct { SDL_Scancode sc; char base, shifted; } punct[] = {
        { SDL_SCANCODE_SPACE, ' ', ' ' }, { SDL_SCANCODE_MINUS, '-', '_' },
        { SDL_SCANCODE_EQUALS, '=', '+' }, { SDL_SCANCODE_LEFTBRACKET, '[', '{' },
        { SDL_SCANCODE_RIGHTBRACKET, ']', '}' }, { SDL_SCANCODE_BACKSLASH, '\\', '|' },
        { SDL_SCANCODE_NONUSHASH, '#', '~' }, { SDL_SCANCODE_SEMICOLON, ';', ':' },
        { SDL_SCANCODE_APOSTROPHE, '\'', '"' }, { SDL_SCANCODE_GRAVE, '`', '~' },
        { SDL_SCANCODE_COMMA, ',', '<' }, { SDL_SCANCODE_PERIOD, '.', '>' },
        { SDL_SCANCODE_SLASH, '/', '?' }, { SDL_SCANCODE_NONUSBACKSLASH, '<', '>' },
    };
    for (size_t i = 0; i < SDL_arraysize(punct); i++) {
        if (punct[i].sc == sc) {
            return (SDL_Keycode)(unsigned char)(shift ? punct[i].shifted : punct[i].base);
        }
    }
    switch (sc) {
    case SDL_SCANCODE_RETURN:    return SDLK_RETURN;
    case SDL_SCANCODE_ESCAPE:    return SDLK_ESCAPE;
    case SDL_SCANCODE_BACKSPACE: return SDLK_BACKSPACE;
    case SDL_SCANCODE_TAB:       return SDLK_TAB;
    case SDL_SCANCODE_DELETE:    return SDLK_DELETE;
    default: break;
    }
    return SDL_SCANCODE_TO_KEYCODE(sc);
}

#if SDLOP_USE_XKB
/* SDL convention: no text for ctrl/alt combos (AltGr = MODE is fine), and
 * no control characters. POSIX-only: on Windows the text arrives finished
 * from WM_CHAR, where Win32 has already applied these rules. */
static void filter_text(char *text_utf8)
{
    SDL_Keymod mod = sdlop.modstate;
    if (mod & SDL_KMOD_MODE) {
        mod &= ~(SDL_KMOD_RALT | SDL_KMOD_LALT);
    }
    if (mod & (SDL_KMOD_CTRL | SDL_KMOD_ALT)) {
        text_utf8[0] = '\0';
    }
    if (text_utf8[0] && (unsigned char)text_utf8[0] < 0x20 && text_utf8[0] != '\t') {
        text_utf8[0] = '\0';
    }
}
#endif /* SDLOP_USE_XKB */

/* Feed a key press to the compose state. Returns true when composition
 * consumed the key (text_utf8 then holds the composed text, or nothing
 * while a sequence is in progress / was cancelled). */
#if SDLOP_USE_XKB

static bool compose_key(xkb_keycode_t xk, char *text_utf8, size_t text_size)
{
    if (!compose_st) {
        return false;
    }
    xkb_keysym_t sym = SDLOP_XKB_xkb_state_key_get_one_sym(xkb_st, xk);
    if (sym == XKB_KEY_NoSymbol ||
        SDLOP_XKB_xkb_compose_state_feed(compose_st, sym) != XKB_COMPOSE_FEED_ACCEPTED) {
        return false; /* modifiers are ignored by compose */
    }
    switch (SDLOP_XKB_xkb_compose_state_get_status(compose_st)) {
    case XKB_COMPOSE_COMPOSING:
        return true; /* dead key / Multi_key: no text yet */
    case XKB_COMPOSE_COMPOSED: {
        int len = SDLOP_XKB_xkb_compose_state_get_utf8(compose_st, text_utf8, text_size);
        if (len <= 0 || len >= (int)text_size) {
            text_utf8[0] = '\0';
        }
        SDLOP_XKB_xkb_compose_state_reset(compose_st);
        filter_text(text_utf8);
        return true;
    }
    case XKB_COMPOSE_CANCELLED:
        SDLOP_XKB_xkb_compose_state_reset(compose_st);
        return true; /* the cancelling key produces no text (SDL3, XIM) */
    case XKB_COMPOSE_NOTHING:
    default:
        return false;
    }
}

#endif /* SDLOP_USE_XKB */

SDL_Keycode SDLOP_KeyboardTranslateKey(Uint16 rawcode, bool key_event, char *text_utf8, size_t text_size, bool *repeats_out)
{
#ifdef _WIN32
    /* `rawcode` is the driver's (VK << 8) | scan pair; the keycode comes from
     * the VK (or from the scan code when there is no VK), and text is sent by
     * the driver from WM_CHAR. */
    if (text_utf8 && text_size) {
        text_utf8[0] = '\0';
    }
    if (repeats_out) {
        /* Win32 auto-repeats held keys itself, but only character keys: SDL3
         * never repeats a modifier or a lock, and the software repeat used on
         * the raw-input path would otherwise emit repeating KEY_DOWNs for
         * LSHIFT/LCTRL/LALT/CAPSLOCK while any packet kept arriving. */
        const Uint32 rvk = SDLOP_WIN32_VK(rawcode);
        const bool modifier_or_lock = (rvk >= VK_SHIFT && rvk <= VK_MENU) || /* SHIFT, CONTROL, MENU(ALT) */
                                      rvk == VK_LSHIFT || rvk == VK_RSHIFT ||
                                      rvk == VK_LCONTROL || rvk == VK_RCONTROL ||
                                      rvk == VK_LMENU || rvk == VK_RMENU ||
                                      rvk == VK_CAPITAL || rvk == VK_NUMLOCK || rvk == VK_SCROLL;
        *repeats_out = (rvk != 0) && !modifier_or_lock;
    }
    const Uint32 vk = SDLOP_WIN32_VK(rawcode);
    if (!vk) {
        /* Focus loss has no VK to report: SDL_ResetKeyboard() packs only the
         * Windows scan code. Recover the keycode from that so the synthetic
         * release carries the same .key as the original press. */
        const SDL_Scancode sc = SDLOP_Win32ScancodeFromScan((Uint16)(rawcode & 0xFFu));
        if (sc != SDL_SCANCODE_UNKNOWN) {
            return SDL_GetKeyFromScancode(sc, SDL_KMOD_NONE, true);
        }
        return SDLK_UNKNOWN;
    }
    /* `key_event == true` means the keycode goes into an SDL_EVENT_KEY_*'s
     * `.key` field, and SDL3 explicitly ignores modifiers there so that a
     * letter key is always SDLK_A..SDLK_Z (i.e. 'a'..'z') regardless of Shift
     * or CapsLock; the shifted form belongs in `.text`. Passing the modifiers
     * through produced 'A' (0x41) -- not a valid SDLK_* letter constant -- and
     * only on the paths that had a lock held. */
    return SDLOP_Win32KeyFromVK(vk, key_event ? SDL_KMOD_NONE : SDL_GetModState());
#else
    if (text_utf8 && text_size) {
        text_utf8[0] = '\0';
    }
    if (repeats_out) {
        *repeats_out = false;
    }
    if (rawcode == 0 || rawcode > SDLOP_EVDEV_KEY_MAX) {
        return SDL_SCANCODE_TO_KEYCODE(SDL_SCANCODE_UNKNOWN);
    }
    SDL_Scancode sc = (SDL_Scancode)sdlop_evdev_to_scancode[rawcode];
#if SDLOP_USE_XKB
    if (!xkb_st) {
#else
    {
#endif
        /* built-in US table: everything but modifiers and locks repeats
         * (xkb's default), printable keys type their character unless a
         * command modifier is held */
        const bool modifier_or_lock = (sc >= SDL_SCANCODE_LCTRL && sc <= SDL_SCANCODE_RGUI) ||
                                      sc == SDL_SCANCODE_CAPSLOCK || sc == SDL_SCANCODE_NUMLOCKCLEAR ||
                                      sc == SDL_SCANCODE_SCROLLLOCK || sc == SDL_SCANCODE_MODE;
        if (repeats_out) {
            *repeats_out = sc != SDL_SCANCODE_UNKNOWN && !modifier_or_lock;
        }
        if (key_event && text_utf8 && text_size >= 2 &&
            sdlop.keyboard_focus && sdlop.keyboard_focus->text_input_active &&
            !(sdlop.modstate & (SDL_KMOD_CTRL | SDL_KMOD_ALT | SDL_KMOD_GUI | SDL_KMOD_MODE))) {
            const SDL_Keycode t = default_key_from_scancode(sc, sdlop.modstate);
            if (t >= 0x20 && t < 0x7f) {
                text_utf8[0] = (char)t;
                text_utf8[1] = '\0';
            }
        }
        return default_key_from_scancode(sc, SDL_KMOD_NONE);
    }
#if SDLOP_USE_XKB
    xkb_keycode_t xk = (xkb_keycode_t)rawcode + 8; /* evdev -> xkb offset */

    /* resolved once for both text + key repeat bookkeeping */
    bool repeats = SDLOP_XKB_xkb_keymap_key_repeats(keymap, xk) == 1;
    if (repeats_out) {
        *repeats_out = repeats;
    }

    /* keycode: SDL3 key-event semantics (see event_keycode); for raw codes
     * without an SDL scancode, the base-layout keysym */
    SDL_Keycode key;
    if (sc != SDL_SCANCODE_UNKNOWN) {
        key = key_event ? event_keycode(sc) : layout_keycode(sc, SDL_KMOD_NONE);
    } else {
        key = keysym_to_keycode(SDLOP_XKB_xkb_state_key_get_one_sym(xkb_st_clean, xk));
    }

    /* text: from the live state (modifiers, active layout), through
     * compose for dead keys / the Compose key */
    if (key_event && text_utf8 && text_size && sdlop.keyboard_focus &&
        sdlop.keyboard_focus->text_input_active) {
        if (compose_key(xk, text_utf8, text_size)) {
            return key;
        }
        if (repeats) {
            int len = SDLOP_XKB_xkb_state_key_get_utf8(xkb_st, xk, text_utf8, text_size);
            if (len <= 0 || len >= (int)text_size) {
                text_utf8[0] = '\0';
            } else {
                filter_text(text_utf8);
            }
        }
    }
    return key;
#endif /* SDLOP_USE_XKB */
#endif /* _WIN32 */
}

bool SDLOP_KeyboardKeyRepeats(SDL_Scancode sc)
{
#ifdef _WIN32
    (void)sc;
    return true; /* every key auto-repeats on Windows */
#elif !SDLOP_USE_XKB
    const bool modifier_or_lock = (sc >= SDL_SCANCODE_LCTRL && sc <= SDL_SCANCODE_RGUI) ||
                                  sc == SDL_SCANCODE_CAPSLOCK || sc == SDL_SCANCODE_NUMLOCKCLEAR ||
                                  sc == SDL_SCANCODE_SCROLLLOCK || sc == SDL_SCANCODE_MODE;
    return sc != SDL_SCANCODE_UNKNOWN && !modifier_or_lock;
#else
    if (!keymap) {
        return false;
    }
    Uint16 evdev = evdev_from_scancode(sc);
    if (!evdev) {
        return false;
    }
    return SDLOP_XKB_xkb_keymap_key_repeats(keymap, (xkb_keycode_t)evdev + 8);
#endif
}
