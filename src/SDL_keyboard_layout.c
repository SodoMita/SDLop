/* SDLop - keyboard layout translation (xkb state, keysym -> keycode, text composition), split from SDL_keyboard.c (SDL3 layout). Zlib license, see LICENSE. */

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
/* xkb state                                                           */
/* ------------------------------------------------------------------ */

/* shared by both platforms (see below) */
 SDL_Keycode SDLOP_default_key_from_scancode(SDL_Scancode sc, SDL_Keymod mod);

#if !SDLOP_USE_XKB
/* No compose table without xkbcommon (e.g. Win32 or minimal POSIX build). */
static void compose_reset(void) { }
#endif

#if SDLOP_USE_XKB
 struct xkb_context *SDLOP_xkb_ctx;
 struct xkb_keymap *SDLOP_keymap;
 struct xkb_state *SDLOP_xkb_st;
 struct xkb_state *SDLOP_xkb_st_clean; /* no modifiers, for key resolution */
static xkb_mod_index_t mod_shift, mod_ctrl, mod_alt, mod_super, mod_caps, mod_num, mod_altgr, mod_level5;

/* Active layout (xkb group) and the SDL3 keymap-layout flags derived from
 * it (SDL_DetermineKeymapLayout): with the default SDL3 keycode options
 * ("french_numbers,latin_letters"), key events on a non-Latin layout carry
 * the US QWERTY keycodes, and a French number row reports digits. */
 xkb_layout_index_t SDLOP_cur_layout;
static bool suppress_layout_event;
 Uint32 SDLOP_layout_flags;

/* dead-key / Compose-key composition (libxkbcommon compose, locale table) */
 struct xkb_compose_table *SDLOP_compose_table;
 struct xkb_compose_state *SDLOP_compose_st;
 bool SDLOP_compose_tried;

/* keycode -> (scancode, modstate) for SDL_GetScancodeFromKey, filled from
 * the active layout level by level (none, shift, AltGr, AltGr+shift) so the
 * first, least-modified match wins - like SDL3's keymap (open addressing) */
struct SDLOP_RevtabEntry SDLOP_revtab[REVTAB_SIZE];

static void revtab_put(SDL_Keycode key, SDL_Scancode sc, SDL_Keymod mod)
{
    uint32_t h = ((uint32_t)key * 2654435761u) & (REVTAB_SIZE - 1);
    for (int n = 0; n < REVTAB_SIZE && SDLOP_revtab[h].key != 0; n++) {
        if (SDLOP_revtab[h].key == key) {
            return; /* first (least modified) entry wins */
        }
        h = (h + 1) & (REVTAB_SIZE - 1);
    }
    if (SDLOP_revtab[h].key == 0) {
        SDLOP_revtab[h].key = key;
        SDLOP_revtab[h].sc = (Uint16)sc;
        SDLOP_revtab[h].mod = (Uint16)mod;
    }
}

 bool SDLOP_revtab_get(SDL_Keycode key, SDL_Scancode *sc, SDL_Keymod *mod)
{
    uint32_t h = ((uint32_t)key * 2654435761u) & (REVTAB_SIZE - 1);
    for (int n = 0; n < REVTAB_SIZE && SDLOP_revtab[h].key != 0; n++) {
        if (SDLOP_revtab[h].key == key) {
            *sc = (SDL_Scancode)SDLOP_revtab[h].sc;
            *mod = (SDL_Keymod)SDLOP_revtab[h].mod;
            return true;
        }
        h = (h + 1) & (REVTAB_SIZE - 1);
    }
    return false;
}

static SDL_Keycode keysym_to_keycode(xkb_keysym_t sym);

static void find_mod_indices(void)
{
    mod_shift  = SDLOP_XKB_xkb_keymap_mod_get_index(SDLOP_keymap, XKB_MOD_NAME_SHIFT);   /* "Shift" */
    mod_ctrl   = SDLOP_XKB_xkb_keymap_mod_get_index(SDLOP_keymap, XKB_MOD_NAME_CTRL);    /* "Control" */
    mod_alt    = SDLOP_XKB_xkb_keymap_mod_get_index(SDLOP_keymap, XKB_MOD_NAME_ALT);     /* "Mod1" */
    mod_super  = SDLOP_XKB_xkb_keymap_mod_get_index(SDLOP_keymap, XKB_MOD_NAME_LOGO);    /* "Mod4" */
    mod_caps   = SDLOP_XKB_xkb_keymap_mod_get_index(SDLOP_keymap, XKB_MOD_NAME_CAPS);    /* "Lock" */
    mod_num    = SDLOP_XKB_xkb_keymap_mod_get_index(SDLOP_keymap, XKB_MOD_NAME_NUM);     /* "Mod2" */
    mod_altgr  = SDLOP_XKB_xkb_keymap_mod_get_index(SDLOP_keymap, "Mod5");   /* "Mod5" */
    mod_level5 = SDLOP_XKB_xkb_keymap_mod_get_index(SDLOP_keymap, "Mod3");               /* ISO_Level5_Shift */
}

static xkb_mod_mask_t xkb_mask_for(SDL_Keymod modstate)
{
    xkb_mod_mask_t mask = 0;
    if ((modstate & SDL_KMOD_SHIFT) && mod_shift != XKB_MOD_INVALID) {
        mask |= (xkb_mod_mask_t)1 << mod_shift;
    }
    if ((modstate & SDL_KMOD_CAPS) && mod_caps != XKB_MOD_INVALID) {
        mask |= (xkb_mod_mask_t)1 << mod_caps;
    }
    if ((modstate & SDL_KMOD_MODE) && mod_altgr != XKB_MOD_INVALID) {
        mask |= (xkb_mod_mask_t)1 << mod_altgr;
    }
    if ((modstate & SDL_KMOD_LEVEL5) && mod_level5 != XKB_MOD_INVALID) {
        mask |= (xkb_mod_mask_t)1 << mod_level5;
    }
    return mask;
}

/* the clean state carries no modifiers, only the active layout */
static void clean_state_set(SDL_Keymod modstate)
{
    SDLOP_XKB_xkb_state_update_mask(SDLOP_xkb_st_clean, xkb_mask_for(modstate), 0, 0, 0, 0, SDLOP_cur_layout);
}

/* keysym of a key on the active layout at the given shift level */
 xkb_keysym_t SDLOP_layout_keysym(Uint16 evdev, SDL_Keymod modstate)
{
    if (modstate) {
        clean_state_set(modstate);
    }
    xkb_keysym_t sym = SDLOP_XKB_xkb_state_key_get_one_sym(SDLOP_xkb_st_clean, (xkb_keycode_t)evdev + 8);
    if (modstate) {
        clean_state_set(SDL_KMOD_NONE);
    }
    return sym;
}

 SDL_Keycode SDLOP_keycode_from_sym(xkb_keysym_t sym, SDL_Scancode sc)
{
    SDL_Keycode key = keysym_to_keycode(sym);
    if (key == SDLK_UNKNOWN && sc != SDL_SCANCODE_UNKNOWN) {
        /* no symbol / no unicode (XF86 keys ...): the scancode keycode */
        key = SDL_SCANCODE_TO_KEYCODE(sc);
    }
    return key;
}

/* SDL3 SDL_GetKeymapKeycode(keyboard->keymap, ...): the active layout */
 SDL_Keycode SDLOP_layout_keycode(SDL_Scancode sc, SDL_Keymod modstate)
{
    Uint16 evdev = sdlop_evdev_from_scancode(sc);
    if (!evdev) {
        return SDL_SCANCODE_TO_KEYCODE(sc);
    }
    if (!SDLOP_keymap) {
        return SDLOP_default_key_from_scancode(sc, modstate);
    }
    return SDLOP_keycode_from_sym(SDLOP_layout_keysym(evdev, modstate), sc);
}

/* SDL3 key_event semantics: SDL_GetCurrentKeymap(false) is the default US
 * keymap for non-Latin / Thai layouts; modifiers are ignored except that a
 * French number row is looked up shifted (digits) */
 SDL_Keycode SDLOP_event_keycode(SDL_Scancode sc)
{
    if (!SDLOP_keymap || !(SDLOP_layout_flags & LAYOUT_LATIN_LETTERS) || (SDLOP_layout_flags & LAYOUT_THAI)) {
        return SDLOP_default_key_from_scancode(sc, SDL_KMOD_NONE);
    }
    SDL_Keymod mod = SDL_KMOD_NONE;
    if ((SDLOP_layout_flags & LAYOUT_FRENCH_NUMBERS) && sc >= SDL_SCANCODE_1 && sc <= SDL_SCANCODE_0) {
        mod = SDL_KMOD_SHIFT;
    }
    return SDLOP_layout_keycode(sc, mod);
}

static bool is_ascii_digit(SDL_Keycode k)
{
    return k >= '0' && k <= '9';
}

/* port of SDL_DetermineKeymapLayout + the keycode->scancode table */
static void build_layout_tables(void)
{
    clean_state_set(SDL_KMOD_NONE);

    SDLOP_layout_flags = LAYOUT_FRENCH_NUMBERS;
    for (int i = SDL_SCANCODE_1; i <= SDL_SCANCODE_0; i++) {
        if (is_ascii_digit(SDLOP_layout_keycode((SDL_Scancode)i, SDL_KMOD_NONE)) ||
            !is_ascii_digit(SDLOP_layout_keycode((SDL_Scancode)i, SDL_KMOD_SHIFT))) {
            SDLOP_layout_flags &= ~LAYOUT_FRENCH_NUMBERS;
            break;
        }
    }
    for (int i = SDL_SCANCODE_A; i <= SDL_SCANCODE_D; i++) {
        const SDL_Keycode key = SDLOP_layout_keycode((SDL_Scancode)i, SDL_KMOD_NONE);
        if (key <= 0xFF) {
            SDLOP_layout_flags |= LAYOUT_LATIN_LETTERS;
            break;
        }
        if (key >= 0x0E00 && key <= 0x0E7F) {
            SDLOP_layout_flags |= LAYOUT_THAI;
            break;
        }
    }

    static const SDL_Keymod levels[] = {
        SDL_KMOD_NONE, SDL_KMOD_SHIFT, SDL_KMOD_MODE, SDL_KMOD_MODE | SDL_KMOD_SHIFT
    };
    memset(SDLOP_revtab, 0, sizeof(SDLOP_revtab));
    for (size_t l = 0; l < SDL_arraysize(levels); l++) {
        clean_state_set(levels[l]);
        for (uint16_t evdev = 1; evdev <= SDLOP_EVDEV_KEY_MAX; evdev++) {
            SDL_Scancode sc = (SDL_Scancode)sdlop_evdev_to_scancode[evdev];
            if (sc == SDL_SCANCODE_UNKNOWN || sdlop_evdev_from_scancode(sc) != evdev) {
                continue;
            }
            xkb_keysym_t sym = SDLOP_XKB_xkb_state_key_get_one_sym(SDLOP_xkb_st_clean, (xkb_keycode_t)evdev + 8);
            if (sym == XKB_KEY_NoSymbol) {
                continue;
            }
            SDL_Keycode key = keysym_to_keycode(sym);
            if (key != SDLK_UNKNOWN && !(key & SDLK_SCANCODE_MASK)) {
                revtab_put(key, sc, levels[l]);
            }
        }
    }
    clean_state_set(SDL_KMOD_NONE);
}

/* follow the live state's layout group (multi-layout keymaps: us,ru ...);
 * a switch rebuilds the tables and is reported like SDL3 (KEYMAP_CHANGED) */
 void SDLOP_check_layout_change(void)
{
    if (!SDLOP_xkb_st) {
        return;
    }
    xkb_layout_index_t layout = SDLOP_XKB_xkb_state_serialize_layout(SDLOP_xkb_st, XKB_STATE_LAYOUT_EFFECTIVE);
    bool suppress = suppress_layout_event;
    suppress_layout_event = false;
    if (layout == SDLOP_cur_layout) {
        return;
    }
    SDLOP_cur_layout = layout;
    build_layout_tables();
    if (!suppress) {
        SDL_Event event;
        SDL_zero(event);
        event.type = SDL_EVENT_KEYMAP_CHANGED;
        event.common.timestamp = SDL_GetTicksNS();
        SDLOP_PushInputEvent(&event);
    }
}

static void compose_init(void)
{
    if (SDLOP_compose_tried || !SDLOP_xkb_ctx || !SDLOP_Xkb_HaveCompose()) {
        return;
    }
    SDLOP_compose_tried = true;
    /* SDL3 order; xkbcommon maps C/POSIX to en_US.UTF-8 and honours
     * XCOMPOSEFILE / ~/.XCompose */
    const char *locale = NULL;
    static const char *const vars[] = { "LC_ALL", "LC_CTYPE", "LANG" };
    for (size_t i = 0; i < SDL_arraysize(vars) && !locale; i++) {
        const char *v = getenv(vars[i]);
        if (v && *v) {
            locale = v;
        }
    }
    if (!locale) {
        locale = "C";
    }
    SDLOP_compose_table = SDLOP_XKB_xkb_compose_table_new_from_locale(SDLOP_xkb_ctx, locale, XKB_COMPOSE_COMPILE_NO_FLAGS);
    if (SDLOP_compose_table) {
        SDLOP_compose_st = SDLOP_XKB_xkb_compose_state_new(SDLOP_compose_table, XKB_COMPOSE_STATE_NO_FLAGS);
    }
}

void SDLOP_KeyboardClearComposition(void)
{
    if (SDLOP_compose_st) {
        SDLOP_XKB_xkb_compose_state_reset(SDLOP_compose_st);
    }
}

static bool set_keymap(struct xkb_keymap *new_keymap)
{
    bool replacing = (SDLOP_keymap != NULL); /* stock: KEYMAP_CHANGED fires for a replaced keymap, not the first one */
    struct xkb_state *new_state = SDLOP_XKB_xkb_state_new(new_keymap);
    struct xkb_state *new_clean = SDLOP_XKB_xkb_state_new(new_keymap);
    if (!new_state || !new_clean) {
        SDLOP_XKB_xkb_state_unref(new_state);
        SDLOP_XKB_xkb_state_unref(new_clean);
        SDLOP_XKB_xkb_keymap_unref(new_keymap);
        return SDL_SetError("SDLOP_XKB_xkb_state_new() failed");
    }
    if (SDLOP_xkb_st) {
        SDLOP_XKB_xkb_state_unref(SDLOP_xkb_st);
    }
    if (SDLOP_xkb_st_clean) {
        SDLOP_XKB_xkb_state_unref(SDLOP_xkb_st_clean);
    }
    if (SDLOP_keymap) {
        SDLOP_XKB_xkb_keymap_unref(SDLOP_keymap);
    }
    SDLOP_keymap = new_keymap;
    SDLOP_xkb_st = new_state;
    SDLOP_xkb_st_clean = new_clean;
    SDLOP_cur_layout = 0;
    find_mod_indices();
    build_layout_tables();
    /* the state sync that follows a new keymap is part of setting it */
    suppress_layout_event = true;
    compose_init();
    SDLOP_KeyboardClearComposition();
    if (replacing) {
        SDL_Event event;
        SDL_zero(event);
        event.type = SDL_EVENT_KEYMAP_CHANGED; /* app event: common layout */
        event.common.timestamp = SDL_GetTicksNS();
        SDLOP_PushInputEvent(&event);
    }
    return true;
}

bool SDLOP_KeyboardSetKeymapString(const char *keymap_string, size_t length)
{
    if (!SDLOP_Xkb_LoadSymbols()) {
        return false;
    }
    if (!SDLOP_xkb_ctx) {
        SDLOP_xkb_ctx = SDLOP_XKB_xkb_context_new(XKB_CONTEXT_NO_FLAGS);
        if (!SDLOP_xkb_ctx) {
            return SDL_SetError("SDLOP_XKB_xkb_context_new() failed");
        }
    }
    /* The compositor sends `length` bytes over an mmap'd fd; they are NOT
     * readable past that point (and may not be NUL-terminated within it),
     * but xkb requires a C string. Copy and terminate defensively. */
    char *terminated = (char *)malloc(length + 1);
    if (!terminated) {
        return SDL_SetError("Out of memory parsing keymap");
    }
    memcpy(terminated, keymap_string, length);
    terminated[length] = '\0';
    struct xkb_keymap *km = SDLOP_XKB_xkb_keymap_new_from_string(SDLOP_xkb_ctx, terminated, XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS);
    free(terminated);
    if (!km) {
        return SDL_SetError("Could not parse Wayland xkb keymap");
    }
    return set_keymap(km);
}

bool SDLOP_KeyboardSetDefaultKeymap(void)
{
    if (!SDLOP_Xkb_LoadSymbols()) {
        return false;
    }
    if (!SDLOP_xkb_ctx) {
        SDLOP_xkb_ctx = SDLOP_XKB_xkb_context_new(XKB_CONTEXT_NO_FLAGS);
        if (!SDLOP_xkb_ctx) {
            return SDL_SetError("SDLOP_XKB_xkb_context_new() failed");
        }
    }
    if (SDLOP_keymap) {
        return true; /* already have one */
    }
    struct xkb_rule_names names = { 0 };
    struct xkb_keymap *km = SDLOP_XKB_xkb_keymap_new_from_names(SDLOP_xkb_ctx, &names, XKB_KEYMAP_COMPILE_NO_FLAGS);
    if (!km) {
        return SDL_SetError("Could not create default xkb keymap");
    }
    return set_keymap(km);
}

/* rebuild the caps/num/level5/mode bits and reconcile L/R modifier bits
 * from xkb's effective modifier state; shared by the mask-based wayland
 * path and the key-event-based raw path */
 void sdlop_sync_mods_from_xkb(void)
{
    if (!SDLOP_xkb_st) {
        return;
    }
    SDL_Keymod mod = sdlop.modstate & (SDL_KMOD_LSHIFT | SDL_KMOD_RSHIFT | SDL_KMOD_LCTRL | SDL_KMOD_RCTRL | SDL_KMOD_LALT | SDL_KMOD_RALT | SDL_KMOD_LGUI | SDL_KMOD_RGUI);

    /* toggle locks come from xkb; left/right bits are tracked from key events */
    if (SDLOP_XKB_xkb_state_mod_index_is_active(SDLOP_xkb_st, mod_caps, XKB_STATE_MODS_EFFECTIVE) == 1) {
        mod |= SDL_KMOD_CAPS;
    }
    if (SDLOP_XKB_xkb_state_mod_index_is_active(SDLOP_xkb_st, mod_num, XKB_STATE_MODS_EFFECTIVE) == 1) {
        mod |= SDL_KMOD_NUM;
    }
    if (SDLOP_XKB_xkb_state_mod_index_is_active(SDLOP_xkb_st, mod_level5, XKB_STATE_MODS_EFFECTIVE) == 1) {
        mod |= SDL_KMOD_LEVEL5;
    }
    if (SDLOP_XKB_xkb_state_mod_index_is_active(SDLOP_xkb_st, mod_altgr, XKB_STATE_MODS_EFFECTIVE) == 1) {
        mod |= SDL_KMOD_MODE;
    }
    /* keep L/R modifier bits in sync with xkb effective state in both
     * directions (matches SDL3 Wayland_ReconcileModifiers for OSK/sticky/
     * remapped modifiers) */
    if (SDLOP_XKB_xkb_state_mod_index_is_active(SDLOP_xkb_st, mod_shift, XKB_STATE_MODS_EFFECTIVE) == 1) {
        if (!(mod & SDL_KMOD_SHIFT)) {
            mod |= SDL_KMOD_SHIFT;
        }
    } else {
        mod &= ~SDL_KMOD_SHIFT;
    }
    if (SDLOP_XKB_xkb_state_mod_index_is_active(SDLOP_xkb_st, mod_ctrl, XKB_STATE_MODS_EFFECTIVE) == 1) {
        if (!(mod & SDL_KMOD_CTRL)) {
            mod |= SDL_KMOD_CTRL;
        }
    } else {
        mod &= ~SDL_KMOD_CTRL;
    }
    if (mod_alt != XKB_MOD_INVALID) {
        if (SDLOP_XKB_xkb_state_mod_index_is_active(SDLOP_xkb_st, mod_alt, XKB_STATE_MODS_EFFECTIVE) == 1) {
            if (!(mod & SDL_KMOD_ALT)) {
                mod |= SDL_KMOD_ALT;
            }
        } else {
            mod &= ~SDL_KMOD_ALT;
        }
    }
    if (SDLOP_XKB_xkb_state_mod_index_is_active(SDLOP_xkb_st, mod_super, XKB_STATE_MODS_EFFECTIVE) == 1) {
        if (!(mod & SDL_KMOD_GUI)) {
            mod |= SDL_KMOD_GUI;
        }
    } else {
        mod &= ~SDL_KMOD_GUI;
    }
    sdlop.modstate = mod;
}

void SDLOP_KeyboardUpdateXkbState(Uint32 depressed, Uint32 latched, Uint32 locked,
                                  Uint32 base_group, Uint32 latched_group, Uint32 locked_group)
{
    if (!SDLOP_xkb_st) {
        return;
    }
    /* the layout group matters for multi-layout setups (us,ru ...): key
     * text and keycodes follow the active group */
    SDLOP_XKB_xkb_state_update_mask(SDLOP_xkb_st, depressed, latched, locked,
                                    base_group, latched_group, locked_group);
    sdlop_sync_mods_from_xkb();
    SDLOP_check_layout_change();
}

void SDLOP_KeyboardUpdateXkbModifiers(Uint32 depressed, Uint32 latched, Uint32 locked)
{
    SDLOP_KeyboardUpdateXkbState(depressed, latched, locked, 0, 0, 0);
}

#endif /* SDLOP_USE_XKB (xkb keymap layer) */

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

static SDL_Keycode keysym_to_keycode(xkb_keysym_t sym)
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
 SDL_Keycode SDLOP_default_key_from_scancode(SDL_Scancode sc, SDL_Keymod mod)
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
    if (!SDLOP_compose_st) {
        return false;
    }
    xkb_keysym_t sym = SDLOP_XKB_xkb_state_key_get_one_sym(SDLOP_xkb_st, xk);
    if (sym == XKB_KEY_NoSymbol ||
        SDLOP_XKB_xkb_compose_state_feed(SDLOP_compose_st, sym) != XKB_COMPOSE_FEED_ACCEPTED) {
        return false; /* modifiers are ignored by compose */
    }
    switch (SDLOP_XKB_xkb_compose_state_get_status(SDLOP_compose_st)) {
    case XKB_COMPOSE_COMPOSING:
        return true; /* dead key / Multi_key: no text yet */
    case XKB_COMPOSE_COMPOSED: {
        int len = SDLOP_XKB_xkb_compose_state_get_utf8(SDLOP_compose_st, text_utf8, text_size);
        if (len <= 0 || len >= (int)text_size) {
            text_utf8[0] = '\0';
        }
        SDLOP_XKB_xkb_compose_state_reset(SDLOP_compose_st);
        filter_text(text_utf8);
        return true;
    }
    case XKB_COMPOSE_CANCELLED:
        SDLOP_XKB_xkb_compose_state_reset(SDLOP_compose_st);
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
    if (!SDLOP_xkb_st) {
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
            const SDL_Keycode t = SDLOP_default_key_from_scancode(sc, sdlop.modstate);
            if (t >= 0x20 && t < 0x7f) {
                text_utf8[0] = (char)t;
                text_utf8[1] = '\0';
            }
        }
        return SDLOP_default_key_from_scancode(sc, SDL_KMOD_NONE);
    }
#if SDLOP_USE_XKB
    xkb_keycode_t xk = (xkb_keycode_t)rawcode + 8; /* evdev -> xkb offset */

    /* resolved once for both text + key repeat bookkeeping */
    bool repeats = SDLOP_XKB_xkb_keymap_key_repeats(SDLOP_keymap, xk) == 1;
    if (repeats_out) {
        *repeats_out = repeats;
    }

    /* keycode: SDL3 key-event semantics (see SDLOP_event_keycode); for raw codes
     * without an SDL scancode, the base-layout keysym */
    SDL_Keycode key;
    if (sc != SDL_SCANCODE_UNKNOWN) {
        key = key_event ? SDLOP_event_keycode(sc) : SDLOP_layout_keycode(sc, SDL_KMOD_NONE);
    } else {
        key = keysym_to_keycode(SDLOP_XKB_xkb_state_key_get_one_sym(SDLOP_xkb_st_clean, xk));
    }

    /* text: from the live state (modifiers, active layout), through
     * compose for dead keys / the Compose key */
    if (key_event && text_utf8 && text_size && sdlop.keyboard_focus &&
        sdlop.keyboard_focus->text_input_active) {
        if (compose_key(xk, text_utf8, text_size)) {
            return key;
        }
        if (repeats) {
            int len = SDLOP_XKB_xkb_state_key_get_utf8(SDLOP_xkb_st, xk, text_utf8, text_size);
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
    if (!SDLOP_keymap) {
        return false;
    }
    Uint16 evdev = sdlop_evdev_from_scancode(sc);
    if (!evdev) {
        return false;
    }
    return SDLOP_XKB_xkb_keymap_key_repeats(SDLOP_keymap, (xkb_keycode_t)evdev + 8);
#endif
}

