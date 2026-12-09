/*
  SDLop - Android window lifecycle.

  Ported from SDL3's Android_CreateWindow/Android_DestroyWindow
  (SDL_androidwindow.c, zlib licensed): Android only ever has one window,
  backed by whichever ANativeWindow the hosting Java Surface currently
  provides.

  Portions Copyright (C) 1997-2026 Sam Lantinga <slouken@libsdl.org> (SDL3).
  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/
#include "sdlop_android_internal.h"

typedef struct SDLOP_AndroidWindowData
{
    ANativeWindow *native_window;
} SDLOP_AndroidWindowData;

bool SDLOP_Android_CreateWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    if (sdlop_android.window) {
        return SDL_SetError("Android only supports one window");
    }

    SDLOP_AndroidWindowData *data = (SDLOP_AndroidWindowData *)SDL_calloc(1, sizeof(*data));
    if (!data) {
        return false;
    }

    window->x = 0;
    window->y = 0;
    if (sdlop_android.surface_w > 0 && sdlop_android.surface_h > 0) {
        window->w = sdlop_android.surface_w;
        window->h = sdlop_android.surface_h;
    }

    data->native_window = SDLOP_Android_AcquireNativeWindow(); /* may be NULL until the surface arrives */
    window->driverdata = data;
    sdlop_android.window = window;

    sdlop.keyboard_focus = window;
    sdlop.mouse_focus = window;
    window->flags |= SDL_WINDOW_INPUT_FOCUS | SDL_WINDOW_MOUSE_FOCUS;
    return true;
}

void SDLOP_Android_DestroyWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    SDLOP_AndroidWindowData *data = (SDLOP_AndroidWindowData *)window->driverdata;
    if (data) {
        if (data->native_window) {
            ANativeWindow_release(data->native_window);
        }
        SDL_free(data);
        window->driverdata = NULL;
    }
    if (sdlop_android.window == window) {
        sdlop_android.window = NULL;
    }
}

/* Called from sdlop_android.c after a SURFACE_CHANGED/CREATED event so the
 * window's cached native_window tracks whatever Java just handed us. */
void SDLOP_Android_RefreshWindowSurface(SDL_Window *window)
{
    if (!window) {
        return;
    }
    SDLOP_AndroidWindowData *data = (SDLOP_AndroidWindowData *)window->driverdata;
    if (!data) {
        return;
    }
    if (data->native_window) {
        ANativeWindow_release(data->native_window);
    }
    data->native_window = SDLOP_Android_AcquireNativeWindow();
}

ANativeWindow *SDLOP_Android_GetWindowNativeWindow(SDL_Window *window)
{
    SDLOP_AndroidWindowData *data = (SDLOP_AndroidWindowData *)(window ? window->driverdata : NULL);
    return data ? data->native_window : NULL;
}
