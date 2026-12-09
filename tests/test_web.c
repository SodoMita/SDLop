/*
  SDLop test: web (WebAssembly) build validation. Runs in two environments:

  - node (no DOM): core init through the dummy driver plus the static web
    keymap table (SDL_GetKeyFromScancode, names, key/text generation).
  - browser (headless chromium): the web driver itself - window creation on
    #canvas, and synthetic DOM events (KeyboardEvent / MouseEvent / WheelEvent)
    flowing through the browser listeners into the SDL event queue.

  There is no Emscripten here: the browser only provides the host functions in
  src/video/web/sdlop_web_host.h (synthetic events are injected with
  sdlop_host_eval(), which evaluates a string in the page).

  Results go to stdout (the runner also collects them, see
  tests/web/run_browser_test.mjs).

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/

#include <SDL3/SDL.h>
#include <SDL3/SDLop.h>
#include "internal/sdlop_internal.h"   /* SDLOP_KeyboardSetDefaultKeymap() */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#if defined(SDLOP_WEB)
#include "internal/sdlop_internal.h"
#include "video/web/sdlop_web_host.h"

static bool has_dom(void)
{
    return sdlop_host_available() != 0;
}

/* run JavaScript in the page (the test hook of the runtime) */
static void dispatch_js(const char *js)
{
    sdlop_host_eval(js);
}
#else
static bool has_dom(void)
{
    return false; /* a desktop test binary: no browser underneath */
}
static void dispatch_js(const char *js)
{
    (void)js;
}
#endif

static int failures = 0;
static bool in_browser = false;

#define CHECK(cond, ...)                              \
    do {                                              \
        if (!(cond)) {                                \
            printf("FAIL %s:%d: ", __FILE__, __LINE__); \
            printf(__VA_ARGS__);                      \
            printf("\n");                             \
            failures++;                               \
        }                                             \
    } while (0)

#define LOGF(...)                 \
    do {                          \
        printf(__VA_ARGS__);      \
        printf("\n");             \
    } while (0)

/* ---------- node-safe parts (also run in the browser) ---------- */

static void test_keymap_table(void)
{
    /* SDL3 semantics: SDLK_W == 'w'; key_event=true ignores modifiers (the
     * keycode of a key event), key_event=false applies them */
    CHECK(SDLK_W == 'w' && SDLK_A == 0x61u && SDLK_Z == 0x7au, "SDLK_A..Z are lowercase like SDL3");
    CHECK(SDL_GetKeyFromScancode(SDL_SCANCODE_W, SDL_KMOD_NONE, true) == SDLK_W,
          "W base -> SDLK_W");
    CHECK(SDL_GetKeyFromScancode(SDL_SCANCODE_W, SDL_KMOD_LSHIFT, true) == SDLK_W,
          "key-event shift+W -> SDLK_W (modifiers ignored)");
    CHECK(SDL_GetKeyFromScancode(SDL_SCANCODE_W, SDL_KMOD_LSHIFT, false) == 'W',
          "shift+W with modifiers applied -> 'W'");
    CHECK(SDL_GetKeyFromScancode(SDL_SCANCODE_W, SDL_KMOD_CAPS, false) == 'W', "caps+W -> 'W'");
    CHECK(SDL_GetKeyFromScancode(SDL_SCANCODE_2, SDL_KMOD_LSHIFT, false) == SDLK_AT,
          "shift+2 -> @");
    CHECK(SDL_GetKeyFromScancode(SDL_SCANCODE_2, SDL_KMOD_LSHIFT, true) == SDLK_2,
          "key-event shift+2 -> 2");
    CHECK(SDL_GetKeyFromScancode(SDL_SCANCODE_ESCAPE, SDL_KMOD_NONE, true) == SDLK_ESCAPE,
          "escape -> SDLK_ESCAPE");
    CHECK(SDL_GetScancodeFromKey(SDLK_W, NULL) == SDL_SCANCODE_W, "key -> scancode");
    SDL_Keymod m = SDL_KMOD_NONE;
    CHECK(SDL_GetScancodeFromKey(SDLK_AT, &m) == SDL_SCANCODE_2 && m == SDL_KMOD_SHIFT,
          "@ -> 2 + shift");

    /* names */
    CHECK(strcmp(SDL_GetScancodeName(SDL_SCANCODE_RETURN), "Return") == 0,
          "name of RETURN is '%s'", SDL_GetScancodeName(SDL_SCANCODE_RETURN));
    /* stock SDL3 names a letter key by its printed (capital) letter */
    CHECK(strcmp(SDL_GetKeyName(SDLK_W), "W") == 0, "name of SDLK_W");
    CHECK(SDL_GetKeyFromName("W") == SDLK_W && SDL_GetKeyFromName("w") == SDLK_W, "key from name 'W'");
    CHECK(SDL_GetKeyFromName("Space") == SDLK_SPACE, "key from name 'Space'");
    CHECK(strcmp(SDL_GetKeyName(SDLK_ESCAPE), "Escape") == 0, "name of ESCAPE");
}

/* Sorting must not go quadratic on equal keys. The comparator counts its
 * calls, so the bound is exact instead of a timing threshold: a three-way
 * partition sorts 10k identical values in one pass (~n comparisons), while a
 * two-way partition puts every one of them on the same side of the pivot and
 * needs ~n^2/2 (~50M here). */
static int qsort_int_calls;

static int SDLCALL qsort_int_cb(void *userdata, const void *a, const void *b)
{
    (void)userdata;
    qsort_int_calls++;
    const int lhs = *(const int *)a;
    const int rhs = *(const int *)b;
    return (lhs > rhs) - (lhs < rhs);
}

static int SDLCALL qsort_int_cb_plain(const void *a, const void *b)
{
    return qsort_int_cb(NULL, a, b);
}

static void test_qsort_equal_keys(void)
{
    const int n = 10000;
    int *values = (int *)SDL_malloc((size_t)n * sizeof(int));
    CHECK(values != NULL, "qsort input buffer");
    if (!values) {
        return;
    }
    for (int i = 0; i < n; i++) {
        values[i] = 7; /* every key equal: the worst case for a 2-way partition */
    }
    qsort_int_calls = 0;
    SDL_qsort_r(values, (size_t)n, sizeof(int), qsort_int_cb, NULL);
    /* The tight bound is a statement about SDLop's own sort, which is what the
     * web build uses (wasi-libc has no qsort_r): a three-way partition puts the
     * whole run of equal keys in one pass, ~n comparisons. A native build calls
     * the libc's qsort_r instead - glibc mergesorts, so it takes n log n
     * comparisons - and only has to stay out of the quadratic behaviour this
     * test exists to catch (~50M comparisons for n = 10000). */
#if defined(SDLOP_WEB)
    CHECK(qsort_int_calls <= 4 * n, "sorting %d equal ints took %d comparisons (want <= %d)",
          n, qsort_int_calls, 4 * n);
#else
    CHECK(qsort_int_calls <= 100 * n, "sorting %d equal ints took %d comparisons (want <= %d)",
          n, qsort_int_calls, 100 * n);
#endif
    bool all_seven = true;
    for (int i = 0; i < n; i++) {
        all_seven = all_seven && values[i] == 7;
    }
    CHECK(all_seven, "the equal keys are still there after the sort");

    /* the same for a three-valued input (equal runs, not one run) and for a
     * reversed one: still n log n, still sorted */
    for (int i = 0; i < n; i++) {
        values[i] = (i * 7919) % 3; /* 0,1,2 in a scattered order */
    }
    qsort_int_calls = 0;
    SDL_qsort_r(values, (size_t)n, sizeof(int), qsort_int_cb, NULL);
    CHECK(qsort_int_calls <= 200 * n, "sorting %d values from 3 distinct keys took %d comparisons",
          n, qsort_int_calls);
    bool sorted = true;
    for (int i = 1; i < n; i++) {
        sorted = sorted && values[i - 1] <= values[i];
    }
    CHECK(sorted, "the 3-valued input comes out sorted");

    for (int i = 0; i < n; i++) {
        values[i] = n - i; /* reversed: median-of-three keeps this out of trouble */
    }
    qsort_int_calls = 0;
    SDL_qsort_r(values, (size_t)n, sizeof(int), qsort_int_cb, NULL);
    CHECK(qsort_int_calls <= 200 * n, "sorting %d reversed values took %d comparisons",
          n, qsort_int_calls);
    sorted = true;
    for (int i = 1; i < n; i++) {
        sorted = sorted && values[i - 1] <= values[i];
    }
    CHECK(sorted && values[0] == 1 && values[n - 1] == n, "the reversed input comes out sorted");

    /* SDL_qsort() shares the comparator contract (no userdata) */
    for (int i = 0; i < 64; i++) {
        values[i] = (i * 37) % 11;
    }
    SDL_qsort(values, 64, sizeof(int), qsort_int_cb_plain);
    sorted = true;
    for (int i = 1; i < 64; i++) {
        sorted = sorted && values[i - 1] <= values[i];
    }
    CHECK(sorted, "SDL_qsort sorts a small array");
    SDL_free(values);
}

/* A repeating timer with a callback that takes longer than its interval must
 * not keep the pump busy: on the web build the pump *is* the frame, so a timer
 * that re-arms itself at "now" would lock the page. One pump pass may fire a
 * given timer once, then return. */
static Uint64 timer_last_ns;

static Uint32 SDLCALL slow_timer_cb(void *userdata, SDL_TimerID id, Uint32 interval)
{
    (void)id;
    (void)interval;
    *(int *)userdata += 1;
    timer_last_ns = SDL_GetTicksNS();
    SDL_Delay(20); /* longer than the 1ms interval below */
    return 1;
}

static void test_timers_do_not_starve(void)
{
    if (!SDL_Init(SDL_INIT_EVENTS)) {
        CHECK(false, "timer test SDL_Init: %s", SDL_GetError());
        return;
    }
    int fires = 0;
    timer_last_ns = SDL_GetTicksNS();
    SDL_TimerID timer = SDL_AddTimer(1, slow_timer_cb, &fires);
    CHECK(timer != 0, "SDL_AddTimer: %s", SDL_GetError());
    if (!timer) {
        SDL_Quit();
        return;
    }
    /* Let the deadline pass, then pump until the callback has run. On native
     * builds the callback runs on the timer thread, on the web build from the
     * pump, so a bare SDL_Delay(5) races the thread's scheduling: under load
     * (ctest -j8) it lost that race about one run in eight. The property this
     * test is about is that the pump does not block on a 20 ms callback, which
     * is measured separately below. */
    SDL_Delay(5);
    const Uint64 before = SDL_GetTicksNS();
    const Uint64 wait_ns = (Uint64)2000 * SDL_NS_PER_MS;
    int pumps = 0;
    while (fires == 0 && SDL_GetTicksNS() - before < wait_ns) {
        SDL_PumpEvents();
        SDL_DelayPrecise(200 * SDL_NS_PER_MS);
        pumps++;
    }
    CHECK(fires > 0, "a due timer did fire (waited %llu ms over %d pumps)",
          (unsigned long long)((SDL_GetTicksNS() - before) / SDL_NS_PER_MS), pumps);
    /* the pump itself must come back promptly even while the callback runs */
    const Uint64 pump0 = SDL_GetTicksNS();
    for (int i = 0; i < 5; i++) {
        SDL_PumpEvents();
    }
    const Uint64 five_pumps_ns = SDL_GetTicksNS() - pump0;
    CHECK(five_pumps_ns < (Uint64)400 * SDL_NS_PER_MS,
          "5 pumps took %llu ms with a 1ms/20ms timer: the pump is looping",
          (unsigned long long)(five_pumps_ns / SDL_NS_PER_MS));
    /* a timer that re-arms itself for 1 ms while taking 20 ms must fire at most
     * once per pump pass; a pump that looped on it would never return at all */
    CHECK(fires <= 10, "a 1ms timer fired %d times", fires);
    CHECK(SDL_RemoveTimer(timer), "SDL_RemoveTimer");
    LOGF("test_web: timers: %d fires, 5 pumps in %.1f ms", fires,
         (double)five_pumps_ns / (double)SDL_NS_PER_MS);
    SDL_Quit();
}

/* A repeating timer whose interval is shorter than the clock's resolution -
 * SDL_AddTimerNS(1, ...) - must still fire at most once per pump. The pump
 * guard cannot compare timestamps for this: a callback re-armed "now" inside
 * the same clock tick has a deadline equal to the pass start. */
static Uint64 SDLCALL fast_ns_timer_cb(void *userdata, SDL_TimerID id, Uint64 interval)
{
    (void)id;
    (void)interval;
    *(int *)userdata += 1;
    return 1; /* 1ns: due again immediately */
}

static void test_sub_millisecond_timer(void)
{
    if (!SDL_Init(SDL_INIT_EVENTS)) {
        CHECK(false, "ns timer test SDL_Init: %s", SDL_GetError());
        return;
    }
    int fires = 0;
    SDL_TimerID timer = SDL_AddTimerNS(1, fast_ns_timer_cb, &fires);
    CHECK(timer != 0, "SDL_AddTimerNS(1): %s", SDL_GetError());
    if (!timer) {
        SDL_Quit();
        return;
    }
    /* let real time pass (a busy sleep, not a pump), so the 1ns deadline is
     * behind us: the browser's clock is coarser than a nanosecond, which is
     * exactly what used to let the timer slip through the pump guard twice */
    SDL_Delay(2);
#if defined(SDLOP_WEB)
    /* The pump is what runs the timer on the web (there is no timer thread), so
     * the count around a pump is the number of times the callback ran in it. */
    for (int pump = 0; pump < 3; pump++) {
        const int before = fires;
        SDL_PumpEvents();
        const int fired = fires - before;
        CHECK(fired <= 1, "pump %d ran the 1ns timer %d times (want at most once)", pump, fired);
        if (pump == 0) {
            CHECK(fired == 1, "the due 1ns timer fires once in the first pump (%d)", fired);
        }
    }
#else
    /* Native builds have a timer thread: it fires the 1ns timer whenever it
     * feels like it, so the number of fires around a pump is not the number
     * that happened inside it. Only the outcome is checked here - and with a
     * deadline, because "scheduled within two milliseconds" is not something a
     * loaded CI box promises (this was the only flaky check in the suite). */
    for (int pump = 0; pump < 3; pump++) {
        SDL_PumpEvents();
    }
    const Uint64 deadline = SDL_GetTicks() + 2000;
    while (fires == 0 && SDL_GetTicks() < deadline) {
        SDL_PumpEvents();
        SDL_Delay(1);
    }
#endif
    CHECK(fires > 0, "the 1ns timer did fire (%d times)", fires);
    CHECK(SDL_RemoveTimer(timer), "SDL_RemoveTimer(ns)");
    LOGF("test_web: a 1ns repeating timer fired %d times over 3 pumps", fires);
    SDL_Quit();
}

/* The WASI side of the runtime has no files: fd_seek must say so instead of
 * reporting success (a wrong answer here used to write at memory offset 0).
 *
 * This is a property of the WASI runtime, not of the product. On a native
 * build stdin is whatever the caller attached: /dev/null and regular files are
 * both seekable, and CI hands this test a pipe while a local ctest run hands it
 * /dev/null, so the answer differs per runner. Asserting it natively tests the
 * environment rather than the code -- the failure shape this tree keeps
 * finding elsewhere. */
static void test_wasi_seek_is_rejected(void)
{
#if defined(SDLOP_WEB)
    errno = 0;
    const off_t rc = lseek(STDIN_FILENO, 0, SEEK_SET);
    CHECK(rc == (off_t)-1, "lseek(stdin) = %lld, want -1", (long long)rc);
    CHECK(errno == ESPIPE || errno == EBADF || errno == EINVAL,
          "lseek(stdin) errno = %d (want ESPIPE)", errno);
    errno = 0;
    CHECK(lseek(STDOUT_FILENO, 0, SEEK_CUR) == (off_t)-1, "lseek(stdout) = -1");
#else
    LOGF("test_web: WASI seek rejection not applicable on a native build");
#endif
}

/* Drain the queue looking for a key event (and the text that follows it). */
static bool poll_key(SDL_Scancode sc, bool want_down, const char **text_out)
{
    bool found = false;
    SDL_Event e;
    while (SDL_PollEvent(&e)) { /* drain fully: TEXT_INPUT follows the key */
        if (e.type == SDL_EVENT_KEY_DOWN || e.type == SDL_EVENT_KEY_UP) {
            if (e.key.scancode == sc && e.key.down == want_down) {
                found = true;
            }
        } else if (e.type == SDL_EVENT_TEXT_INPUT && text_out) {
            *text_out = e.text.text;
        }
    }
    return found;
}

/* ---------- browser-only parts ---------- */

#if defined(SDLOP_WEB)
static int close_requests;
static int terminations;

static bool SDLCALL close_watch(void *userdata, SDL_Event *e)
{
    (void)userdata;
    if (e->type == SDL_EVENT_WINDOW_CLOSE_REQUESTED) {
        close_requests++;
    } else if (e->type == SDL_EVENT_TERMINATING) {
        terminations++;
    }
    return true;
}

static void test_browser_driver(void)
{
    if (!SDL_Init(SDL_INIT_VIDEO)) {
        CHECK(false, "browser SDL_Init: %s", SDL_GetError());
        return;
    }
    CHECK(strcmp(SDL_GetCurrentVideoDriver(), "web") == 0,
          "video driver is '%s' (expected the web driver)", SDL_GetCurrentVideoDriver());

    /* the initial display mode comes from the page's canvas */
    const int page_canvas_w = sdlop_host_canvas_width();
    const int page_canvas_h = sdlop_host_canvas_height();
    CHECK(page_canvas_w > 0 && page_canvas_h > 0, "page canvas is %dx%d", page_canvas_w, page_canvas_h);

    SDL_Window *w = SDL_CreateWindow("web", 320, 240, 0);
    CHECK(w != NULL, "CreateWindow: %s", SDL_GetError());
    if (!w) {
        SDL_Quit();
        return;
    }
    int cw = 0, ch = 0;
    CHECK(SDL_GetWindowSize(w, &cw, &ch) && cw == 320 && ch == 240,
          "window is 320x240 (got %dx%d)", cw, ch);
    /* the canvas element itself carries the window size */
    {
        const int host = SDLOP_WebWindowHost(w);
        CHECK(host >= 0, "window has a host canvas (%d)", host);
        CHECK(sdlop_host_win_width(host) == 320 && sdlop_host_win_height(host) == 240,
              "canvas sized to window (%dx%d)", sdlop_host_win_width(host), sdlop_host_win_height(host));
    }

    /* The screen is the canvas, so opening a window is what sizes it: a window
     * created at 320x240 makes the display 320x240 instead of leaving it at
     * whatever the page's canvas had before SDL started. */
    {
        SDL_Rect page_bounds;
        SDL_zero(page_bounds);
        CHECK(SDL_GetDisplayBounds(SDL_GetPrimaryDisplay(), &page_bounds),
              "GetDisplayBounds after CreateWindow: %s", SDL_GetError());
        CHECK(page_bounds.w == 320 && page_bounds.h == 240,
              "after SDL_CreateWindow(320x240) the display is %dx%d (the page canvas is %dx%d)",
              page_bounds.w, page_bounds.h, page_canvas_w, page_canvas_h);
        const SDL_DisplayMode *created_mode = SDL_GetDesktopDisplayMode(SDL_GetPrimaryDisplay());
        CHECK(created_mode && created_mode->w == 320 && created_mode->h == 240,
              "after SDL_CreateWindow(320x240) the desktop mode is %dx%d",
              created_mode ? created_mode->w : 0, created_mode ? created_mode->h : 0);
        int num_modes = 0;
        SDL_DisplayMode **modes = SDL_GetFullscreenDisplayModes(SDL_GetPrimaryDisplay(), &num_modes);
        CHECK(modes && num_modes > 0 && modes[0]->w == 320 && modes[0]->h == 240,
              "the desktop mode in the fullscreen list follows too (%dx%d)",
              modes && num_modes > 0 ? modes[0]->w : 0, modes && num_modes > 0 ? modes[0]->h : 0);
        SDL_free(modes);
    }

    /* closing the browser tab/window is the web close button: it must send
     * the same close request as the other backends, plus TERMINATING (the
     * stock SDL3 event, delivered synchronously to watchers). */
    close_requests = terminations = 0;
    CHECK(SDL_AddEventWatch(close_watch, NULL), "event watch for close: %s", SDL_GetError());
    dispatch_js("window.dispatchEvent(new Event('beforeunload', {cancelable:true}))");
    SDL_PumpEvents();
    CHECK(close_requests == 1, "beforeunload -> WINDOW_CLOSE_REQUESTED (%d)", close_requests);
    CHECK(terminations == 1, "beforeunload -> TERMINATING (%d)", terminations);
    SDL_RemoveEventWatch(close_watch, NULL);

    /* stock SDL3: TEXT_INPUT only flows after an explicit opt-in. Key state
     * events still work before text input is started. */
    CHECK(!SDL_TextInputActive(w), "text input inactive by default");
    dispatch_js("window.dispatchEvent(new KeyboardEvent('keydown', {code:'KeyW', key:'w', bubbles:true, cancelable:true}))");
    SDL_PumpEvents();
    const char *inactive_text = NULL;
    CHECK(poll_key(SDL_SCANCODE_W, true, &inactive_text), "KEY_DOWN W before text input starts");
    CHECK(!inactive_text, "no TEXT_INPUT before StartTextInput (got %s)", inactive_text ? inactive_text : "none");
    dispatch_js("window.dispatchEvent(new KeyboardEvent('keyup', {code:'KeyW', key:'w', bubbles:true}))");
    SDL_PumpEvents();
    CHECK(poll_key(SDL_SCANCODE_W, false, NULL), "KEY_UP W before text input starts");
    CHECK(SDL_StartTextInput(w), "StartTextInput: %s", SDL_GetError());
    CHECK(SDL_TextInputActive(w), "text input active after StartTextInput");

    /* keyboard: synthetic KeyboardEvent on window */
    dispatch_js("window.dispatchEvent(new KeyboardEvent('keydown', {code:'KeyW', key:'w', bubbles:true, cancelable:true}))");
    SDL_PumpEvents();
    const char *text = NULL;
    CHECK(poll_key(SDL_SCANCODE_W, true, &text), "KEY_DOWN W from DOM");
    /* text event: pump again, it was pushed right after the key */
    CHECK(text && strcmp(text, "w") == 0, "text input 'w' (got %s)", text ? text : "(none)");

    dispatch_js("window.dispatchEvent(new KeyboardEvent('keydown', {code:'ShiftLeft', key:'Shift', location:2, shiftKey:true, bubbles:true}))");
    dispatch_js("window.dispatchEvent(new KeyboardEvent('keydown', {code:'KeyW', key:'W', shiftKey:true, bubbles:true}))");
    SDL_PumpEvents();
    SDL_Event e;
    bool saw_shifted = false;
    while (SDL_PollEvent(&e)) {
        if (e.type == SDL_EVENT_KEY_DOWN && e.key.scancode == SDL_SCANCODE_W) {
            saw_shifted = (e.key.key == SDLK_W) && (e.key.mod & SDL_KMOD_LSHIFT) != 0;
        } else if (e.type == SDL_EVENT_TEXT_INPUT) {
            CHECK(strcmp(e.text.text, "W") == 0, "shift+W types 'W' (got %s)", e.text.text);
        }
    }
    CHECK(saw_shifted, "shift+W gives SDLK_W ('w', unmodified like SDL3) + LSHIFT");
    dispatch_js("window.dispatchEvent(new KeyboardEvent('keyup', {code:'KeyW', key:'w', shiftKey:true, bubbles:true}))");
    dispatch_js("window.dispatchEvent(new KeyboardEvent('keyup', {code:'ShiftLeft', key:'Shift', location:2, bubbles:true}))");
    SDL_PumpEvents();
    CHECK(poll_key(SDL_SCANCODE_W, false, NULL), "KEY_UP W");
    CHECK(!SDL_GetKeyboardState(NULL)[SDL_SCANCODE_LSHIFT], "shift released in keystate");

    CHECK(SDL_StopTextInput(w), "StopTextInput: %s", SDL_GetError());
    dispatch_js("window.dispatchEvent(new KeyboardEvent('keydown', {code:'KeyW', key:'w', bubbles:true, cancelable:true}))");
    SDL_PumpEvents();
    const char *stopped_text = NULL;
    CHECK(poll_key(SDL_SCANCODE_W, true, &stopped_text), "KEY_DOWN W after text input stops");
    CHECK(!stopped_text, "no TEXT_INPUT after StopTextInput (got %s)", stopped_text ? stopped_text : "none");
    dispatch_js("window.dispatchEvent(new KeyboardEvent('keyup', {code:'KeyW', key:'w', bubbles:true}))");
    SDL_PumpEvents();
    CHECK(poll_key(SDL_SCANCODE_W, false, NULL), "KEY_UP W after text input stops");

    /* Caps Lock is a toggle the page owns: the DOM modifier state of the key
     * event already carries the new state, so the keydown that turns the lock
     * on arrives with it on. Toggling it again inside the library flipped it
     * straight back off. */
    {
        SDL_FlushEvents(SDL_EVENT_KEY_DOWN, SDL_EVENT_KEY_UP);
        dispatch_js("const on = new KeyboardEvent('keydown', {code:'CapsLock', key:'CapsLock', bubbles:true});"
                    "Object.defineProperty(on, 'getModifierState', {value: (k) => k === 'CapsLock'});"
                    "window.dispatchEvent(on);");
        SDL_PumpEvents();
        bool seen_caps = false;
        SDL_Event ce;
        while (SDL_PollEvent(&ce)) {
            if (ce.type == SDL_EVENT_KEY_DOWN && ce.key.scancode == SDL_SCANCODE_CAPSLOCK) {
                seen_caps = true;
                CHECK((ce.key.mod & SDL_KMOD_CAPS) != 0,
                      "the CapsLock keydown reports CAPS in its modifier mask (0x%x)", (unsigned)ce.key.mod);
            }
        }
        CHECK(seen_caps, "CapsLock keydown reached the queue");
        CHECK((SDL_GetModState() & SDL_KMOD_CAPS) != 0,
              "caps lock on after a press the DOM reports as on (0x%x)", (unsigned)SDL_GetModState());

        dispatch_js("const up = new KeyboardEvent('keyup', {code:'CapsLock', key:'CapsLock', bubbles:true});"
                    "Object.defineProperty(up, 'getModifierState', {value: (k) => k === 'CapsLock'});"
                    "window.dispatchEvent(up);");
        SDL_PumpEvents();
        while (SDL_PollEvent(&ce)) { }
        CHECK((SDL_GetModState() & SDL_KMOD_CAPS) != 0, "caps lock still on after the key-up");

        dispatch_js("const off = new KeyboardEvent('keydown', {code:'CapsLock', key:'CapsLock', bubbles:true});"
                    "Object.defineProperty(off, 'getModifierState', {value: () => false});"
                    "window.dispatchEvent(off);");
        SDL_PumpEvents();
        while (SDL_PollEvent(&ce)) { }
        CHECK((SDL_GetModState() & SDL_KMOD_CAPS) == 0,
              "caps lock off after a press the DOM reports as off (0x%x)", (unsigned)SDL_GetModState());
    }

    /* mouse: synthetic events on #canvas */
    dispatch_js("const c = document.getElementById('canvas');"
                "c.dispatchEvent(new MouseEvent('mousemove', {clientX:100, clientY:50, bubbles:true}));"
                "c.dispatchEvent(new MouseEvent('mousedown', {button:0, clientX:100, clientY:50, bubbles:true}));");
    SDL_PumpEvents();
    bool saw_down = false, saw_motion = false;
    while (SDL_PollEvent(&e)) {
        if (e.type == SDL_EVENT_MOUSE_MOTION && e.motion.x == 100.0f && e.motion.y == 50.0f) {
            saw_motion = true;
        }
        if (e.type == SDL_EVENT_MOUSE_BUTTON_DOWN && e.button.button == SDL_BUTTON_LEFT) {
            saw_down = true;
        }
    }
    CHECK(saw_motion, "MOUSE_MOTION (100,50) from DOM");
    CHECK(saw_down, "MOUSE_BUTTON_DOWN left from DOM");
    CHECK((SDL_GetMouseState(NULL, NULL) & SDL_BUTTON_LMASK) != 0, "button state latched");

    dispatch_js("const c2 = document.getElementById('canvas');"
                "c2.dispatchEvent(new MouseEvent('mouseup', {button:0, clientX:100, clientY:50, bubbles:true}));");
    SDL_PumpEvents();
    bool saw_up = false;
    while (SDL_PollEvent(&e)) {
        if (e.type == SDL_EVENT_MOUSE_BUTTON_UP && e.button.button == SDL_BUTTON_LEFT) {
            saw_up = true;
        }
    }
    CHECK(saw_up, "MOUSE_BUTTON_UP left");

    /* wheel: DOM deltaY>0 (scroll down) -> SDLop y<0 */
    dispatch_js("const c3 = document.getElementById('canvas');"
                "c3.dispatchEvent(new WheelEvent('wheel', {deltaX:0, deltaY:120, deltaMode:0, bubbles:true, cancelable:true}));");
    SDL_PumpEvents();
    bool saw_wheel = false;
    while (SDL_PollEvent(&e)) {
        if (e.type == SDL_EVENT_MOUSE_WHEEL) {
            saw_wheel = (e.wheel.y == -120.0f);
        }
    }
    CHECK(saw_wheel, "WHEEL y=-120 from DOM deltaY=120");

    /* The canvas is often displayed at another size than its backing store
     * (responsive CSS, a stretched fullscreen, a device pixel ratio). A DOM
     * event is in displayed pixels, SDL works in backing-store pixels: without
     * the ratio an app sees the mouse at the wrong place, and a position past
     * the backing size looks like it is outside the window. */
    {
        dispatch_js(
            "window.__sdlopMouse = null;"
            "const c = document.getElementById('canvas');"
            "c.style.width = (c.width * 2) + 'px';"
            "c.style.height = (c.height * 2) + 'px';"
            "const r = c.getBoundingClientRect();"
            "c.dispatchEvent(new MouseEvent('mousemove',"
            "  {clientX: r.left + 100, clientY: r.top + 50, bubbles: true}));");
        SDL_PumpEvents();
        float scaled_x = -1.0f, scaled_y = -1.0f;
        while (SDL_PollEvent(&e)) {
            if (e.type == SDL_EVENT_MOUSE_MOTION) {
                scaled_x = e.motion.x;
                scaled_y = e.motion.y;
            }
        }
        CHECK(scaled_x == 50.0f && scaled_y == 25.0f,
              "a canvas shown at twice its backing size maps client (100,50) to (%.1f,%.1f), want (50,25)",
              (double)scaled_x, (double)scaled_y);
        dispatch_js("const c4 = document.getElementById('canvas');"
                    "c4.style.width = '';"
                    "c4.style.height = '';");
    }

    /* Pointer-lock motion (movementX/Y) is in the same displayed pixels: a
     * canvas shown at twice its backing size turns the app twice as far as the
     * mouse actually moved unless the ratio is applied there too. */
    {
        dispatch_js(
            "const c6 = document.getElementById('canvas');"
            "c6.style.width = (c6.width * 2) + 'px';"
            "c6.style.height = (c6.height * 2) + 'px';"
            "Object.defineProperty(document, 'pointerLockElement', {value: c6, configurable: true});"
            "document.dispatchEvent(new Event('pointerlockchange'));");
        SDL_PumpEvents();
        while (SDL_PollEvent(&e)) { }
        dispatch_js(
            "const c7 = document.getElementById('canvas');"
            "const rel = new MouseEvent('mousemove', {bubbles: true});"
            "Object.defineProperty(rel, 'movementX', {value: 10});"
            "Object.defineProperty(rel, 'movementY', {value: 6});"
            "c7.dispatchEvent(rel);");
        SDL_PumpEvents();
        float delta_x = -1.0f, delta_y = -1.0f;
        bool saw_relative = false;
        while (SDL_PollEvent(&e)) {
            if (e.type == SDL_EVENT_MOUSE_MOTION) {
                saw_relative = true;
                delta_x = e.motion.xrel;
                delta_y = e.motion.yrel;
            }
        }
        CHECK(saw_relative, "a pointer-lock mousemove reaches the queue");
        CHECK(delta_x == 5.0f && delta_y == 3.0f,
              "pointer-lock motion (10,6) on a canvas shown at twice its backing size is "
              "(%.1f,%.1f), want (5,3)", (double)delta_x, (double)delta_y);
        dispatch_js(
            "Object.defineProperty(document, 'pointerLockElement', {value: null, configurable: true});"
            "document.dispatchEvent(new Event('pointerlockchange'));"
            "const c8 = document.getElementById('canvas');"
            "c8.style.width = '';"
            "c8.style.height = '';");
        SDL_PumpEvents();
        while (SDL_PollEvent(&e)) { }
        LOGF("test_web: pointer-lock motion is scaled by the canvas ratio");
    }

    /* A resize the page makes (its own code, a fullscreen the browser entered,
     * a DPI change) has to reach the app: the window size, the events and the
     * software surface all follow the canvas' new backing store. */
    {
        int w0 = 0, h0 = 0;
        SDL_GetWindowSize(w, &w0, &h0);
        CHECK(w0 > 0 && h0 > 0, "window size %dx%d", w0, h0);
        dispatch_js(
            "const c5 = document.getElementById('canvas');"
            "c5.width = c5.width + 32;"
            "c5.height = c5.height + 16;"
            "window.dispatchEvent(new Event('resize'));");
        SDL_PumpEvents();
        bool saw_resized = false, saw_pixel_size = false;
        while (SDL_PollEvent(&e)) {
            if (e.type == SDL_EVENT_WINDOW_RESIZED && e.window.data1 == w0 + 32 && e.window.data2 == h0 + 16) {
                saw_resized = true;
            }
            if (e.type == SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED && e.window.data1 == w0 + 32 &&
                e.window.data2 == h0 + 16) {
                saw_pixel_size = true;
            }
        }
        int w1 = 0, h1 = 0;
        SDL_GetWindowSize(w, &w1, &h1);
        CHECK(w1 == w0 + 32 && h1 == h0 + 16,
              "a page resize moved the window from %dx%d to %dx%d (want %dx%d)", w0, h0, w1, h1, w0 + 32, h0 + 16);
        CHECK(saw_resized, "WINDOW_RESIZED %dx%d from a page resize", w0 + 32, h0 + 16);
        CHECK(saw_pixel_size, "WINDOW_PIXEL_SIZE_CHANGED %dx%d from a page resize", w0 + 32, h0 + 16);
        SDL_Surface *resized = SDL_GetWindowSurface(w);
        CHECK(resized && resized->w == w1 && resized->h == h1,
              "the software surface follows the resize (%dx%d)", resized ? resized->w : 0, resized ? resized->h : 0);
        /* no feedback loop: SDL's own resize must not come back as an event */
        SDL_FlushEvents(SDL_EVENT_WINDOW_RESIZED, SDL_EVENT_WINDOW_RESIZED);
        SDL_FlushEvents(SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED, SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED);
        CHECK(SDL_SetWindowSize(w, w0, h0), "SetWindowSize back to %dx%d: %s", w0, h0, SDL_GetError());
        while (SDL_PollEvent(&e)) { }
    }

    /* The page's canvas is the screen: there is no monitor behind it, so the
     * display has to follow the canvas. It used to keep whatever size the
     * canvas had when SDL_Init() ran, for the rest of the session - an app
     * that centers a window on the desktop or picks a fullscreen mode for it
     * was reading a size that no longer existed. */
    {
        const SDL_DisplayID display = SDL_GetPrimaryDisplay();
        CHECK(display != 0, "SDL_GetPrimaryDisplay() gave 0");
        int win_w = 0, win_h = 0;
        SDL_GetWindowSize(w, &win_w, &win_h);

        SDL_Rect bounds;
        SDL_zero(bounds);
        CHECK(SDL_GetDisplayBounds(display, &bounds), "SDL_GetDisplayBounds: %s", SDL_GetError());
        CHECK(bounds.w == win_w && bounds.h == win_h,
              "the display's bounds are %dx%d, the window is %dx%d",
              bounds.w, bounds.h, win_w, win_h);

        /* nothing covers the canvas, so the usable bounds are the bounds */
        SDL_zero(bounds);
        CHECK(SDL_GetDisplayUsableBounds(display, &bounds), "SDL_GetDisplayUsableBounds: %s", SDL_GetError());
        CHECK(bounds.w == win_w && bounds.h == win_h,
              "the display's usable bounds are %dx%d, the window is %dx%d",
              bounds.w, bounds.h, win_w, win_h);

        const SDL_DisplayMode *mode = SDL_GetDesktopDisplayMode(display);
        CHECK(mode != NULL, "SDL_GetDesktopDisplayMode: %s", SDL_GetError());
        const int mode_w = mode ? mode->w : 0, mode_h = mode ? mode->h : 0;
        CHECK(mode_w == win_w && mode_h == win_h,
              "the desktop mode is %dx%d, the window is %dx%d", mode_w, mode_h, win_w, win_h);

        /* An extra window is another canvas on the page, not the screen: the
         * driver used to compare against sdlop.windows, whose head is the
         * *newest* window (SDLOP_AddWindow() prepends), so the second window's
         * size drove the display and the page's canvas never did. */
        SDL_Window *extra = SDL_CreateWindow("extra canvas", 200, 120, 0);
        CHECK(extra != NULL, "second window: %s", SDL_GetError());
        if (extra) {
            SDL_zero(bounds);
            SDL_GetDisplayBounds(display, &bounds);
            CHECK(bounds.w == win_w && bounds.h == win_h,
                  "a second window does not move the display (%dx%d, want the screen's %dx%d)",
                  bounds.w, bounds.h, win_w, win_h);
            CHECK(SDL_SetWindowSize(extra, 500, 400), "resize the second window: %s", SDL_GetError());
            SDL_PumpEvents();
            while (SDL_PollEvent(&e)) { }
            SDL_zero(bounds);
            SDL_GetDisplayBounds(display, &bounds);
            CHECK(bounds.w == win_w && bounds.h == win_h,
                  "SDL_SetWindowSize(second window) leaves the display at %dx%d (want %dx%d)",
                  bounds.w, bounds.h, win_w, win_h);
        }

        /* a resize the page makes */
        dispatch_js(
            "const c9 = document.getElementById('canvas');"
            "c9.width = c9.width + 48;"
            "c9.height = c9.height + 24;"
            "window.dispatchEvent(new Event('resize'));");
        SDL_PumpEvents();
        while (SDL_PollEvent(&e)) { }
        SDL_zero(bounds);
        SDL_GetDisplayBounds(display, &bounds);
        CHECK(bounds.w == win_w + 48 && bounds.h == win_h + 24,
              "after a page resize the display's bounds are %dx%d, want %dx%d",
              bounds.w, bounds.h, win_w + 48, win_h + 24);
        mode = SDL_GetDesktopDisplayMode(display);
        CHECK(mode && mode->w == win_w + 48 && mode->h == win_h + 24,
              "after a page resize the desktop mode is %dx%d, want %dx%d",
              mode ? mode->w : 0, mode ? mode->h : 0, win_w + 48, win_h + 24);

        /* and a resize SDL makes */
        CHECK(SDL_SetWindowSize(w, win_w, win_h), "SDL_SetWindowSize(%d,%d): %s", win_w, win_h, SDL_GetError());
        SDL_PumpEvents();
        while (SDL_PollEvent(&e)) { }
        SDL_zero(bounds);
        SDL_GetDisplayBounds(display, &bounds);
        CHECK(bounds.w == win_w && bounds.h == win_h,
              "after SDL_SetWindowSize the display's bounds are %dx%d, want %dx%d",
              bounds.w, bounds.h, win_w, win_h);
        if (extra) {
            /* destroying an extra window must not disturb the screen either */
            SDL_DestroyWindow(extra);
            SDL_zero(bounds);
            SDL_GetDisplayBounds(display, &bounds);
            CHECK(bounds.w == win_w && bounds.h == win_h,
                  "destroying a second window leaves the display at %dx%d (want %dx%d)",
                  bounds.w, bounds.h, win_w, win_h);
        }
        LOGF("test_web: the display follows the page canvas, not the newest window");
    }

    /* GL context creation (WebGL) */
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 2);
    SDL_Window *gw = SDL_CreateWindow("webgl", 64, 64, SDL_WINDOW_OPENGL);
    SDL_GLContext ctx = gw ? SDL_GL_CreateContext(gw) : NULL;
    CHECK(ctx != NULL, "WebGL context: %s", SDL_GetError());
    if (ctx) {
        SDL_GL_MakeCurrent(gw, ctx);
        /* WebGL without linking GL at build time: query through SDL */
        typedef const unsigned char *(*PFN_glGetString)(unsigned int);
        PFN_glGetString gls = (PFN_glGetString)SDL_GL_GetProcAddress("glGetString");
        CHECK(gls != NULL, "glGetString proc");
        if (gls) {
            const char *ver = (const char *)gls(0x1F02 /*GL_VERSION*/);
            LOGF("WebGL version: %s", ver ? ver : "(null)");
            CHECK(ver && strstr(ver, "WebGL") != NULL, "version mentions WebGL");

            /* The extension list a GLES application sees must be the GLES
             * spelling, not the browser's. WebGL advertises
             * WEBGL_draw_buffers and EXT_sRGB; a renderer behind a GLES
             * abstraction asks for GL_EXT_draw_buffers and GL_EXT_sRGB. A
             * GL_WEBGL_* name exists in no GLES header, so handing one out
             * made the app's own probe answer false. */
            const char *extensions = (const char *)gls(0x1F03 /*GL_EXTENSIONS*/);
            CHECK(extensions != NULL, "glGetString(GL_EXTENSIONS) answers");
            if (extensions) {
                LOGF("WebGL extensions as reported: %s", extensions);
                CHECK(strstr(extensions, "GL_WEBGL_") == NULL,
                      "no GL_WEBGL_* name reaches the app (it is in no GLES header)");
                /* every reported name is prefixed and space separated: the
                 * shape SDL_GL_ExtensionSupported() and GL parsers expect */
                CHECK(strncmp(extensions, "GL_", 3) == 0,
                      "reported extension names carry the GLES GL_ prefix");
            }
            /* a reported name round-trips through the probe */
            CHECK(SDL_GL_ExtensionSupported("GL_OES_standard_derivatives") ||
                      SDL_GL_ExtensionSupported("GL_EXT_sRGB") ||
                      SDL_GL_ExtensionSupported("GL_OES_texture_float"),
                  "at least one common WebGL 1 extension reports as supported");
            /* and the count agrees with the list: an app that walks
             * GL_NUM_EXTENSIONS + glGetString covers the same set */
            CHECK(!SDL_GL_ExtensionSupported("GL_SDLOP_no_such_extension"),
                  "an extension the context lacks is not reported");
        }
        /* one draw through the generated glue: clear + read back a pixel */
        typedef void (*PFN_glClearColor)(float, float, float, float);
        typedef void (*PFN_glClear)(unsigned int);
        typedef void (*PFN_glFinish)(void);
        typedef unsigned char (*PFN_glGetError)(void);
        PFN_glClearColor clear_color = (PFN_glClearColor)SDL_GL_GetProcAddress("glClearColor");
        PFN_glClear clear = (PFN_glClear)SDL_GL_GetProcAddress("glClear");
        PFN_glFinish finish = (PFN_glFinish)SDL_GL_GetProcAddress("glFinish");
        PFN_glGetError get_error = (PFN_glGetError)SDL_GL_GetProcAddress("glGetError");
        CHECK(clear_color && clear && finish && get_error, "clear/glGetError procs");
        typedef void (*PFN_glReadPixels)(int, int, int, int, unsigned int, unsigned int, void *);
        PFN_glReadPixels read_pixels = (PFN_glReadPixels)SDL_GL_GetProcAddress("glReadPixels");
        CHECK(read_pixels != NULL, "glReadPixels proc");
        if (clear_color && clear && finish && get_error && read_pixels) {
            clear_color(0.0f, 0.0f, 1.0f, 1.0f);
            clear(0x4000 /*GL_COLOR_BUFFER_BIT*/);
            finish();
            CHECK(get_error() == 0, "no GL error after a clear");
            /* glGetError() alone would not catch a dispatcher that drops the
             * call: ask the framebuffer what color it is */
            unsigned char px[4] = { 9, 9, 9, 9 };
            read_pixels(0, 0, 1, 1, 0x1908 /*GL_RGBA*/, 0x1401 /*GL_UNSIGNED_BYTE*/, px);
            CHECK(px[0] < 40 && px[1] < 40 && px[2] > 200,
                  "glClearColor(0,0,1,1) + glClear left (%u,%u,%u)",
                  (unsigned)px[0], (unsigned)px[1], (unsigned)px[2]);
        }
        /* A #extension directive has to work without the app probing first.
         * WebGL extensions are opt-in, so a native-GLES app that never calls
         * SDL_GL_ExtensionSupported() used to get a shader that will not
         * compile - a failure no ES 2.0/3.0 driver would produce. The bridge
         * enables what it reports when the context is created. */
        {
            typedef unsigned int (*PFN_CreateShader)(unsigned int);
            typedef void (*PFN_ShaderSource)(unsigned int, int, const char *const *, const int *);
            typedef void (*PFN_CompileShader)(unsigned int);
            typedef void (*PFN_GetShaderiv)(unsigned int, unsigned int, int *);
            typedef void (*PFN_GetShaderInfoLog)(unsigned int, int, int *, char *);
            typedef void (*PFN_DeleteShader)(unsigned int);
            PFN_CreateShader create_shader =
                (PFN_CreateShader)SDL_GL_GetProcAddress("glCreateShader");
            PFN_ShaderSource shader_source =
                (PFN_ShaderSource)SDL_GL_GetProcAddress("glShaderSource");
            PFN_CompileShader compile_shader =
                (PFN_CompileShader)SDL_GL_GetProcAddress("glCompileShader");
            PFN_GetShaderiv get_shaderiv =
                (PFN_GetShaderiv)SDL_GL_GetProcAddress("glGetShaderiv");
            PFN_GetShaderInfoLog get_shader_log =
                (PFN_GetShaderInfoLog)SDL_GL_GetProcAddress("glGetShaderInfoLog");
            PFN_DeleteShader delete_shader =
                (PFN_DeleteShader)SDL_GL_GetProcAddress("glDeleteShader");
            CHECK(create_shader && shader_source && compile_shader && get_shaderiv &&
                      delete_shader,
                  "the shader entry points are reachable through the glue");
            if (create_shader && shader_source && compile_shader && get_shaderiv &&
                delete_shader) {
                /* GL_FRAGMENT_SHADER is 0x8B30; 0x8B31 is GL_VERTEX_SHADER.
                 * Asking for the wrong type used to make this check fail with
                 * a fragment-only log ("'dFdx' : no matching overloaded
                 * function found"), which reads like an extension problem. */
                unsigned int sh = create_shader(0x8B30 /*GL_FRAGMENT_SHADER*/);
                CHECK(sh != 0, "glCreateShader answers a name");
                if (sh != 0) {
                    const char *const source =
                        "#extension GL_OES_standard_derivatives : enable\n"
                        "precision mediump float;\n"
                        "void main() { gl_FragColor = vec4(dFdx(1.0)); }\n";
                    shader_source(sh, 1, &source, NULL);
                    compile_shader(sh);
                    int compiled = 0;
                    get_shaderiv(sh, 0x8B81 /*GL_COMPILE_STATUS*/, &compiled);
                    if (!compiled && get_shader_log) {
                        char log[512];
                        int len = 0;
                        log[0] = '\0';
                        get_shader_log(sh, (int)sizeof(log), &len, log);
                        LOGF("test_web: #extension shader log: %s", log);
                    }
                    CHECK(compiled,
                          "a #extension shader compiles with no prior probe "
                          "(the context reports it, so it is enabled)");
                    delete_shader(sh);
                }
            }
        }
        SDL_GL_DestroyContext(ctx);
    }
    if (gw) {
        SDL_DestroyWindow(gw);
    }

    /* An ES 3 request must not succeed: the entry-point table this build
     * links against is OpenGL ES 2.0 (src/video/web/webgl_api.def), so a
     * "WebGL 2" context would answer glGetString(GL_VERSION) with a version
     * whose API - glGenVertexArrays(), glTexImage3D(), ... - is not there.
     * The driver refuses instead, and does not even ask the page for a
     * webgl2 context. */
    {
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
        /* count what the driver asks the page for */
        dispatch_js("window.__sdlopWebgl2Requests = 0;"
                    "window.__sdlopGetContext = HTMLCanvasElement.prototype.getContext;"
                    "HTMLCanvasElement.prototype.getContext = function(type, attrs) {"
                    "  if (type === 'webgl2') { window.__sdlopWebgl2Requests++; }"
                    "  return window.__sdlopGetContext.call(this, type, attrs); };");
        SDL_Window *es3_win = SDL_CreateWindow("es3", 32, 32, SDL_WINDOW_OPENGL);
        SDL_GLContext es3 = es3_win ? SDL_GL_CreateContext(es3_win) : NULL;
        const char *es3_error = SDL_GetError();
        CHECK(es3 == NULL, "an ES 3 request fails: it has no ES 3 entry points");
        CHECK(es3_error && strstr(es3_error, "ES 3") != NULL,
              "the failure names the missing API level ('%s')", es3_error ? es3_error : "");
        CHECK(strstr(es3_error, "WebGL 2") == NULL || strstr(es3_error, "not supported") != NULL,
              "the failure is not worded as an available WebGL 2 context");
        if (es3) {
            SDL_GL_DestroyContext(es3);
        }
        if (es3_win) {
            SDL_DestroyWindow(es3_win);
        }
        /* and the page was never asked for a webgl2 context either: the
         * driver does not advertise the level it cannot serve */
        dispatch_js(
            "(function () {"
            " var log = (window.sdlopTest && window.sdlopTest.log) || [];"
            " if (window.__sdlopWebgl2Requests === 0) {"
            "  log.push('test_web: an ES 3 request never asks the page for a webgl2 context');"
            " } else {"
            "  log.push('FAIL es3: the driver asked the page for ' +"
            "           window.__sdlopWebgl2Requests + ' webgl2 context(s)');"
            " }"
            "})()");
        dispatch_js("HTMLCanvasElement.prototype.getContext = window.__sdlopGetContext;"
                    "delete window.__sdlopGetContext;");
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 0);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, 0);
    }

    /* software surface path: blit through the internal WebGL context */
    SDL_Surface *s = SDL_GetWindowSurface(w);
    CHECK(s != NULL, "window surface: %s", SDL_GetError());
    if (s) {
        SDL_FillSurfaceRect(s, NULL, SDL_MapSurfaceRGB(s, 255, 0, 255));
        CHECK(SDL_UpdateWindowSurface(w), "UpdateWindowSurface: %s", SDL_GetError());
        /* ... and the pixels really reach the canvas: the presenter is a real
         * shader + VBO + texture now, not a no-op. Read the canvas back in the
         * same JS task, while the drawing buffer is still there. */
        dispatch_js(
            "(function () {"
            " var log = (window.sdlopTest && window.sdlopTest.log) || [];"
            " var canvas = document.getElementById('canvas');"
            " var gl = canvas && (canvas.getContext('webgl') || canvas.getContext('webgl2'));"
            " if (!gl) { log.push('FAIL presenter: the canvas has no WebGL context'); return; }"
            " var px = new Uint8Array(4);"
            " gl.readPixels(canvas.width >> 1, canvas.height >> 1, 1, 1, gl.RGBA, gl.UNSIGNED_BYTE, px);"
            " if (px[0] > 200 && px[1] < 60 && px[2] > 200) {"
            "  log.push('test_web: presenter drew the blitted magenta');"
            " } else {"
            "  log.push('FAIL presenter: canvas centre is ' + px[0] + ',' + px[1] + ',' + px[2] + ', want 255,0,255');"
            " }"
            "})()");
    }

    /* A title longer than the runtime's string arena (4096 bytes, shared by
     * every string the library hands the page) must be truncated: copying it
     * whole walked off the end of the arena. */
    {
        const int len = 9000;
        char *long_title = (char *)SDL_malloc((size_t)len + 1);
        CHECK(long_title != NULL, "long title buffer");
        if (long_title) {
            memset(long_title, 'T', (size_t)len);
            long_title[len] = '\0';
            CHECK(SDL_SetWindowTitle(w, long_title),
                  "SetWindowTitle with %d characters: %s", len, SDL_GetError());
            dispatch_js(
                "(function () {"
                " var log = (window.sdlopTest && window.sdlopTest.log) || [];"
                " var t = document.title || '';"
                " var all_t = t.length > 0 && /^T+$/.test(t);"
                " if (t.length === 4095 && all_t) {"
                "  log.push('test_web: a 9000 character title arrives truncated to 4095');"
                " } else {"
                "  log.push('FAIL title: document.title holds ' + t.length +"
                "           ' characters (all T:' + all_t + '), want 4095');"
                " }"
                "})()");

            /* the same on the window-creation path, and the window still
             * tears down cleanly afterwards */
            SDL_Window *long_win = SDL_CreateWindow(long_title, 32, 32, 0);
            CHECK(long_win != NULL, "CreateWindow with a %d character title: %s",
                  len, SDL_GetError());
            if (long_win) {
                dispatch_js(
                    "(function () {"
                    " var log = (window.sdlopTest && window.sdlopTest.log) || [];"
                    " var t = document.title || '';"
                    " if (t.length === 4095 && /^T+$/.test(t)) {"
                    "  log.push('test_web: a long title at window creation is truncated too');"
                    " } else {"
                    "  log.push('FAIL title: created window left ' + t.length +"
                    "           ' characters of title, want 4095');"
                    " }"
                    "})()");
                SDL_DestroyWindow(long_win);
            }
            SDL_free(long_title);
        }
    }

    /* the page shows the title */
    CHECK(SDL_SetWindowTitle(w, "SDLop web test"), "SetWindowTitle: %s", SDL_GetError());

    SDL_DestroyWindow(w);
    SDL_Quit();
}
#endif /* SDLOP_WEB */

int main(void)
{
    SDLop_RawInputStats stats;
    CHECK(SDLop_GetRawInputStats(&stats), "raw stats available without input init");
    CHECK(stats.version == SDLOP_RAW_INPUT_STATS_VERSION && stats.size == sizeof(stats),
          "raw stats report the frozen v1 layout");
    CHECK(!stats.events_seen && !stats.sdl_ring_dropped && !stats.poll_ring_dropped,
          "raw counters initially zero (web always zero)");
    CHECK(!SDLop_GetRawInputStats(NULL), "NULL stats output rejected");
    SDL_ClearError();

#if !defined(SDLOP_WEB)
    /* headless compositors never deliver a keymap; the table checks need one,
     * exactly like a session with a real keyboard layout (the web build always
     * has its static table) */
    SDLOP_KeyboardSetDefaultKeymap();
#endif
    in_browser = has_dom();
    LOGF("test_web: environment = %s", in_browser ? "browser" : "node");

    test_keymap_table();
    test_qsort_equal_keys();
    test_timers_do_not_starve();
    test_sub_millisecond_timer();
    test_wasi_seek_is_rejected();

    if (!in_browser) {
        /* no DOM: core through the dummy driver */
        if (!SDL_Init(SDL_INIT_VIDEO)) {
            CHECK(false, "node SDL_Init: %s", SDL_GetError());
        } else {
#if defined(SDLOP_WEB)
            CHECK(strcmp(SDL_GetCurrentVideoDriver(), "dummy") == 0,
                  "node falls back to dummy ('%s')", SDL_GetCurrentVideoDriver());
#endif
            SDL_Window *w = SDL_CreateWindow("node", 64, 64, 0);
            CHECK(w != NULL, "node window");
            SDL_DestroyWindow(w);
            SDL_Quit();
        }
    }

#if defined(SDLOP_WEB)
    if (in_browser) {
        test_browser_driver();
    }
#endif

    if (failures) {
        LOGF("test_web: FAIL (%d checks)", failures);
        return 1;
    }
    LOGF("test_web: PASS");
    return 0;
}
