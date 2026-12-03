/*
  SDLop web test: pixel density (HiDPI).

  The page's devicePixelRatio decides two things on the web, as it does in
  SDL3's emscripten backend:

    * the display's pixel density and content scale, because the canvas is the
      screen;
    * the backing store of a window created with SDL_WINDOW_HIGH_PIXEL_DENSITY -
      the app draws w*ratio x h*ratio pixels into a canvas whose CSS box stays
      w x h, so the compositor maps one canvas pixel to one device pixel instead
      of upscaling a low-density buffer.

  Everything here is checked against the ratio the runtime reports
  (sdlop_host_device_pixel_ratio(), the DOM's devicePixelRatio), so the same
  module is meaningful at 1x and at 2x:

    python3 tests/web/run_browser_test.mjs build-web --module test_web_hidpi.wasm
    ... --scale 2                     # devicePixelRatio 2 via a puppeteer viewport

  Under node there is no DOM (the dummy driver), and the test says so and
  succeeds: there is no device pixel ratio to be right about.

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/

#if defined(SDLOP_WEB)
#define SDL_MAIN_USE_CALLBACKS 1
#endif
#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#include <SDL3/SDLop.h>
#include "../src/video/web/sdlop_web_host.h"

#include <math.h>
#include <stdio.h>

static int failures;

#define CHECK(cond, ...)                                     \
    do {                                                     \
        if (!(cond)) {                                       \
            failures++;                                      \
            SDL_Log("FAIL %s:%d: ", __FILE__, __LINE__);     \
            SDL_Log(__VA_ARGS__);                            \
        }                                                    \
    } while (0)

static bool close_to(double a, double b)
{
    return fabs(a - b) <= 0.001;
}

static int run(void)
{
#if !defined(SDLOP_WEB)
    printf("test_web_hidpi: PASS (not the web build)\n");
    return 0;
#else
    if (!sdlop_host_available()) {
        /* node: no canvas, so no DOM and no device pixel ratio either */
        printf("test_web_hidpi: PASS (no DOM: nothing to check)\n");
        return 0;
    }

    if (!SDL_Init(SDL_INIT_VIDEO)) {
        printf("FAIL SDL_Init: %s\n", SDL_GetError());
        return 1;
    }

    const double ratio = sdlop_host_device_pixel_ratio();
    SDL_Log("test_web_hidpi: devicePixelRatio = %.3f", ratio);
    CHECK(ratio >= 1.0, "devicePixelRatio is >= 1 (got %.3f)", ratio);

    /* the canvas is the screen: the display follows the page */
    const SDL_DisplayID display = SDL_GetPrimaryDisplay();
    CHECK(display != 0, "SDL_GetPrimaryDisplay: %s", SDL_GetError());
    const float scale = SDL_GetDisplayContentScale(display);
    CHECK(close_to(scale, ratio),
          "display content scale is the device pixel ratio (%.3f, want %.3f)", scale, ratio);

    const SDL_DisplayMode *mode = SDL_GetDesktopDisplayMode(display);
    CHECK(mode != NULL, "SDL_GetDesktopDisplayMode: %s", SDL_GetError());
    CHECK(mode && close_to(mode->pixel_density, ratio),
          "desktop mode pixel density is the device pixel ratio (%.3f, want %.3f)",
          mode ? mode->pixel_density : 0.0, ratio);

    /* a high-density window: logical size stays what was asked, pixels scale */
    SDL_Window *hidpi = SDL_CreateWindow("hidpi", 320, 240, SDL_WINDOW_HIGH_PIXEL_DENSITY);
    CHECK(hidpi != NULL, "SDL_CreateWindow(HIGH_PIXEL_DENSITY): %s", SDL_GetError());
    if (hidpi) {
        int w = 0, h = 0, pw = 0, ph = 0;
        CHECK(SDL_GetWindowSize(hidpi, &w, &h), "SDL_GetWindowSize");
        CHECK(w == 320 && h == 240, "the logical size is the one asked for (%dx%d)", w, h);
        CHECK(SDL_GetWindowSizeInPixels(hidpi, &pw, &ph), "SDL_GetWindowSizeInPixels");
        CHECK(pw == (int)(320 * ratio + 0.5) && ph == (int)(240 * ratio + 0.5),
              "the pixel size is the logical size times the ratio (%dx%d, want %dx%d)", pw, ph,
              (int)(320 * ratio + 0.5), (int)(240 * ratio + 0.5));
        const float density = SDL_GetWindowPixelDensity(hidpi);
        CHECK(close_to(density, ratio), "SDL_GetWindowPixelDensity is the ratio (%.3f, want %.3f)",
              density, ratio);
        CHECK((SDL_GetWindowFlags(hidpi) & SDL_WINDOW_HIGH_PIXEL_DENSITY) != 0,
              "the flag stays set, and now means what it says");
        CHECK(close_to(SDL_GetWindowDisplayScale(hidpi), ratio),
              "SDL_GetWindowDisplayScale is the page's ratio too (%.3f, want %.3f)",
              SDL_GetWindowDisplayScale(hidpi), ratio);

        /* the window surface is sized in pixels, like stock SDL */
        SDL_Surface *surface = SDL_GetWindowSurface(hidpi);
        CHECK(surface != NULL, "SDL_GetWindowSurface: %s", SDL_GetError());
        if (surface) {
            CHECK(surface->w == pw && surface->h == ph,
                  "the window surface is the pixel size (%dx%d, want %dx%d)", surface->w,
                  surface->h, pw, ph);
        }

        /* resizing keeps the ratio: logical from the app, pixels follow */
        CHECK(SDL_SetWindowSize(hidpi, 200, 150), "SDL_SetWindowSize: %s", SDL_GetError());
        CHECK(SDL_GetWindowSize(hidpi, &w, &h) && w == 200 && h == 150,
              "the logical size follows SDL_SetWindowSize (%dx%d)", w, h);
        CHECK(SDL_GetWindowSizeInPixels(hidpi, &pw, &ph), "SDL_GetWindowSizeInPixels");
        CHECK(pw == (int)(200 * ratio + 0.5) && ph == (int)(150 * ratio + 0.5),
              "and the pixel size follows at the same ratio (%dx%d)", pw, ph);
    }

    /* a window that did not ask for it stays 1:1, whatever the display is */
    SDL_Window *plain = SDL_CreateWindow("plain", 160, 120, 0);
    CHECK(plain != NULL, "SDL_CreateWindow: %s", SDL_GetError());
    if (plain) {
        int w = 0, h = 0, pw = 0, ph = 0;
        CHECK(SDL_GetWindowSizeInPixels(plain, &pw, &ph), "SDL_GetWindowSizeInPixels");
        CHECK(SDL_GetWindowSize(plain, &w, &h), "SDL_GetWindowSize");
        CHECK(pw == w && ph == h,
              "a window without the flag is 1:1 (%dx%d pixels, %dx%d logical)", pw, ph, w, h);
        CHECK(close_to(SDL_GetWindowPixelDensity(plain), 1.0),
              "and reports a pixel density of 1 (%.3f)", SDL_GetWindowPixelDensity(plain));
    }

    if (hidpi) {
        SDL_DestroyWindow(hidpi);
    }
    if (plain) {
        SDL_DestroyWindow(plain);
    }
    SDL_Quit();

    if (failures == 0) {
        printf("test_web_hidpi: PASS (ratio %.2f)\n", ratio);
        return 0;
    }
    printf("test_web_hidpi: FAIL (%d checks)\n", failures);
    return 1;
#endif
}

#if defined(SDLOP_WEB)
SDL_AppResult SDL_AppInit(void **appstate, int argc, char *argv[])
{
    (void)appstate;
    (void)argc;
    (void)argv;
    return run() == 0 ? SDL_APP_SUCCESS : SDL_APP_FAILURE;
}

SDL_AppResult SDL_AppIterate(void *appstate)
{
    (void)appstate;
    return SDL_APP_SUCCESS;
}

SDL_AppResult SDL_AppEvent(void *appstate, SDL_Event *event)
{
    (void)appstate;
    (void)event;
    return SDL_APP_CONTINUE;
}

void SDL_AppQuit(void *appstate, SDL_AppResult result)
{
    (void)appstate;
    (void)result;
}
#else
int main(void)
{
    return run();
}
#endif
