/*
  SDLop - KolibriOS video driver.

  One skinned window per process (the KolibriOS window system's model),
  presented through the software window framebuffer: SDL_PIXELFORMAT_BGR888
  matches the SysFn7 blit's 24-bit BGR layout, so UpdateWindowFramebuffer
  hands the surface pixels straight to the kernel. Input arrives from
  sdlop_kolibri_events.c via the same event pump.

  Syscall semantics follow the KolibriOS SDL2 port (GSoC 2024,
  sdl-2.30.3-kolibri) - see src/internal/sdlop_kolibri_syscalls.h.

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/

#include "internal/sdlop_internal.h"
#include "internal/sdlop_kolibri_syscalls.h"

#ifdef SDLOP_KOS

typedef struct SDLOP_KOS_WindowData
{
    Uint32 style; /* skinned (0x34) or plain (0x01, fullscreen) */
    /* restore target for leaving fullscreen */
    int restore_x, restore_y, restore_w, restore_h;
} SDLOP_KOS_WindowData;

static SDL_Window *kos_window; /* KolibriOS: one window per process */

/* ------------------------------------------------------------------ */
/* display                                                             */
/* ------------------------------------------------------------------ */

static bool kolibri_Init(SDLop_VideoDevice *device)
{
    (void)device;
    const SDLOP_KOS_Size screen = SDLOP_KOS_ScreenSize();
    SDLOP_AddDisplay("kolibri", screen.w, screen.h, 60000, SDL_ORIENTATION_LANDSCAPE, NULL, sdlop.init_done);
    return true;
}

static void kolibri_Quit(SDLop_VideoDevice *device)
{
    (void)device;
    while (sdlop.num_displays > 0) {
        SDLOP_DelDisplay(sdlop.displays[sdlop.num_displays - 1].id, false);
    }
    kos_window = NULL;
}

/* ------------------------------------------------------------------ */
/* windows                                                             */
/* ------------------------------------------------------------------ */

static bool kolibri_CreateWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    if (kos_window) {
        return SDL_SetError("KolibriOS supports one window per process");
    }
    SDLOP_KOS_WindowData *wdata = (SDLOP_KOS_WindowData *)SDL_calloc(1, sizeof(*wdata));
    if (!wdata) {
        return SDL_OutOfMemory();
    }
    window->driverdata = wdata;
    kos_window = window;

    const SDLOP_KOS_Size screen = SDLOP_KOS_ScreenSize();
    int x = window->x == SDL_WINDOWPOS_UNDEFINED ? (screen.w > window->w ? (screen.w - window->w) / 2 : 0) : window->x;
    int y = window->y == SDL_WINDOWPOS_UNDEFINED ? (screen.h > window->h ? (screen.h - window->h) / 2 : 0) : window->y;
    int w = window->w > 0 ? window->w : 640;
    int h = window->h > 0 ? window->h : 480;
    if (x + w > screen.w) {
        x = 0;
    }
    if (y + h > screen.h) {
        y = 0;
    }
    wdata->restore_x = x;
    wdata->restore_y = y;
    wdata->restore_w = w;
    wdata->restore_h = h;

    SDLOP_KOS_SetEventMask(SDLOP_KOS_EVENT_MASK);
    SDLOP_KOS_SetKeyScancodeMode(1);
    wdata->style = SDLOP_KOS_WINDOW_STYLE;
    SDLOP_KOS_CreateWindowEx(x, y,
                             SDLOP_KOS_OuterW(w, wdata->style),
                             SDLOP_KOS_OuterH(h, wdata->style),
                             wdata->style, window->title ? window->title : "SDL");
    SDLOP_KOS_SetPumpWindow(window);

    /* the one window has keyboard and mouse focus by construction */
    sdlop.keyboard_focus = window;
    sdlop.mouse_focus = window;
    window->flags |= SDL_WINDOW_INPUT_FOCUS | SDL_WINDOW_MOUSE_FOCUS;
    return true;
}

static void kolibri_DestroyWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    SDLOP_KOS_SetPumpWindow(NULL);
    if (window->driverdata) {
        SDL_free(window->driverdata);
        window->driverdata = NULL;
    }
    if (kos_window == window) {
        kos_window = NULL;
    }
}

static void kolibri_ShowWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    sdlop.keyboard_focus = window;
    sdlop.mouse_focus = window;
    window->flags |= SDL_WINDOW_INPUT_FOCUS | SDL_WINDOW_MOUSE_FOCUS;
}

static void kolibri_HideWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    /* KolibriOS windows are always visible; dropping focus is the part the
     * core models */
    window->flags &= ~(SDL_WINDOW_INPUT_FOCUS | SDL_WINDOW_MOUSE_FOCUS);
    if (sdlop.keyboard_focus == window) {
        sdlop.keyboard_focus = NULL;
    }
    if (sdlop.mouse_focus == window) {
        sdlop.mouse_focus = NULL;
    }
}

static bool kolibri_SetWindowTitle(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    /* SysFn71.1 (kernel >= r7000-ish); on older kernels the caption only
     * changes through SysFn0 - the next fullscreen/size change reapplies it */
    SDLOP_KOS_SetWindowTitle(window->title ? window->title : "");
    return true;
}

/* resize + re-present so the framebuffer follows the new size */
static bool kolibri_ApplyWindowSize(SDL_Window *window)
{
    SDLOP_KOS_WindowData *wdata = (SDLOP_KOS_WindowData *)window->driverdata;
    const SDLOP_KOS_Size screen = SDLOP_KOS_ScreenSize();
    int w = window->w > 0 ? window->w : 1;
    int h = window->h > 0 ? window->h : 1;
    if (w > screen.w) {
        w = screen.w;
    }
    if (h > screen.h) {
        h = screen.h;
    }
    int x = window->x;
    int y = window->y;
    if (x == SDL_WINDOWPOS_UNDEFINED || x + w > screen.w) {
        x = 0;
    }
    if (y == SDL_WINDOWPOS_UNDEFINED || y + h > screen.h) {
        y = 0;
    }
    const Uint32 style = wdata ? wdata->style : SDLOP_KOS_WINDOW_STYLE;
    if (wdata && (window->flags & SDL_WINDOW_FULLSCREEN) == 0) {
        wdata->restore_x = x;
        wdata->restore_y = y;
        wdata->restore_w = w;
        wdata->restore_h = h;
    }
    /* SysFn67 takes the outer rectangle, like SysFn0 */
    SDLOP_KOS_ChangeWindow(x, y, SDLOP_KOS_OuterW(w, style), SDLOP_KOS_OuterH(h, style));
    if (window->surface) {
        /* keep an existing software surface in sync (SDL3 semantics) */
        void *pixels = SDL_realloc(window->surface->pixels, (size_t)window->surface->pitch * (size_t)window->h);
        if (!pixels) {
            return SDL_OutOfMemory();
        }
        window->surface->pixels = pixels;
        window->surface->h = window->h;
    }
    SDLOP_SendWindowEvent(window, SDL_EVENT_WINDOW_RESIZED, window->w, window->h);
    SDLOP_SendWindowEvent(window, SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED, window->w, window->h);
    return true;
}

static bool kolibri_SetWindowSize(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    return kolibri_ApplyWindowSize(window);
}

static bool kolibri_SetWindowPosition(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    SDLOP_KOS_WindowData *wdata = (SDLOP_KOS_WindowData *)window->driverdata;
    if (wdata && (window->flags & SDL_WINDOW_FULLSCREEN) == 0) {
        wdata->restore_x = window->x;
        wdata->restore_y = window->y;
    }
    const Uint32 style = wdata ? wdata->style : SDLOP_KOS_WINDOW_STYLE;
    SDLOP_KOS_ChangeWindow(window->x, window->y,
                           SDLOP_KOS_OuterW(window->w, style),
                           SDLOP_KOS_OuterH(window->h, style));
    SDLOP_SendWindowEvent(window, SDL_EVENT_WINDOW_MOVED, window->x, window->y);
    return true;
}

static void kolibri_MinimizeWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    /* SysFn18.10 minimizes the thread's window; esi = -1 selects this thread */
    SDLOP_KOS_Syscall(18, 10, 0, 0, 0xFFFFFFFFu, 0);
    window->flags |= SDL_WINDOW_MINIMIZED;
    SDLOP_SendWindowEvent(window, SDL_EVENT_WINDOW_MINIMIZED, 0, 0);
}

static void kolibri_MaximizeWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    const SDLOP_KOS_Size screen = SDLOP_KOS_ScreenSize();
    SDLOP_KOS_ChangeWindow(0, 0, screen.w + 1, screen.h + 1);
    window->flags |= SDL_WINDOW_MAXIMIZED;
    SDLOP_SendWindowEvent(window, SDL_EVENT_WINDOW_MAXIMIZED, 0, 0);
}

static void kolibri_RestoreWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    SDLOP_KOS_WindowData *wdata = (SDLOP_KOS_WindowData *)window->driverdata;
    if (wdata) {
        SDLOP_KOS_ChangeWindow(wdata->restore_x, wdata->restore_y,
                               SDLOP_KOS_OuterW(wdata->restore_w, wdata->style),
                               SDLOP_KOS_OuterH(wdata->restore_h, wdata->style));
    }
    window->flags &= ~(SDL_WINDOW_MINIMIZED | SDL_WINDOW_MAXIMIZED);
    SDLOP_SendWindowEvent(window, SDL_EVENT_WINDOW_RESTORED, 0, 0);
}

static bool kolibri_SetWindowFullscreen(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    SDLOP_KOS_WindowData *wdata = (SDLOP_KOS_WindowData *)window->driverdata;
    if (!wdata) {
        return SDL_SetError("Window has no KolibriOS data");
    }
    if (window->flags & SDL_WINDOW_FULLSCREEN) {
        window->flags &= ~SDL_WINDOW_FULLSCREEN;
        wdata->style = SDLOP_KOS_WINDOW_STYLE;
        SDLOP_KOS_ChangeWindow(wdata->restore_x, wdata->restore_y,
                               SDLOP_KOS_OuterW(wdata->restore_w, wdata->style),
                               SDLOP_KOS_OuterH(wdata->restore_h, wdata->style));
        SDLOP_SendWindowEvent(window, SDL_EVENT_WINDOW_LEAVE_FULLSCREEN, 0, 0);
    } else {
        const SDLOP_KOS_Size screen = SDLOP_KOS_ScreenSize();
        wdata->restore_x = window->x;
        wdata->restore_y = window->y;
        wdata->restore_w = window->w;
        wdata->restore_h = window->h;
        window->flags |= SDL_WINDOW_FULLSCREEN;
        /* plain style: no caption, no borders (like the SDL2 port) */
        wdata->style = SDLOP_KOS_WINDOW_STYLE_FS;
        /* the +1 quirk comes from the SDL2 port (SysFn67 clamps at the
         * screen edge otherwise) */
        SDLOP_KOS_ChangeWindow(0, 0, screen.w + 1, screen.h + 1);
        SDLOP_SendWindowEvent(window, SDL_EVENT_WINDOW_ENTER_FULLSCREEN, 0, 0);
    }
    return true;
}

static void kolibri_RaiseWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    /* no dedicated raise syscall; focus follows the pointer on KolibriOS */
    (void)window;
}

static bool kolibri_SetWindowRelativeMouseMode(SDLop_VideoDevice *device, SDL_Window *window, bool enabled)
{
    (void)device;
    (void)window;
    (void)enabled;
    return SDL_Unsupported(); /* no pointer-confinement syscall wired up yet */
}

static void kolibri_SetWindowClearColor(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    (void)window;
}

/* ------------------------------------------------------------------ */
/* framebuffer                                                         */
/* ------------------------------------------------------------------ */

static bool kolibri_CreateWindowFramebuffer(SDLop_VideoDevice *device, SDL_Window *window, SDL_Surface **surface)
{
    (void)device;
    /* SysFn7 blits 24-bit BGR rows - SDL_PIXELFORMAT_BGR24 is that layout,
     * so UpdateWindowFramebuffer hands the pixels to the kernel as-is */
    SDL_Surface *s = SDL_CreateSurface(window->w, window->h, SDL_PIXELFORMAT_BGR24);
    if (!s) {
        return false;
    }
    *surface = s;
    return true;
}

static bool kolibri_UpdateWindowFramebuffer(SDLop_VideoDevice *device, SDL_Window *window, const SDL_Rect *rects, int numrects)
{
    (void)device;
    (void)rects;
    (void)numrects;
    if (!window->surface) {
        return SDL_SetError("No window surface");
    }
    /* full-window blit; SysFn7 works outside the redraw cycle, the same way
     * the SDL2 port presents. Dirty-rect clipping is a future refinement. */
    SDLOP_KOS_DrawBitmap(window->surface->pixels, window->surface->w,
                         window->surface->h, 0, 0);
    return true;
}

static void kolibri_DestroyWindowFramebuffer(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    if (window->surface) {
        SDL_DestroySurface(window->surface);
        window->surface = NULL;
    }
}

/* The kernel invalidates the window whenever it moves, is covered, or the
 * skin changes, and withholds further events until the app answers the
 * redraw event with SysFn12.1 + SysFn0 + SysFn12.2 - exactly the SDL2 port's
 * KOLIBRI_RepaintWnd(). The pump calls this on event bit 0x01. */
void SDLOP_KOLIBRI_RepaintWindow(void)
{
    SDL_Window *window = kos_window;
    if (!window) {
        return;
    }
    const SDLOP_KOS_WindowData *wdata = (const SDLOP_KOS_WindowData *)window->driverdata;
    const Uint32 style = wdata ? wdata->style : SDLOP_KOS_WINDOW_STYLE;
    const SDLOP_KOS_Size screen = SDLOP_KOS_ScreenSize();
    int x = window->x;
    int y = window->y;
    int w = window->w > 0 ? window->w : 1;
    int h = window->h > 0 ? window->h : 1;
    if (window->flags & SDL_WINDOW_FULLSCREEN) {
        x = 0;
        y = 0;
        w = screen.w;
        h = screen.h;
    }
    SDLOP_KOS_StartDraw();
    SDLOP_KOS_CreateWindowEx(x, y, SDLOP_KOS_OuterW(w, style),
                             SDLOP_KOS_OuterH(h, style), style,
                             window->title ? window->title : "");
    if (window->surface) {
        SDLOP_KOS_DrawBitmap(window->surface->pixels, window->surface->w,
                             window->surface->h, 0, 0);
    }
    SDLOP_KOS_EndDraw();
}

/* ------------------------------------------------------------------ */
/* clipboard (SysFn54/55)                                              */
/* ------------------------------------------------------------------ */

static bool kolibri_SetClipboardData(SDLop_VideoDevice *device)
{
    (void)device;
    size_t size = 0;
    void *internal = SDLOP_GetInternalClipboardData("text/plain;charset=utf-8", &size);
    if (!internal || size == 0) {
        return false;
    }
    Uint8 *slot = (Uint8 *)SDL_malloc(SDLOP_KOS_CLIP_HEADER + size);
    if (!slot) {
        SDL_free(internal);
        return false;
    }
    SDL_memset(slot, 0, SDLOP_KOS_CLIP_HEADER);
    SDL_memcpy(slot + SDLOP_KOS_CLIP_HEADER, internal, size);
    slot[4] = SDLOP_KOS_CLIP_TEXT; /* format: text */
    slot[8] = (Uint8)(size & 0xFF);
    slot[9] = (Uint8)((size >> 8) & 0xFF);
    slot[10] = (Uint8)((size >> 16) & 0xFF);
    slot[11] = (Uint8)((size >> 24) & 0xFF);
    const bool ok = SDLOP_KOS_ClipWrite(SDLOP_KOS_CLIP_HEADER + (Uint32)size, slot);
    SDL_free(slot);
    SDL_free(internal);
    return ok;
}

static void *kolibri_GetClipboardData(SDLop_VideoDevice *device, const char *mime_type, size_t *size)
{
    (void)device;
    if (SDL_strcmp(mime_type, "text/plain;charset=utf-8") != 0) {
        return NULL;
    }
    const Uint32 count = SDLOP_KOS_ClipCount();
    if (count == 0) {
        return NULL;
    }
    const Uint32 n = count - 1; /* the most recent slot */
    const Uint32 total = SDLOP_KOS_ClipSlotSize(n);
    if (total <= SDLOP_KOS_CLIP_HEADER) {
        return NULL;
    }
    Uint8 *slot = (Uint8 *)SDL_malloc(total);
    if (!slot) {
        return NULL;
    }
    if (!SDLOP_KOS_ClipRead(n, slot)) {
        SDL_free(slot);
        return NULL;
    }
    if (slot[4] != SDLOP_KOS_CLIP_TEXT) { /* not text */
        SDL_free(slot);
        return NULL;
    }
    Uint32 len = ((Uint32)slot[8] | ((Uint32)slot[9] << 8) |
                  ((Uint32)slot[10] << 16) | ((Uint32)slot[11] << 24));
    if (len > total - SDLOP_KOS_CLIP_HEADER) {
        len = total - SDLOP_KOS_CLIP_HEADER;
    }
    /* malloc'd, NUL-padded copy - the contract SDLOP_GetInternalClipboardData
     * documents for driver clipboard hooks */
    Uint8 *out = (Uint8 *)SDL_malloc(len + 1);
    if (!out) {
        SDL_free(slot);
        return NULL;
    }
    SDL_memcpy(out, slot + SDLOP_KOS_CLIP_HEADER, len);
    out[len] = '\0';
    SDL_free(slot);
    if (size) {
        *size = len;
    }
    return out;
}

static bool kolibri_HasClipboardData(SDLop_VideoDevice *device, const char *mime_type)
{
    (void)device;
    void *data = kolibri_GetClipboardData(NULL, mime_type, NULL);
    if (data) {
        SDL_free(data);
        return true;
    }
    return false;
}

static const char *const kolibri_text_mimes[] = {
    "text/plain;charset=utf-8",
    NULL
};

static const char *const *kolibri_GetTextMimeTypes(SDLop_VideoDevice *device, size_t *num_mime_types)
{
    (void)device;
    if (num_mime_types) {
        *num_mime_types = 1;
    }
    return kolibri_text_mimes;
}

/* ------------------------------------------------------------------ */
/* event pump (implemented in sdlop_kolibri_events.c)                  */
/* ------------------------------------------------------------------ */

void SDLOP_KOLIBRI_PumpEvents(int timeout_ms);

static void kolibri_PumpEvents(SDLop_VideoDevice *device, int timeout_ms)
{
    (void)device;
    SDLOP_KOLIBRI_PumpEvents(timeout_ms);
}

static int kolibri_GetEventFD(SDLop_VideoDevice *device)
{
    (void)device;
    return -1;
}

/* ------------------------------------------------------------------ */
/* device                                                              */
/* ------------------------------------------------------------------ */

static bool kolibri_WindowOkBool(SDLop_VideoDevice *device, SDL_Window *window, bool on)
{
    (void)device;
    (void)window;
    (void)on;
    return true;
}

static void kolibri_WindowNoop(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    (void)window;
}

static void kolibri_WindowNoopBool(SDLop_VideoDevice *device, SDL_Window *window, bool on)
{
    (void)device;
    (void)window;
    (void)on;
}

SDLop_VideoDevice SDLop_kolibri_device = {
    "kolibri",
    kolibri_Init,
    kolibri_Quit,
    kolibri_CreateWindow,
    kolibri_DestroyWindow,
    kolibri_ShowWindow,
    kolibri_HideWindow,
    kolibri_SetWindowTitle,
    kolibri_SetWindowSize,
    kolibri_SetWindowPosition,
    kolibri_MinimizeWindow,
    kolibri_MaximizeWindow,
    kolibri_RestoreWindow,
    kolibri_SetWindowFullscreen,
    kolibri_RaiseWindow,
    kolibri_SetWindowClearColor,
    kolibri_SetWindowRelativeMouseMode,
    kolibri_PumpEvents,
    kolibri_GetEventFD,
    kolibri_CreateWindowFramebuffer,
    kolibri_UpdateWindowFramebuffer,
    kolibri_DestroyWindowFramebuffer,
    NULL, /* GL_CreateContext: no GL driver on KolibriOS */
    NULL, /* GL_MakeCurrent */
    NULL, /* GL_SwapBuffers */
    NULL, /* GL_DeleteContext */
    NULL, /* GL_GetProcAddress */
    NULL, /* GL_SetSwapInterval */
    NULL, /* GL_GetSwapInterval */
    NULL, /* GL_GetAttribute */
    NULL, /* Vulkan_CreateSurface: no Vulkan loader on KolibriOS */
    NULL, /* Vulkan_GetInstanceExtensions */
    /* optional hooks */
    .Vulkan_GetPresentationSupport = NULL,
    .supports_popups = false, /* one window per process */
    .SetWindowMinimumSize = kolibri_WindowNoop,
    .SetWindowMaximumSize = kolibri_WindowNoop,
    .SetWindowAspectRatio = kolibri_WindowNoop,
    .SetWindowOpacity = NULL,
    .SetWindowParent = NULL,
    .SetWindowModal = kolibri_WindowOkBool,
    .SetWindowBordered = kolibri_WindowNoopBool,
    .SetWindowResizable = kolibri_WindowNoopBool,
    .SetWindowAlwaysOnTop = kolibri_WindowNoopBool,
    .SetWindowIcon = NULL,
    .SetWindowMouseGrab = kolibri_WindowOkBool,
    .SetWindowKeyboardGrab = kolibri_WindowOkBool,
    .FlashWindow = NULL,
    .SetWindowFocusable = kolibri_WindowOkBool,
    .CreateCursor = NULL,  /* the system arrow cursor only */
    .ShowCursor = NULL,
    .SetClipboardData = kolibri_SetClipboardData,
    .GetClipboardData = kolibri_GetClipboardData,
    .HasClipboardData = kolibri_HasClipboardData,
    .GetTextMimeTypes = kolibri_GetTextMimeTypes,
};

#endif /* SDLOP_KOS */
