/*
  SDLop test: SDL_HINT_MAIN_CALLBACK_RATE in the browser loop.

  The page owns the clock, so the web main loop runs its iteration from the
  animation frame. The hint still has to cap that rate: an app that asks for
  20 Hz must not iterate 60+ times a second just because the display does.

  The check is about counts, not milliseconds: over ~400 ms of wall clock a
  20 Hz loop can only manage ~8 iterations, while an unthrottled loop gets one
  per frame (60 Hz and up in a browser, one per timer tick under node, i.e.
  thousands). Events are pumped on every frame regardless, which is why the
  loop keeps running while iterations are skipped.

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/

#define SDL_MAIN_USE_CALLBACKS 1
#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#include <stdio.h>

#define RATE_HZ 20
#define RATE_TEXT "20"
#define RUN_MS 400

static Uint64 start_ns;
static int iterations;
static int events;
static bool failed;

SDL_AppResult SDL_AppInit(void **appstate, int argc, char *argv[])
{
    (void)appstate;
    (void)argc;
    (void)argv;

    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS)) {
        printf("FAIL: SDL_Init: %s\n", SDL_GetError());
        return SDL_APP_FAILURE;
    }
    if (!SDL_SetHint(SDL_HINT_MAIN_CALLBACK_RATE, RATE_TEXT)) {
        printf("FAIL: could not set SDL_HINT_MAIN_CALLBACK_RATE\n");
        return SDL_APP_FAILURE;
    }
    if (!SDL_CreateWindow("SDLop web callback rate", 120, 90, 0)) {
        printf("FAIL: SDL_CreateWindow: %s\n", SDL_GetError());
        return SDL_APP_FAILURE;
    }
    start_ns = SDL_GetTicksNS();
    return SDL_APP_CONTINUE;
}

SDL_AppResult SDL_AppIterate(void *appstate)
{
    (void)appstate;

    iterations++;
    const Uint64 elapsed = SDL_GetTicksNS() - start_ns;
    if (elapsed < (Uint64)RUN_MS * SDL_NS_PER_MS) {
        return SDL_APP_CONTINUE;
    }

    const double ms = (double)elapsed / (double)SDL_NS_PER_MS;
    printf("test_web_rate: %d iterations in %.0f ms at %d Hz\n", iterations, ms, RATE_HZ);

    /* ~8 iterations fit in RUN_MS at RATE_HZ; more than double that means the
     * loop ignored the hint and ran at the frame rate */
    const int expected = (RUN_MS * RATE_HZ) / 1000;
    if (iterations > expected * 2) {
        printf("FAIL: %d iterations in %.0f ms: the frame loop ignored SDL_HINT_MAIN_CALLBACK_RATE\n",
               iterations, ms);
        failed = true;
    }
    if (iterations < 2) {
        /* one iteration means the loop never came back for a second frame */
        printf("FAIL: the loop iterated %d time(s), expected about %d\n", iterations, expected);
        failed = true;
    }
    printf("test_web_rate: %s\n", failed ? "FAIL" : "PASS");
    return failed ? SDL_APP_FAILURE : SDL_APP_SUCCESS;
}

SDL_AppResult SDL_AppEvent(void *appstate, SDL_Event *event)
{
    (void)appstate;
    if (event->type == SDL_EVENT_QUIT || event->type == SDL_EVENT_WINDOW_CLOSE_REQUESTED) {
        /* a close request ends the loop early, and that is not a failure */
        printf("test_web_rate: %d iterations (closed early)\n", iterations);
        printf("test_web_rate: PASS\n");
        return SDL_APP_SUCCESS;
    }
    events++;
    return SDL_APP_CONTINUE;
}

void SDL_AppQuit(void *appstate, SDL_AppResult result)
{
    (void)appstate;
    (void)result;
    SDL_Quit();
}
