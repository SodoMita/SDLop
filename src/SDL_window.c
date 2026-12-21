/*
  SDLop - SDL 3.4 window management API, split from SDL_video.c
  (SDL3 layout).

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/


#include "internal/sdlop_internal.h"
#if !defined(_MSC_VER) /* no <strings.h> on MSVC; sdlop_msvc_compat.h provides the macros */
#if !defined(_MSC_VER) /* no <strings.h> on MSVC; sdlop_msvc_compat.h provides the macros */
#if !defined(_MSC_VER) /* MSVC has no <strings.h>; the build force-includes sdlop_msvc_compat.h */
#include <strings.h>
#endif
#endif
#endif
#include <math.h>

/* ------------------------------------------------------------------ */
/* SDL 3.4 window management                                           */
/* ------------------------------------------------------------------ */

SDL_Window **SDLCALL SDL_GetWindows(int *count)
{
    if (count) {
        *count = 0;
    }
    if (!sdlop.video) {
        SDL_SetError("Video subsystem has not been initialized");
        return NULL;
    }
    int n = 0;
    for (SDL_Window *w = sdlop.windows; w; w = w->next) {
        ++n;
    }
    SDL_Window **list = (SDL_Window **)SDL_malloc((size_t)(n + 1) * sizeof(*list));
    if (!list) {
        return NULL;
    }
    int i = 0;
    for (SDL_Window *w = sdlop.windows; w && i < n; w = w->next) {
        list[i++] = w;
    }
    list[i] = NULL;
    if (count) {
        *count = i;
    }
    return list;
}

SDL_PropertiesID SDL_GetWindowProperties(SDL_Window *window)
{
    CHECK_WINDOW(window, 0);
    if (window->props == 0) {
        window->props = SDL_CreateProperties();
    }
    return window->props;
}

SDL_Window *SDL_GetWindowParent(SDL_Window *window)
{
    CHECK_WINDOW(window, NULL);
    return window->parent;
}

SDL_PixelFormat SDL_GetWindowPixelFormat(SDL_Window *window)
{
    CHECK_WINDOW(window, SDL_PIXELFORMAT_UNKNOWN);
    const SDL_DisplayMode *mode = SDL_GetCurrentDisplayMode(SDL_GetDisplayForWindow(window));
    return mode ? mode->format : SDL_PIXELFORMAT_UNKNOWN;
}

bool SDL_GetWindowSafeArea(SDL_Window *window, SDL_Rect *rect)
{
    if (rect) {
        SDL_zerop(rect);
    }
    CHECK_WINDOW(window, false);
    if (rect) {
        if (SDL_RectEmpty(&window->safe_rect)) {
            rect->w = window->w;
            rect->h = window->h;
        } else {
            *rect = window->safe_rect;
        }
    }
    return true;
}

void *SDL_GetWindowICCProfile(SDL_Window *window, size_t *size)
{
    CHECK_WINDOW(window, NULL);
    if (!sdlop.video->GetWindowICCProfile) {
        SDL_Unsupported();
        return NULL;
    }
    return sdlop.video->GetWindowICCProfile(sdlop.video, window, size);
}

bool SDL_GetWindowSizeInPixels(SDL_Window *window, int *w, int *h)
{
    int filter;
    CHECK_WINDOW(window, false);
    if (!w) {
        w = &filter;
    }
    if (!h) {
        h = &filter;
    }
    SDL_GetWindowSize(window, w, h);
    const SDL_DisplayMode *mode;
    SDL_DisplayID displayID = SDL_GetDisplayForWindow(window);
    const bool exclusive = (window->flags & SDL_WINDOW_FULLSCREEN) && SDL_GetWindowFullscreenMode(window);
    if (!exclusive && sdlop.video && sdlop.video->GetWindowSizeInPixels) {
        sdlop.video->GetWindowSizeInPixels(sdlop.video, window, w, h);
        return true;
    }
    if (exclusive) {
        mode = SDL_GetCurrentDisplayMode(displayID);
    } else {
        mode = SDL_GetDesktopDisplayMode(displayID);
    }
    if (mode) {
        *w = (int)SDL_ceilf(*w * mode->pixel_density);
        *h = (int)SDL_ceilf(*h * mode->pixel_density);
    }
    return true;
}

bool SDL_SetWindowIcon(SDL_Window *window, SDL_Surface *icon)
{
    CHECK_WINDOW(window, false);
    if (!icon) {
        return SDL_InvalidParamError("icon");
    }
    SDL_DestroySurface(window->icon);
    window->icon = SDL_ConvertSurface(icon, SDL_PIXELFORMAT_ARGB8888);
    if (!window->icon) {
        return false;
    }
    if (!sdlop.video->SetWindowIcon) {
        return SDL_Unsupported();
    }
    return sdlop.video->SetWindowIcon(sdlop.video, window, window->icon);
}

static bool toggle_flag(SDL_Window *window, SDL_WindowFlags flag, bool on)
{
    bool have = (window->flags & flag) != 0;
    if (have == on) {
        return false;
    }
    if (on) {
        window->flags |= flag;
    } else {
        window->flags &= ~flag;
    }
    return true;
}

bool SDL_SetWindowBordered(SDL_Window *window, bool bordered)
{
    CHECK_WINDOW(window, false);
    CHECK_WINDOW_NOT_POPUP(window, false);
    if (!sdlop.video->SetWindowBordered) {
        return SDL_Unsupported();
    }
    if (toggle_flag(window, SDL_WINDOW_BORDERLESS, !bordered)) {
        sdlop.video->SetWindowBordered(sdlop.video, window, bordered);
    }
    return true;
}

bool SDL_SetWindowResizable(SDL_Window *window, bool resizable)
{
    CHECK_WINDOW(window, false);
    CHECK_WINDOW_NOT_POPUP(window, false);
    if (!sdlop.video->SetWindowResizable) {
        return SDL_Unsupported();
    }
    if (toggle_flag(window, SDL_WINDOW_RESIZABLE, resizable)) {
        sdlop.video->SetWindowResizable(sdlop.video, window, resizable);
    }
    return true;
}

bool SDL_SetWindowAlwaysOnTop(SDL_Window *window, bool on_top)
{
    CHECK_WINDOW(window, false);
    CHECK_WINDOW_NOT_POPUP(window, false);
    if (!sdlop.video->SetWindowAlwaysOnTop) {
        return SDL_Unsupported();
    }
    if (toggle_flag(window, SDL_WINDOW_ALWAYS_ON_TOP, on_top)) {
        sdlop.video->SetWindowAlwaysOnTop(sdlop.video, window, on_top);
    }
    return true;
}

bool SDL_SetWindowAspectRatio(SDL_Window *window, float min_aspect, float max_aspect)
{
    CHECK_WINDOW(window, false);
    window->min_aspect = min_aspect;
    window->max_aspect = max_aspect;
    if (sdlop.video->SetWindowAspectRatio) {
        sdlop.video->SetWindowAspectRatio(sdlop.video, window);
    }
    return SDL_SetWindowSize(window, window->w, window->h);
}

bool SDL_GetWindowAspectRatio(SDL_Window *window, float *min_aspect, float *max_aspect)
{
    CHECK_WINDOW(window, false);
    if (min_aspect) {
        *min_aspect = window->min_aspect;
    }
    if (max_aspect) {
        *max_aspect = window->max_aspect;
    }
    return true;
}

bool SDL_GetWindowBordersSize(SDL_Window *window, int *top, int *left, int *bottom, int *right)
{
    int dummy = 0;
    if (!top) {
        top = &dummy;
    }
    if (!left) {
        left = &dummy;
    }
    if (!right) {
        right = &dummy;
    }
    if (!bottom) {
        bottom = &dummy;
    }
    *top = *left = *bottom = *right = 0;
    CHECK_WINDOW(window, false);
    if (!sdlop.video->GetWindowBordersSize) {
        return SDL_Unsupported();
    }
    return sdlop.video->GetWindowBordersSize(sdlop.video, window, top, left, bottom, right);
}

bool SDL_SetWindowMinimumSize(SDL_Window *window, int min_w, int min_h)
{
    CHECK_WINDOW(window, false);
    if (min_w < 0) {
        return SDL_InvalidParamError("min_w");
    }
    if (min_h < 0) {
        return SDL_InvalidParamError("min_h");
    }
    if ((window->max_w && min_w > window->max_w) || (window->max_h && min_h > window->max_h)) {
        return SDL_SetError("SDL_SetWindowMinimumSize(): Tried to set minimum size larger than maximum size");
    }
    window->min_w = min_w;
    window->min_h = min_h;
    if (sdlop.video->SetWindowMinimumSize) {
        sdlop.video->SetWindowMinimumSize(sdlop.video, window);
    }
    return SDL_SetWindowSize(window, window->w, window->h);
}

bool SDL_GetWindowMinimumSize(SDL_Window *window, int *min_w, int *min_h)
{
    CHECK_WINDOW(window, false);
    if (min_w) {
        *min_w = window->min_w;
    }
    if (min_h) {
        *min_h = window->min_h;
    }
    return true;
}

bool SDL_SetWindowMaximumSize(SDL_Window *window, int max_w, int max_h)
{
    CHECK_WINDOW(window, false);
    if (max_w < 0) {
        return SDL_InvalidParamError("max_w");
    }
    if (max_h < 0) {
        return SDL_InvalidParamError("max_h");
    }
    if ((max_w && max_w < window->min_w) || (max_h && max_h < window->min_h)) {
        return SDL_SetError("SDL_SetWindowMaximumSize(): Tried to set maximum size smaller than minimum size");
    }
    window->max_w = max_w;
    window->max_h = max_h;
    if (sdlop.video->SetWindowMaximumSize) {
        sdlop.video->SetWindowMaximumSize(sdlop.video, window);
    }
    return SDL_SetWindowSize(window, window->w, window->h);
}

bool SDL_GetWindowMaximumSize(SDL_Window *window, int *max_w, int *max_h)
{
    CHECK_WINDOW(window, false);
    if (max_w) {
        *max_w = window->max_w;
    }
    if (max_h) {
        *max_h = window->max_h;
    }
    return true;
}

bool SDL_SyncWindow(SDL_Window *window)
{
    CHECK_WINDOW(window, false);
    if (sdlop.video->SyncWindow) {
        return sdlop.video->SyncWindow(sdlop.video, window);
    }
    return true;
}

bool SDL_SetWindowSurfaceVSync(SDL_Window *window, int vsync)
{
    CHECK_WINDOW(window, false);
    if (!sdlop.video->SetWindowFramebufferVSync) {
        return SDL_Unsupported();
    }
    return sdlop.video->SetWindowFramebufferVSync(sdlop.video, window, vsync);
}

bool SDL_GetWindowSurfaceVSync(SDL_Window *window, int *vsync)
{
    CHECK_WINDOW(window, false);
    if (!sdlop.video->GetWindowFramebufferVSync) {
        return SDL_Unsupported();
    }
    return sdlop.video->GetWindowFramebufferVSync(sdlop.video, window, vsync);
}

bool SDL_SetWindowOpacity(SDL_Window *window, float opacity)
{
    CHECK_WINDOW(window, false);
    if (!sdlop.video->SetWindowOpacity) {
        return SDL_Unsupported();
    }
    if (opacity < 0.0f) {
        opacity = 0.0f;
    } else if (opacity > 1.0f) {
        opacity = 1.0f;
    }
    bool result = sdlop.video->SetWindowOpacity(sdlop.video, window, opacity);
    if (result) {
        window->opacity = opacity;
    }
    return result;
}

float SDL_GetWindowOpacity(SDL_Window *window)
{
    CHECK_WINDOW(window, -1.0f);
    return window->opacity;
}

bool SDL_SetWindowParent(SDL_Window *window, SDL_Window *parent)
{
    CHECK_WINDOW(window, false);
    CHECK_WINDOW_NOT_POPUP(window, false);
    if (parent) {
        CHECK_WINDOW(parent, false);
        CHECK_WINDOW_NOT_POPUP(parent, false);
    }
    if (window == parent) {
        return SDL_SetError("Cannot set the parent of a window to itself.");
    }
    if (!sdlop.video->SetWindowParent) {
        return SDL_Unsupported();
    }
    if (window->flags & SDL_WINDOW_MODAL) {
        return SDL_SetError("Modal windows cannot change parents; call SDL_SetWindowModal() to clear modal status first.");
    }
    if (window->parent == parent) {
        return true;
    }
    const bool ret = sdlop.video->SetWindowParent(sdlop.video, window, parent);
    window->parent = ret ? parent : NULL;
    if (ret) {
        SDL_ClearError();
    }
    return ret;
}

bool SDL_SetWindowModal(SDL_Window *window, bool modal)
{
    CHECK_WINDOW(window, false);
    CHECK_WINDOW_NOT_POPUP(window, false);
    if (!sdlop.video->SetWindowModal) {
        return SDL_Unsupported();
    }
    if (modal) {
        if (!window->parent) {
            return SDL_SetError("Window must have a parent to enable the modal state; use SDL_SetWindowParent() to set the parent first.");
        }
        window->flags |= SDL_WINDOW_MODAL;
    } else if (window->flags & SDL_WINDOW_MODAL) {
        window->flags &= ~SDL_WINDOW_MODAL;
    } else {
        return true;
    }
    if (window->flags & SDL_WINDOW_HIDDEN) {
        /* A success path leaves SDL_GetError() alone in SDL, but a hidden
         * window returning true while a previous failure is still readable is
         * what made test_window_api believe this call had failed: the test
         * calls SDL_SetWindowParent(child, child) above, which sets
         * "Cannot set the parent of a window to itself.", then reads the error
         * string here. Clear it so a successful call reports no error. */
        SDL_ClearError();
        return true;
    }
    const bool ret = sdlop.video->SetWindowModal(sdlop.video, window, modal);
    if (ret) {
        SDL_ClearError();
    }
    return ret;
}

bool SDL_SetWindowFocusable(SDL_Window *window, bool focusable)
{
    CHECK_WINDOW(window, false);
    const bool have = !(window->flags & SDL_WINDOW_NOT_FOCUSABLE);
    if (focusable != have && sdlop.video->SetWindowFocusable) {
        toggle_flag(window, SDL_WINDOW_NOT_FOCUSABLE, !focusable);
        if (!sdlop.video->SetWindowFocusable(sdlop.video, window, focusable)) {
            return false;
        }
    }
    return true;
}

bool SDL_SetWindowFillDocument(SDL_Window *window, bool fill)
{
    CHECK_WINDOW(window, false);
    /* browser-only in stock SDL3 (SDL_GL_SwapWindow pacing); no-op here */
    (void)fill;
    return true;
}

void SDLOP_UpdateWindowGrab(SDL_Window *window)
{
    bool mouse_grabbed = false, keyboard_grabbed = false;
    if (window->flags & SDL_WINDOW_INPUT_FOCUS) {
        mouse_grabbed = (window->flags & (SDL_WINDOW_MOUSE_RELATIVE_MODE | SDL_WINDOW_MOUSE_GRABBED)) != 0;
        keyboard_grabbed = (window->flags & SDL_WINDOW_KEYBOARD_GRABBED) != 0;
    }
    SDLop_VideoDevice *dev = sdlop.video;
    if (!dev) {
        return;
    }
    if (mouse_grabbed || keyboard_grabbed) {
        if (sdlop.grabbed_window && sdlop.grabbed_window != window) {
            /* stealing a grab from another window */
            SDL_Window *old = sdlop.grabbed_window;
            old->flags &= ~(SDL_WINDOW_MOUSE_GRABBED | SDL_WINDOW_KEYBOARD_GRABBED);
            if (dev->SetWindowMouseGrab) {
                dev->SetWindowMouseGrab(dev, old, false);
            }
            if (dev->SetWindowKeyboardGrab) {
                dev->SetWindowKeyboardGrab(dev, old, false);
            }
        }
        sdlop.grabbed_window = window;
    } else if (sdlop.grabbed_window == window) {
        sdlop.grabbed_window = NULL;
    }
    if (dev->SetWindowMouseGrab && !dev->SetWindowMouseGrab(dev, window, mouse_grabbed)) {
        window->flags &= ~SDL_WINDOW_MOUSE_GRABBED;
    }
    if (dev->SetWindowKeyboardGrab && !dev->SetWindowKeyboardGrab(dev, window, keyboard_grabbed)) {
        window->flags &= ~SDL_WINDOW_KEYBOARD_GRABBED;
    }
    if (sdlop.grabbed_window &&
        !(sdlop.grabbed_window->flags & (SDL_WINDOW_MOUSE_GRABBED | SDL_WINDOW_KEYBOARD_GRABBED))) {
        sdlop.grabbed_window = NULL;
    }
}

static bool set_grab(SDL_Window *window, SDL_WindowFlags flag, bool grabbed)
{
    CHECK_WINDOW(window, false);
    CHECK_WINDOW_NOT_POPUP(window, false);
    if (window->flags & SDL_WINDOW_HIDDEN) {
        if (grabbed) {
            window->pending_flags |= flag;
        } else {
            window->pending_flags &= ~flag;
        }
        return true;
    }
    if (!toggle_flag(window, flag, grabbed)) {
        return true;
    }
    SDLOP_UpdateWindowGrab(window);
    if (grabbed && !(window->flags & flag)) {
        return false;
    }
    return true;
}

bool SDL_SetWindowKeyboardGrab(SDL_Window *window, bool grabbed)
{
    return set_grab(window, SDL_WINDOW_KEYBOARD_GRABBED, grabbed);
}

bool SDL_SetWindowMouseGrab(SDL_Window *window, bool grabbed)
{
    return set_grab(window, SDL_WINDOW_MOUSE_GRABBED, grabbed);
}

bool SDL_GetWindowKeyboardGrab(SDL_Window *window)
{
    CHECK_WINDOW(window, false);
    return window == sdlop.grabbed_window && (window->flags & SDL_WINDOW_KEYBOARD_GRABBED);
}

bool SDL_GetWindowMouseGrab(SDL_Window *window)
{
    CHECK_WINDOW(window, false);
    return window == sdlop.grabbed_window && (window->flags & SDL_WINDOW_MOUSE_GRABBED);
}

SDL_Window *SDL_GetGrabbedWindow(void)
{
    if (sdlop.grabbed_window &&
        (sdlop.grabbed_window->flags & (SDL_WINDOW_MOUSE_GRABBED | SDL_WINDOW_KEYBOARD_GRABBED))) {
        return sdlop.grabbed_window;
    }
    return NULL;
}

bool SDL_SetWindowMouseRect(SDL_Window *window, const SDL_Rect *rect)
{
    CHECK_WINDOW(window, false);
    if (!sdlop.video->SetWindowMouseRect) {
        return SDL_Unsupported();
    }
    SDL_Rect zero = { 0, 0, 0, 0 };
    if (!rect) {
        rect = &zero;
    }
    if (SDL_memcmp(&window->mouse_rect, rect, sizeof(*rect)) == 0) {
        return true;
    }
    window->mouse_rect = *rect;
    return sdlop.video->SetWindowMouseRect(sdlop.video, window);
}

const SDL_Rect *SDL_GetWindowMouseRect(SDL_Window *window)
{
    CHECK_WINDOW(window, NULL);
    return SDL_RectEmpty(&window->mouse_rect) ? NULL : &window->mouse_rect;
}

bool SDL_FlashWindow(SDL_Window *window, SDL_FlashOperation operation)
{
    CHECK_WINDOW(window, false);
    CHECK_WINDOW_NOT_POPUP(window, false);
    if (sdlop.video->FlashWindow) {
        return sdlop.video->FlashWindow(sdlop.video, window, operation);
    }
    return SDL_Unsupported();
}

bool SDL_SetWindowProgressState(SDL_Window *window, SDL_ProgressState state)
{
    CHECK_WINDOW(window, false);
    CHECK_WINDOW_NOT_POPUP(window, false);
    if (state < SDL_PROGRESS_STATE_NONE || state > SDL_PROGRESS_STATE_ERROR) {
        return SDL_InvalidParamError("state");
    }
    window->progress_state = state;
    SDLOP_Desktop_UpdateProgress(window); /* Unity launcher API over D-Bus (stock) */
    return true;
}

SDL_ProgressState SDL_GetWindowProgressState(SDL_Window *window)
{
    CHECK_WINDOW(window, SDL_PROGRESS_STATE_INVALID);
    CHECK_WINDOW_NOT_POPUP(window, SDL_PROGRESS_STATE_INVALID);
    return window->progress_state;
}

bool SDL_SetWindowProgressValue(SDL_Window *window, float value)
{
    CHECK_WINDOW(window, false);
    CHECK_WINDOW_NOT_POPUP(window, false);
    window->progress_value = SDL_clamp(value, 0.0f, 1.0f);
    SDLOP_Desktop_UpdateProgress(window);
    return true;
}

float SDL_GetWindowProgressValue(SDL_Window *window)
{
    CHECK_WINDOW(window, -1.0f);
    CHECK_WINDOW_NOT_POPUP(window, -1.0f);
    return window->progress_value;
}

bool SDL_ShowWindowSystemMenu(SDL_Window *window, int x, int y)
{
    CHECK_WINDOW(window, false);
    CHECK_WINDOW_NOT_POPUP(window, false);
    if (sdlop.video->ShowWindowSystemMenu) {
        sdlop.video->ShowWindowSystemMenu(sdlop.video, window, x, y);
        return true;
    }
    return SDL_Unsupported();
}

bool SDL_SetWindowHitTest(SDL_Window *window, SDL_HitTest callback, void *callback_data)
{
    CHECK_WINDOW(window, false);
    if (!sdlop.video->SetWindowHitTest) {
        return SDL_Unsupported();
    }
    window->hit_test = callback;
    window->hit_test_data = callback_data;
    return sdlop.video->SetWindowHitTest(sdlop.video, window, callback != NULL);
}

static void SDLCALL cleanup_surface_property(void *userdata, void *value)
{
    (void)userdata;
    SDL_DestroySurface((SDL_Surface *)value);
}

bool SDL_SetWindowShape(SDL_Window *window, SDL_Surface *shape)
{
    CHECK_WINDOW(window, false);
    if (!(window->flags & SDL_WINDOW_TRANSPARENT)) {
        return SDL_SetError("Window must be created with SDL_WINDOW_TRANSPARENT");
    }
    SDL_PropertiesID props = SDL_GetWindowProperties(window);
    if (!props) {
        return false;
    }
    SDL_Surface *surface = NULL;
    if (shape) {
        surface = SDL_ConvertSurface(shape, SDL_PIXELFORMAT_ARGB32);
        if (!surface) {
            return false;
        }
    }
    if (!SDL_SetPointerPropertyWithCleanup(props, SDL_PROP_WINDOW_SHAPE_POINTER, surface, cleanup_surface_property, NULL)) {
        return false;
    }
    if (sdlop.video->UpdateWindowShape) {
        if (!sdlop.video->UpdateWindowShape(sdlop.video, window, surface)) {
            return false;
        }
    }
    return true;
}

bool SDL_ScreenSaverEnabled(void)
{
    if (!sdlop.video) {
        return true;
    }
    return !sdlop.suspend_screensaver;
}

static bool set_screensaver(bool suspend)
{
    if (!sdlop.video) {
        return SDL_SetError("Video subsystem has not been initialized");
    }
    if (sdlop.suspend_screensaver == suspend) {
        return true;
    }
    sdlop.suspend_screensaver = suspend;
    if (sdlop.video->SuspendScreenSaver) {
        return sdlop.video->SuspendScreenSaver(sdlop.video);
    }
    return SDL_Unsupported();
}

bool SDL_EnableScreenSaver(void)
{
    return set_screensaver(false);
}

bool SDL_DisableScreenSaver(void)
{
    return set_screensaver(true);
}

SDL_SystemTheme SDL_GetSystemTheme(void)
{
    if (sdlop.video && sdlop.video->GetSystemTheme) {
        const SDL_SystemTheme t = sdlop.video->GetSystemTheme(sdlop.video);
        if (t != SDL_SYSTEM_THEME_UNKNOWN) {
            return t;
        }
    }
    /* desktop sessions (dummy too, for headless tools and tests); consoles
     * have no theme, like stock */
    if (sdlop.video && strcmp(sdlop.video->name, "kmsdrm") != 0 && strcmp(sdlop.video->name, "fbdev") != 0) {
        return SDLOP_Desktop_GetSystemTheme();
    }
    return SDL_SYSTEM_THEME_UNKNOWN;
}

#ifndef SDLop_VIDEO_ANDROID
/* Public SDLop extension (SDL3/SDLop.h). The Android surface-destruction
 * handshake is meaningless off Android (no Java SurfaceHolder), so this is a
 * no-op. The real implementation lives in src/video/android/sdlop_android.c. */
void SDLop_AndroidSetRenderingActive(bool active)
{
    (void)active;
}
#endif
