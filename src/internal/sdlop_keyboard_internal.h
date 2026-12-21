/* SDLop - shared keyboard/xkb state across the split TUs
 * (SDL_keyboard.c, SDL_keyboard_keysym.c, SDL_keyboard_events.c). */
#ifndef sdlop_keyboard_internal_h_
#define sdlop_keyboard_internal_h_

#include "internal/sdlop_internal.h"

#include <string.h>
#include <stdlib.h>
#if !defined(_MSC_VER)
#include <strings.h>
#endif
#include "internal/scancode_evdev.h"
#ifndef _WIN32
#include "internal/sdlop_xkb_dyn.h"
#ifndef SDLOP_USE_XKB
#if SDLOP_HAVE_XKBCOMMON
#define SDLOP_USE_XKB 1
#else
#define SDLOP_USE_XKB 0
#endif
#endif
#else
#include "internal/sdlop_win32_keymap.h"
#ifndef SDLOP_USE_XKB
#define SDLOP_USE_XKB 0
#endif
#endif

#ifndef _WIN32
Uint16 evdev_from_scancode(SDL_Scancode sc);
#endif
void compose_reset(void);
#if SDLOP_USE_XKB
extern struct xkb_context *xkb_ctx;
extern struct xkb_keymap *keymap;
extern struct xkb_state *xkb_st;
extern struct xkb_state *xkb_st_clean;
extern xkb_layout_index_t cur_layout;
extern Uint32 layout_flags;
#define LAYOUT_FRENCH_NUMBERS 0x01
#define LAYOUT_LATIN_LETTERS  0x02
#define LAYOUT_THAI           0x04
bool revtab_get(SDL_Keycode key, SDL_Scancode *sc, SDL_Keymod *mod);
xkb_keysym_t layout_keysym(Uint16 evdev, SDL_Keymod modstate);
SDL_Keycode keycode_from_sym(xkb_keysym_t sym, SDL_Scancode sc);
SDL_Keycode layout_keycode(SDL_Scancode sc, SDL_Keymod modstate);
SDL_Keycode event_keycode(SDL_Scancode sc);
void check_layout_change(void);
void sdlop_sync_mods_from_xkb(void);
SDL_Keycode keysym_to_keycode(xkb_keysym_t sym);
#endif /* SDLOP_USE_XKB */
SDL_Keycode default_key_from_scancode(SDL_Scancode sc, SDL_Keymod mod);

#endif /* sdlop_keyboard_internal_h_ */
