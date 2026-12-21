/*
  SDLop - Windows software framebuffer, split from sdlop_windows.c (SDL3 layout).

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/

#include "internal/sdlop_internal.h"
#include "internal/sdlop_win32_keymap.h"

#ifdef _WIN32

#include "sdlop_windows.h"

#include <windowsx.h>
#include <imm.h>
#include <shellapi.h>

/* ------------------------------------------------------------------ */
/* Software framebuffer                                                */
/* ------------------------------------------------------------------ */

/* a w x h top-down XRGB DIB section selected into a memory DC; on failure
 * data is unchanged */
static bool create_dib(SDLop_Win32WindowData *data, int w, int h)
{
    BITMAPINFO bmi;
    SDL_zero(bmi);
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = w;
    bmi.bmiHeader.biHeight = -h; /* top-down, like SDL surfaces */
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void *pixels = NULL;
    HDC screen = GetDC(data->hwnd);
    HDC dc = CreateCompatibleDC(screen);
    HBITMAP bitmap = CreateDIBSection(screen, &bmi, DIB_RGB_COLORS, &pixels, NULL, 0);
    ReleaseDC(data->hwnd, screen);
    if (!dc || !bitmap || !pixels) {
        if (bitmap) {
            DeleteObject(bitmap);
        }
        if (dc) {
            DeleteDC(dc);
        }
        return SDL_SetError("Couldn't create DIB section");
    }
    SelectObject(dc, bitmap);
    data->dc = dc;
    data->bitmap = bitmap;
    data->pixels = pixels;
    return true;
}

 bool win32_CreateWindowFramebuffer(SDLop_VideoDevice *device, SDL_Window *window, SDL_Surface **surface)
{
    (void)device;
    SDLop_Win32WindowData *data = (SDLop_Win32WindowData *)window->driverdata;
    if (!data || !data->hwnd) {
        return SDL_SetError("Window has no HWND");
    }
    SDLOP_MUTEX_LOCK(&data->surfacelock);
    destroy_dib(data);
    if (!create_dib(data, window->w, window->h)) {
        SDLOP_MUTEX_UNLOCK(&data->surfacelock);
        return false;
    }

    SDL_Surface *s = SDL_CreateSurfaceFrom(window->w, window->h, SDL_PIXELFORMAT_XRGB8888,
                                           data->pixels, window->w * 4);
    if (!s) {
        destroy_dib(data);
        SDLOP_MUTEX_UNLOCK(&data->surfacelock);
        return false;
    }
    data->surface = s;
    data->surface_dirty = true;
    SDLOP_MUTEX_UNLOCK(&data->surfacelock);
    *surface = s;
    return true;
}

 bool win32_UpdateWindowFramebuffer(SDLop_VideoDevice *device, SDL_Window *window, const SDL_Rect *rects, int numrects)
{
    (void)device;
    SDLop_Win32WindowData *data = (SDLop_Win32WindowData *)window->driverdata;
    if (!data || !data->hwnd || !data->dc || !data->surface) {
        return true;
    }
    SDLOP_MUTEX_LOCK(&data->surfacelock);
    /* drawn before a resize reached the surface: shown at the size it was
     * drawn at; the core resizes the surface right after
     * (win32_ResizeWindowFramebuffer) */
    HDC hdc = GetDC(data->hwnd);
    if (hdc) {
        if (numrects > 0 && rects) {
            for (int i = 0; i < numrects; i++) {
                const RECT rc = { rects[i].x, rects[i].y, rects[i].x + rects[i].w, rects[i].y + rects[i].h };
                BitBlt(hdc, rc.left, rc.top, rects[i].w, rects[i].h, data->dc, rc.left, rc.top, SRCCOPY);
            }
        } else {
            BitBlt(hdc, 0, 0, data->surface->w, data->surface->h, data->dc, 0, 0, SRCCOPY);
        }
        ReleaseDC(data->hwnd, hdc);
    }
    data->surface_dirty = false;
    SDLOP_MUTEX_UNLOCK(&data->surfacelock);
    return true;
}

/* the window surface follows the client size, in place: a new DIB behind
 * the same SDL_Surface (SDLop keeps the pointer valid across resizes) */
 bool win32_ResizeWindowFramebuffer(SDLop_VideoDevice *device, SDL_Window *window, SDL_Surface *surface)
{
    (void)device;
    SDLop_Win32WindowData *data = (SDLop_Win32WindowData *)window->driverdata;
    if (!data || !data->hwnd || data->surface != surface || window->w <= 0 || window->h <= 0) {
        return true;
    }
    SDLOP_MUTEX_LOCK(&data->surfacelock);
    if (surface->w == window->w && surface->h == window->h) {
        SDLOP_MUTEX_UNLOCK(&data->surfacelock);
        return true;
    }
    HDC old_dc = data->dc;
    HBITMAP old_bitmap = data->bitmap;
    if (!create_dib(data, window->w, window->h)) {
        SDLOP_MUTEX_UNLOCK(&data->surfacelock);
        return false;
    }
    if (old_dc) {
        DeleteDC(old_dc); /* first: a bitmap selected into a DC can't be deleted */
    }
    if (old_bitmap) {
        DeleteObject(old_bitmap);
    }
    /* new contents start at the clear colour, as on X11 / Wayland */
    const Uint32 clear = ((Uint32)window->clear_r << 16) | ((Uint32)window->clear_g << 8) | window->clear_b;
    Uint32 *px = (Uint32 *)data->pixels;
    for (size_t i = 0, n = (size_t)window->w * (size_t)window->h; i < n; i++) {
        px[i] = clear;
    }
    SDLOP_SetSurfacePixels(surface, data->pixels, window->w, window->h, window->w * 4);
    data->surface_dirty = true;
    SDLOP_MUTEX_UNLOCK(&data->surfacelock);
    return true;
}

 void win32_DestroyWindowFramebuffer(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    SDLop_Win32WindowData *data = (SDLop_Win32WindowData *)window->driverdata;
    if (data) {
        SDLOP_MUTEX_LOCK(&data->surfacelock);
        destroy_dib(data);
        SDLOP_MUTEX_UNLOCK(&data->surfacelock);
    }
}


#endif /* _WIN32 */
