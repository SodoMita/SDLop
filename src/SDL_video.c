
/*
  SDLop - video / window management core.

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


SDLop_VideoDevice *const SDLOP_VideoDrivers[] = {
#if SDLop_VIDEO_ANDROID
    &SDLop_android_device,
#endif
#if SDLop_VIDEO_WINDOWS
    &SDLop_windows_device,
#endif
#if SDLop_VIDEO_WEB
    &SDLop_web_device,
#endif
#if SDLop_VIDEO_WAYLAND
    &SDLop_wayland_device,
#endif
#if SDLop_VIDEO_X11
    &SDLop_x11_device,
#endif
#if SDLop_VIDEO_KMSDRM
    &SDLop_kmsdrm_device,
#endif
#if SDLop_VIDEO_FBDEV && defined(__linux__)
    &SDLop_fbdev_device,
#endif
    &SDLop_dummy_device,
    /* Explicit-only (SDL_VIDEODRIVER=offscreen): listed after dummy so the
     * automatic fallback still ends at dummy, as before. */
    &SDLop_offscreen_device,
};

#define SDLOP_NUM_VIDEO_DRIVERS ((int)SDL_arraysize(SDLOP_VideoDrivers))
int SDLOP_NumVideoDrivers(void) { return SDLOP_NUM_VIDEO_DRIVERS; }

static const char *default_driver_order(void)
{
    const char *hint = SDL_GetHint(SDL_HINT_VIDEO_DRIVER);
    return hint;
}

static void video_post_init(void)
{
    /* desktop sessions: system theme from the settings portal (async) */
    if (strcmp(sdlop.video->name, "wayland") == 0 || strcmp(sdlop.video->name, "x11") == 0) {
        SDLOP_Desktop_Init();
    }
    sdlop.grabbed_window = NULL;
    sdlop.suspend_screensaver = false;
    /* stock SDL3 inhibits the screensaver unless the app opts in */
    if (!SDL_GetHintBoolean(SDL_HINT_VIDEO_ALLOW_SCREENSAVER, false)) {
        sdlop.suspend_screensaver = true;
        if (sdlop.video->SuspendScreenSaver) {
            sdlop.video->SuspendScreenSaver(sdlop.video);
        }
    }
}

bool SDLOP_VideoInit(void)
{
    const char *driver = default_driver_order();

    if (driver && driver[0]) {
        for (int i = 0; i < SDLOP_NUM_VIDEO_DRIVERS; i++) {
            if (strcasecmp(SDLOP_VideoDrivers[i]->name, driver) == 0) {
                if (SDLOP_VideoDrivers[i]->Init(SDLOP_VideoDrivers[i])) {
                    sdlop.video = SDLOP_VideoDrivers[i];
                    video_post_init();
                    return true;
                }
                return false;
            }
        }
        return SDL_SetError("%s not available", driver);
    }

    /* try drivers in order */
    for (int i = 0; i < SDLOP_NUM_VIDEO_DRIVERS; i++) {
        if (SDLOP_VideoDrivers[i]->Init(SDLOP_VideoDrivers[i])) {
            sdlop.video = SDLOP_VideoDrivers[i];
            SDL_ClearError(); /* drop errors of drivers tried before */
            video_post_init();
            return true;
        }
    }
    return SDL_SetError("No available video device");
}

void SDLOP_VideoQuit(void)
{
    /* destroy remaining windows first */
    while (sdlop.windows) {
        SDL_DestroyWindow(sdlop.windows);
    }
    /* windows give their modes back on destroy; catch anything left over */
    for (int i = 0; i < sdlop.num_displays; i++) {
        SDLop_Display *d = &sdlop.displays[i];
        d->fullscreen_window = NULL;
        if (d->current_mode.w > 0 && sdlop.video && sdlop.video->SetDisplayMode) {
            sdlop.video->SetDisplayMode(sdlop.video, d, &d->desktop_mode);
        }
        memset(&d->current_mode, 0, sizeof(d->current_mode));
    }
    SDLOP_GL_Quit();
    SDLOP_Vulkan_Quit();
    SDLOP_MouseQuit(); /* cursors hold driver resources */
    sdlop.grabbed_window = NULL;
    sdlop.keyboard_grabbed_elsewhere = false;
    sdlop.pointer_grabbed_elsewhere = false;
    sdlop.suspend_screensaver = false;
    if (sdlop.video) {
        sdlop.video->Quit(sdlop.video);
        sdlop.video = NULL;
    }
    SDLOP_RemoveAllPens();
    SDLOP_IME_DBus_Quit(); /* drivers quit it; this catches any other use */
    SDLOP_Desktop_Quit();
    SDLOP_Dialog_Quit();
    SDLOP_DBus_Quit();
    /* drivers are responsible for DelDisplay at Quit; make sure nothing leaks */
    for (int i = 0; i < sdlop.num_displays; i++) {
        SDLop_Display *d = &sdlop.displays[i];
        free(d->fullscreen_modes);
        d->fullscreen_modes = NULL;
        d->num_fullscreen_modes = 0;
        if (d->props) {
            SDL_DestroyProperties(d->props);
            d->props = 0;
        }
        free(d->name);
        d->name = NULL;
    }
    memset(sdlop.displays, 0, sizeof(sdlop.displays));
    sdlop.num_displays = 0;
}

void SDLOP_AddWindow(SDL_Window *window)
{
    window->next = sdlop.windows;
    sdlop.windows = window;
    sdlop.num_windows++;
}

void SDLOP_RemoveWindow(SDL_Window *window)
{
    SDL_Window **pp = &sdlop.windows;
    while (*pp) {
        if (*pp == window) {
            *pp = window->next;
            sdlop.num_windows--;
            break;
        }
        pp = &(*pp)->next;
    }
    if (sdlop.keyboard_focus == window) {
        sdlop.keyboard_focus = NULL;
    }
    SDLOP_IME_DBus_WindowDestroyed(window); /* its input context focus goes */
    if (sdlop.mouse_focus == window) {
        sdlop.mouse_focus = NULL;
        SDLOP_RawInputResetPointerFrame();
        sdlop.mouse_has_position = false;
    }
    if (sdlop.relative_mode_window == window) {
        sdlop.relative_mode_window = NULL;
    }
}

SDL_WindowID SDLOP_FocusWindowID(void)
{
    if (sdlop.keyboard_focus) {
        return sdlop.keyboard_focus->id;
    }
    return sdlop.windows ? sdlop.windows->id : 0;
}

SDL_Window *SDLOP_GetFocusedKeyboardWindow(void)
{
    return sdlop.keyboard_focus ? sdlop.keyboard_focus : sdlop.windows;
}

/* ------------------------------------------------------------------ */
/* Display list                                                       */
/* ------------------------------------------------------------------ */

/* SDL3's cmpmodes: widest first, then tallest, then deepest, then fastest. */
static int cmp_display_modes(const void *A, const void *B)
{
    const SDL_DisplayMode *a = (const SDL_DisplayMode *)A;
    const SDL_DisplayMode *b = (const SDL_DisplayMode *)B;
    int a_refresh = a->refresh_rate_numerator > 0 && a->refresh_rate_denominator > 0
                        ? a->refresh_rate_numerator * 100 / a->refresh_rate_denominator
                        : (int)(a->refresh_rate * 100);
    int b_refresh = b->refresh_rate_numerator > 0 && b->refresh_rate_denominator > 0
                        ? b->refresh_rate_numerator * 100 / b->refresh_rate_denominator
                        : (int)(b->refresh_rate * 100);
    int a_bpp = SDLOP_BytesPerPixel(a->format);
    int b_bpp = SDLOP_BytesPerPixel(b->format);
    int a_density = (int)(a->pixel_density * 100);
    int b_density = (int)(b->pixel_density * 100);

    if (a->w != b->w) {
        return b->w - a->w;
    } else if (a->h != b->h) {
        return b->h - a->h;
    } else if (a_bpp != b_bpp) {
        return b_bpp - a_bpp;
    } else if (a->format != b->format) {
        return b->format > a->format ? 1 : -1;
    } else if (a_refresh != b_refresh) {
        return b_refresh - a_refresh;
    } else if (a_density != b_density) {
        return a_density - b_density;
    }
    return 0;
}

void SDLOP_FinalizeDisplayMode(SDL_DisplayMode *mode)
{
    if (mode->pixel_density <= 0.0f) {
        mode->pixel_density = 1.0f;
    }
    if (mode->refresh_rate_numerator > 0) {
        if (mode->refresh_rate_denominator <= 0) {
            mode->refresh_rate_denominator = 1;
        }
        mode->refresh_rate = (float)mode->refresh_rate_numerator / (float)mode->refresh_rate_denominator;
    }
}

bool SDLOP_AddFullscreenDisplayMode(SDL_DisplayID displayID, const SDL_DisplayMode *mode)
{
    SDLop_Display *d = SDLOP_DisplayByID(displayID);
    if (!d || !mode) {
        return false;
    }
    SDL_DisplayMode new_mode = *mode;
    new_mode.displayID = displayID;
    new_mode.internal = NULL;
    SDLOP_FinalizeDisplayMode(&new_mode);

    /* dedupe */
    for (int i = 0; i < d->num_fullscreen_modes; i++) {
        if (cmp_display_modes(&new_mode, &d->fullscreen_modes[i]) == 0) {
            return false;
        }
    }
    SDL_DisplayMode *modes = (SDL_DisplayMode *)realloc(d->fullscreen_modes,
                                                        (size_t)(d->num_fullscreen_modes + 1) * sizeof(SDL_DisplayMode));
    if (!modes) {
        SDL_OutOfMemory();
        return false;
    }
    d->fullscreen_modes = modes;
    d->fullscreen_modes[d->num_fullscreen_modes++] = new_mode;
    qsort(d->fullscreen_modes, (size_t)d->num_fullscreen_modes, sizeof(SDL_DisplayMode), cmp_display_modes);
    return true;
}

void SDLOP_UpdateWindowDisplay(SDL_Window *window)
{
    if (!window || sdlop.num_displays == 0) {
        return;
    }
    SDL_Rect bounds = { window->x, window->y, window->w, window->h };
    SDL_DisplayID new_id = 0;
    if ((window->flags & SDL_WINDOW_FULLSCREEN) && window->has_fullscreen_mode
        && window->fullscreen_mode.displayID) {
        new_id = window->fullscreen_mode.displayID;
    } else {
        new_id = SDL_GetDisplayForRect(&bounds);
    }
    if (new_id && new_id != window->displayID) {
        window->displayID = new_id;
        SDLOP_SendWindowEvent(window, SDL_EVENT_WINDOW_DISPLAY_CHANGED, 0, 0);
    }
}

int SDLOP_GetDisplayIndexById(SDL_DisplayID displayID)
{
    for (int i = 0; i < sdlop.num_displays; i++) {
        if (sdlop.displays[i].id == displayID) {
            return i;
        }
    }
    return -1;
}

SDL_DisplayID SDLOP_GetDisplayIdAtIndex(int index)
{
    if (index < 0 || index >= sdlop.num_displays) {
        return 0;
    }
    return sdlop.displays[index].id;
}

SDLop_Display *SDLOP_DisplayByID(SDL_DisplayID displayID)
{
    int i = SDLOP_GetDisplayIndexById(displayID);
    return i >= 0 ? &sdlop.displays[i] : NULL;
}

static void SDLOP_ReflowDisplayBounds(void)
{
    int x = 0;
    for (int i = 0; i < sdlop.num_displays; i++) {
        SDLop_Display *d = &sdlop.displays[i];
        d->bounds.x = x;
        d->bounds.y = 0;
        x += d->bounds.w;
    }
}

bool SDLOP_GetDisplayBoundsById(SDL_DisplayID displayID, SDL_Rect *rect)
{
    SDLop_Display *d = SDLOP_DisplayByID(displayID);
    if (!d || !rect) {
        return false;
    }
    *rect = d->bounds;
    return true;
}

SDL_DisplayID SDLOP_AddDisplay(const char *name, int w, int h, int refresh_mhz,
                               SDL_DisplayOrientation natural_orientation,
                               void *internal, bool send_event)
{
    if (sdlop.num_displays >= SDLOP_MAX_DISPLAYS) {
        SDL_SetError("SDLOP_MAX_DISPLAYS reached");
        return 0;
    }
    if (w <= 0 || h <= 0) {
        SDL_SetError("Invalid display mode");
        return 0;
    }
    SDLop_Display *d = &sdlop.displays[sdlop.num_displays++];
    memset(d, 0, sizeof(*d));
    d->id = ++sdlop.next_display_id;
    d->name = strdup(name && *name ? name : "display");
    d->content_scale = 1.0f;
    d->natural_orientation = natural_orientation;
    d->current_orientation = natural_orientation;
    d->internal = internal;
    d->bounds.w = w;
    d->bounds.h = h;
    d->desktop_mode.displayID = d->id;
    d->desktop_mode.format = SDL_PIXELFORMAT_ARGB8888;
    d->desktop_mode.w = w;
    d->desktop_mode.h = h;
    d->desktop_mode.pixel_density = 1.0f;
    if (refresh_mhz > 0) {
        d->desktop_mode.refresh_rate = refresh_mhz / 1000.0f;
        d->desktop_mode.refresh_rate_numerator = refresh_mhz;
        d->desktop_mode.refresh_rate_denominator = 1000;
    } else {
        d->desktop_mode.refresh_rate = 0.0f;
        d->desktop_mode.refresh_rate_numerator = 0;
        d->desktop_mode.refresh_rate_denominator = 0;
    }
    d->desktop_mode.internal = NULL;
    d->fullscreen_modes = NULL;
    d->num_fullscreen_modes = 0;
    d->props = 0;
    SDLOP_ReflowDisplayBounds();
    /* the desktop mode is always an available exclusive mode; backends add
     * their full list on top of this */
    SDLOP_AddFullscreenDisplayMode(d->id, &d->desktop_mode);
    if (send_event) {
        SDLOP_SendDisplayEvent(d->id, SDL_EVENT_DISPLAY_ADDED, 0, 0);
    }
    return d->id;
}

void SDLOP_SetDisplayPixelDensity(SDL_DisplayID displayID, float pixel_density)
{
    const int i = SDLOP_GetDisplayIndexById(displayID);
    if (i < 0 || pixel_density <= 0.0f) {
        return;
    }
    SDLop_Display *d = &sdlop.displays[i];
    d->desktop_mode.pixel_density = pixel_density;
    for (int m = 0; m < d->num_fullscreen_modes; m++) {
        d->fullscreen_modes[m].pixel_density = pixel_density;
    }
}

/* Update a display's natural/current orientation after AddDisplay. Backends
 * whose orientation is dynamic (Android: the Activity reports the display
 * rotation) call this; a current-orientation change fires
 * SDL_EVENT_DISPLAY_ORIENTATION with the new value in data1, like SDL3. */
void SDLOP_SetDisplayOrientation(SDL_DisplayID displayID, SDL_DisplayOrientation natural,
                                 SDL_DisplayOrientation current)
{
    const int i = SDLOP_GetDisplayIndexById(displayID);
    if (i < 0) {
        return;
    }
    SDLop_Display *d = &sdlop.displays[i];
    d->natural_orientation = natural;
    if (d->current_orientation != current) {
        d->current_orientation = current;
        SDLOP_SendDisplayEvent(displayID, SDL_EVENT_DISPLAY_ORIENTATION, current, 0);
    }
}

/* A backend whose "screen" is not a real monitor - the web canvas is the
 * obvious one - reports its size here when it changes: the bounds, the desktop
 * mode and the fullscreen list all follow it, and the app hears about it.
 *
 * This is the size-only sibling of SDLOP_SetDisplayDesktopMode() below, which
 * is the same bookkeeping plus a refresh rate and a content scale, and its own
 * event set (DESKTOP+CURRENT_MODE and CONTENT_SCALE_CHANGED, where this one
 * sends DESKTOP+USABLE_BOUNDS). They are deliberately separate rather than one
 * helper with flags: the canvas has no refresh rate to report and the Android
 * panel has no usable-bounds notion. */
void SDLOP_SetDisplayDesktopSize(SDL_DisplayID displayID, int w, int h)
{
    const int i = SDLOP_GetDisplayIndexById(displayID);
    if (i < 0 || w <= 0 || h <= 0) {
        return;
    }
    SDLop_Display *d = &sdlop.displays[i];
    if (d->bounds.w == w && d->bounds.h == h) {
        return;
    }
    const int old_w = d->bounds.w;
    const int old_h = d->bounds.h;
    d->bounds.w = w;
    d->bounds.h = h;
    SDLOP_ReflowDisplayBounds();
    d->desktop_mode.w = w;
    d->desktop_mode.h = h;
    /* the desktop mode was added to the fullscreen list as a copy */
    for (int m = 0; m < d->num_fullscreen_modes; m++) {
        if (d->fullscreen_modes[m].w == old_w && d->fullscreen_modes[m].h == old_h) {
            d->fullscreen_modes[m].w = w;
            d->fullscreen_modes[m].h = h;
        }
    }
    SDLOP_SendDisplayEvent(d->id, SDL_EVENT_DISPLAY_DESKTOP_MODE_CHANGED, 0, 0);
    SDLOP_SendDisplayEvent(d->id, SDL_EVENT_DISPLAY_USABLE_BOUNDS_CHANGED, 0, 0);
}

/* Update a display's desktop mode (size/refresh) and content scale after
 * AddDisplay - SDLOP_SetDisplayDesktopSize() above does the same for a backend
 * whose screen has no refresh rate of its own. Dynamic-display backends
 * (Android: the Activity reports the
 * surface size, panel refresh rate and densityDpi/160 on every surfaceChanged)
 * call this so SDL_GetDisplayBounds / SDL_GetCurrentDisplayMode /
 * SDL_GetDisplayContentScale stay truthful across rotation and density changes.
 * Like SDL3, size/refresh changes are signalled via DESKTOP_MODE_CHANGED +
 * CURRENT_MODE_CHANGED (there is no DISPLAY_RESIZED event); a content-scale
 * change fires CONTENT_SCALE_CHANGED. Only the main thread calls this. */
void SDLOP_SetDisplayDesktopMode(SDL_DisplayID displayID, int w, int h, int refresh_mhz,
                                 float content_scale)
{
    const int i = SDLOP_GetDisplayIndexById(displayID);
    if (i < 0 || w <= 0 || h <= 0) {
        return;
    }
    SDLop_Display *d = &sdlop.displays[i];
    SDL_DisplayMode next = d->desktop_mode;
    next.w = w;
    next.h = h;
    if (refresh_mhz > 0) {
        next.refresh_rate = refresh_mhz / 1000.0f;
        next.refresh_rate_numerator = refresh_mhz;
        next.refresh_rate_denominator = 1000;
    }
    const bool mode_changed =
        d->desktop_mode.w != w || d->desktop_mode.h != h ||
        fabsf(d->desktop_mode.refresh_rate - next.refresh_rate) >= 0.01f;
    const bool scale_changed = content_scale > 0.0f && d->content_scale != content_scale;

    d->desktop_mode = next;
    d->bounds.w = w;
    d->bounds.h = h;
    /* Android exposes a single mode; keep the lone fullscreen entry in sync. */
    if (d->num_fullscreen_modes == 1) {
        d->fullscreen_modes[0] = next;
    }
    SDLOP_ReflowDisplayBounds();
    if (scale_changed) {
        d->content_scale = content_scale;
    }

    if (mode_changed) {
        SDLOP_SendDisplayEvent(displayID, SDL_EVENT_DISPLAY_DESKTOP_MODE_CHANGED, 0, 0);
        if (d->current_mode.w == 0) {
            SDLOP_SendDisplayEvent(displayID, SDL_EVENT_DISPLAY_CURRENT_MODE_CHANGED, 0, 0);
        }
    }
    if (scale_changed) {
        SDLOP_SendDisplayEvent(displayID, SDL_EVENT_DISPLAY_CONTENT_SCALE_CHANGED, 0, 0);
    }
}

void SDLOP_DelDisplay(SDL_DisplayID displayID, bool send_event)
{
    int i = SDLOP_GetDisplayIndexById(displayID);
    if (i < 0) {
        return;
    }
    SDLop_Display *d = &sdlop.displays[i];
    if (send_event) {
        SDLOP_SendDisplayEvent(displayID, SDL_EVENT_DISPLAY_REMOVED, 0, 0);
    }
    free(d->name);
    free(d->fullscreen_modes);
    d->fullscreen_modes = NULL;
    d->num_fullscreen_modes = 0;
    if (d->props) {
        SDL_DestroyProperties(d->props);
        d->props = 0;
    }
    memset(d, 0, sizeof(*d));
    if (i < sdlop.num_displays - 1) {
        memmove(&sdlop.displays[i], &sdlop.displays[i + 1],
                (size_t)(sdlop.num_displays - i - 1) * sizeof(SDLop_Display));
    }
    sdlop.num_displays--;
    memset(&sdlop.displays[sdlop.num_displays], 0, sizeof(SDLop_Display));
    SDLOP_ReflowDisplayBounds();
}
