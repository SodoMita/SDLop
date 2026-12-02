/*
  SDLop test: sleeping on a DOM callback path (JSPI, or the spin without it).

  An SDL event watch may do real work - debouncing, rate limiting, logging -
  and that work can sleep. The watch runs inside SDL_PushEvent(), and on the web
  a key event is pushed from the DOM handler the page calls
  (sdlop_web_on_key), so such a sleep happens in the middle of a call the page
  made, not in the app's main loop.

  A DOM handler is a plain synchronous call in the runtime, and while one runs
  the sleep spins (sdlop_host_can_suspend() answers no) - it must not be left
  suspended, or the next event would be queued in front of the one it is
  pushing. Two things can go wrong there and are checked here: a trap ("trying
  to suspend without WebAssembly.promising", which would abort
  sdlop_web_on_key() half-way and eat the input), and reordering (a press whose
  watcher sleeps, then its release, arriving the wrong way round).

  Phase 1 pushes the event from C (works under node as well), phase 2 waits for
  one dispatched by the page, phase 3 checks that a press still comes before its
  release. Also checked: a sleep is never shorter than asked for.

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/

#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#include <stdio.h>

#if defined(SDLOP_WEB)
#include "video/web/sdlop_web_host.h"
#endif

#define WATCH_SLEEP_MS 5

/* A sleep must not come back early, not even a sub-millisecond one: setTimeout()
 * takes whole milliseconds, so a fractional delay would fire sooner than asked -
 * which is why the runtime re-arms the timer until its own clock agrees
 * (SDLOP_SLEEP_UNTIL_NS promises "on or after"). 20 short sleeps, 1.7 ms each.
 */
#define SHORT_SLEEP_NS 1700000ull
#define SHORT_SLEEPS 20
#define SHORT_SLEEP_EARLY_NS 1500000ull /* clearly short, above clock granularity */

static int failures;
static int watch_delays;
static Uint64 watch_slept_ns;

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

/* A watch that sleeps: the debounce shape. It runs inside SDL_PushEvent(). */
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

/* The queue may also hold window events (exposed, resized, ...): wait for a
 * key and ignore the rest, like a real app does. */
static bool wait_for_key(SDL_Event *event, int timeout_ms)
{
    const Uint64 deadline = SDL_GetTicks() + (Uint64)timeout_ms;
    for (;;) {
        const Uint64 now = SDL_GetTicks();
        if (now >= deadline) {
            return false;
        }
        if (!SDL_WaitEventTimeout(event, (Sint32)(deadline - now))) {
            return false;
        }
        if (event->type == SDL_EVENT_KEY_DOWN) {
            return true;
        }
        LOGF("test_web_dom_sleep: ignoring event type 0x%x while waiting for a key",
             (unsigned)event->type);
    }
}

static bool push_key_from_c(void)
{
    SDL_Event event;
    SDL_zero(event);
    event.type = SDL_EVENT_KEY_DOWN;
    event.key.key = SDLK_A;
    event.key.scancode = SDL_SCANCODE_A;
    if (!SDL_PushEvent(&event)) {
        LOGF("FAIL: SDL_PushEvent: %s", SDL_GetError());
        return false;
    }
    return true;
}

int main(void)
{
    if (!SDL_Init(SDL_INIT_VIDEO)) {
        LOGF("FAIL: SDL_Init: %s", SDL_GetError());
        return 1;
    }
    SDL_Window *window = SDL_CreateWindow("DOM-context sleep", 160, 120, 0);
    if (!window) {
        LOGF("FAIL: SDL_CreateWindow: %s", SDL_GetError());
        SDL_Quit();
        return 1;
    }
    const bool is_web = SDL_strcmp(SDL_GetCurrentVideoDriver(), "web") == 0;
    LOGF("test_web_dom_sleep: driver = %s", SDL_GetCurrentVideoDriver());

    /* the sleep contract, measured from C: nothing shorter than asked for */
    int short_sleeps = 0;
    int short_early = 0;
    for (int i = 0; i < SHORT_SLEEPS; i++) {
        const Uint64 before = SDL_GetTicksNS();
        SDL_DelayNS(SHORT_SLEEP_NS);
        const Uint64 took = SDL_GetTicksNS() - before;
        short_sleeps++;
        if (took < SHORT_SLEEP_EARLY_NS) {
            short_early++;
        }
    }
    LOGF("test_web_dom_sleep: %d x SDL_DelayNS(%.1f ms), %d returned early",
         short_sleeps, (double)SHORT_SLEEP_NS / 1e6, short_early);

    if (!SDL_AddEventWatch(slow_watch, NULL)) {
        LOGF("FAIL: SDL_AddEventWatch: %s", SDL_GetError());
        SDL_DestroyWindow(window);
        SDL_Quit();
        return 1;
    }

    /* ---- phase 1: the event is pushed from C, so the watch sleeps inside
     * SDL_PushEvent() on the app's own stack (both environments) ---- */
    SDL_Event event;
    const int delays_before = watch_delays;
    const bool pushed = push_key_from_c();
    const bool got = wait_for_key(&event, 1000);
    CHECK(pushed, "the event could be pushed");
    CHECK(got, "the pushed key event arrived");
    CHECK(got && event.key.key == SDLK_A, "the event that arrived is the pushed key");
    CHECK(watch_delays == delays_before + 1,
          "the watch ran once for the pushed event (%d of %d)", watch_delays, delays_before + 1);
    CHECK(watch_slept_ns >= (Uint64)WATCH_SLEEP_MS * 900000ull,
          "the watch's SDL_Delay(%d) really waited (%.2f ms)", WATCH_SLEEP_MS,
          (double)watch_slept_ns / 1e6);

#if defined(SDLOP_WEB)
    /* ---- phase 2: the same thing, but the event has to come from the page,
     * which is a call into the module that is not the app's main loop ---- */
    if (is_web && sdlop_host_available()) {
        const int key_delays_before = watch_delays;
        const Uint64 t0 = SDL_GetTicksNS();
        /* The page dispatches the key: the DOM listener calls into the module,
         * the watch sleeps inside it. Done synchronously from here so it works
         * with and without JSPI - a dispatch the page has to schedule with
         * setTimeout() could never run while a blocking loop owns the thread. */
        sdlop_host_eval(
            "window.dispatchEvent(new KeyboardEvent('keydown',"
            "  { code: 'KeyB', key: 'b', keyCode: 66, bubbles: true }));");

        /* the handler has pushed the event by the time the dispatch returns,
         * since its sleep spins; the wait is what a real app does anyway */
        const bool got_dom = wait_for_key(&event, 1000);
        const Uint64 waited_ns = SDL_GetTicksNS() - t0;
        CHECK(got_dom, "the key event dispatched by the page arrived");
        CHECK(got_dom && event.key.key == SDLK_B, "the event from the page is the key it sent");
        CHECK(watch_delays == key_delays_before + 1,
              "the watch ran once for the page's event (%d of %d)",
              watch_delays, key_delays_before + 1);
        LOGF("test_web_dom_sleep: the page's key arrived after %.0f ms, "
             "the watch slept inside it", (double)waited_ns / 1e6);

        /* ---- phase 3: a press and its release, dispatched back to back. The
         * press runs a watch that sleeps, the release's watch does not: if that
         * sleep were a suspension the release would be pushed while the press
         * is still inside SDL_PushEvent(), and the app would see the two the
         * wrong way round - a debouncing watch would leave the key stuck down.
         * The pushing thread is not allowed to be left, which is why a sleep in
         * a DOM handler spins instead of yielding. ---- */
        const int order_delays_before = watch_delays;
        sdlop_host_eval(
            "window.dispatchEvent(new KeyboardEvent('keydown',"
            "  { code: 'KeyC', key: 'c', keyCode: 67, bubbles: true }));"
            "window.dispatchEvent(new KeyboardEvent('keyup',"
            "  { code: 'KeyC', key: 'c', keyCode: 67, bubbles: true }));");
        int seen_up = 0;
        int seen_down = 0;
        bool order_ok = true;
        const Uint64 order_deadline = SDL_GetTicks() + 2000;
        while ((seen_up + seen_down) < 2 && SDL_GetTicks() < order_deadline) {
            const Uint64 now = SDL_GetTicks();
            if (!SDL_WaitEventTimeout(&event, (Sint32)(order_deadline - now))) {
                break;
            }
            if (event.type == SDL_EVENT_KEY_UP) {
                /* a release before its press means the press' sleeping watch
                 * did not finish inside its own SDL_PushEvent() */
                if (seen_down == 0) {
                    order_ok = false;
                }
                seen_up++;
            } else if (event.type == SDL_EVENT_KEY_DOWN) {
                seen_down++;
            }
        }
        CHECK(seen_up == 1 && seen_down == 1,
              "both the release and the press arrived (%d up, %d down)", seen_up, seen_down);
        CHECK(order_ok, "the press came before the release (downs %d, ups %d)",
              seen_down, seen_up);
        CHECK(watch_delays == order_delays_before + 1,
              "only the press ran the sleeping watch (%d of %d)",
              watch_delays, order_delays_before + 1);
        LOGF("test_web_dom_sleep: the press and the release arrived in dispatch order "
             "(watch delays %d)", watch_delays);
    } else {
        LOGF("test_web_dom_sleep: no DOM (node): only phase 1 applies");
    }
#endif

    SDL_RemoveEventWatch(slow_watch, NULL);
    SDL_DestroyWindow(window);
    SDL_Quit();

    CHECK(short_early == 0,
          "%d of %d short sleeps came back before %.1f ms (a truncating timer)",
          short_early, short_sleeps, (double)SHORT_SLEEP_NS / 1e6);

    if (failures) {
        LOGF("test_web_dom_sleep: FAIL (%d checks)", failures);
        return 1;
    }
    LOGF("test_web_dom_sleep: PASS");
    return 0;
}
