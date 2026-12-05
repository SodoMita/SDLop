/*
  SDLop test: offscreen video driver (SDL_VIDEODRIVER=offscreen), headless.

  Covers the SDL3 offscreen contract: driver selection + enumeration, a
  RAM-framebuffer software surface (fill / readback / resize / recreate),
  and SDL_VIDEO_OFFSCREEN_SAVE_FRAMES writing "SDL_windowX-Y.bmp" files
  on SDL_UpdateWindowSurface.

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/

#include <SDL3/SDL.h>
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void frame_path(char *buf, size_t cap, SDL_WindowID id, int frame)
{
    snprintf(buf, cap, "SDL_window%u-%d.bmp", (unsigned)id, frame);
}

static bool file_exists(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        return false;
    }
    fclose(f);
    return true;
}

/* 24-bit BMP: 14-byte file header + 40-byte info header, bottom-up rows
 * padded to 4 bytes. Returns the expected file size, or 0 if the file is
 * not a BMP of the expected dimensions. */
static long bmp_size(const char *path, int w, int h)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        return 0;
    }
    unsigned char header[54];
    if (fread(header, 1, sizeof(header), f) != sizeof(header)) {
        fclose(f);
        return 0;
    }
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fclose(f);
    if (header[0] != 'B' || header[1] != 'M') {
        return 0;
    }
    int bw = header[18] | (header[19] << 8) | (header[20] << 16) | (header[21] << 24);
    int bh = header[22] | (header[23] << 8) | (header[24] << 16) | (header[25] << 24);
    if (bw != w || bh != h || header[28] != 24) {
        return 0;
    }
    long expected = 54 + (long)(((w * 3 + 3) & ~3) * h);
    return size == expected ? size : 0;
}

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
    SDL_WindowID id = SDL_GetWindowID(w);

    char path0[64], path1[64];
    frame_path(path0, sizeof(path0), id, 0);
    frame_path(path1, sizeof(path1), id, 1);
    remove(path0);
    remove(path1);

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

    /* present without SAVE_FRAMES: no file is written */
    assert(SDL_UpdateWindowSurface(w));
    assert(!file_exists(path0));

    /* SAVE_FRAMES on: each present writes SDL_windowX-Y.bmp */
    assert(SDL_SetHint(SDL_HINT_VIDEO_OFFSCREEN_SAVE_FRAMES, "1"));
    assert(SDL_UpdateWindowSurface(w));
    assert(file_exists(path0));
    assert(bmp_size(path0, 320, 200) == 54 + (long)(((320 * 3 + 3) & ~3) * 200));
    assert(SDL_UpdateWindowSurfaceRects(w, NULL, 0));
    assert(file_exists(path1));
    assert(bmp_size(path1, 320, 200) == 54 + (long)(((320 * 3 + 3) & ~3) * 200));

    /* SAVE_FRAMES off again: no further files */
    assert(SDL_SetHint(SDL_HINT_VIDEO_OFFSCREEN_SAVE_FRAMES, "0"));
    char path2[64];
    frame_path(path2, sizeof(path2), id, 2);
    remove(path2);
    assert(SDL_UpdateWindowSurface(w));
    assert(!file_exists(path2));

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

    remove(path0);
    remove(path1);
    SDL_DestroyWindow(w);
    SDL_Quit();
    printf("test_offscreen: PASS\n");
    return 0;
}
