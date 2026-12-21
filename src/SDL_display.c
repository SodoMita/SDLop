/* SDLop - public display API (SDL_video.h). Split from SDL_video.c
   at its section banners. */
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
