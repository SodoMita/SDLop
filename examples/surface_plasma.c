/*
  SDLop example: software rendering via the window surface.
  The surface maps directly onto the Wayland shm buffer (zero copy).

  Usage: surface_plasma [frames]   (pass a frame count to benchmark)

  Built for the web the drawing loop moves to SDL_MAIN_USE_CALLBACKS: the wasm
  module cannot yield to the browser from a blocking while() loop, so the page
  would freeze (see README, "Web target"). The web build has no argument line,
  so it renders until the tab is closed.
*/

#if defined(SDLOP_WEB)
/* must be defined before SDL_main.h/SDL.h are included */
#define SDL_MAIN_USE_CALLBACKS 1
#endif
#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

static void render(SDL_Surface *s, Uint64 t_ns)
{
    double t = (double)t_ns / 1e9;
    Uint32 *pix = (Uint32 *)s->pixels;
    int pitch32 = s->pitch / 4;
    for (int y = 0; y < s->h; y++) {
        for (int x = 0; x < s->w; x++) {
            double v = sin(x / 32.0 + t) + sin(y / 24.0 + t * 1.3) +
                       sin((x + y) / 48.0 + t * 0.7) + sin(sqrt((double)(x * x + y * y)) / 40.0 - t);
            Uint32 r = (Uint32)(127 + 127 * sin(v * 3.14159));
            Uint32 g = (Uint32)(127 + 127 * sin(v * 3.14159 + 2.0));
            Uint32 b = (Uint32)(127 + 127 * sin(v * 3.14159 + 4.0));
            /* opaque 0xAARRGGBB: the window surface is ARGB8888 on the web (its
             * alpha byte is ignored by the opaque present) and XRGB8888 on most
             * desktops, where the top byte is padding */
            pix[(size_t)y * (size_t)pitch32 + x] =
                0xFF000000u | (r << 16) | (g << 8) | b;
        }
    }
}

static SDL_Window *create_window(void)
{
    SDL_Window *window = SDL_CreateWindow("SDLop - software surface plasma", 640, 480, 0);
    if (!window) {
        fprintf(stderr, "SDL_CreateWindow failed: %s\n", SDL_GetError());
        return NULL;
    }
    return window;
}

static void print_surface(SDL_Surface *surface)
{
    /* name the format instead of comparing against one: render() writes packed
     * 32-bit pixels, which both XRGB8888 and ARGB8888 store the same way */
    printf("software surface: %dx%d pitch=%d format=%s (0x%08x)\n",
           surface->w, surface->h, surface->pitch,
           SDL_GetPixelFormatName(surface->format), (unsigned)surface->format);
}

#if defined(SDLOP_WEB)

/* the web entry point: one frame per animation frame, no loop */

static SDL_Window *window;
static SDL_Surface *surface;
static int frames;
static Uint64 t0;

SDL_AppResult SDL_AppInit(void **appstate, int argc, char *argv[])
{
    (void)appstate;
    (void)argc;
    (void)argv;

    if (!SDL_Init(SDL_INIT_VIDEO)) {
        fprintf(stderr, "SDL_Init failed: %s\n", SDL_GetError());
        return SDL_APP_FAILURE;
    }
    window = create_window();
    if (!window) {
        return SDL_APP_FAILURE;
    }
    surface = SDL_GetWindowSurface(window);
    if (!surface) {
        fprintf(stderr, "SDL_GetWindowSurface failed: %s\n", SDL_GetError());
        return SDL_APP_FAILURE;
    }
    print_surface(surface);
    t0 = SDL_GetTicksNS();
    return SDL_APP_CONTINUE;
}

SDL_AppResult SDL_AppIterate(void *appstate)
{
    (void)appstate;

    if (!surface) {
        return SDL_APP_FAILURE;
    }
    render(surface, SDL_GetTicksNS());
    SDL_UpdateWindowSurface(window);
    frames++;
    return SDL_APP_CONTINUE; /* until the tab is closed */
}

SDL_AppResult SDL_AppEvent(void *appstate, SDL_Event *event)
{
    (void)appstate;

    if (event->type == SDL_EVENT_QUIT || event->type == SDL_EVENT_WINDOW_CLOSE_REQUESTED) {
        const Uint64 dt = SDL_GetTicksNS() - t0;
        printf("software surface: %d frames in %.3f s => %.1f fps (%.1f MPix/s)\n",
               frames, dt / 1e9, frames / (dt / 1e9),
               surface ? (double)frames * surface->w * surface->h / (dt / 1e9) / 1e6 : 0.0);
        return SDL_APP_SUCCESS;
    }
    if (event->type == SDL_EVENT_WINDOW_RESIZED) {
        surface = SDL_GetWindowSurface(window); /* follows the resize */
    }
    return SDL_APP_CONTINUE;
}

void SDL_AppQuit(void *appstate, SDL_AppResult result)
{
    (void)appstate;
    (void)result;
    SDL_Quit();
}

#else

int main(int argc, char *argv[])
{
    int bench_frames = 0;
    if (argc > 1) {
        bench_frames = atoi(argv[1]);
    }

    if (!SDL_Init(SDL_INIT_VIDEO)) {
        fprintf(stderr, "SDL_Init failed: %s\n", SDL_GetError());
        return 1;
    }
    SDL_Window *window = create_window();
    if (!window) {
        SDL_Quit();
        return 1;
    }
    SDL_Surface *surface = SDL_GetWindowSurface(window);
    if (!surface) {
        fprintf(stderr, "SDL_GetWindowSurface failed: %s\n", SDL_GetError());
        SDL_Quit();
        return 1;
    }
    print_surface(surface);

    bool done = false;
    int frames = 0;
    Uint64 t0 = SDL_GetTicksNS();
    while (!done && (!bench_frames || frames < bench_frames)) {
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            if (e.type == SDL_EVENT_QUIT || e.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED) {
                done = true;
            }
            if (e.type == SDL_EVENT_WINDOW_RESIZED) {
                surface = SDL_GetWindowSurface(window); /* follows the resize */
            }
        }
        if (surface) {
            render(surface, SDL_GetTicksNS());
            SDL_UpdateWindowSurface(window);
            frames++;
        }
        if (!bench_frames) {
            SDL_Delay(16);
        }
    }
    Uint64 dt = SDL_GetTicksNS() - t0;
    if (bench_frames) {
        printf("software surface: %d frames in %.3f s => %.1f fps (%.1f MPix/s)\n",
               frames, dt / 1e9, frames / (dt / 1e9),
               (double)frames * surface->w * surface->h / (dt / 1e9) / 1e6);
    }

    SDL_DestroyWindow(window);
    SDL_Quit();
    return 0;
}

#endif
