/* SDLop - Wayland keyboard (wl_keyboard), split from sdlop_wayland.c (SDL3 layout). Zlib license, see LICENSE. */

#include "internal/sdlop_internal.h"
#include "internal/scancode_evdev.h"
#include "sdlop_wayland_internal.h"
#include "sdlop_wayland_scroll.h"

/* dlopen-ed libwayland-client (SDL3-style); must precede every
 * *-client-protocol.h include (their inlines compile against the
 * SDLOP_WL_* pointers) */
#include "sdlop_wayland_dyn.h"
#include "../sdlop_egl_dyn.h"

#include "../sdlop_xcursor.h"


#include "xdg-shell-client-protocol.h"

/* ------------------------------------------------------------------ */
/* wl_keyboard                                                         */
/* ------------------------------------------------------------------ */

static void keyboard_keymap(void *data, struct wl_keyboard *keyboard, uint32_t format, int32_t fd, uint32_t size)
{
    (void)data;
    (void)keyboard;
    if (format != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1) {
        close(fd);
        return;
    }
    char *map = (char *)mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (map == MAP_FAILED) {
        return;
    }
    SDLOP_KeyboardSetKeymapString(map, size);
    munmap(map, size);
}

static void keyboard_enter(void *data, struct wl_keyboard *keyboard, uint32_t serial, struct wl_surface *surface, struct wl_array *keys)
{
    (void)keyboard;
    WaylandDeviceData *d = (WaylandDeviceData *)data;
    SDL_Window *window = NULL;
    for (SDL_Window *w = sdlop.windows; w; w = w->next) {
        WaylandWindowData *wd = (WaylandWindowData *)w->driverdata;
        if (wd && wd->surface == surface) {
            window = w;
            break;
        }
    }
    d->keyboard_serial = serial;
    if (window) {
        if (sdlop.keyboard_focus && sdlop.keyboard_focus != window) {
            sdlop.keyboard_focus->flags &= ~SDL_WINDOW_INPUT_FOCUS;
            SDLOP_SendWindowEvent(sdlop.keyboard_focus, SDL_EVENT_WINDOW_FOCUS_LOST, 0, 0);
        }
        sdlop.keyboard_focus = window;
        window->flags |= SDL_WINDOW_INPUT_FOCUS;
        SDLOP_SendWindowEvent(window, SDL_EVENT_WINDOW_FOCUS_GAINED, 0, 0);
        /* Restore only held modifiers, never action keys/text/repeats, and
         * never mix seat keyboard events into a running raw source. */
        if (!SDLOP_RawInputIsSource()) {
            uint32_t *key;
            wl_array_for_each(key, keys) {
                if (*key > SDLOP_EVDEV_KEY_MAX) { continue; }
                SDL_Scancode sc = (SDL_Scancode)sdlop_evdev_to_scancode[*key];
                switch (sc) {
                case SDL_SCANCODE_LSHIFT: case SDL_SCANCODE_RSHIFT:
                case SDL_SCANCODE_LCTRL: case SDL_SCANCODE_RCTRL:
                case SDL_SCANCODE_LALT: case SDL_SCANCODE_RALT:
                case SDL_SCANCODE_LGUI: case SDL_SCANCODE_RGUI:
                case SDL_SCANCODE_MODE:
                    if (!sdlop.keystate[sc]) {
                        SDLOP_SendKeyboardKey(true, false, sc, (Uint16)*key, 0);
                    }
                    break;
                default: break;
                }
            }
            sdlop.repeat_active = false;
        }
    }
    SDLOP_Wayland_TextInput_Update();
}

static void keyboard_leave(void *data, struct wl_keyboard *keyboard, uint32_t serial, struct wl_surface *surface)
{
    (void)data;
    (void)keyboard;
    (void)serial;
    (void)surface;
    if (sdlop.keyboard_focus) {
        sdlop.keyboard_focus->flags &= ~SDL_WINDOW_INPUT_FOCUS;
        SDLOP_SendWindowEvent(sdlop.keyboard_focus, SDL_EVENT_WINDOW_FOCUS_LOST, 0, 0);
        sdlop.keyboard_focus = NULL;
        SDL_ResetKeyboard();
    }
    SDLOP_Wayland_TextInput_Update();
}

static void keyboard_key(void *data, struct wl_keyboard *keyboard, uint32_t serial, uint32_t time, uint32_t key, uint32_t state)
{
    (void)data;
    (void)keyboard;
    (void)time;
    wayland_data.input_serial = serial;

    /* SDLOP_RAW_INPUT: evdev delivers every key; never mix the two. The
     * modifiers/keymap/repeat events below still keep the layout state. */
    if (SDLOP_RawInputIsSource()) {
        return;
    }

    SDL_Scancode sc = SDL_SCANCODE_UNKNOWN;
    if (key <= SDLOP_EVDEV_KEY_MAX) {
        sc = (SDL_Scancode)sdlop_evdev_to_scancode[key];
    }
    if (sc != SDL_SCANCODE_UNKNOWN) {
        SDLOP_SendKeyboardKey(state == WL_KEYBOARD_KEY_STATE_PRESSED, false, sc, (Uint16)key, SDLOP_MonotonicNS());
    }
}

static void keyboard_modifiers(void *data, struct wl_keyboard *keyboard, uint32_t serial, uint32_t mods_depressed, uint32_t mods_latched, uint32_t mods_locked, uint32_t group)
{
    (void)data;
    (void)keyboard;
    (void)serial;
    /* wl_keyboard.modifiers carries the effective (locked) layout group */
    SDLOP_KeyboardUpdateXkbState(mods_depressed, mods_latched, mods_locked, 0, 0, group);
}

static void keyboard_repeat_info(void *data, struct wl_keyboard *keyboard, int32_t rate, int32_t delay)
{
    (void)data;
    (void)keyboard;
    /* rate 0: the compositor turned key repeat off */
    sdlop.repeat_disabled = rate <= 0;
    if (rate > 0 && delay > 0) {
        SDLOP_RawInputSetRepeatInfo((Uint32)delay, (Uint32)SDL_max(1000 / rate, 1));
    }
}

 const struct wl_keyboard_listener wayland_keyboard_listener = {
    keyboard_keymap,
    keyboard_enter,
    keyboard_leave,
    keyboard_key,
    keyboard_modifiers,
    keyboard_repeat_info,
};
