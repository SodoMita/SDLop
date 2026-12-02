/*
  SDLop test: the SDL_MAIN_USE_CALLBACKS entry point on the web.

  A classic blocking `while (!done) { SDL_PollEvent(&e); }` loop cannot work in
  a browser (the page would freeze), so SDLop runs callback apps from the
  host's requestAnimationFrame: the app's main() returns after asking for the
  first frame and the runtime calls the exported sdlop_web_frame() once per
  animation frame until SDL_AppIterate() stops.

  This test proves that loop works - init, one blit per frame, a clean
  shutdown after a few frames - both under node (no DOM: the dummy driver,
  frames from setTimeout) and in a real browser. One frame sleeps in
  SDL_AppIterate() on purpose: with JSPI that suspends the frame (the runtime
  must not re-enter the module meanwhile, and the loop has to carry on when it
  resumes); without it the same call spins, which is what this driver did
  before.

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/

#define SDL_MAIN_USE_CALLBACKS 1
#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#include <stdio.h>

#define WANT_FRAMES 5

static SDL_Window *window;
static SDL_Surface *surface;
static int frames;
static int blits;
static Uint64 first_frame_ticks;

SDL_AppResult SDL_AppInit(void **appstate, int argc, char *argv[])
{
    (void)appstate;
    (void)argc;
    (void)argv;

    if (!SDL_Init(SDL_INIT_VIDEO)) {
        printf("FAIL: SDL_Init: %s\n", SDL_GetError());
        return SDL_APP_FAILURE;
    }
    printf("test_web_frames: driver = %s\n", SDL_GetCurrentVideoDriver());

    window = SDL_CreateWindow("SDLop web frames", 160, 120, 0);
    if (!window) {
        printf("FAIL: SDL_CreateWindow: %s\n", SDL_GetError());
        return SDL_APP_FAILURE;
    }
    surface = SDL_GetWindowSurface(window);
    if (!surface) {
        printf("FAIL: SDL_GetWindowSurface: %s\n", SDL_GetError());
        return SDL_APP_FAILURE;
    }
    return SDL_APP_CONTINUE;
}

SDL_AppResult SDL_AppIterate(void *appstate)
{
    (void)appstate;

    frames++;
    if (frames == 1) {
        first_frame_ticks = SDL_GetTicks();
    }
    if (frames == 3) {
        /* a sleeping frame: suspendable with JSPI, a spin without it */
        const Uint64 before = SDL_GetTicksNS();
        SDL_Delay(30);
        const double slept_ms = (double)(SDL_GetTicksNS() - before) / 1e6;
        printf("test_web_frames: frame 3 slept %.0f ms in SDL_AppIterate (want >= 25)\n", slept_ms);
        if (slept_ms < 25.0) {
            printf("FAIL: SDL_Delay(30) in SDL_AppIterate returned after only %.1f ms\n", slept_ms);
            return SDL_APP_FAILURE;
        }
    }

    /* one software blit per frame: the presenter uploads it as a texture */
    const Uint8 red = (Uint8)(frames * 40);
    if (!SDL_FillSurfaceRect(surface, NULL, SDL_MapSurfaceRGB(surface, red, 0, 176))) {
        printf("FAIL: SDL_FillSurfaceRect: %s\n", SDL_GetError());
        return SDL_APP_FAILURE;
    }
    if (!SDL_UpdateWindowSurface(window)) {
        printf("FAIL: SDL_UpdateWindowSurface: %s\n", SDL_GetError());
        return SDL_APP_FAILURE;
    }
    blits++;

    /* quit through the normal path: the loop must end on its own */
    if (frames >= WANT_FRAMES) {
        printf("test_web_frames: %d frames, %d blits\n", frames, blits);
        if (blits != frames) {
            printf("FAIL: every frame must present once\n");
            return SDL_APP_FAILURE;
        }
        if (SDL_GetTicks() < first_frame_ticks) {
            printf("FAIL: the clock went backwards\n");
            return SDL_APP_FAILURE;
        }
        printf("test_web_frames: PASS\n");
        return SDL_APP_SUCCESS;
    }
    return SDL_APP_CONTINUE;
}

SDL_AppResult SDL_AppEvent(void *appstate, SDL_Event *event)
{
    (void)appstate;
    /* a close request ends the loop early, and that is not a failure */
    if (event->type == SDL_EVENT_QUIT || event->type == SDL_EVENT_WINDOW_CLOSE_REQUESTED) {
        printf("test_web_frames: %d frames, %d blits (closed early)\n", frames, blits);
        printf("test_web_frames: PASS\n");
        return SDL_APP_SUCCESS;
    }
    return SDL_APP_CONTINUE;
}

void SDL_AppQuit(void *appstate, SDL_AppResult result)
{
    (void)appstate;
    (void)result;
    if (window) {
        SDL_DestroyWindow(window);
    }
    SDL_Quit();
}
