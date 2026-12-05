/*
  SDLop test: offscreen video driver (SDL_VIDEODRIVER=offscreen), headless.

  Covers driver selection + enumeration, RAM-framebuffer software surface
  behavior (fill / readback / resize / recreate), and OpenGL: a real EGL
  context on a pbuffer, cleared and read back through glReadPixels. The GL
  section requires the driver to expose GL at all, which it does whenever an
  EGL device exists; it does not require a GPU (llvmpipe qualifies).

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

    /* ---------------------------------------------------------------- GL --
     * SDL3's offscreen driver gives OpenGL a real EGL context on a pbuffer.
     * Render into it and read back from the GL framebuffer itself: no copy
     * into the RAM surface is expected or wanted, so the RAM surface must
     * stay untouched. */
    SDL_GL_ResetAttributes();
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 2);
    SDL_Window *gw = SDL_CreateWindow("gl", 96, 64, SDL_WINDOW_OPENGL);
    assert(gw);
    SDL_GLContext ctx = SDL_GL_CreateContext(gw);
    assert(ctx);

    typedef const unsigned char *(*PFN_glGetString)(unsigned int);
    typedef void (*PFN_glClearColor)(float, float, float, float);
    typedef void (*PFN_glClear)(unsigned int);
    typedef void (*PFN_glReadPixels)(int, int, int, int, unsigned int, unsigned int, void *);
    PFN_glGetString pGetString = (PFN_glGetString)SDL_GL_GetProcAddress("glGetString");
    PFN_glClearColor pClearColor = (PFN_glClearColor)SDL_GL_GetProcAddress("glClearColor");
    PFN_glClear pClear = (PFN_glClear)SDL_GL_GetProcAddress("glClear");
    PFN_glReadPixels pReadPixels = (PFN_glReadPixels)SDL_GL_GetProcAddress("glReadPixels");
    assert(pGetString && pClearColor && pClear && pReadPixels);

    /* a context that cannot even name its renderer is not a context */
    const char *renderer = (const char *)pGetString(0x1F01u); /* GL_RENDERER */
    const char *version = (const char *)pGetString(0x1F02u);  /* GL_VERSION */
    assert(renderer && renderer[0] && version && version[0]);
    printf("test_offscreen: GL renderer = %s (%s)\n", renderer, version);

    /* drawable is the window size, so the pbuffer tracks SDL_Window */
    int dw = 0, dh = 0;
    assert(SDL_GetWindowSizeInPixels(gw, &dw, &dh));
    assert(dw == 96 && dh == 64);

    pClearColor(0.2f, 0.4f, 0.6f, 1.0f);
    pClear(0x00004000u); /* GL_COLOR_BUFFER_BIT */
    assert(SDL_GL_SwapWindow(gw));

    unsigned char px[4] = { 0, 0, 0, 0 };
    pReadPixels(0, 0, 1, 1, 0x1908u /* GL_RGBA */, 0x1401u /* GL_UNSIGNED_BYTE */, px);
    assert(px[0] > 40 && px[0] < 65);   /* 0.2 * 255 ~= 51 */
    assert(px[1] > 90 && px[1] < 115);  /* 0.4 * 255 ~= 102 */
    assert(px[2] > 140 && px[2] < 170); /* 0.6 * 255 ~= 153 */

    /* the clear landed in GL, not in the driver's RAM framebuffer */
    SDL_Surface *glram = SDL_GetWindowSurface(gw);
    assert(glram && glram->pixels);
    assert(SDL_ReadSurfacePixel(glram, 0, 0, &r, &g, &b, &a));
    assert(r == 0 && g == 0 && b == 0);

    /* resize rebuilds the pbuffer instead of leaving it stale: clear again and
     * read the new far corner, which a 96x64 pbuffer could not hold */
    assert(SDL_SetWindowSize(gw, 128, 72));
    assert(SDL_GetWindowSizeInPixels(gw, &dw, &dh) && dw == 128 && dh == 72);

    pClearColor(0.1f, 0.8f, 0.3f, 1.0f);
    pClear(0x00004000u);
    px[0] = px[1] = px[2] = px[3] = 0;
    pReadPixels(127, 71, 1, 1, 0x1908u, 0x1401u, px);
    assert(px[0] > 15 && px[0] < 40);   /* 0.1 * 255 ~= 26 */
    assert(px[1] > 190 && px[1] < 220); /* 0.8 * 255 ~= 204 */
    assert(px[2] > 60 && px[2] < 95);   /* 0.3 * 255 ~= 76 */

    SDL_GL_DestroyContext(ctx);
    SDL_DestroyWindow(gw);

    /* Offscreen GL is this driver's own EGL context, not the generic offload
     * path in SDL_gl.c, so the offload policy must not govern it. Offload
     * exists to render on a GPU and copy into a software buffer; there is
     * nothing to copy here, so "SDLOP_GL_OFFLOAD=0" disables a mechanism this
     * driver never uses and must leave GL working. */
    setenv("SDLOP_GL_OFFLOAD", "0", 1);
    gw = SDL_CreateWindow("gl-nopolicy", 32, 32, SDL_WINDOW_OPENGL);
    assert(gw);
    ctx = SDL_GL_CreateContext(gw);
    assert(ctx);
    SDL_GL_DestroyContext(ctx);
    SDL_DestroyWindow(gw);
    unsetenv("SDLOP_GL_OFFLOAD");

    SDL_Quit();
    printf("test_offscreen: PASS\n");
    return 0;
}
