/* SDLop - web video driver implementation. Split from
   sdlop_web.c at its section banners. */
#include "video/web/sdlop_web_internal.h"

#if SDLOP_WEB

/* ------------------------------------------------------------------ */
/* driver implementation                                               */
/* ------------------------------------------------------------------ */

bool web_Init(SDLop_VideoDevice *device)
{
    (void)device;
    /* the DOM reports the modifier mask (including the lock keys) with every
     * key event, so it decides the locks - see SDLOP_WebOnKey() */
    sdlop.locks_from_driver = true;
    /* #canvas must exist (the test page and the examples provide it); in node
     * there is no DOM at all and SDL_VIDEODRIVER=dummy is used instead */
    if (!sdlop_host_available()) {
        return SDL_SetError("No #canvas element in the document");
    }
    int w = sdlop_host_canvas_width();
    int h = sdlop_host_canvas_height();
    if (w <= 0) {
        w = 1280;
    }
    if (h <= 0) {
        h = 720;
    }
    web_display = SDLOP_AddDisplay("web", w, h, 60000, SDL_ORIENTATION_LANDSCAPE, NULL,
                                   sdlop.init_done);
    /* SDL3's emscripten backend: the desktop mode's pixel density is the page's
     * devicePixelRatio, and the display's content scale is the same number. The
     * bounds stay in CSS pixels - the canvas' logical size - so a window and a
     * display are measured in the same unit. */
    web_device_pixel_ratio = (float)sdlop_host_device_pixel_ratio();
    if (!(web_device_pixel_ratio > 0.0f)) {
        web_device_pixel_ratio = 1.0f;
    }
    if (web_display) {
        /* both without events: nothing has asked yet, and SDL3 does not send a
         * DISPLAY event for the density it starts with */
        SDLOP_SetDisplayPixelDensity(web_display, web_device_pixel_ratio);
        SDLOP_SetDisplayContentScale(web_display, web_device_pixel_ratio);
    }
    return true;
}

void web_Quit(SDLop_VideoDevice *device)
{
    (void)device;
    while (sdlop.num_displays > 0) {
        SDLOP_DelDisplay(sdlop.displays[sdlop.num_displays - 1].id, false);
    }
    SDL_free(web_gl_contexts);
    web_gl_contexts = NULL;
    web_gl_context_count = 0;
    web_gl_context_capacity = 0;
}

bool web_CreateWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    WebWindowData *d = (WebWindowData *)calloc(1, sizeof(*d));
    if (!d) {
        return SDL_OutOfMemory();
    }
    int host = sdlop_host_win_create();
    if (host < 0) {
        free(d);
        return SDL_SetError("Could not create a canvas element");
    }
    d->host = host;
    d->owns_canvas = (host != 0); /* handle 0 is the page's #canvas */
    {
        char selector[64];
        sdlop_host_win_get_id(host, selector, sizeof(selector));
        if (!selector[0]) {
            sdlop_host_win_destroy(host);
            free(d);
            return SDL_SetError("Could not identify the WebGPU canvas");
        }
        if (!window->props) {
            window->props = SDL_CreateProperties();
        }
        if (!window->props ||
            !SDL_SetStringProperty(window->props,
                                   SDL_PROP_WINDOW_EMSCRIPTEN_CANVAS_ID_STRING,
                                   selector)) {
            sdlop_host_win_destroy(host);
            free(d);
            return false;
        }
    }
    /* SDL3: only a window that asked for it gets a high-density buffer; the
     * others stay 1:1 and the compositor may upscale them. */
    d->pixel_ratio = (window->flags & SDL_WINDOW_HIGH_PIXEL_DENSITY) ? web_device_pixel_ratio : 1.0f;
    /* SDL_GetWindowDisplayScale(): the scale of the output the window is on,
     * which on the web is the page's ratio (SDL3's emscripten backend reports
     * the same number for the display and for its windows) */
    window->display_scale = web_device_pixel_ratio;
    window->driverdata = d;

    sdlop_host_win_set_size(host, window->w, window->h, d->pixel_ratio);
    sdlop_host_win_listen(host);
    if (web_is_screen_window(window)) {
        /* this window owns the page's canvas - it *is* the screen, and opening
         * a window is the usual way the screen gets its size */
        web_update_display_size(window->w, window->h);
    }
    if (window->title) {
        /* copy, do not strcpy(): a title can be longer than the arena */
        sdlop_host_set_title(SDLOP_WebCopyString(window->title));
    }
    return true;
}

void web_DestroyWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    WebWindowData *d = (WebWindowData *)window->driverdata;
    if (!d) {
        return;
    }
    if (d->gl_context) {
        web_gl_context_forget((void *)(intptr_t)d->gl_context);
        sdlop_host_gl_destroy(d->gl_context);
        /* the window may go without SDL_GL_DestroyContext(): its GL strings
         * belong to that context and must not outlive it */
        SDLOP_WebGLStringRelease(d->gl_context);
    }
    if (d->sw_context && !d->sw_context_is_app) {
        /* the software presenter never queries a GL string, but its slots are
         * context-scoped state like the app's: drop them with the context */
        sdlop_host_gl_destroy(d->sw_context);
        SDLOP_WebGLStringRelease(d->sw_context);
    }
    const bool was_screen = web_is_screen_window(window);
    sdlop_host_win_destroy(d->host);
    if (was_screen) {
        /* #canvas stays in the page (the runtime does not remove it), so the
         * screen is still the canvas' size, whatever happened to it meanwhile */
        web_update_display_size(sdlop_host_canvas_width(), sdlop_host_canvas_height());
    }
    free(d);
    window->driverdata = NULL;
}

void web_ShowWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    sdlop.keyboard_focus = window;
    sdlop.mouse_focus = window;
    window->flags |= SDL_WINDOW_INPUT_FOCUS | SDL_WINDOW_MOUSE_FOCUS;
}

void web_HideWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    window->flags &= ~(SDL_WINDOW_INPUT_FOCUS | SDL_WINDOW_MOUSE_FOCUS);
    if (sdlop.keyboard_focus == window) {
        sdlop.keyboard_focus = NULL;
    }
    if (sdlop.mouse_focus == window) {
        sdlop.mouse_focus = NULL;
    }
}

bool web_SetWindowTitle(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    sdlop_host_set_title(SDLOP_WebCopyString(window->title));
    return true;
}

bool web_SetWindowSize(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    WebWindowData *d = (WebWindowData *)window->driverdata;
    if (d) {
        /* follow the page if the ratio changed under us (a window dragged to
         * another display, a browser zoom): SDL3 re-reads it here too */
        if (window->flags & SDL_WINDOW_HIGH_PIXEL_DENSITY) {
            const float ratio = (float)sdlop_host_device_pixel_ratio();
            if (ratio > 0.0f) {
                d->pixel_ratio = ratio;
            }
        }
        sdlop_host_win_set_size(d->host, window->w, window->h, d->pixel_ratio);
    }
    if (web_is_screen_window(window)) {
        web_update_display_size(window->w, window->h);
    }
    if (!web_sync_surface_size(window)) {
        return false;
    }
    SDLOP_SendWindowEvent(window, SDL_EVENT_WINDOW_RESIZED, window->w, window->h);
    web_send_pixel_size(window);
    return true;
}

bool web_SetWindowPosition(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    (void)window;
    return true; /* canvas position is CSS's business */
}

void web_MinimizeWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    (void)window;
}

void web_MaximizeWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    (void)window;
}

void web_RestoreWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    (void)window;
}

bool web_SetWindowFullscreen(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    WebWindowData *d = (WebWindowData *)window->driverdata;
    if (!d) {
        return SDL_SetError("No window data");
    }
    sdlop_host_win_fullscreen(d->host, (window->flags & SDL_WINDOW_FULLSCREEN) != 0);
    return true;
}

void web_RaiseWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    (void)window;
}

void web_SetWindowClearColor(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    (void)window;
}

bool web_SetWindowRelativeMouseMode(SDLop_VideoDevice *device, SDL_Window *window, bool enabled)
{
    (void)device;
    WebWindowData *d = (WebWindowData *)window->driverdata;
    if (!d) {
        return SDL_SetError("No window data");
    }
    int rc = sdlop_host_win_pointer_lock(d->host, enabled ? 1 : 0);
    if (rc < 0) {
        return SDL_SetError("Pointer %s refused - the browser needs a user gesture",
                            enabled ? "lock" : "unlock");
    }
    return true;
}

void web_PumpEvents(SDLop_VideoDevice *device, int timeout_ms)
{
    (void)device;
    (void)timeout_ms;
    /* DOM listeners push events directly from the browser event loop */
}

int web_GetEventFD(SDLop_VideoDevice *device)
{
    (void)device;
    return -1;
}

#endif /* SDLOP_WEB */
