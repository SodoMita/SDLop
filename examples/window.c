/*
  SDLop example: classic SDL3-style window + event loop.

  This exact source compiles against real SDL3 unchanged.

  Built for the web it uses SDL_MAIN_USE_CALLBACKS instead of the blocking
  while(!done) loop: a wasm module cannot hand control back to the browser from
  inside a loop, so the page - the whole tab - would freeze. The host drives
  SDL_AppIterate() from requestAnimationFrame instead (see README, "Web
  target"). The same switch is what any SDL3 app needs on the web.
*/

#if defined(SDLOP_WEB)
/* must be defined before SDL_main.h/SDL.h are included */
#define SDL_MAIN_USE_CALLBACKS 1
#endif
#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#include <stdio.h>

/* one event, one print; returns true when the app should stop */
static bool handle_event(const SDL_Event *event)
{
    switch (event->type) {
    case SDL_EVENT_QUIT:
    case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
        return true;
    case SDL_EVENT_KEY_DOWN:
        printf("key down: %s (scancode %d, raw evdev %u)%s\n",
               SDL_GetKeyName(event->key.key), (int)event->key.scancode,
               (unsigned)event->key.raw, event->key.repeat ? " [repeat]" : "");
        return event->key.scancode == SDL_SCANCODE_ESCAPE;
    case SDL_EVENT_KEY_UP:
        printf("key up:   %s\n", SDL_GetKeyName(event->key.key));
        break;
    case SDL_EVENT_TEXT_INPUT:
        printf("text:     \"%s\"\n", event->text.text);
        break;
    case SDL_EVENT_MOUSE_MOTION:
        printf("motion:   %.1f, %.1f (rel %.1f, %.1f)\n",
               event->motion.x, event->motion.y, event->motion.xrel, event->motion.yrel);
        break;
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    case SDL_EVENT_MOUSE_BUTTON_UP:
        printf("button %s: %u at %.1f, %.1f\n",
               event->button.down ? "down" : "up", (unsigned)event->button.button,
               event->button.x, event->button.y);
        break;
    case SDL_EVENT_MOUSE_WHEEL:
        printf("wheel:    %.2f, %.2f\n", event->wheel.x, event->wheel.y);
        break;
    case SDL_EVENT_WINDOW_RESIZED:
        printf("resized:  %d x %d\n", event->window.data1, event->window.data2);
        break;
    default:
        break;
    }
    return false;
}

#if defined(SDLOP_WEB)

/* the web entry point: no loop, the browser calls back once per frame */

static SDL_Window *window;

SDL_AppResult SDL_AppInit(void **appstate, int argc, char *argv[])
{
    (void)appstate;
    (void)argc;
    (void)argv;

    if (!SDL_Init(SDL_INIT_VIDEO)) {
        fprintf(stderr, "SDL_Init failed: %s\n", SDL_GetError());
        return SDL_APP_FAILURE;
    }
    window = SDL_CreateWindow("SDLop - window example", 800, 600, 0);
    if (!window) {
        fprintf(stderr, "SDL_CreateWindow failed: %s\n", SDL_GetError());
        return SDL_APP_FAILURE;
    }
    return SDL_APP_CONTINUE;
}

SDL_AppResult SDL_AppIterate(void *appstate)
{
    (void)appstate;
    (void)window;
    return SDL_APP_CONTINUE; /* nothing to draw: this example only prints input */
}

SDL_AppResult SDL_AppEvent(void *appstate, SDL_Event *event)
{
    (void)appstate;
    return handle_event(event) ? SDL_APP_SUCCESS : SDL_APP_CONTINUE;
}

void SDL_AppQuit(void *appstate, SDL_AppResult result)
{
    (void)appstate;
    (void)result;
    SDL_Quit();
}

#else

/* SDL_main.h (included above for the callback entry point) renames main(),
 * and on Windows the prototype it declares takes argc/argv - a bare
 * `int main(void)` then conflicts, so keep the standard signature everywhere
 * and ignore the arguments. */
int main(int argc, char *argv[])
{
    (void)argc;
    (void)argv;

    if (!SDL_Init(SDL_INIT_VIDEO)) {
        fprintf(stderr, "SDL_Init failed: %s\n", SDL_GetError());
        return 1;
    }

    SDL_Window *window = SDL_CreateWindow("SDLop - window example", 800, 600, 0);
    if (!window) {
        fprintf(stderr, "SDL_CreateWindow failed: %s\n", SDL_GetError());
        SDL_Quit();
        return 1;
    }

    bool done = false;
    while (!done) {
        SDL_Event event;
        while (SDL_PollEvent(&event)) {
            done = handle_event(&event);
        }
        SDL_Delay(16); /* ~60 Hz idle */
    }

    SDL_DestroyWindow(window);
    SDL_Quit();
    return 0;
}

#endif
