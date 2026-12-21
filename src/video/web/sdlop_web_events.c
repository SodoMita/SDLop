/* SDLop - web driver host->SDL event entry points. Split from
   sdlop_web.c at its section banners. */
#include "video/web/sdlop_web_internal.h"

#if SDLOP_WEB

/* ------------------------------------------------------------------ */
/* host -> SDL event entry points (called by web/sdlop.mjs)             */
/* ------------------------------------------------------------------ */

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
    SDL_Window *w = focused_window();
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
    SDL_Window *w = focused_window();
    if (w) {
        SDLOP_SendWindowEvent(w, SDL_EVENT_WINDOW_CLOSE_REQUESTED, 0, 0);
    }
    SDLOP_SendSimpleEvent(SDL_EVENT_TERMINATING);
}

/* The canvas backing store is the window's pixel size, so the software
 * surface has to be reallocated whenever that changes - including when the page
 * changed it, not SDL. */
bool web_set_surface_size(SDL_Window *window, int width, int height)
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
void web_window_pixel_size(const SDL_Window *window, int *w, int *h)
{
    const WebWindowData *d = window ? (const WebWindowData *)window->driverdata : NULL;
    const float ratio = (d && d->pixel_ratio > 0.0f) ? d->pixel_ratio : 1.0f;
    *w = (int)(window->w * ratio + 0.5f);
    *h = (int)(window->h * ratio + 0.5f);
}

/* SDL3's window surfaces are sized in pixels, not in logical units. */
bool web_sync_surface_size(SDL_Window *window)
{
    int pw = 0, ph = 0;
    web_window_pixel_size(window, &pw, &ph);
    if (window->surface && (window->surface->w != pw || window->surface->h != ph)) {
        return web_set_surface_size(window, pw, ph);
    }
    return true;
}

void web_send_pixel_size(SDL_Window *window)
{
    int pw = 0, ph = 0;
    web_window_pixel_size(window, &pw, &ph);
    SDLOP_SendWindowEvent(window, SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED, pw, ph);
}

/* The page's canvas is the screen: there is no monitor behind it, so the
 * display follows the canvas' size instead of keeping the size it had when
 * SDL_Init() ran. */
SDL_DisplayID web_display;
/* the page's devicePixelRatio at SDL_Init(): a window created with
 * SDL_WINDOW_HIGH_PIXEL_DENSITY sizes its backing store by it */
float web_device_pixel_ratio = 1.0f;

void web_update_display_size(int width, int height)
{
    if (web_display) {
        SDLOP_SetDisplayDesktopSize(web_display, width, height);
    }
}

/* Which window *is* the screen: host handle 0 is the page's #canvas, every
 * other handle is a canvas the driver made itself and just another element on
 * the page. It cannot be "the first window" either - SDLOP_AddWindow()
 * prepends to sdlop.windows, so that pointer names the newest window. */
bool web_is_screen_window(const SDL_Window *window)
{
    const WebWindowData *d = window ? (const WebWindowData *)window->driverdata : NULL;
    return d && d->host == 0;
}

/* A resize the page made (its own code, a fullscreen the browser entered or
 * left, a device-pixel-ratio change) rather than one SDL asked for. */
void SDLOP_WebOnResize(int win, int width, int height)
{
    SDL_Window *w = SDLOP_WebWindowFromHost(win);
    if (!w || width <= 0 || height <= 0) {
        return;
    }
    if (w->w == width && w->h == height) {
        return; /* the size SDL already knows: nothing happened */
    }
    w->w = width;
    w->h = height;
    if (!web_sync_surface_size(w)) {
        return;
    }
    if (web_is_screen_window(w)) {
        web_update_display_size(width, height);
    }
    SDLOP_SendWindowEvent(w, SDL_EVENT_WINDOW_RESIZED, width, height);
    web_send_pixel_size(w);
}

#endif /* SDLOP_WEB */
