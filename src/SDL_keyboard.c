/*
  SDLop - keyboard handling + xkbcommon integration.

  Keys arrive as SDL scancodes (converted from evdev raw codes or Wayland
  key events). This file maintains the key state array, modifier state,
  key repeat emulation, and xkb-based layout translation (keycode + text).

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/

#include "internal/sdlop_internal.h"

#include <string.h>
#include <stdlib.h>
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

#include "internal/sdlop_keyboard_internal.h"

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

Uint16 evdev_from_scancode(SDL_Scancode sc)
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
/* xkb state                                                           */
/* ------------------------------------------------------------------ */

/* shared by both platforms (see below) */

#if !SDLOP_USE_XKB
/* No compose table without xkbcommon (e.g. Win32 or minimal POSIX build). */
void compose_reset(void) { }
#endif

#if SDLOP_USE_XKB
struct xkb_context *xkb_ctx;
struct xkb_keymap *keymap;
struct xkb_state *xkb_st;
struct xkb_state *xkb_st_clean; /* no modifiers, for key resolution */
static xkb_mod_index_t mod_shift, mod_ctrl, mod_alt, mod_super, mod_caps, mod_num, mod_altgr, mod_level5;

/* Active layout (xkb group) and the SDL3 keymap-layout flags derived from
 * it (SDL_DetermineKeymapLayout): with the default SDL3 keycode options
 * ("french_numbers,latin_letters"), key events on a non-Latin layout carry
 * the US QWERTY keycodes, and a French number row reports digits. */
xkb_layout_index_t cur_layout;
static bool suppress_layout_event;
Uint32 layout_flags;

/* dead-key / Compose-key composition (libxkbcommon compose, locale table) */
static struct xkb_compose_table *compose_table;
static struct xkb_compose_state *compose_st;
static bool compose_tried;

/* keycode -> (scancode, modstate) for SDL_GetScancodeFromKey, filled from
 * the active layout level by level (none, shift, AltGr, AltGr+shift) so the
 * first, least-modified match wins - like SDL3's keymap (open addressing) */
#define REVTAB_SIZE 2048
static struct { SDL_Keycode key; Uint16 sc; Uint16 mod; } revtab[REVTAB_SIZE];

static void revtab_put(SDL_Keycode key, SDL_Scancode sc, SDL_Keymod mod)
{
    uint32_t h = ((uint32_t)key * 2654435761u) & (REVTAB_SIZE - 1);
    for (int n = 0; n < REVTAB_SIZE && revtab[h].key != 0; n++) {
        if (revtab[h].key == key) {
            return; /* first (least modified) entry wins */
        }
        h = (h + 1) & (REVTAB_SIZE - 1);
    }
    if (revtab[h].key == 0) {
        revtab[h].key = key;
        revtab[h].sc = (Uint16)sc;
        revtab[h].mod = (Uint16)mod;
    }
}

bool revtab_get(SDL_Keycode key, SDL_Scancode *sc, SDL_Keymod *mod)
{
    uint32_t h = ((uint32_t)key * 2654435761u) & (REVTAB_SIZE - 1);
    for (int n = 0; n < REVTAB_SIZE && revtab[h].key != 0; n++) {
        if (revtab[h].key == key) {
            *sc = (SDL_Scancode)revtab[h].sc;
            *mod = (SDL_Keymod)revtab[h].mod;
            return true;
        }
        h = (h + 1) & (REVTAB_SIZE - 1);
    }
    return false;
}



static void find_mod_indices(void)
{
    mod_shift  = SDLOP_XKB_xkb_keymap_mod_get_index(keymap, XKB_MOD_NAME_SHIFT);   /* "Shift" */
    mod_ctrl   = SDLOP_XKB_xkb_keymap_mod_get_index(keymap, XKB_MOD_NAME_CTRL);    /* "Control" */
    mod_alt    = SDLOP_XKB_xkb_keymap_mod_get_index(keymap, XKB_MOD_NAME_ALT);     /* "Mod1" */
    mod_super  = SDLOP_XKB_xkb_keymap_mod_get_index(keymap, XKB_MOD_NAME_LOGO);    /* "Mod4" */
    mod_caps   = SDLOP_XKB_xkb_keymap_mod_get_index(keymap, XKB_MOD_NAME_CAPS);    /* "Lock" */
    mod_num    = SDLOP_XKB_xkb_keymap_mod_get_index(keymap, XKB_MOD_NAME_NUM);     /* "Mod2" */
    mod_altgr  = SDLOP_XKB_xkb_keymap_mod_get_index(keymap, "Mod5");   /* "Mod5" */
    mod_level5 = SDLOP_XKB_xkb_keymap_mod_get_index(keymap, "Mod3");               /* ISO_Level5_Shift */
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
    SDLOP_XKB_xkb_state_update_mask(xkb_st_clean, xkb_mask_for(modstate), 0, 0, 0, 0, cur_layout);
}

/* keysym of a key on the active layout at the given shift level */
xkb_keysym_t layout_keysym(Uint16 evdev, SDL_Keymod modstate)
{
    if (modstate) {
        clean_state_set(modstate);
    }
    xkb_keysym_t sym = SDLOP_XKB_xkb_state_key_get_one_sym(xkb_st_clean, (xkb_keycode_t)evdev + 8);
    if (modstate) {
        clean_state_set(SDL_KMOD_NONE);
    }
    return sym;
}

SDL_Keycode keycode_from_sym(xkb_keysym_t sym, SDL_Scancode sc)
{
    SDL_Keycode key = keysym_to_keycode(sym);
    if (key == SDLK_UNKNOWN && sc != SDL_SCANCODE_UNKNOWN) {
        /* no symbol / no unicode (XF86 keys ...): the scancode keycode */
        key = SDL_SCANCODE_TO_KEYCODE(sc);
    }
    return key;
}

/* SDL3 SDL_GetKeymapKeycode(keyboard->keymap, ...): the active layout */
SDL_Keycode layout_keycode(SDL_Scancode sc, SDL_Keymod modstate)
{
    Uint16 evdev = evdev_from_scancode(sc);
    if (!evdev) {
        return SDL_SCANCODE_TO_KEYCODE(sc);
    }
    if (!keymap) {
        return default_key_from_scancode(sc, modstate);
    }
    return keycode_from_sym(layout_keysym(evdev, modstate), sc);
}

/* SDL3 key_event semantics: SDL_GetCurrentKeymap(false) is the default US
 * keymap for non-Latin / Thai layouts; modifiers are ignored except that a
 * French number row is looked up shifted (digits) */
SDL_Keycode event_keycode(SDL_Scancode sc)
{
    if (!keymap || !(layout_flags & LAYOUT_LATIN_LETTERS) || (layout_flags & LAYOUT_THAI)) {
        return default_key_from_scancode(sc, SDL_KMOD_NONE);
    }
    SDL_Keymod mod = SDL_KMOD_NONE;
    if ((layout_flags & LAYOUT_FRENCH_NUMBERS) && sc >= SDL_SCANCODE_1 && sc <= SDL_SCANCODE_0) {
        mod = SDL_KMOD_SHIFT;
    }
    return layout_keycode(sc, mod);
}

static bool is_ascii_digit(SDL_Keycode k)
{
    return k >= '0' && k <= '9';
}

/* port of SDL_DetermineKeymapLayout + the keycode->scancode table */
static void build_layout_tables(void)
{
    clean_state_set(SDL_KMOD_NONE);

    layout_flags = LAYOUT_FRENCH_NUMBERS;
    for (int i = SDL_SCANCODE_1; i <= SDL_SCANCODE_0; i++) {
        if (is_ascii_digit(layout_keycode((SDL_Scancode)i, SDL_KMOD_NONE)) ||
            !is_ascii_digit(layout_keycode((SDL_Scancode)i, SDL_KMOD_SHIFT))) {
            layout_flags &= ~LAYOUT_FRENCH_NUMBERS;
            break;
        }
    }
    for (int i = SDL_SCANCODE_A; i <= SDL_SCANCODE_D; i++) {
        const SDL_Keycode key = layout_keycode((SDL_Scancode)i, SDL_KMOD_NONE);
        if (key <= 0xFF) {
            layout_flags |= LAYOUT_LATIN_LETTERS;
            break;
        }
        if (key >= 0x0E00 && key <= 0x0E7F) {
            layout_flags |= LAYOUT_THAI;
            break;
        }
    }

    static const SDL_Keymod levels[] = {
        SDL_KMOD_NONE, SDL_KMOD_SHIFT, SDL_KMOD_MODE, SDL_KMOD_MODE | SDL_KMOD_SHIFT
    };
    memset(revtab, 0, sizeof(revtab));
    for (size_t l = 0; l < SDL_arraysize(levels); l++) {
        clean_state_set(levels[l]);
        for (uint16_t evdev = 1; evdev <= SDLOP_EVDEV_KEY_MAX; evdev++) {
            SDL_Scancode sc = (SDL_Scancode)sdlop_evdev_to_scancode[evdev];
            if (sc == SDL_SCANCODE_UNKNOWN || evdev_from_scancode(sc) != evdev) {
                continue;
            }
            xkb_keysym_t sym = SDLOP_XKB_xkb_state_key_get_one_sym(xkb_st_clean, (xkb_keycode_t)evdev + 8);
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
void check_layout_change(void)
{
    if (!xkb_st) {
        return;
    }
    xkb_layout_index_t layout = SDLOP_XKB_xkb_state_serialize_layout(xkb_st, XKB_STATE_LAYOUT_EFFECTIVE);
    bool suppress = suppress_layout_event;
    suppress_layout_event = false;
    if (layout == cur_layout) {
        return;
    }
    cur_layout = layout;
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
    if (compose_tried || !xkb_ctx || !SDLOP_Xkb_HaveCompose()) {
        return;
    }
    compose_tried = true;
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
    compose_table = SDLOP_XKB_xkb_compose_table_new_from_locale(xkb_ctx, locale, XKB_COMPOSE_COMPILE_NO_FLAGS);
    if (compose_table) {
        compose_st = SDLOP_XKB_xkb_compose_state_new(compose_table, XKB_COMPOSE_STATE_NO_FLAGS);
    }
}

void SDLOP_KeyboardClearComposition(void)
{
    if (compose_st) {
        SDLOP_XKB_xkb_compose_state_reset(compose_st);
    }
}

static bool set_keymap(struct xkb_keymap *new_keymap)
{
    bool replacing = (keymap != NULL); /* stock: KEYMAP_CHANGED fires for a replaced keymap, not the first one */
    struct xkb_state *new_state = SDLOP_XKB_xkb_state_new(new_keymap);
    struct xkb_state *new_clean = SDLOP_XKB_xkb_state_new(new_keymap);
    if (!new_state || !new_clean) {
        SDLOP_XKB_xkb_state_unref(new_state);
        SDLOP_XKB_xkb_state_unref(new_clean);
        SDLOP_XKB_xkb_keymap_unref(new_keymap);
        return SDL_SetError("SDLOP_XKB_xkb_state_new() failed");
    }
    if (xkb_st) {
        SDLOP_XKB_xkb_state_unref(xkb_st);
    }
    if (xkb_st_clean) {
        SDLOP_XKB_xkb_state_unref(xkb_st_clean);
    }
    if (keymap) {
        SDLOP_XKB_xkb_keymap_unref(keymap);
    }
    keymap = new_keymap;
    xkb_st = new_state;
    xkb_st_clean = new_clean;
    cur_layout = 0;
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
    if (!xkb_ctx) {
        xkb_ctx = SDLOP_XKB_xkb_context_new(XKB_CONTEXT_NO_FLAGS);
        if (!xkb_ctx) {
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
    struct xkb_keymap *km = SDLOP_XKB_xkb_keymap_new_from_string(xkb_ctx, terminated, XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS);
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
    if (!xkb_ctx) {
        xkb_ctx = SDLOP_XKB_xkb_context_new(XKB_CONTEXT_NO_FLAGS);
        if (!xkb_ctx) {
            return SDL_SetError("SDLOP_XKB_xkb_context_new() failed");
        }
    }
    if (keymap) {
        return true; /* already have one */
    }
    struct xkb_rule_names names = { 0 };
    struct xkb_keymap *km = SDLOP_XKB_xkb_keymap_new_from_names(xkb_ctx, &names, XKB_KEYMAP_COMPILE_NO_FLAGS);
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
    if (!xkb_st) {
        return;
    }
    SDL_Keymod mod = sdlop.modstate & (SDL_KMOD_LSHIFT | SDL_KMOD_RSHIFT | SDL_KMOD_LCTRL | SDL_KMOD_RCTRL | SDL_KMOD_LALT | SDL_KMOD_RALT | SDL_KMOD_LGUI | SDL_KMOD_RGUI);

    /* toggle locks come from xkb; left/right bits are tracked from key events */
    if (SDLOP_XKB_xkb_state_mod_index_is_active(xkb_st, mod_caps, XKB_STATE_MODS_EFFECTIVE) == 1) {
        mod |= SDL_KMOD_CAPS;
    }
    if (SDLOP_XKB_xkb_state_mod_index_is_active(xkb_st, mod_num, XKB_STATE_MODS_EFFECTIVE) == 1) {
        mod |= SDL_KMOD_NUM;
    }
    if (SDLOP_XKB_xkb_state_mod_index_is_active(xkb_st, mod_level5, XKB_STATE_MODS_EFFECTIVE) == 1) {
        mod |= SDL_KMOD_LEVEL5;
    }
    if (SDLOP_XKB_xkb_state_mod_index_is_active(xkb_st, mod_altgr, XKB_STATE_MODS_EFFECTIVE) == 1) {
        mod |= SDL_KMOD_MODE;
    }
    /* keep L/R modifier bits in sync with xkb effective state in both
     * directions (matches SDL3 Wayland_ReconcileModifiers for OSK/sticky/
     * remapped modifiers) */
    if (SDLOP_XKB_xkb_state_mod_index_is_active(xkb_st, mod_shift, XKB_STATE_MODS_EFFECTIVE) == 1) {
        if (!(mod & SDL_KMOD_SHIFT)) {
            mod |= SDL_KMOD_SHIFT;
        }
    } else {
        mod &= ~SDL_KMOD_SHIFT;
    }
    if (SDLOP_XKB_xkb_state_mod_index_is_active(xkb_st, mod_ctrl, XKB_STATE_MODS_EFFECTIVE) == 1) {
        if (!(mod & SDL_KMOD_CTRL)) {
            mod |= SDL_KMOD_CTRL;
        }
    } else {
        mod &= ~SDL_KMOD_CTRL;
    }
    if (mod_alt != XKB_MOD_INVALID) {
        if (SDLOP_XKB_xkb_state_mod_index_is_active(xkb_st, mod_alt, XKB_STATE_MODS_EFFECTIVE) == 1) {
            if (!(mod & SDL_KMOD_ALT)) {
                mod |= SDL_KMOD_ALT;
            }
        } else {
            mod &= ~SDL_KMOD_ALT;
        }
    }
    if (SDLOP_XKB_xkb_state_mod_index_is_active(xkb_st, mod_super, XKB_STATE_MODS_EFFECTIVE) == 1) {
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
    if (!xkb_st) {
        return;
    }
    /* the layout group matters for multi-layout setups (us,ru ...): key
     * text and keycodes follow the active group */
    SDLOP_XKB_xkb_state_update_mask(xkb_st, depressed, latched, locked,
                                    base_group, latched_group, locked_group);
    sdlop_sync_mods_from_xkb();
    check_layout_change();
}

void SDLOP_KeyboardUpdateXkbModifiers(Uint32 depressed, Uint32 latched, Uint32 locked)
{
    SDLOP_KeyboardUpdateXkbState(depressed, latched, locked, 0, 0, 0);
}

#endif /* SDLOP_USE_XKB (xkb keymap layer) */
