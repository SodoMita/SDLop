/*
  SDLop test: the classic blocking SDL main loop on the web.

  A wasm module cannot yield to the browser from inside a C function - unless
  the runtime can suspend the wasm stack (JSPI: WebAssembly.Suspending /
  promising). Then SDL_Delay() really is a timer, the page keeps running while
  the app sleeps, and

      while (!done) { SDL_PollEvent(&e); SDL_Delay(16); }

  works like it does on the desktop instead of freezing the tab. Without JSPI
  the same call spins and the page is frozen for the duration, which is what
  this test tells apart.

  It runs a blocking loop for a couple of seconds - half of it sleeping in
  SDL_Delay(), half of it waiting in SDL_WaitEventTimeout() - and asks the page
  whether it was alive meanwhile: a setInterval() in the page ticks while the
  wasm stack is suspended, and cannot tick while it spins.

  The browser runner drives it (tests/web/run_browser_test.mjs --alive 2
  --finish): the page has to answer while the loop runs, and the module has to
  finish afterwards.

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/

#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#include <stdio.h>

#if defined(SDLOP_WEB)
#include "video/web/sdlop_web_host.h"
#endif

/* 400 * 16 ms = 6.4 s, split between the two waits: the runner's --alive check
 * (2 s) then lands well inside the blocking loop, with seconds of it left */
#define FRAMES 400
#define SLEEP_MS 16

static int failures;

#define CHECK(cond, ...)                                \
    do {                                                \
        if (!(cond)) {                                  \
            printf("FAIL %s:%d: ", __FILE__, __LINE__);  \
            printf(__VA_ARGS__);                        \
            printf("\n");                               \
            failures++;                                 \
        }                                               \
    } while (0)

#define LOGF(...)                \
    do {                         \
        printf(__VA_ARGS__);     \
        printf("\n");            \
    } while (0)

#if defined(SDLOP_WEB)
static void dispatch_js(const char *js)
{
    sdlop_host_eval(js);
}
#else
static void dispatch_js(const char *js)
{
    (void)js;
}
#endif

int main(void)
{
    if (!SDL_Init(SDL_INIT_VIDEO)) {
        LOGF("FAIL: SDL_Init: %s", SDL_GetError());
        return 1;
    }
    SDL_Window *window = SDL_CreateWindow("blocking main loop", 160, 120, 0);
    if (!window) {
        LOGF("FAIL: SDL_CreateWindow: %s", SDL_GetError());
        SDL_Quit();
        return 1;
    }
    LOGF("test_web_block: driver = %s, blocking main() with SDL_Delay",
         SDL_GetCurrentVideoDriver());

#if defined(SDLOP_WEB)
    /* Does the page get to run while we sleep? A 10 ms interval counts the
     * chances; it only fires if the wasm stack is really suspended. */
    bool page_alive = sdlop_host_available() != 0;
    if (page_alive) {
        dispatch_js("window.__blockTicks = 0;"
                    "if (window.__blockTimer) { clearInterval(window.__blockTimer); }"
                    "window.__blockTimer = setInterval(() => { window.__blockTicks++; }, 10);");
    } else {
        page_alive = false; /* no DOM (node): nothing to prove */
    }
#else
    const bool page_alive = false;
#endif

    const Uint64 t0 = SDL_GetTicksNS();
    bool done = false;
    int frames = 0;
    while (!done && frames < FRAMES) {
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            if (e.type == SDL_EVENT_QUIT || e.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED) {
                done = true;
            }
        }
        if (frames < FRAMES / 2) {
            /* the plain "frame limiter" every SDL app writes */
            SDL_Delay(SLEEP_MS);
        } else {
            /* and the other way to wait: no events, so this sleeps internally */
            SDL_WaitEventTimeout(&e, SLEEP_MS);
        }
        frames++;
    }
    const Uint64 elapsed_ns = SDL_GetTicksNS() - t0;
    const double elapsed_ms = (double)elapsed_ns / 1e6;

    CHECK(!done, "the loop ran to its frame count");
    CHECK(frames == FRAMES, "the loop ran %d of %d frames", frames, FRAMES);
    /* The waits have to have taken time: an import that returned at once would
     * run the whole loop in a few milliseconds. */
    const double expected_ms = (double)FRAMES * SLEEP_MS * 0.6;
    CHECK(elapsed_ms >= expected_ms,
          "the blocking loop took %.0f ms, so the waits really waited (want >= %.0f ms)",
          elapsed_ms, expected_ms);

#if defined(SDLOP_WEB)
    if (page_alive) {
        /* the verdict is read from the page, where the ticks live */
        dispatch_js("(function () {"
                    " const log = (window.sdlopTest && window.sdlopTest.log) || [];"
                    " clearInterval(window.__blockTimer);"
                    " window.__blockTimer = null;"
                    " if (window.__blockTicks >= 20) {"
                    "  log.push('test_web_block: the page ran while the app slept (' +"
                    "           window.__blockTicks + ' page ticks)');"
                    " } else {"
                    "  log.push('FAIL block: the page was frozen while the app slept (' +"
                    "           window.__blockTicks + ' page ticks)');"
                    " }"
                    "})()");
        LOGF("test_web_block: asked the page whether it stayed alive (%.0f ms of blocking)",
             elapsed_ms);
    }
#endif

    SDL_DestroyWindow(window);
    SDL_Quit();

    if (failures) {
        LOGF("test_web_block: FAIL (%d checks)", failures);
        return 1;
    }
    LOGF("test_web_block: PASS");
    return 0;
}
