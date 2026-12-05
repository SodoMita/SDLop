/*
  SDLop - offscreen video driver.

  SDL3's offscreen driver: a headless driver for offscreen rendering and
  testing. Windows are virtual, the software window surface is a plain RAM
  framebuffer, and (like SDL3) frames can be saved to BMP files with
  SDL_HINT_VIDEO_OFFSCREEN_SAVE_FRAMES ("SDL_windowX-Y.bmp", X = window ID,
  Y = frame number). Only software frames are saved, not accelerated
  OpenGL/Vulkan frames, exactly as the hint documents.

  Selected with SDL_VIDEODRIVER=offscreen (or SDL_HINT_VIDEO_DRIVER). It is
  deliberately not part of the automatic fallback order: the dummy driver
  remains the last-resort fallback, so headless auto-detection is unchanged.

  OpenGL/Vulkan work through the generic headless offload in SDL_gl.c /
  SDL_vulkan.c (EGL pbuffer / VK_EXT_headless_surface), the same path the
  dummy driver uses: the GL/Vulkan hooks below stay NULL and the offload
  layer reads back into the RAM framebuffer.

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/

#include "internal/sdlop_internal.h"

#include <errno.h>
#include <string.h>

/* Per-window state: the frame counter for SDL_VIDEO_OFFSCREEN_SAVE_FRAMES. */
typedef struct OffscreenWindowData
{
    int frame;
} OffscreenWindowData;

static OffscreenWindowData *offscreen_data(SDL_Window *window)
{
    return window ? (OffscreenWindowData *)window->driverdata : NULL;
}

static bool offscreen_Init(SDLop_VideoDevice *device)
{
    (void)device;
    SDLOP_AddDisplay("offscreen", 1024, 768, 60000, SDL_ORIENTATION_LANDSCAPE, NULL, sdlop.init_done);
    return true;
}

static void offscreen_Quit(SDLop_VideoDevice *device)
{
    (void)device;
    while (sdlop.num_displays > 0) {
        SDLOP_DelDisplay(sdlop.displays[sdlop.num_displays - 1].id, false);
    }
}

static bool offscreen_CreateWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    OffscreenWindowData *data = (OffscreenWindowData *)calloc(1, sizeof(*data));
    if (!data) {
        return SDL_OutOfMemory();
    }
    window->driverdata = data;
    return true;
}

static void offscreen_DestroyWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    free(window->driverdata);
    window->driverdata = NULL;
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
        window->surface->pixels = pixels;
        window->surface->w = window->w;
        window->surface->h = window->h;
        window->surface->pitch = window->w * 4;
    }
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

/* SDL_VIDEO_OFFSCREEN_SAVE_FRAMES: write the window surface as a 24-bit BMP
 * named "SDL_windowX-Y.bmp" (X = window ID, Y = frame number), as stock
 * SDL3's offscreen driver does. Image IO is not linked into SDLop, so the
 * encoder lives here (same approach as the fbdev frame dump). A failed save
 * is logged but never fails the present. */
static void offscreen_save_frame(SDL_Window *window, int frame)
{
    SDL_Surface *surface = window->surface;
    if (!surface || !surface->pixels || surface->w <= 0 || surface->h <= 0) {
        return;
    }

    char path[64];
    snprintf(path, sizeof(path), "SDL_window%u-%d.bmp", (unsigned)window->id, frame);

    const int w = surface->w;
    const int h = surface->h;
    const int row_bytes = ((w * 3 + 3) & ~3); /* BMP rows are 4-byte aligned */
    const Uint32 image_size = (Uint32)row_bytes * (Uint32)h;
    const Uint32 file_size = 54u + image_size;

    FILE *f = fopen(path, "wb");
    if (!f) {
        SDL_LogError(SDL_LOG_CATEGORY_VIDEO, "offscreen: cannot save frame to %s: %s", path, strerror(errno));
        return;
    }

    /* BITMAPFILEHEADER (14 bytes) + BITMAPINFOHEADER (40 bytes), little-endian */
    Uint8 header[54];
    memset(header, 0, sizeof(header));
    header[0] = 'B';
    header[1] = 'M';
    header[2] = (Uint8)(file_size & 0xFF);
    header[3] = (Uint8)((file_size >> 8) & 0xFF);
    header[4] = (Uint8)((file_size >> 16) & 0xFF);
    header[5] = (Uint8)((file_size >> 24) & 0xFF);
    header[10] = 54; /* pixel data offset */
    header[14] = 40; /* BITMAPINFOHEADER size */
    header[18] = (Uint8)(w & 0xFF);
    header[19] = (Uint8)((w >> 8) & 0xFF);
    header[20] = (Uint8)((w >> 16) & 0xFF);
    header[21] = (Uint8)((w >> 24) & 0xFF);
    header[22] = (Uint8)(h & 0xFF);
    header[23] = (Uint8)((h >> 8) & 0xFF);
    header[24] = (Uint8)((h >> 16) & 0xFF);
    header[25] = (Uint8)((h >> 24) & 0xFF);
    header[26] = 1;  /* planes */
    header[28] = 24; /* bits per pixel */
    header[34] = (Uint8)(image_size & 0xFF);
    header[35] = (Uint8)((image_size >> 8) & 0xFF);
    header[36] = (Uint8)((image_size >> 16) & 0xFF);
    header[37] = (Uint8)((image_size >> 24) & 0xFF);

    bool ok = fwrite(header, 1, sizeof(header), f) == sizeof(header);

    const bool direct32 = (surface->format == SDL_PIXELFORMAT_XRGB8888 ||
                           surface->format == SDL_PIXELFORMAT_ARGB8888);
    Uint8 *row = (Uint8 *)calloc((size_t)row_bytes, 1);
    if (!row) {
        ok = false;
    }
    for (int y = h - 1; ok && y >= 0; y--) { /* BMP rows are bottom-up */
        memset(row, 0, (size_t)row_bytes);
        for (int x = 0; x < w; x++) {
            Uint8 r, g, b;
            if (direct32) {
                Uint32 v = ((const Uint32 *)((const Uint8 *)surface->pixels +
                                             (size_t)y * (size_t)surface->pitch))[x];
                r = (Uint8)((v >> 16) & 0xFF);
                g = (Uint8)((v >> 8) & 0xFF);
                b = (Uint8)(v & 0xFF);
            } else {
                Uint8 a;
                if (!SDL_ReadSurfacePixel(surface, x, y, &r, &g, &b, &a)) {
                    ok = false;
                    break;
                }
            }
            row[(size_t)x * 3 + 0] = b;
            row[(size_t)x * 3 + 1] = g;
            row[(size_t)x * 3 + 2] = r;
        }
        if (ok && fwrite(row, 1, (size_t)row_bytes, f) != (size_t)row_bytes) {
            ok = false;
        }
    }
    free(row);
    fclose(f);
    if (!ok) {
        SDL_LogError(SDL_LOG_CATEGORY_VIDEO, "offscreen: failed to save frame to %s", path);
        remove(path);
    }
}

static bool offscreen_UpdateWindowFramebuffer(SDLop_VideoDevice *device, SDL_Window *window, const SDL_Rect *rects, int numrects)
{
    (void)device;
    (void)rects;
    (void)numrects;
    if (SDL_GetHintBoolean(SDL_HINT_VIDEO_OFFSCREEN_SAVE_FRAMES, false)) {
        OffscreenWindowData *data = offscreen_data(window);
        if (!data) {
            /* CreateWindow normally allocated this; allocate lazily so a
             * window that somehow missed it still counts frames. */
            data = (OffscreenWindowData *)calloc(1, sizeof(*data));
            if (data) {
                window->driverdata = data;
            }
        }
        if (data) {
            offscreen_save_frame(window, data->frame);
            data->frame++;
        }
    }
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
    NULL, /* GL_CreateContext: generic GL offload in SDL_gl.c when hardware GPU available */
    NULL, /* GL_MakeCurrent */
    NULL, /* GL_SwapBuffers */
    NULL, /* GL_DeleteContext */
    NULL, /* GL_GetProcAddress */
    NULL, /* GL_SetSwapInterval */
    NULL, /* GL_GetSwapInterval */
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
