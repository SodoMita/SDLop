/*
  SDLop - web (WebAssembly) video driver: windows, display bookkeeping and
  the device vtable. Split from sdlop_web.c; the sibling TUs own the host
  event entry points (sdlop_web_events.c), the WebGL context machinery
  (sdlop_webgl.c) and the software-framebuffer presenter
  (sdlop_web_framebuffer.c).

  Windows map to HTML canvas elements (first window: the page's #canvas,
  extra windows get a canvas of their own); input comes from DOM listeners
  in web/sdlop.mjs, OpenGL is WebGL1/WebGL2 through the generated
  trampolines in webgl_glue.c. Nothing in here knows about Emscripten:
  the module is plain wasm32-wasi and every host interaction goes
  through sdlop_web_host.h.

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/

#include "internal/sdlop_internal.h"
#include "video/web/sdlop_web_host.h"
#include "video/web/sdlop_web_internal.h"

#if SDLOP_WEB

#include "webgl_glue.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

/* The page's canvas is the screen: there is no monitor behind it, so the
 * display follows the canvas' size instead of keeping the size it had when
 * SDL_Init() ran. */
static SDL_DisplayID web_display;
/* the page's devicePixelRatio at SDL_Init(): a window created with
 * SDL_WINDOW_HIGH_PIXEL_DENSITY sizes its backing store by it */
static float web_device_pixel_ratio = 1.0f;

static void web_update_display_size(int width, int height)
{
    if (web_display) {
        SDLOP_SetDisplayDesktopSize(web_display, width, height);
    }
}

/* Which window *is* the screen: host handle 0 is the page's #canvas, every
 * other handle is a canvas the driver made itself and just another element on
 * the page. It cannot be "the first window" either - SDLOP_AddWindow()
 * prepends to sdlop.windows, so that pointer names the newest window. */
static bool web_is_screen_window(const SDL_Window *window)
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
    if (!SDLOP_WebSyncSurfaceSize(w)) {
        return;
    }
    if (web_is_screen_window(w)) {
        web_update_display_size(width, height);
    }
    SDLOP_SendWindowEvent(w, SDL_EVENT_WINDOW_RESIZED, width, height);
    SDLOP_WebSendPixelSize(w);
}

static bool web_Init(SDLop_VideoDevice *device)
{
    (void)device;
#if defined(SDLOP_WEB_THREADS)
    /* The page's DOM belongs to the main instance; a worker has no document
     * (and the host imports are safe stubs there). Fail with a named error
     * instead of letting a stub answer for the driver. */
    if (!SDLOP_WebOnMainThread()) {
        return SDL_SetError("SDL_Init(SDL_INIT_VIDEO) cannot be called from a worker thread");
    }
#endif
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

static void web_Quit(SDLop_VideoDevice *device)
{
    (void)device;
    while (sdlop.num_displays > 0) {
        SDLOP_DelDisplay(sdlop.displays[sdlop.num_displays - 1].id, false);
    }
    SDLOP_WebGLContextsFreeAll();
}

static bool web_CreateWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
#if defined(SDLOP_WEB_THREADS)
    if (!SDLOP_WebOnMainThread()) {
        return SDL_SetError("SDL_CreateWindow cannot be called from a worker thread");
    }
#endif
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

static void web_DestroyWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    WebWindowData *d = (WebWindowData *)window->driverdata;
    if (!d) {
        return;
    }
    if (d->gl_context) {
        SDLOP_WebGLContextForget((void *)(intptr_t)d->gl_context);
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

static void web_ShowWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    sdlop.keyboard_focus = window;
    sdlop.mouse_focus = window;
    window->flags |= SDL_WINDOW_INPUT_FOCUS | SDL_WINDOW_MOUSE_FOCUS;
}

static void web_HideWindow(SDLop_VideoDevice *device, SDL_Window *window)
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

static bool web_SetWindowTitle(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    sdlop_host_set_title(SDLOP_WebCopyString(window->title));
    return true;
}

static bool web_SetWindowSize(SDLop_VideoDevice *device, SDL_Window *window)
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
    if (!SDLOP_WebSyncSurfaceSize(window)) {
        return false;
    }
    SDLOP_SendWindowEvent(window, SDL_EVENT_WINDOW_RESIZED, window->w, window->h);
    SDLOP_WebSendPixelSize(window);
    return true;
}

static bool web_SetWindowPosition(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    (void)window;
    return true; /* canvas position is CSS's business */
}

static void web_MinimizeWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    (void)window;
}

static void web_MaximizeWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    (void)window;
}

static void web_RestoreWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    (void)window;
}

static bool web_SetWindowFullscreen(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    WebWindowData *d = (WebWindowData *)window->driverdata;
    if (!d) {
        return SDL_SetError("No window data");
    }
    sdlop_host_win_fullscreen(d->host, (window->flags & SDL_WINDOW_FULLSCREEN) != 0);
    return true;
}

static void web_RaiseWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    (void)window;
}

static void web_SetWindowClearColor(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    (void)window;
}

static bool web_SetWindowRelativeMouseMode(SDLop_VideoDevice *device, SDL_Window *window, bool enabled)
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

static void web_PumpEvents(SDLop_VideoDevice *device, int timeout_ms)
{
    (void)device;
    (void)timeout_ms;
#if defined(SDLOP_WEB_THREADS)
    /* Nothing to pump in a worker: the page's frame loop is the main
     * instance's, and it merges the events workers push through
     * SDL_PushEvent's side queue on every pump (see SDL_events.c). Say so
     * rather than pretending the call did something. */
    if (!SDLOP_WebOnMainThread()) {
        SDL_SetError("SDL_PumpEvents cannot be called from a worker thread");
        return;
    }
#endif
    /* DOM listeners push events directly from the browser event loop */
}

static int web_GetEventFD(SDLop_VideoDevice *device)
{
    (void)device;
    return -1;
}


SDLop_VideoDevice SDLop_web_device = {
    .name = "web",
    .GetWindowSizeInPixels = SDLOP_WebGetWindowSizeInPixels,
    .Init = web_Init,
    .Quit = web_Quit,
    .CreateWindow = web_CreateWindow,
    .DestroyWindow = web_DestroyWindow,
    .ShowWindow = web_ShowWindow,
    .HideWindow = web_HideWindow,
    .SetWindowTitle = web_SetWindowTitle,
    .SetWindowSize = web_SetWindowSize,
    .SetWindowPosition = web_SetWindowPosition,
    .MinimizeWindow = web_MinimizeWindow,
    .MaximizeWindow = web_MaximizeWindow,
    .RestoreWindow = web_RestoreWindow,
    .SetWindowFullscreen = web_SetWindowFullscreen,
    .RaiseWindow = web_RaiseWindow,
    .SetWindowClearColor = web_SetWindowClearColor,
    .SetWindowRelativeMouseMode = web_SetWindowRelativeMouseMode,
    .PumpEvents = web_PumpEvents,
    .GetEventFD = web_GetEventFD,
    .CreateWindowFramebuffer = SDLOP_WebCreateWindowFramebuffer,
    .UpdateWindowFramebuffer = SDLOP_WebUpdateWindowFramebuffer,
    .DestroyWindowFramebuffer = SDLOP_WebDestroyWindowFramebuffer,
    .GL_CreateContext = SDLOP_WebGLCreateContext,
    .GL_MakeCurrent = SDLOP_WebGLMakeCurrent,
    .GL_GetAttribute = SDLOP_WebGLGetAttribute,
    .GL_SwapBuffers = SDLOP_WebGLSwapBuffers,
    .GL_DeleteContext = SDLOP_WebGLDeleteContext,
    .GL_GetProcAddress = SDLOP_WebVTableGLGetProcAddress,
    .GL_SetSwapInterval = SDLOP_WebGLSetSwapInterval,
    .GL_GetSwapInterval = SDLOP_WebGLGetSwapInterval,
    .Vulkan_CreateSurface = NULL, /* no Vulkan on the web */
    .Vulkan_GetInstanceExtensions = NULL,
};

#endif /* SDLOP_WEB */
