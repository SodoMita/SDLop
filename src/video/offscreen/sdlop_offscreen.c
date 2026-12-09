/*
  SDLop - offscreen video driver.

  SDL3's offscreen driver: a headless driver for offscreen rendering and
  testing. Windows are virtual; the software window surface is a plain RAM
  framebuffer, and OpenGL gets a real EGL context on a pbuffer (see
  sdlop_offscreen_gl.c), as in stock SDL3's offscreen driver.

  Selected with SDL_VIDEODRIVER=offscreen (or SDL_HINT_VIDEO_DRIVER). It is
  deliberately not part of the automatic fallback order: the dummy driver
  remains the last-resort fallback, so headless auto-detection is unchanged.

  OpenGL is created here, not through the generic offload path in SDL_gl.c:
  offload exists to render on a GPU and *copy* the result into someone else's
  software buffer (a KMS dumb buffer, a wl_shm pool). Offscreen has no such
  buffer and never copies anything, so offload would only add a wasted
  readback; on a software renderer it would be a CPU render copied into RAM by
  the CPU.

  Vulkan is not implemented natively (stock SDL3 has SDL_offscreenvulkan.c;
  this tree has not ported it). VK_EXT_headless_surface requests fall through
  to the generic Vulkan offload in SDL_vulkan.c, which renders on a device and
  reads back into this driver's RAM framebuffer. That readback is meaningful
  here because the framebuffer is the only output.

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/

#include "internal/sdlop_internal.h"


static bool offscreen_Init(SDLop_VideoDevice *device)
{
    SDLOP_AddDisplay("offscreen", 1024, 768, 60000, SDL_ORIENTATION_LANDSCAPE, NULL, sdlop.init_done);
    /* Fill in the GL hooks when an EGL device exists. Without one the hooks
     * stay NULL and SDL_GL_* reports the usual "not supported", rather than
     * pretending and failing later. */
    SDLOP_Offscreen_GL_Init(device);
    return true;
}

static void offscreen_Quit(SDLop_VideoDevice *device)
{
    (void)device;
    SDLOP_Offscreen_GL_Quit();
    while (sdlop.num_displays > 0) {
        SDLOP_DelDisplay(sdlop.displays[sdlop.num_displays - 1].id, false);
    }
}

static bool offscreen_CreateWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    (void)window;
    return true;
}

static void offscreen_DestroyWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    SDLOP_Offscreen_GL_DestroyWindow(window);
}

static void offscreen_ShowWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    sdlop.keyboard_focus = window;
    sdlop.mouse_focus = window;
    window->flags |= SDL_WINDOW_INPUT_FOCUS | SDL_WINDOW_MOUSE_FOCUS;
}

static void offscreen_HideWindow(SDLop_VideoDevice *device, SDL_Window *window)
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

static bool offscreen_SetWindowTitle(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    (void)window;
    return true;
}

static bool offscreen_SetWindowSize(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    /* keep an existing software surface in sync (SDL3 semantics: the
     * surface survives resizes) */
    if (window->surface) {
        void *pixels = realloc(window->surface->pixels, (size_t)window->w * 4u * (size_t)window->h);
        if (!pixels) {
            return SDL_OutOfMemory();
        }
        SDLOP_SetSurfacePixels(window->surface, pixels, window->w, window->h, window->w * 4);
    }
    /* a pbuffer is fixed-size at creation, so GL has to follow a resize */
    SDLOP_Offscreen_GL_ResizeWindow(window);
    SDLOP_SendWindowEvent(window, SDL_EVENT_WINDOW_RESIZED, window->w, window->h);
    SDLOP_SendWindowEvent(window, SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED, window->w, window->h);
    return true;
}

static bool offscreen_SetWindowPosition(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    SDLOP_SendWindowEvent(window, SDL_EVENT_WINDOW_MOVED, window->x, window->y);
    return true;
}

static void offscreen_MinimizeWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    window->flags |= SDL_WINDOW_MINIMIZED;
    SDLOP_SendWindowEvent(window, SDL_EVENT_WINDOW_MINIMIZED, 0, 0);
}

static void offscreen_MaximizeWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    window->flags |= SDL_WINDOW_MAXIMIZED;
    SDLOP_SendWindowEvent(window, SDL_EVENT_WINDOW_MAXIMIZED, 0, 0);
}

static void offscreen_RestoreWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    window->flags &= ~(SDL_WINDOW_MINIMIZED | SDL_WINDOW_MAXIMIZED);
    SDLOP_SendWindowEvent(window, SDL_EVENT_WINDOW_RESTORED, 0, 0);
}

static bool offscreen_SetWindowFullscreen(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    if (window->flags & SDL_WINDOW_FULLSCREEN) {
        window->flags &= ~SDL_WINDOW_FULLSCREEN;
        SDLOP_SendWindowEvent(window, SDL_EVENT_WINDOW_LEAVE_FULLSCREEN, 0, 0);
    } else {
        window->flags |= SDL_WINDOW_FULLSCREEN;
        SDLOP_SendWindowEvent(window, SDL_EVENT_WINDOW_ENTER_FULLSCREEN, 0, 0);
    }
    return true;
}

static void offscreen_RaiseWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    offscreen_ShowWindow(device, window);
}

static void offscreen_SetWindowClearColor(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    (void)window;
}

static bool offscreen_SetWindowRelativeMouseMode(SDLop_VideoDevice *device, SDL_Window *window, bool enabled)
{
    (void)device;
    (void)window;
    (void)enabled;
    return true;
}

static void offscreen_PumpEvents(SDLop_VideoDevice *device, int timeout_ms)
{
    (void)device;
    SDLOP_KeyboardProcessRepeats();
    if (timeout_ms > 0) {
        /* nothing to wait on in the offscreen driver; sleep in small steps so
         * SDL_WaitEventTimeout stays responsive to injected events */
        int waited = 0;
        while (waited < timeout_ms) {
            SDL_Delay(1);
            waited++;
        }
    }
}

static int offscreen_GetEventFD(SDLop_VideoDevice *device)
{
    (void)device;
    return -1;
}

/* software surface: plain RAM framebuffer */

static bool offscreen_CreateWindowFramebuffer(SDLop_VideoDevice *device, SDL_Window *window, SDL_Surface **surface)
{
    (void)device;
    SDL_Surface *s = SDL_CreateSurface(window->w, window->h, SDL_PIXELFORMAT_XRGB8888);
    if (!s) {
        return false;
    }
    *surface = s;
    return true;
}

static bool offscreen_UpdateWindowFramebuffer(SDLop_VideoDevice *device, SDL_Window *window, const SDL_Rect *rects, int numrects)
{
    (void)device;
    (void)window;
    (void)rects;
    (void)numrects;
    return true; /* nowhere to present */
}

static void offscreen_DestroyWindowFramebuffer(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    if (window->surface) {
        SDL_DestroySurface(window->surface);
        window->surface = NULL;
    }
}

/* ---- SDL 3.4 window management: a virtual window system, so the state
 * lives in the core and every request simply succeeds ---- */
static void offscreen_WindowNoop(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    (void)window;
}

static void offscreen_WindowNoopBool(SDLop_VideoDevice *device, SDL_Window *window, bool on)
{
    (void)device;
    (void)window;
    (void)on;
}

static bool offscreen_WindowOkBool(SDLop_VideoDevice *device, SDL_Window *window, bool on)
{
    (void)device;
    (void)window;
    (void)on;
    return true;
}

static bool offscreen_GetWindowBordersSize(SDLop_VideoDevice *device, SDL_Window *window, int *top, int *left, int *bottom, int *right)
{
    (void)device;
    (void)window;
    *top = *left = *bottom = *right = 0;
    return true;
}

static bool offscreen_SetWindowOpacity(SDLop_VideoDevice *device, SDL_Window *window, float opacity)
{
    (void)device;
    (void)window;
    (void)opacity;
    return true;
}

static bool offscreen_SetWindowParent(SDLop_VideoDevice *device, SDL_Window *window, SDL_Window *parent)
{
    (void)device;
    (void)window;
    (void)parent;
    return true;
}

static bool offscreen_SetWindowIcon(SDLop_VideoDevice *device, SDL_Window *window, SDL_Surface *icon)
{
    (void)device;
    (void)window;
    (void)icon;
    return true;
}

static bool offscreen_SetWindowMouseRect(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    (void)window;
    return true;
}

static bool offscreen_FlashWindow(SDLop_VideoDevice *device, SDL_Window *window, SDL_FlashOperation operation)
{
    (void)device;
    (void)window;
    (void)operation;
    return true;
}

static bool offscreen_CreateCursor(SDLop_VideoDevice *device, SDL_Cursor *cursor)
{
    (void)device;
    (void)cursor;
    return true;
}

static bool offscreen_ShowCursor(SDLop_VideoDevice *device, SDL_Cursor *cursor)
{
    (void)device;
    (void)cursor;
    return true;
}

SDLop_VideoDevice SDLop_offscreen_device = {
    "offscreen",
    offscreen_Init,
    offscreen_Quit,
    offscreen_CreateWindow,
    offscreen_DestroyWindow,
    offscreen_ShowWindow,
    offscreen_HideWindow,
    offscreen_SetWindowTitle,
    offscreen_SetWindowSize,
    offscreen_SetWindowPosition,
    offscreen_MinimizeWindow,
    offscreen_MaximizeWindow,
    offscreen_RestoreWindow,
    offscreen_SetWindowFullscreen,
    offscreen_RaiseWindow,
    offscreen_SetWindowClearColor,
    offscreen_SetWindowRelativeMouseMode,
    offscreen_PumpEvents,
    offscreen_GetEventFD,
    offscreen_CreateWindowFramebuffer,
    offscreen_UpdateWindowFramebuffer,
    offscreen_DestroyWindowFramebuffer,
    NULL, /* GL_CreateContext: set by offscreen_Init -> SDLOP_Offscreen_GL_Init */
    NULL, /* GL_MakeCurrent */
    NULL, /* GL_SwapBuffers */
    NULL, /* GL_DeleteContext */
    NULL, /* GL_GetProcAddress */
    NULL, /* GL_SetSwapInterval */
    NULL, /* GL_GetSwapInterval */
    NULL, /* GL_GetAttribute */
    NULL, /* Vulkan_CreateSurface: generic VK_EXT_headless_surface offload in SDL_vulkan.c */
    NULL, /* Vulkan_GetInstanceExtensions */
    /* optional hooks */
    .Vulkan_GetPresentationSupport = NULL,
    .supports_popups = true,
    .SetWindowMinimumSize = offscreen_WindowNoop,
    .SetWindowMaximumSize = offscreen_WindowNoop,
    .SetWindowAspectRatio = offscreen_WindowNoop,
    .GetWindowBordersSize = offscreen_GetWindowBordersSize,
    .SetWindowOpacity = offscreen_SetWindowOpacity,
    .SetWindowParent = offscreen_SetWindowParent,
    .SetWindowModal = offscreen_WindowOkBool,
    .SetWindowBordered = offscreen_WindowNoopBool,
    .SetWindowResizable = offscreen_WindowNoopBool,
    .SetWindowAlwaysOnTop = offscreen_WindowNoopBool,
    .SetWindowIcon = offscreen_SetWindowIcon,
    .SetWindowMouseGrab = offscreen_WindowOkBool,
    .SetWindowKeyboardGrab = offscreen_WindowOkBool,
    .SetWindowMouseRect = offscreen_SetWindowMouseRect,
    .FlashWindow = offscreen_FlashWindow,
    .SetWindowFocusable = offscreen_WindowOkBool,
    .CreateCursor = offscreen_CreateCursor,
    .ShowCursor = offscreen_ShowCursor,
};
