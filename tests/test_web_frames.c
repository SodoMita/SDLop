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

  That suspended frame is also the state in which a DOM handler has to keep its
  wits: the page dispatches a key *while the frame is suspended*, and the app's
  event watch sleeps on it. The runtime's promising call is still live at that
  moment, so the sleep must still spin (a handler's stack cannot suspend) - if
  the runtime got that wrong, the handler would trap and the key would be lost.

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/

#define SDL_MAIN_USE_CALLBACKS 1
#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#include <stdio.h>

#define WANT_FRAMES 5

#if defined(SDLOP_WEB)
#include "video/web/sdlop_web_host.h"
#endif

/* the sleeping frame, and the key the page dispatches while it sleeps */
#define FRAME_SLEEP_MS 400
#define FRAME_DISPATCH_MS 100
#define WATCH_SLEEP_MS 30

static SDL_Window *window;
static SDL_Surface *surface;
static int frames;
static int blits;
static Uint64 first_frame_ticks;
static int watch_delays;
static Uint64 watch_slept_ns;
static int key_events;
static bool key_arrived;
static bool dom_dispatch; /* the page was asked to dispatch a key: DOM only */

/* A watch that sleeps: it runs inside SDL_PushEvent(), which the DOM handler
 * that pushed the key called - all while the frame above is suspended. */
static bool SDLCALL slow_watch(void *userdata, SDL_Event *event)
{
    (void)userdata;
    if (event->type != SDL_EVENT_KEY_DOWN) {
        return true;
    }
    const Uint64 before = SDL_GetTicksNS();
    SDL_Delay(WATCH_SLEEP_MS);
    watch_slept_ns += SDL_GetTicksNS() - before;
    watch_delays++;
    return true;
}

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
    if (!SDL_AddEventWatch(slow_watch, NULL)) {
        printf("FAIL: SDL_AddEventWatch: %s\n", SDL_GetError());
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
#if defined(SDLOP_WEB)
        if (sdlop_host_available()) {
            /* let the page dispatch a key while this frame is suspended: its
             * DOM handler runs on a plain stack while our promising call is
             * live, which is the state where the runtime has to keep spinning */
            char js[256];
            SDL_snprintf(js, sizeof(js),
                         "setTimeout(function () { window.dispatchEvent("
                         "new KeyboardEvent('keydown',"
                         "  { code: 'KeyD', key: 'd', keyCode: 68, bubbles: true }));"
                         "}, %d);",
                         FRAME_DISPATCH_MS);
            sdlop_host_eval(js);
            dom_dispatch = true;
        }
#endif
        const Uint64 before = SDL_GetTicksNS();
        SDL_Delay(FRAME_SLEEP_MS);
        const double slept_ms = (double)(SDL_GetTicksNS() - before) / 1e6;
        printf("test_web_frames: frame 3 slept %.0f ms in SDL_AppIterate (want >= %d)\n",
               slept_ms, FRAME_SLEEP_MS - 5);
        if (slept_ms < (double)(FRAME_SLEEP_MS - 5)) {
            printf("FAIL: SDL_Delay(%d) in SDL_AppIterate returned after only %.1f ms\n",
                   FRAME_SLEEP_MS, slept_ms);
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
#if defined(SDLOP_WEB)
        if (dom_dispatch) {
            /* the key was dispatched into the sleeping frame: it has to have
             * reached the app (a trap in the DOM handler would have lost it) */
            if (watch_delays != 1) {
                printf("FAIL: the DOM handler's watch ran %d time(s), want 1 "
                       "(a sleep in the handler that did not spin?)\n", watch_delays);
                return SDL_APP_FAILURE;
            }
            if (!key_arrived) {
                printf("FAIL: the key dispatched while the frame was suspended never "
                       "reached the app (%d key events)\n", key_events);
                return SDL_APP_FAILURE;
            }
            printf("test_web_frames: the sleeping-frame dispatch is fine "
                   "(watch slept %.0f ms in a DOM handler)\n",
                   (double)watch_slept_ns / 1e6);
        }
#endif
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
    if (event->type == SDL_EVENT_KEY_DOWN) {
        key_events++;
        key_arrived = event->key.key == SDLK_D;
        printf("test_web_frames: the key dispatched during the sleeping frame arrived "
               "(watch ran %d time(s), slept %.0f ms)\n",
               watch_delays, (double)watch_slept_ns / 1e6);
        return SDL_APP_CONTINUE;
    }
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
    SDL_RemoveEventWatch(slow_watch, NULL);
    if (window) {
        SDL_DestroyWindow(window);
    }
    SDL_Quit();
}
