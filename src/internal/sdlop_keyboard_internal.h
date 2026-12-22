/* SDLop - keyboard internals shared by SDL_keyboard.c and SDL_keyboard_layout.c. Zlib license, see LICENSE. */

#ifndef sdlop_keyboard_internal_h_
#define sdlop_keyboard_internal_h_

#include "internal/sdlop_internal.h"
#include "internal/scancode_evdev.h"
#ifndef _WIN32
#include "internal/sdlop_xkb_dyn.h"
#if SDLOP_HAVE_XKBCOMMON
#define SDLOP_KB_USE_XKB 1
#else
#define SDLOP_KB_USE_XKB 0
#endif
#else
#define SDLOP_KB_USE_XKB 0
#endif

#define LAYOUT_FRENCH_NUMBERS 0x01
#define LAYOUT_LATIN_LETTERS  0x02
#define LAYOUT_THAI           0x04

#ifndef REVTAB_SIZE
#define REVTAB_SIZE 2048
#endif
struct SDLOP_RevtabEntry { SDL_Keycode key; Uint16 sc; Uint16 mod; };
extern struct SDLOP_RevtabEntry SDLOP_revtab[REVTAB_SIZE];

SDL_Keycode SDLOP_default_key_from_scancode(SDL_Scancode sc, SDL_Keymod mod);
SDL_Keycode SDLOP_event_keycode(SDL_Scancode sc);
SDL_Keycode SDLOP_layout_keycode(SDL_Scancode sc, SDL_Keymod modstate);
Uint16 sdlop_evdev_from_scancode(SDL_Scancode sc);
bool SDLOP_revtab_get(SDL_Keycode key, SDL_Scancode *sc, SDL_Keymod *mod);
extern Uint32 SDLOP_layout_flags;
extern bool SDLOP_compose_tried;
void SDLOP_check_layout_change(void);
void sdlop_sync_mods_from_xkb(void);

#if SDLOP_KB_USE_XKB
SDL_Keycode SDLOP_keycode_from_sym(xkb_keysym_t sym, SDL_Scancode sc);
extern struct xkb_compose_state *SDLOP_compose_st;
extern struct xkb_compose_table *SDLOP_compose_table;
extern struct xkb_context *SDLOP_xkb_ctx;
extern struct xkb_keymap *SDLOP_keymap;
extern struct xkb_state *SDLOP_xkb_st;
extern struct xkb_state *SDLOP_xkb_st_clean;
extern xkb_layout_index_t SDLOP_cur_layout;
xkb_keysym_t SDLOP_layout_keysym(Uint16 evdev, SDL_Keymod modstate);
#endif

#endif /* sdlop_keyboard_internal_h_ */
