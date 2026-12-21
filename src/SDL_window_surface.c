/* SDLop - window software surfaces (SDL_video.h). Split from
   SDL_surface.c; dispatched to the video driver. */
#include "internal/sdlop_internal.h"
#include "internal/sdlop_pixels.h"
#include "internal/sdlop_surface.h"

#include <stdint.h>

#define CHECK_PARAM(invalid) if (invalid)

/* pixel packing helpers from SDL3's SDL_blit.h */
#define ARGB8888_FROM_RGBA(Pixel, r, g, b, a) { Pixel = (a << 24) | (r << 16) | (g << 8) | b; }
#define RGBA8888_FROM_RGBA(Pixel, r, g, b, a) { Pixel = (r << 24) | (g << 16) | (b << 8) | a; }
#define RGBA_FROM_RGBA8888(Pixel, r, g, b, a) { r = (Pixel >> 24); g = ((Pixel >> 16) & 0xFF); b = ((Pixel >> 8) & 0xFF); a = (Pixel & 0xFF); }
#define RGBA_FROM_ARGB8888(Pixel, r, g, b, a) { r = ((Pixel >> 16) & 0xFF); g = ((Pixel >> 8) & 0xFF); b = (Pixel & 0xFF); a = (Pixel >> 24); }
#undef SDL_assert
#define SDL_assert(x) ((void)0)

/* ------------------------------------------------------------------ */
/* Window surface plumbing (dispatched to the video driver)            */
/* ------------------------------------------------------------------ */

void SDLOP_SetSurfacePixels(SDL_Surface *surface, void *pixels, int w, int h, int pitch)
{
    if (!surface) {
        return;
    }
    surface->pixels = pixels;
    surface->w = w;
    surface->h = h;
    surface->pitch = pitch;
    SDL_SetSurfaceClipRect(surface, NULL); /* the old clip may exceed the new size */
}

/*
  Window surfaces and resizes (SDLop): unlike stock SDL3, which invalidates
  the window surface on every pixel-size change and fails
  SDL_UpdateWindowSurface until SDL_GetWindowSurface is called again, a
  window surface here stays valid - the same SDL_Surface pointer, resized
  in place. Drivers do no reallocation while handling resize events; the
  surface is brought to the current size once, lazily:
    - SDL_GetWindowSurface resizes a stale surface before returning it
    - SDL_UpdateWindowSurface(Rects) presents what the application drew at
      the old size, then resizes, so the next frame is drawn at the new
      size; a whole interactive resize therefore reallocates at most once
      per presented frame. The new contents start at the clear colour.
*/
static bool window_surface_sync_size(SDL_Window *window)
{
    if (window->surface && sdlop.video && sdlop.video->ResizeWindowFramebuffer) {
        return sdlop.video->ResizeWindowFramebuffer(sdlop.video, window, window->surface);
    }
    return true;
}

SDL_Surface *SDL_GetWindowSurface(SDL_Window *window)
{
    if (!window) {
        SDL_SetError("Invalid window");
        return NULL;
    }
    if (window->surface) {
        if (!window_surface_sync_size(window)) {
            return NULL; /* driver sets error; the old surface stays usable */
        }
        return window->surface;
    }
    if (!sdlop.video || !sdlop.video->CreateWindowFramebuffer) {
        SDL_SetError("Video driver does not support window surfaces");
        return NULL;
    }
    SDL_Surface *surface = NULL;
    if (!sdlop.video->CreateWindowFramebuffer(sdlop.video, window, &surface) || !surface) {
        return NULL; /* driver sets error */
    }
    window->surface = surface;
    return surface;
}

bool SDL_UpdateWindowSurfaceRects(SDL_Window *window, const SDL_Rect *rects, int numrects)
{
    if (!window || !window->surface) {
        return SDL_SetError("No window surface to update");
    }
    if (!sdlop.video || !sdlop.video->UpdateWindowFramebuffer) {
        return SDL_SetError("Video driver does not support window surfaces");
    }
    if (!sdlop.video->UpdateWindowFramebuffer(sdlop.video, window, rects, numrects)) {
        return false;
    }
    if (!window_surface_sync_size(window)) {
        return false;
    }
    return true;
}

bool SDL_UpdateWindowSurface(SDL_Window *window)
{
    return SDL_UpdateWindowSurfaceRects(window, NULL, 0);
}

bool SDL_WindowHasSurface(SDL_Window *window)
{
    return window && window->surface != NULL;
}

bool SDL_DestroyWindowSurface(SDL_Window *window)
{
    if (!window) {
        return SDL_SetError("Invalid window");
    }
    if (!window->surface) {
        return true;
    }
    if (sdlop.video && sdlop.video->DestroyWindowFramebuffer) {
        sdlop.video->DestroyWindowFramebuffer(sdlop.video, window);
    }
    window->surface = NULL; /* driver owns/frees the surface memory */
    return true;
}
