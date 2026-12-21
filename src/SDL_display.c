/*
  SDLop - display list and public display API (SDL_video.h),
  split from SDL_video.c: displays and windows change for different
  reasons and now compile separately.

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

/* ------------------------------------------------------------------ */
/* Public display API                                                  */
/* ------------------------------------------------------------------ */

SDL_DisplayID *SDL_GetDisplays(int *count)
{
    if (!sdlop.video) {
        if (count) {
            *count = 0;
        }
        (void)SDL_SetError("Video subsystem not initialized");
        return NULL;
    }
    SDL_DisplayID *ids = (SDL_DisplayID *)calloc((size_t)sdlop.num_displays + 1, sizeof(SDL_DisplayID));
    if (!ids) {
        if (count) {
            *count = 0;
        }
        SDL_OutOfMemory();
        return NULL;
    }
    for (int i = 0; i < sdlop.num_displays; i++) {
        ids[i] = sdlop.displays[i].id;
    }
    ids[sdlop.num_displays] = 0;
    if (count) {
        *count = sdlop.num_displays;
    }
    return ids; /* caller frees with free() (SDLop has no SDL_free) */
}

SDL_DisplayID SDL_GetPrimaryDisplay(void)
{
    if (!sdlop.video || sdlop.num_displays == 0) {
        (void)SDL_SetError("Video subsystem not initialized");
        return 0;
    }
    return sdlop.displays[0].id;
}

SDL_PropertiesID SDL_GetDisplayProperties(SDL_DisplayID displayID)
{
    SDLop_Display *d = SDLOP_DisplayByID(displayID);
    if (!d) {
        SDL_SetError("Invalid display");
        return 0;
    }
    if (d->props == 0) {
        d->props = SDL_CreateProperties();
        if (d->props) {
            SDL_SetBooleanProperty(d->props, SDL_PROP_DISPLAY_HDR_ENABLED_BOOLEAN, false);
        }
    }
    return d->props;
}

const char *SDL_GetDisplayName(SDL_DisplayID displayID)
{
    SDLop_Display *d = SDLOP_DisplayByID(displayID);
    return d ? d->name : NULL;
}

bool SDL_GetDisplayBounds(SDL_DisplayID displayID, SDL_Rect *rect)
{
    SDLop_Display *d = SDLOP_DisplayByID(displayID);
    if (!d) {
        SDL_SetError("Invalid display");
        return false;
    }
    if (!rect) {
        SDL_SetError("rect is NULL");
        return false;
    }
    *rect = d->bounds;
    return true;
}

bool SDL_GetDisplayUsableBounds(SDL_DisplayID displayID, SDL_Rect *rect)
{
    /* SDLop has no chrome; usable == entire display bounds */
    return SDL_GetDisplayBounds(displayID, rect);
}

SDL_DisplayOrientation SDL_GetNaturalDisplayOrientation(SDL_DisplayID displayID)
{
    SDLop_Display *d = SDLOP_DisplayByID(displayID);
    return d ? d->natural_orientation : SDL_ORIENTATION_UNKNOWN;
}

SDL_DisplayOrientation SDL_GetCurrentDisplayOrientation(SDL_DisplayID displayID)
{
    SDLop_Display *d = SDLOP_DisplayByID(displayID);
    return d ? d->current_orientation : SDL_ORIENTATION_UNKNOWN;
}

/* Set a display's content scale without an event: for a backend that knows the
 * scale when it registers the display (the web canvas: the page's
 * devicePixelRatio), before any app could have asked. */
void SDLOP_SetDisplayContentScale(SDL_DisplayID displayID, float content_scale)
{
    SDLop_Display *d = SDLOP_DisplayByID(displayID);
    if (d && content_scale > 0.0f) {
        d->content_scale = content_scale;
    }
}

float SDL_GetDisplayContentScale(SDL_DisplayID displayID)
{
    SDLop_Display *d = SDLOP_DisplayByID(displayID);
    return d ? d->content_scale : 1.0f;
}

SDL_DisplayMode **SDL_GetFullscreenDisplayModes(SDL_DisplayID displayID, int *count)
{
    if (count) {
        *count = 0;
    }
    SDLop_Display *d = SDLOP_DisplayByID(displayID);
    if (!d) {
        SDL_SetError("Invalid display");
        return NULL;
    }
    int num_modes = d->num_fullscreen_modes;
    SDL_DisplayMode **result = (SDL_DisplayMode **)malloc(
        (size_t)(num_modes + 1) * sizeof(*result) + (size_t)num_modes * sizeof(**result));
    if (!result) {
        SDL_OutOfMemory();
        return NULL;
    }
    SDL_DisplayMode *modes = (SDL_DisplayMode *)((Uint8 *)result + (size_t)(num_modes + 1) * sizeof(*result));
    if (num_modes) {
        memcpy(modes, d->fullscreen_modes, (size_t)num_modes * sizeof(*modes));
    }
    for (int i = 0; i < num_modes; i++) {
        result[i] = &modes[i];
    }
    result[num_modes] = NULL;
    if (count) {
        *count = num_modes;
    }
    return result;
}

bool SDL_GetClosestFullscreenDisplayMode(SDL_DisplayID displayID, int w, int h, float refresh_rate, bool include_high_density_modes, SDL_DisplayMode *result)
{
    if (!result) {
        return SDL_SetError("Invalid parameter 'closest'");
    }
    memset(result, 0, sizeof(*result));

    SDLop_Display *d = SDLOP_DisplayByID(displayID);
    if (!d) {
        return SDL_SetError("Invalid display");
    }

    float aspect_ratio;
    if (h > 0) {
        aspect_ratio = (float)w / (float)h;
    } else {
        aspect_ratio = 1.0f;
    }

    if (refresh_rate == 0.0f) {
        refresh_rate = d->desktop_mode.refresh_rate;
    }

    const SDL_DisplayMode *mode, *closest = NULL;
    for (int i = 0; i < d->num_fullscreen_modes; i++) {
        mode = &d->fullscreen_modes[i];

        if (w > mode->w) {
            /* modes are sorted largest-first: no larger modes remain */
            break;
        }
        if (h > mode->h) {
            /* wider, but not tall enough; closer modes may still follow */
            continue;
        }
        if (mode->pixel_density > 1.0f && !include_high_density_modes) {
            continue;
        }
        if (closest) {
            float current_aspect_ratio = (float)mode->w / (float)mode->h;
            float closest_aspect_ratio = (float)closest->w / (float)closest->h;
            if (fabsf(aspect_ratio - closest_aspect_ratio) < fabsf(aspect_ratio - current_aspect_ratio)) {
                /* the mode we already found has a better aspect ratio match */
                continue;
            }
            if (mode->w == closest->w && mode->h == closest->h) {
                if (fabsf(closest->refresh_rate - refresh_rate) < fabsf(mode->refresh_rate - refresh_rate)) {
                    continue;
                }
                if (SDLOP_BytesPerPixel(closest->format) > SDLOP_BytesPerPixel(mode->format)) {
                    /* prefer the highest color depth */
                    continue;
                }
            }
        }
        closest = mode;
    }
    if (!closest) {
        return SDL_SetError("Couldn't find any matching video modes");
    }
    *result = *closest;
    return true;
}

const SDL_DisplayMode *SDL_GetDesktopDisplayMode(SDL_DisplayID displayID)
{
    SDLop_Display *d = SDLOP_DisplayByID(displayID);
    return d ? &d->desktop_mode : NULL;
}

const SDL_DisplayMode *SDL_GetCurrentDisplayMode(SDL_DisplayID displayID)
{
    SDLop_Display *d = SDLOP_DisplayByID(displayID);
    if (!d) {
        return NULL;
    }
    return d->current_mode.w > 0 ? &d->current_mode : &d->desktop_mode;
}

static bool same_mode(const SDL_DisplayMode *a, const SDL_DisplayMode *b)
{
    return a->w == b->w && a->h == b->h && a->pixel_density == b->pixel_density &&
           fabsf(a->refresh_rate - b->refresh_rate) < 0.01f;
}

void SDLOP_SetCurrentDisplayMode(SDL_DisplayID displayID, const SDL_DisplayMode *mode)
{
    SDLop_Display *d = SDLOP_DisplayByID(displayID);
    if (!d) {
        return;
    }
    SDL_DisplayMode next;
    memset(&next, 0, sizeof(next));
    if (mode && !same_mode(mode, &d->desktop_mode)) {
        next = *mode;
        next.displayID = displayID;
        SDLOP_FinalizeDisplayMode(&next);
    }
    const SDL_DisplayMode *was = d->current_mode.w > 0 ? &d->current_mode : &d->desktop_mode;
    const SDL_DisplayMode *now = next.w > 0 ? &next : &d->desktop_mode;
    const bool changed = !same_mode(was, now);
    d->current_mode = next;
    if (changed) {
        SDLOP_SendDisplayEvent(displayID, SDL_EVENT_DISPLAY_CURRENT_MODE_CHANGED, 0, 0);
    }
}

static Uint64 mode_switch_deadline;

bool SDLOP_DisplayModeSwitchPending(void)
{
    return mode_switch_deadline && SDL_GetTicks() < mode_switch_deadline;
}

/* mode == NULL: back to the desktop mode */
static bool set_display_mode(SDLop_Display *d, const SDL_DisplayMode *mode)
{
    const SDL_DisplayMode *target = mode ? mode : &d->desktop_mode;
    const SDL_DisplayMode *cur = d->current_mode.w > 0 ? &d->current_mode : &d->desktop_mode;
    if (same_mode(target, cur)) {
        return true;
    }
    if (!sdlop.video || !sdlop.video->SetDisplayMode) {
        return true; /* emulated */
    }
    const SDL_DisplayID id = d->id;
    mode_switch_deadline = SDL_GetTicks() + 400; /* stock: PENDING_FOCUS_TIME * 2 */
    if (!sdlop.video->SetDisplayMode(sdlop.video, d, target)) {
        return false;
    }
    /* the driver may have refreshed the display table meanwhile */
    SDLOP_SetCurrentDisplayMode(id, mode ? target : NULL);
    return true;
}

void SDLOP_UpdateFullscreenMode(SDL_Window *window, bool enter)
{
    if (!sdlop.video || !sdlop.video->SetDisplayMode || !window) {
        return;
    }
    const bool exclusive = enter && window->has_fullscreen_mode && window->fullscreen_mode.w > 0 &&
                           (window->flags & SDL_WINDOW_FULLSCREEN) && !window->is_destroying &&
                           !(window->flags & (SDL_WINDOW_HIDDEN | SDL_WINDOW_MINIMIZED));
    const SDL_DisplayID target = exclusive ? (window->fullscreen_mode.displayID ? window->fullscreen_mode.displayID
                                                                                : SDL_GetDisplayForWindow(window))
                                           : 0;
    /* give back what this window holds elsewhere (or everywhere on leave) */
    for (int i = 0; i < sdlop.num_displays; i++) {
        SDLop_Display *d = &sdlop.displays[i];
        if (d->fullscreen_window == window && d->id != target) {
            d->fullscreen_window = NULL;
            set_display_mode(d, NULL);
        }
    }
    SDLop_Display *d = SDLOP_DisplayByID(target);
    if (!d) {
        return;
    }
    SDL_DisplayMode m;
    const SDL_DisplayMode *fm = &window->fullscreen_mode;
    if (!SDL_GetClosestFullscreenDisplayMode(d->id, fm->w, fm->h, fm->refresh_rate, fm->pixel_density > 1.0f, &m)) {
        return;
    }
    if (set_display_mode(d, &m)) {
        /* SDLOP_DisplayByID again: the driver may have re-sorted the table */
        SDLop_Display *after = SDLOP_DisplayByID(target);
        if (after) {
            after->fullscreen_window = window;
        }
    }
}

SDL_DisplayID SDL_GetDisplayForPoint(const SDL_Point *point)
{
    if (!point) {
        return SDL_GetPrimaryDisplay();
    }
    for (int i = 0; i < sdlop.num_displays; i++) {
        SDLop_Display *d = &sdlop.displays[i];
        if (point->x >= d->bounds.x && point->x < d->bounds.x + d->bounds.w &&
            point->y >= d->bounds.y && point->y < d->bounds.y + d->bounds.h) {
            return d->id;
        }
    }
    return SDL_GetPrimaryDisplay();
}

SDL_DisplayID SDL_GetDisplayForRect(const SDL_Rect *rect)
{
    if (!rect) {
        return SDL_GetPrimaryDisplay();
    }
    SDL_DisplayID best = 0;
    int64_t best_overlap = 0;
    for (int i = 0; i < sdlop.num_displays; i++) {
        SDLop_Display *d = &sdlop.displays[i];
        int x1 = rect->x > d->bounds.x ? rect->x : d->bounds.x;
        int y1 = rect->y > d->bounds.y ? rect->y : d->bounds.y;
        int x2 = rect->x + rect->w < d->bounds.x + d->bounds.w ? rect->x + rect->w : d->bounds.x + d->bounds.w;
        int y2 = rect->y + rect->h < d->bounds.y + d->bounds.h ? rect->y + rect->h : d->bounds.y + d->bounds.h;
        if (x2 > x1 && y2 > y1) {
            int64_t overlap = (int64_t)(x2 - x1) * (int64_t)(y2 - y1);
            if (overlap > best_overlap) {
                best_overlap = overlap;
                best = d->id;
            }
        }
    }
    if (best) {
        return best;
    }
    SDL_Point center = { rect->x + rect->w / 2, rect->y + rect->h / 2 };
    return SDL_GetDisplayForPoint(&center);
}

SDL_DisplayID SDL_GetDisplayForWindow(SDL_Window *window)
{
    if (!window) {
        return 0;
    }
    /* an explicit fullscreen display overrides all */
    if ((window->flags & SDL_WINDOW_FULLSCREEN) && window->has_fullscreen_mode
        && window->fullscreen_mode.displayID) {
        return window->fullscreen_mode.displayID;
    }
    SDL_Rect wr = { window->x, window->y, window->w, window->h };
    return SDL_GetDisplayForRect(&wr);
}

float SDL_GetWindowPixelDensity(SDL_Window *window)
{
    /* stock: pixel size / window size */
    int w = 0, h = 0, pw = 0, ph = 0;
    if (!SDL_GetWindowSize(window, &w, &h) || !SDL_GetWindowSizeInPixels(window, &pw, &ph)) {
        return 0.0f;
    }
    return w > 0 ? (float)pw / (float)w : 1.0f;
}
