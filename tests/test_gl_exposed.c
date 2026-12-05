/*
  SDLop test: a swap must not announce an expose.

  Stock SDL3 does not treat SDL_GL_SwapWindow as an expose source. SDLop used to
  send SDL_EVENT_WINDOW_EXPOSED after every present, which made any application
  that draws from inside its EXPOSED handler present again from the event it had
  just queued -- it never returned. An engine hit this and its X11 capture ran
  for 15 minutes instead of 0.6 s (exposed == swaps exactly).

  This asserts the property directly, and also checks the pattern that broke:
  presenting inside the handler must not feed itself.

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/

#include <SDL3/SDL.h>

#include <stdio.h>
#include <string.h>

static int failures = 0;

#define CHECK(cond, ...)                                           \
    do {                                                           \
        if (!(cond)) {                                             \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);   \
            fprintf(stderr, __VA_ARGS__);                          \
            fprintf(stderr, "\n");                                 \
            failures++;                                            \
        }                                                          \
    } while (0)

static const char *driver_or_skip(void)
{
    if (!SDL_Init(SDL_INIT_VIDEO)) {
        printf("test_gl_exposed: SKIP (SDL_Init: %s)\n", SDL_GetError());
        return NULL;
    }
    return SDL_GetCurrentVideoDriver();
}

/* N swaps must not manufacture N expose events. A driver is still allowed to
 * report a genuine expose (X sends one when the window is mapped), so the
 * assertion is on growth, not on zero. */
static void test_swap_does_not_expose(void)
{
    SDL_Window *w = SDL_CreateWindow("gl-exposed", 64, 48, SDL_WINDOW_OPENGL);
    if (!w) {
        printf("test_gl_exposed: SKIP (no GL window: %s)\n", SDL_GetError());
        SDL_Quit();
        return;
    }
    SDL_GLContext ctx = SDL_GL_CreateContext(w);
    if (!ctx) {
        printf("test_gl_exposed: SKIP (no GL context: %s)\n", SDL_GetError());
        SDL_DestroyWindow(w);
        SDL_Quit();
        return;
    }

    /* drain whatever the map produced before measuring */
    SDL_Event e;
    while (SDL_PumpEvents(), SDL_PollEvent(&e)) {
    }

    const int swaps = 50;
    int exposed = 0;
    for (int i = 0; i < swaps; i++) {
        SDL_GL_SwapWindow(w);
        while (SDL_PollEvent(&e)) {
            if (e.type == SDL_EVENT_WINDOW_EXPOSED) {
                exposed++;
            }
        }
    }
    /* a handful would still be suspicious; zero is what stock gives */
    CHECK(exposed == 0,
          "%d swaps produced %d EXPOSED events: a swap is not an expose source", swaps, exposed);

    SDL_GL_DestroyContext(ctx);
    SDL_DestroyWindow(w);
    SDL_Quit();
}

/* The failure mode that mattered: an app that presents from inside its EXPOSED
 * handler. With the spurious events still being sent this presented once per
 * frame and never drained the queue; the queue growing is the symptom to catch,
 * because it is what makes the app stop making progress. */
static void test_present_inside_handler_terminates(void)
{
    SDL_Window *w = SDL_CreateWindow("gl-exposed-loop", 64, 48, SDL_WINDOW_OPENGL);
    if (!w) {
        printf("test_gl_exposed: SKIP (no GL window: %s)\n", SDL_GetError());
        SDL_Quit();
        return;
    }
    SDL_GLContext ctx = SDL_GL_CreateContext(w);
    if (!ctx) {
        printf("test_gl_exposed: SKIP (no GL context: %s)\n", SDL_GetError());
        SDL_DestroyWindow(w);
        SDL_Quit();
        return;
    }

    int presents = 0;
    int drained = 0;
    const Uint64 start = SDL_GetTicks();
    /* bounded: a self-feeding loop would never leave this */
    for (int frame = 0; frame < 20 && SDL_GetTicks() - start < 5000; frame++) {
        SDL_GL_SwapWindow(w);
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            drained++;
            if (e.type == SDL_EVENT_WINDOW_EXPOSED) {
                SDL_GL_SwapWindow(w);
                presents++;
            }
        }
    }
    const Uint64 elapsed = SDL_GetTicks() - start;
    CHECK(presents <= 20,
          "presenting inside EXPOSED fed itself: %d presents for 20 frames", presents);
    CHECK(elapsed < 5000, "the loop did not finish: %llu ms", (unsigned long long)elapsed);

    SDL_GL_DestroyContext(ctx);
    SDL_DestroyWindow(w);
    SDL_Quit();
}

int main(void)
{
    if (!driver_or_skip()) {
        return 77;
    }
    const char *drv = SDL_GetCurrentVideoDriver();
    printf("test_gl_exposed: driver=%s\n", drv ? drv : "(null)");

    if (!drv || (strcmp(drv, "offscreen") != 0 && strcmp(drv, "x11") != 0 &&
                 strcmp(drv, "wayland") != 0)) {
        printf("test_gl_exposed: SKIP (driver %s not exercised here)\n", drv ? drv : "(null)");
        SDL_Quit();
        return 77;
    }
    SDL_Quit();

    test_swap_does_not_expose();
    test_present_inside_handler_terminates();

    if (failures) {
        printf("test_gl_exposed: FAIL (%d checks)\n", failures);
        return 1;
    }
    printf("test_gl_exposed: PASS\n");
    return 0;
}
