/* SDLop KolibriOS smoke demo. Board markers (SysFn63 via int 0x40). */
#include <SDL3/SDL.h>

static void board(const char *s)
{
    while (*s) {
        __asm__ volatile("int $0x40" ::"a"(63), "b"(1), "c"((unsigned char)*s++));
    }
    __asm__ volatile("int $0x40" ::"a"(63), "b"(1), "c"('\n'));
}

static void __attribute__((constructor)) sdlop_crt_marker(void)
{
    board("SDLOP-CRT");
}

int main(void)
{
    board("SDLOP-START");
    if (!SDL_Init(SDL_INIT_VIDEO)) {
        board("SDLOP-INIT-FAIL");
        return 1;
    }
    board("SDLOP-INIT-OK");
    SDL_Window *win = SDL_CreateWindow("SDLop KolibriOS", 320, 200, 0);
    if (!win) {
        board("SDLOP-WIN-FAIL");
        SDL_Quit();
        return 1;
    }
    board("SDLOP-WIN-OK");
    SDL_Surface *surf = SDL_GetWindowSurface(win);
    if (!surf) {
        board("SDLOP-SURF-FAIL");
        SDL_DestroyWindow(win);
        SDL_Quit();
        return 1;
    }
    Uint32 tick = 0;
    for (;;) {
        SDL_Event ev;
        while (SDL_PollEvent(&ev)) {
            if (ev.type == SDL_EVENT_QUIT || ev.type == SDL_EVENT_KEY_DOWN ||
                ev.type == SDL_EVENT_MOUSE_BUTTON_DOWN) {
                goto done;
            }
        }
        Uint32 color = SDL_MapSurfaceRGB(surf,
            (Uint8)(60 + tick * 4), (Uint8)(40 + tick * 2), (Uint8)(120 + tick * 3));
        SDL_FillSurfaceRect(surf, NULL, color);
        if (!SDL_UpdateWindowSurface(win)) {
            board("SDLOP-BLIT-FAIL");
            break;
        }
        SDL_Delay(40);
        if (++tick > 75) {
            break;
        }
    }
done:
    board("SDLOP-OK");
    SDL_DestroyWindow(win);
    SDL_Quit();
    return 0;
}
