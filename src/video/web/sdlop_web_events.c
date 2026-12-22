/*
  SDLop - web (WebAssembly) video driver: host -> SDL event entry points
  (SDLOP_WebOn*, called by web/sdlop.mjs) and the string/scratch helpers
  they are built on. Split from sdlop_web.c.

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/

#include "internal/sdlop_internal.h"
#include "video/web/sdlop_web_host.h"
#include "video/web/sdlop_web_internal.h"

#if SDLOP_WEB

#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------ */
/* key mapping (DOM code string -> scancode)                           */
/* ------------------------------------------------------------------ */

struct code_map
{
    const char *code;
    SDL_Scancode scancode;
};

/* clang-format off */
static const struct code_map code_table[] = {
    { "KeyA", SDL_SCANCODE_A }, { "KeyB", SDL_SCANCODE_B }, { "KeyC", SDL_SCANCODE_C },
    { "KeyD", SDL_SCANCODE_D }, { "KeyE", SDL_SCANCODE_E }, { "KeyF", SDL_SCANCODE_F },
    { "KeyG", SDL_SCANCODE_G }, { "KeyH", SDL_SCANCODE_H }, { "KeyI", SDL_SCANCODE_I },
    { "KeyJ", SDL_SCANCODE_J }, { "KeyK", SDL_SCANCODE_K }, { "KeyL", SDL_SCANCODE_L },
    { "KeyM", SDL_SCANCODE_M }, { "KeyN", SDL_SCANCODE_N }, { "KeyO", SDL_SCANCODE_O },
    { "KeyP", SDL_SCANCODE_P }, { "KeyQ", SDL_SCANCODE_Q }, { "KeyR", SDL_SCANCODE_R },
    { "KeyS", SDL_SCANCODE_S }, { "KeyT", SDL_SCANCODE_T }, { "KeyU", SDL_SCANCODE_U },
    { "KeyV", SDL_SCANCODE_V }, { "KeyW", SDL_SCANCODE_W }, { "KeyX", SDL_SCANCODE_X },
    { "KeyY", SDL_SCANCODE_Y }, { "KeyZ", SDL_SCANCODE_Z },
    { "Digit0", SDL_SCANCODE_0 }, { "Digit1", SDL_SCANCODE_1 }, { "Digit2", SDL_SCANCODE_2 },
    { "Digit3", SDL_SCANCODE_3 }, { "Digit4", SDL_SCANCODE_4 }, { "Digit5", SDL_SCANCODE_5 },
    { "Digit6", SDL_SCANCODE_6 }, { "Digit7", SDL_SCANCODE_7 }, { "Digit8", SDL_SCANCODE_8 },
    { "Digit9", SDL_SCANCODE_9 },
    { "F1", SDL_SCANCODE_F1 }, { "F2", SDL_SCANCODE_F2 }, { "F3", SDL_SCANCODE_F3 },
    { "F4", SDL_SCANCODE_F4 }, { "F5", SDL_SCANCODE_F5 }, { "F6", SDL_SCANCODE_F6 },
    { "F7", SDL_SCANCODE_F7 }, { "F8", SDL_SCANCODE_F8 }, { "F9", SDL_SCANCODE_F9 },
    { "F10", SDL_SCANCODE_F10 }, { "F11", SDL_SCANCODE_F11 }, { "F12", SDL_SCANCODE_F12 },
    { "Numpad0", SDL_SCANCODE_KP_0 }, { "Numpad1", SDL_SCANCODE_KP_1 },
    { "Numpad2", SDL_SCANCODE_KP_2 }, { "Numpad3", SDL_SCANCODE_KP_3 },
    { "Numpad4", SDL_SCANCODE_KP_4 }, { "Numpad5", SDL_SCANCODE_KP_5 },
    { "Numpad6", SDL_SCANCODE_KP_6 }, { "Numpad7", SDL_SCANCODE_KP_7 },
    { "Numpad8", SDL_SCANCODE_KP_8 }, { "Numpad9", SDL_SCANCODE_KP_9 },
    { "NumpadAdd", SDL_SCANCODE_KP_PLUS }, { "NumpadSubtract", SDL_SCANCODE_KP_MINUS },
    { "NumpadMultiply", SDL_SCANCODE_KP_MULTIPLY }, { "NumpadDivide", SDL_SCANCODE_KP_DIVIDE },
    { "NumpadDecimal", SDL_SCANCODE_KP_PERIOD }, { "NumpadEnter", SDL_SCANCODE_KP_ENTER },
    { "NumpadEqual", SDL_SCANCODE_KP_EQUALS },
    { "Enter", SDL_SCANCODE_RETURN }, { "Space", SDL_SCANCODE_SPACE },
    { "Tab", SDL_SCANCODE_TAB }, { "Backspace", SDL_SCANCODE_BACKSPACE },
    { "Escape", SDL_SCANCODE_ESCAPE }, { "CapsLock", SDL_SCANCODE_CAPSLOCK },
    { "NumLock", SDL_SCANCODE_NUMLOCKCLEAR }, { "ScrollLock", SDL_SCANCODE_SCROLLLOCK },
    { "ShiftLeft", SDL_SCANCODE_LSHIFT }, { "ShiftRight", SDL_SCANCODE_RSHIFT },
    { "ControlLeft", SDL_SCANCODE_LCTRL }, { "ControlRight", SDL_SCANCODE_RCTRL },
    { "AltLeft", SDL_SCANCODE_LALT }, { "AltRight", SDL_SCANCODE_RALT },
    { "MetaLeft", SDL_SCANCODE_LGUI }, { "MetaRight", SDL_SCANCODE_RGUI },
    { "ArrowUp", SDL_SCANCODE_UP }, { "ArrowDown", SDL_SCANCODE_DOWN },
    { "ArrowLeft", SDL_SCANCODE_LEFT }, { "ArrowRight", SDL_SCANCODE_RIGHT },
    { "Home", SDL_SCANCODE_HOME }, { "End", SDL_SCANCODE_END },
    { "PageUp", SDL_SCANCODE_PAGEUP }, { "PageDown", SDL_SCANCODE_PAGEDOWN },
    { "Insert", SDL_SCANCODE_INSERT }, { "Delete", SDL_SCANCODE_DELETE },
    { "Minus", SDL_SCANCODE_MINUS }, { "Equal", SDL_SCANCODE_EQUALS },
    { "BracketLeft", SDL_SCANCODE_LEFTBRACKET }, { "BracketRight", SDL_SCANCODE_RIGHTBRACKET },
    { "Backslash", SDL_SCANCODE_BACKSLASH }, { "Semicolon", SDL_SCANCODE_SEMICOLON },
    { "Quote", SDL_SCANCODE_APOSTROPHE }, { "Backquote", SDL_SCANCODE_GRAVE },
    { "Comma", SDL_SCANCODE_COMMA }, { "Period", SDL_SCANCODE_PERIOD },
    { "Slash", SDL_SCANCODE_SLASH }, { "PrintScreen", SDL_SCANCODE_PRINTSCREEN },
    { "Pause", SDL_SCANCODE_PAUSE }, { "ContextMenu", SDL_SCANCODE_APPLICATION },
    { "IntlBackslash", SDL_SCANCODE_NONUSBACKSLASH },
};
/* clang-format on */

static SDL_Scancode scancode_from_code(const char *code)
{
    if (!code) {
        return SDL_SCANCODE_UNKNOWN;
    }
    for (size_t i = 0; i < SDL_arraysize(code_table); i++) {
        if (strcmp(code_table[i].code, code) == 0) {
            return code_table[i].scancode;
        }
    }
    return SDL_SCANCODE_UNKNOWN;
}

/* DOM button index -> SDL button (DOM: 0 left, 1 middle, 2 right,
 * 3 back, 4 forward; SDL: LEFT 1, MIDDLE 2, RIGHT 3, X1 4, X2 5) */
static Uint8 sdl_button_from_dom(int dom_button)
{
    switch (dom_button) {
    case 0:
        return SDL_BUTTON_LEFT;
    case 1:
        return SDL_BUTTON_MIDDLE;
    case 2:
        return SDL_BUTTON_RIGHT;
    case 3:
        return SDL_BUTTON_X1;
    case 4:
        return SDL_BUTTON_X2;
    default:
        return (Uint8)(dom_button + 1);
    }
}


/* ------------------------------------------------------------------ */
/* window <-> canvas handle bookkeeping                                */
/* ------------------------------------------------------------------ */

int SDLOP_WebWindowHost(SDL_Window *window)
{
    WebWindowData *d = window ? (WebWindowData *)window->driverdata : NULL;
    return d ? d->host : -1;
}

SDL_Window *SDLOP_WebWindowFromHost(int host)
{
    for (SDL_Window *w = sdlop.windows; w; w = w->next) {
        WebWindowData *d = (WebWindowData *)w->driverdata;
        if (d && d->host == host) {
            return w;
        }
    }
    return NULL;
}

SDL_Window *SDLOP_WebFocusedWindow(void)
{
    return sdlop.keyboard_focus ? sdlop.keyboard_focus : sdlop.windows;
}

/* ------------------------------------------------------------------ */
/* arena the runtime copies strings into                               */
/* ------------------------------------------------------------------ */

char *SDLOP_WebScratch(int len)
{
    static char arena[SDLOP_WEB_SCRATCH_SIZE];
    if (len < 0) {
        len = 0;
    }
    if (len >= (int)sizeof(arena)) {
        len = (int)sizeof(arena) - 1;
    }
    arena[len] = '\0';
    return arena;
}

int SDLOP_WebScratchSize(void)
{
    return SDLOP_WEB_SCRATCH_SIZE;
}

char *SDLOP_WebCopyString(const char *text)
{
    size_t len = text ? SDL_strlen(text) : 0;
    if (len >= SDLOP_WEB_SCRATCH_SIZE) {
        len = SDLOP_WEB_SCRATCH_SIZE - 1; /* the arena cannot hold more */
    }
    char *scratch = SDLOP_WebScratch((int)len);
    if (len > 0) {
        SDL_memcpy(scratch, text, len);
    }
    scratch[len] = '\0';
    return scratch;
}


/* ------------------------------------------------------------------ */
/* entry points (called by web/sdlop.mjs)                              */
/*                                                                     */
/* These two are the wasm roots: the host is their only caller, so      */
/* they are what keeps the library (and SDL_main.c) in the link.        */
/* ------------------------------------------------------------------ */

void SDLOP_WebEntry(void)
{
    SDLOP_MainEntry();
}

void SDLOP_WebFrame(void)
{
    SDLOP_MainFrame();
}

void SDLOP_WebOnKey(int down, int repeat, int keycode, int location, int mods, const char *code)
{
    SDL_Scancode sc = scancode_from_code(code);
    if (sc == SDL_SCANCODE_UNKNOWN && keycode == 229) {
        return; /* IME composition key: the browser keeps it */
    }
    /* DOM tells us which modifiers are down; left/right comes from the
     * location of the modifier key itself */
    SDL_Keymod state = SDL_KMOD_NONE;
    if (mods & 1) { /* shift */
        state |= SDL_KMOD_LSHIFT;
    }
    if (mods & 2) { /* ctrl */
        state |= SDL_KMOD_LCTRL;
    }
    if (mods & 4) { /* alt */
        state |= SDL_KMOD_LALT;
    }
    if (mods & 8) { /* meta */
        state |= SDL_KMOD_LGUI;
    }
    if (mods & 16) { /* caps lock: a toggle, so it comes from the page */
        state |= SDL_KMOD_CAPS;
    }
    if (mods & 32) { /* num lock */
        state |= SDL_KMOD_NUM;
    }
    if (mods & 64) { /* scroll lock */
        state |= SDL_KMOD_SCROLL;
    }
    if (location == 2 /* DOM_KEY_LOCATION_RIGHT */) {
        state &= ~(SDL_KMOD_LSHIFT | SDL_KMOD_LCTRL | SDL_KMOD_LALT | SDL_KMOD_LGUI);
        if (mods & 1) {
            state |= SDL_KMOD_RSHIFT;
        }
        if (mods & 2) {
            state |= SDL_KMOD_RCTRL;
        }
        if (mods & 4) {
            state |= SDL_KMOD_RALT;
        }
        if (mods & 8) {
            state |= SDL_KMOD_RGUI;
        }
    }
    /* The DOM's modifier mask is the whole truth, including the locks: it is
     * already updated when the event arrives, so the CapsLock keydown that
     * turns the lock on arrives with the lock on. Assign it (no "keep the old
     * bits") and let SDLOP_SendKeyboardKey() leave the locks alone
     * (sdlop.locks_from_driver) - toggling there as well would flip Caps Lock
     * a second time and report it off. */
    sdlop.modstate = state;
    SDLOP_SendKeyboardKey(down != 0, repeat != 0, sc, (Uint16)keycode, SDLOP_MonotonicNS());
}

void SDLOP_WebOnMouseMove(int win, double x, double y, double dx, double dy)
{
    SDL_Window *w = SDLOP_WebWindowFromHost(win);
    WebWindowData *d = w ? (WebWindowData *)w->driverdata : NULL;
    if (!w || !d) {
        return;
    }
    Uint64 now = SDLOP_MonotonicNS();
    if (d->pointer_locked) {
        SDLOP_SendMouseMotion(0, 0, (float)dx, (float)dy, now);
    } else {
        SDLOP_SendMouseMotion((float)x, (float)y, 0, 0, now);
    }
}

void SDLOP_WebOnMouseButton(int win, int down, int dom_button, double x, double y)
{
    SDL_Window *w = SDLOP_WebWindowFromHost(win);
    if (!w) {
        return;
    }
    sdlop.mouse_x = (float)x;
    sdlop.mouse_y = (float)y;
    SDLOP_SendMouseButton(down != 0, sdl_button_from_dom(dom_button), (float)x, (float)y, SDLOP_MonotonicNS());
}

void SDLOP_WebOnWheel(int win, double dx, double dy, int delta_mode)
{
    (void)win;
    if (delta_mode == 1) { /* DOM_DELTA_LINE */
        dx *= 20.0;
        dy *= 20.0;
    } else if (delta_mode == 2) { /* DOM_DELTA_PAGE */
        dx *= 800.0;
        dy *= 800.0;
    }
    /* DOM: deltaY > 0 scrolls down; SDL3: y negative = down */
    SDLOP_SendMouseWheel((float)-dx, (float)-dy, SDLOP_MonotonicNS());
}

void SDLOP_WebOnPointerLock(int win, int active)
{
    SDL_Window *w = SDLOP_WebWindowFromHost(win);
    WebWindowData *d = w ? (WebWindowData *)w->driverdata : NULL;
    if (!d) {
        return;
    }
    bool locked = active != 0;
    if (locked != d->pointer_locked) {
        d->pointer_locked = locked;
        SDLOP_SendWindowEvent(w, locked ? SDL_EVENT_WINDOW_MOUSE_ENTER : SDL_EVENT_WINDOW_MOUSE_LEAVE, 0, 0);
    }
}

void SDLOP_WebOnFocus(int focused)
{
    SDL_Window *w = SDLOP_WebFocusedWindow();
    if (w) {
        SDLOP_SendWindowEvent(w, focused ? SDL_EVENT_WINDOW_FOCUS_GAINED : SDL_EVENT_WINDOW_FOCUS_LOST, 0, 0);
    }
}

/* The browser tab/window close button fires beforeunload. There is no event
 * pump after the page goes away, so this has to notify watchers synchronously
 * (as stock SDL3 does with SDL_EVENT_TERMINATING). Deliver the window close
 * request the other backends produce for their close button as well, so apps
 * that only handle SDL_EVENT_WINDOW_CLOSE_REQUESTED see it. */
void SDLOP_WebOnBeforeUnload(void)
{
    SDL_Window *w = SDLOP_WebFocusedWindow();
    if (w) {
        SDLOP_SendWindowEvent(w, SDL_EVENT_WINDOW_CLOSE_REQUESTED, 0, 0);
    }
    SDLOP_SendSimpleEvent(SDL_EVENT_TERMINATING);
}


static bool web_set_surface_size(SDL_Window *window, int width, int height)
{
    if (!window || !window->surface) {
        return true;
    }
    if (width <= 0 || height <= 0) {
        /* Nothing to show: free the pixels and drop the pointer. realloc(p, 0)
         * is allowed to free and return NULL, which would leave a dangling
         * pointer behind. (No caller reaches this today - zero-sized resizes are
         * rejected earlier - but the arithmetic below must not rely on it.) */
        SDL_free(window->surface->pixels);
        window->surface->pixels = NULL;
        window->surface->w = 0;
        window->surface->h = 0;
        window->surface->pitch = 0;
        SDL_SetSurfaceClipRect(window->surface, NULL);
        return true;
    }
    void *pixels = realloc(window->surface->pixels, (size_t)width * 4u * (size_t)height);
    if (!pixels) {
        return SDL_OutOfMemory();
    }
    window->surface->pixels = pixels;
    window->surface->w = width;
    window->surface->h = height;
    window->surface->pitch = width * 4;
    /* A resized surface's old clip rect may extend past the new dimensions.
     * Full-surface fills use it directly, so leaving it stale can write beyond
     * the reallocated pixel buffer when the canvas shrinks. */
    SDL_SetSurfaceClipRect(window->surface, NULL);
    return true;
}

/* The pixels the app draws in, i.e. the canvas backing store: the logical size
 * times the window's pixel ratio (1 unless HIGH_PIXEL_DENSITY, SDL3's rule). */
void SDLOP_WebWindowPixelSize(const SDL_Window *window, int *w, int *h)
{
    const WebWindowData *d = window ? (const WebWindowData *)window->driverdata : NULL;
    const float ratio = (d && d->pixel_ratio > 0.0f) ? d->pixel_ratio : 1.0f;
    *w = (int)(window->w * ratio + 0.5f);
    *h = (int)(window->h * ratio + 0.5f);
}

/* SDL3's window surfaces are sized in pixels, not in logical units. */
bool SDLOP_WebSyncSurfaceSize(SDL_Window *window)
{
    int pw = 0, ph = 0;
    SDLOP_WebWindowPixelSize(window, &pw, &ph);
    if (window->surface && (window->surface->w != pw || window->surface->h != ph)) {
        return web_set_surface_size(window, pw, ph);
    }
    return true;
}

void SDLOP_WebSendPixelSize(SDL_Window *window)
{
    int pw = 0, ph = 0;
    SDLOP_WebWindowPixelSize(window, &pw, &ph);
    SDLOP_SendWindowEvent(window, SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED, pw, ph);
}

#endif /* SDLOP_WEB */
