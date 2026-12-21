/*
  SDLop - surface fills (SDL_fillSurfaceRect*), SDL3 src/video/SDL_fillrect.c counterpart.

  Split from SDL_surface.c (SDL3 layout: one topic per file).

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/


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
/* Fills (SDL3 src/video/SDL_fillrect.c, portable C paths)             */
/* ------------------------------------------------------------------ */

static void SDL_FillSurfaceRect1(Uint8 *pixels, int pitch, Uint32 color, int w, int h)
{
    while (h--) {
        SDL_memset(pixels, (int)(color & 0xFF), (size_t)w);
        pixels += pitch;
    }
}

static void SDL_FillSurfaceRect2(Uint8 *pixels, int pitch, Uint32 color, int w, int h)
{
    while (h--) {
        Uint16 *p = (Uint16 *)pixels;
        for (int n = 0; n < w; ++n) {
            p[n] = (Uint16)color;
        }
        pixels += pitch;
    }
}

static void SDL_FillSurfaceRect3(Uint8 *pixels, int pitch, Uint32 color, int w, int h)
{
#if SDL_BYTEORDER == SDL_LIL_ENDIAN
    Uint8 b1 = (Uint8)(color & 0xFF);
    Uint8 b2 = (Uint8)((color >> 8) & 0xFF);
    Uint8 b3 = (Uint8)((color >> 16) & 0xFF);
#elif SDL_BYTEORDER == SDL_BIG_ENDIAN
    Uint8 b1 = (Uint8)((color >> 16) & 0xFF);
    Uint8 b2 = (Uint8)((color >> 8) & 0xFF);
    Uint8 b3 = (Uint8)(color & 0xFF);
#endif
    while (h--) {
        Uint8 *p = pixels;
        for (int n = 0; n < w; ++n) {
            p[0] = b1;
            p[1] = b2;
            p[2] = b3;
            p += 3;
        }
        pixels += pitch;
    }
}

static void SDL_FillSurfaceRect4(Uint8 *pixels, int pitch, Uint32 color, int w, int h)
{
    while (h--) {
        SDL_memset4(pixels, color, (size_t)w);
        pixels += pitch;
    }
}

bool SDL_FillSurfaceRect(SDL_Surface *dst, const SDL_Rect *rect, Uint32 color)
{
    CHECK_PARAM(!SDL_SurfaceValid(dst)) {
        return SDL_InvalidParamError("SDL_FillSurfaceRect(): dst");
    }

    // If 'rect' == NULL, then fill the whole surface
    if (!rect) {
        rect = &SI(dst)->clip_rect;
        // Don't attempt to fill if the surface's clip_rect is empty
        if (SDL_RectEmpty(rect)) {
            return true;
        }
    }

    return SDL_FillSurfaceRects(dst, rect, 1, color);
}

bool SDL_FillSurfaceRects(SDL_Surface *dst, const SDL_Rect *rects, int count, Uint32 color)
{
    SDL_Rect clipped;
    Uint8 *pixels;
    const SDL_Rect *rect;
    void (*fill_function)(Uint8 * pixels, int pitch, Uint32 color, int w, int h) = NULL;
    int i;

    CHECK_PARAM(!SDL_SurfaceValid(dst)) {
        return SDL_InvalidParamError("SDL_FillSurfaceRects(): dst");
    }

    CHECK_PARAM(!rects) {
        return SDL_InvalidParamError("SDL_FillSurfaceRects(): rects");
    }

    if (!dst->pixels && SDL_MUSTLOCK(dst)) {
        return SDL_SetError("SDL_FillSurfaceRects(): You must lock the surface");
    }

    // Nothing to do
    if (dst->w == 0 || dst->h == 0 || !dst->pixels) {
        return true;
    }

    /* This function doesn't usually work on surfaces < 8 bpp
     * Except: support for 4bits, when filling full size.
     */
    if (SDL_BITSPERPIXEL(dst->format) < 8) {
        if (count == 1) {
            const SDL_Rect *r = &rects[0];
            if (r->x == 0 && r->y == 0 && r->w == dst->w && r->h == dst->h) {
                if (SDL_BITSPERPIXEL(dst->format) == 4) {
                    Uint8 b = (((Uint8)color << 4) | (Uint8)color);
                    SDL_memset(dst->pixels, b, (size_t)dst->h * dst->pitch);
                    return true;
                }
            }
        }
        return SDL_SetError("SDL_FillSurfaceRects(): Unsupported surface format");
    }

    switch (SDL_BYTESPERPIXEL(dst->format)) {
    case 1:
        fill_function = SDL_FillSurfaceRect1;
        break;
    case 2:
        fill_function = SDL_FillSurfaceRect2;
        break;
    case 3:
        fill_function = SDL_FillSurfaceRect3;
        break;
    case 4:
        fill_function = SDL_FillSurfaceRect4;
        break;
    default:
        return SDL_SetError("Unsupported pixel format");
    }

    for (i = 0; i < count; ++i) {
        rect = &rects[i];
        // Perform clipping
        if (!SDL_GetRectIntersection(rect, &SI(dst)->clip_rect, &clipped)) {
            continue;
        }
        rect = &clipped;

        pixels = (Uint8 *)dst->pixels + rect->y * dst->pitch +
                 rect->x * SDL_BYTESPERPIXEL(dst->format);

        fill_function(pixels, dst->pitch, color, rect->w, rect->h);
    }

    // We're done!
    return true;
}
