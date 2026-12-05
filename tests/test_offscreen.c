/*
  SDLop test: offscreen video driver (SDL_VIDEODRIVER=offscreen), headless.

  Covers driver selection + enumeration, and RAM-framebuffer software
  surface behavior (fill / readback / resize / recreate).

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/

#include <SDL3/SDL.h>
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(void)
{
    setenv("SDL_VIDEODRIVER", "offscreen", 1);
    setenv("SDLOP_DISABLE_RAW_INPUT", "1", 1);
    assert(SDL_Init(SDL_INIT_VIDEO));

    /* driver selection + enumeration (offscreen and dummy both listed) */
    assert(SDL_GetCurrentVideoDriver() && strcmp(SDL_GetCurrentVideoDriver(), "offscreen") == 0);
    bool saw_offscreen = false, saw_dummy = false;
    for (int i = 0; i < SDL_GetNumVideoDrivers(); i++) {
        const char *name = SDL_GetVideoDriver(i);
        assert(name);
        if (strcmp(name, "offscreen") == 0) {
            saw_offscreen = true;
        }
        if (strcmp(name, "dummy") == 0) {
            saw_dummy = true;
        }
    }
    assert(saw_offscreen && saw_dummy);

    SDL_Window *w = SDL_CreateWindow("offscreen", 320, 200, 0);
    assert(w);
    /* software surface: plain RAM framebuffer */
    assert(!SDL_WindowHasSurface(w));
    SDL_Surface *s = SDL_GetWindowSurface(w);
    assert(s);
    assert(SDL_WindowHasSurface(w));
    assert(s->w == 320 && s->h == 200);
    assert(s->pitch == 320 * 4);
    assert(s->format == SDL_PIXELFORMAT_XRGB8888);
    assert(s->pixels);
    assert(SDL_GetWindowSurface(w) == s);

    assert(SDL_FillSurfaceRect(s, NULL, 0x00FF0000)); /* red */
    Uint8 r = 0, g = 0, b = 0, a = 0;
    assert(SDL_ReadSurfacePixel(s, 0, 0, &r, &g, &b, &a));
    assert(r == 0xFF && g == 0 && b == 0);
    assert(SDL_ReadSurfacePixel(s, 319, 199, &r, &g, &b, &a));
    assert(r == 0xFF);

    /* presenting is a successful no-op on a virtual display */
    assert(SDL_UpdateWindowSurface(w));
    assert(SDL_UpdateWindowSurfaceRects(w, NULL, 0));

    /* resize: surface follows the window (same pointer, new dims) */
    assert(SDL_SetWindowSize(w, 400, 300));
    SDL_Surface *s2 = SDL_GetWindowSurface(w);
    assert(s2->w == 400 && s2->h == 300);
    assert(s2->pitch == 400 * 4);
    assert(s2->pixels);
    /* Resize must reset the clip rectangle to the new bounds too. */
    assert(SDL_FillSurfaceRect(s2, NULL, 0x0000FF00)); /* green */
    assert(SDL_ReadSurfacePixel(s2, 399, 299, &r, &g, &b, &a));
    assert(r == 0 && g == 0xFF && b == 0);

    /* destroy window surface then recreate */
    assert(SDL_DestroyWindowSurface(w));
    assert(!SDL_WindowHasSurface(w));
    s2 = SDL_GetWindowSurface(w);
    assert(s2 && s2->w == 400);

    SDL_DestroyWindow(w);
    SDL_Quit();
    printf("test_offscreen: PASS\n");
    return 0;
}
