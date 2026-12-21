/* SDLop - cursors (SDL_mouse.h). Split from SDL_mouse.c at its
   section banners. */
#include "internal/sdlop_internal.h"

#if !defined(_MSC_VER) /* no <strings.h> on MSVC; sdlop_msvc_compat.h provides the macros */
#if !defined(_MSC_VER) /* no <strings.h> on MSVC; sdlop_msvc_compat.h provides the macros */
#if !defined(_MSC_VER) /* MSVC has no <strings.h>; the build force-includes sdlop_msvc_compat.h */
#include <strings.h>
#endif
#endif
#endif

/* ------------------------------------------------------------------ */
/* cursors                                                             */
/* ------------------------------------------------------------------ */

static SDL_Cursor *cursors;      /* every live cursor (incl. animation frames) */
static SDL_Cursor *def_cursor;
static SDL_Cursor *cur_cursor;
static bool cursor_hidden;       /* SDL_HideCursor */
static bool cursors_initialized;

static SDL_Cursor *alloc_cursor(SDL_SystemCursor system_id, SDL_Surface *argb, int hot_x, int hot_y)
{
    SDL_Cursor *cursor = (SDL_Cursor *)SDL_calloc(1, sizeof(*cursor));
    if (!cursor) {
        return NULL;
    }
    cursor->system_id = system_id;
    cursor->hot_x = hot_x;
    cursor->hot_y = hot_y;
    if (argb) {
        cursor->surface = SDL_DuplicateSurface(argb);
        if (!cursor->surface) {
            SDL_free(cursor);
            return NULL;
        }
    }
    if (sdlop.video && sdlop.video->CreateCursor && !sdlop.video->CreateCursor(sdlop.video, cursor)) {
        SDL_DestroySurface(cursor->surface);
        SDL_free(cursor);
        return NULL;
    }
    return cursor;
}

static void free_cursor(SDL_Cursor *cursor)
{
    if (sdlop.video && sdlop.video->FreeCursor) {
        sdlop.video->FreeCursor(sdlop.video, cursor);
    }
    for (int i = 0; i < cursor->num_frames; ++i) {
        free_cursor(cursor->frames[i]);
    }
    SDL_free(cursor->frames);
    SDL_free(cursor->durations);
    SDL_DestroySurface(cursor->surface);
    SDL_free(cursor);
}

static void link_cursor(SDL_Cursor *cursor)
{
    cursor->next = cursors;
    cursors = cursor;
}

static void ensure_cursors(void)
{
    if (cursors_initialized || !sdlop.video) {
        return;
    }
    cursors_initialized = true;
    cursor_hidden = false;
    SDL_Cursor *c = NULL;
    if (sdlop.video->CreateCursor) {
        c = alloc_cursor(SDL_SYSTEM_CURSOR_DEFAULT, NULL, 0, 0);
    }
    if (!c) {
        /* stock SDL_PostInitMouse: a blank 1x1 cursor keeps the API sane */
        SDL_Surface *surface = SDL_CreateSurface(1, 1, SDL_PIXELFORMAT_ARGB8888);
        if (surface) {
            SDL_memset(surface->pixels, 0, (size_t)surface->h * (size_t)surface->pitch);
            c = alloc_cursor(SDL_SYSTEM_CURSOR_COUNT, surface, 0, 0);
            SDL_DestroySurface(surface);
        }
    }
    def_cursor = cur_cursor = c;
}

SDL_Cursor *SDLOP_GetCurrentCursor(void)
{
    ensure_cursors();
    SDL_Cursor *cursor = sdlop.mouse_focus ? cur_cursor : def_cursor;
    /* cursor_hidden is not conditional on the pointer being over one of our
     * windows: SDL_HideCursor() hides the cursor for the application, and
     * win32_ShowCursor() installs whatever this returns. Leaving it out of the
     * mouse_focus == NULL branch meant the driver switched the system arrow
     * back on after SDL_HideCursor() whenever the pointer sat outside the
     * window - so the cursor visibly reappeared while the core still reported
     * it hidden. relative_mode_window stays conditional: it is per-window. */
    if (cursor_hidden || (sdlop.mouse_focus && sdlop.relative_mode_window)) {
        cursor = NULL;
    }
    if (cursor && cursor->num_frames > 0) {
        cursor = cursor->frames[cursor->current_frame];
    }
    return cursor;
}

bool SDLOP_CursorVisible(void)
{
    return !cursor_hidden;
}

void SDLOP_RedrawCursor(void)
{
    if (sdlop.video && sdlop.video->ShowCursor) {
        sdlop.video->ShowCursor(sdlop.video, SDLOP_GetCurrentCursor());
    }
}

void SDLOP_UpdateCursorAnimation(void)
{
    SDL_Cursor *cursor = cur_cursor;
    if (!cursor || cursor->num_frames <= 0 || !sdlop.mouse_focus) {
        return;
    }
    Uint32 duration = cursor->durations[cursor->current_frame];
    if (!duration) {
        return; /* stop frame */
    }
    Uint64 now = SDL_GetTicks();
    if (now < cursor->last_update + duration) {
        return;
    }
    cursor->current_frame = (cursor->current_frame + 1) % cursor->num_frames;
    cursor->last_update = now;
    SDLOP_RedrawCursor();
}

void SDLOP_MouseQuit(void)
{
    update_mouse_capture(true);
    capture_desired = false;
    capture_window = NULL;
    wheel_residual_x = wheel_residual_y = 0.0f;
    if (sdlop.video && sdlop.video->ShowCursor && cursors_initialized) {
        sdlop.video->ShowCursor(sdlop.video, NULL);
    }
    while (cursors) {
        SDL_Cursor *next = cursors->next;
        free_cursor(cursors);
        cursors = next;
    }
    if (def_cursor) {
        free_cursor(def_cursor);
    }
    def_cursor = cur_cursor = NULL;
    cursors_initialized = false;
    cursor_hidden = false;
    relative_transform = NULL;
    relative_transform_data = NULL;
}

SDL_Cursor *SDL_CreateColorCursor(SDL_Surface *surface, int hot_x, int hot_y)
{
    if (!surface) {
        SDL_InvalidParamError("surface");
        return NULL;
    }
    SDL_PropertiesID props = SDL_GetSurfaceProperties(surface);
    hot_x = (int)SDL_GetNumberProperty(props, SDL_PROP_SURFACE_HOTSPOT_X_NUMBER, hot_x);
    hot_y = (int)SDL_GetNumberProperty(props, SDL_PROP_SURFACE_HOTSPOT_Y_NUMBER, hot_y);
    if (hot_x < 0 || hot_y < 0 || hot_x >= surface->w || hot_y >= surface->h) {
        SDL_SetError("Cursor hot spot doesn't lie within cursor");
        return NULL;
    }
    ensure_cursors();
    SDL_Surface *temp = NULL;
    if (surface->format != SDL_PIXELFORMAT_ARGB8888) {
        temp = SDL_ConvertSurface(surface, SDL_PIXELFORMAT_ARGB8888);
        if (!temp) {
            return NULL;
        }
        surface = temp;
    }
    SDL_Cursor *cursor = alloc_cursor(SDL_SYSTEM_CURSOR_COUNT, surface, hot_x, hot_y);
    if (cursor) {
        link_cursor(cursor);
    }
    SDL_DestroySurface(temp);
    return cursor;
}

SDL_Cursor *SDL_CreateCursor(const Uint8 *data, const Uint8 *mask, int w, int h, int hot_x, int hot_y)
{
    const Uint32 black = 0xFF000000;
    const Uint32 white = 0xFFFFFFFF;
    const Uint32 transparent = 0x00000000;
    const Uint32 inverted = 0xFF000000; /* only Win32 can invert */
    Uint8 datab = 0, maskb = 0;

    w = ((w + 7) & ~7);
    SDL_Surface *surface = SDL_CreateSurface(w, h, SDL_PIXELFORMAT_ARGB8888);
    if (!surface) {
        return NULL;
    }
    for (int y = 0; y < h; ++y) {
        Uint32 *pixels = (Uint32 *)((Uint8 *)surface->pixels + y * surface->pitch);
        for (int x = 0; x < w; ++x) {
            if ((x % 8) == 0) {
                datab = *data++;
                maskb = *mask++;
            }
            if (maskb & 0x80) {
                *pixels++ = (datab & 0x80) ? black : white;
            } else {
                *pixels++ = (datab & 0x80) ? inverted : transparent;
            }
            datab <<= 1;
            maskb <<= 1;
        }
    }
    SDL_Cursor *cursor = SDL_CreateColorCursor(surface, hot_x, hot_y);
    SDL_DestroySurface(surface);
    return cursor;
}

SDL_Cursor *SDL_CreateAnimatedCursor(SDL_CursorFrameInfo *frames, int frame_count, int hot_x, int hot_y)
{
    if (!frames) {
        SDL_InvalidParamError("frames");
        return NULL;
    }
    if (!frames[0].surface) {
        SDL_SetError("NULL surface in frame 0");
        return NULL;
    }
    if (frame_count <= 0) {
        SDL_InvalidParamError("frame_count");
        return NULL;
    }
    if (frame_count == 1) {
        return SDL_CreateColorCursor(frames[0].surface, hot_x, hot_y);
    }
    SDL_PropertiesID props = SDL_GetSurfaceProperties(frames[0].surface);
    hot_x = (int)SDL_GetNumberProperty(props, SDL_PROP_SURFACE_HOTSPOT_X_NUMBER, hot_x);
    hot_y = (int)SDL_GetNumberProperty(props, SDL_PROP_SURFACE_HOTSPOT_Y_NUMBER, hot_y);
    if (hot_x < 0 || hot_y < 0 || hot_x >= frames[0].surface->w || hot_y >= frames[0].surface->h) {
        SDL_SetError("Cursor hot spot doesn't lie within cursor");
        return NULL;
    }
    const int w = frames[0].surface->w;
    const int h = frames[0].surface->h;
    for (int i = 0; i < frame_count; ++i) {
        if (!frames[i].surface) {
            SDL_SetError("Null surface in frame %i", i);
            return NULL;
        }
        if (frames[i].surface->w != w || frames[i].surface->h != h) {
            SDL_SetError("All frames in an animated sequence must have the same dimensions");
            return NULL;
        }
    }
    ensure_cursors();
    SDL_Cursor *cursor = (SDL_Cursor *)SDL_calloc(1, sizeof(*cursor));
    if (!cursor) {
        return NULL;
    }
    cursor->system_id = SDL_SYSTEM_CURSOR_COUNT;
    cursor->hot_x = hot_x;
    cursor->hot_y = hot_y;
    cursor->frames = (SDL_Cursor **)SDL_calloc((size_t)frame_count, sizeof(*cursor->frames));
    cursor->durations = (Uint32 *)SDL_calloc((size_t)frame_count, sizeof(*cursor->durations));
    if (!cursor->frames || !cursor->durations) {
        free_cursor(cursor);
        return NULL;
    }
    for (int i = 0; i < frame_count; ++i) {
        SDL_Surface *s = frames[i].surface;
        SDL_Surface *temp = NULL;
        if (s->format != SDL_PIXELFORMAT_ARGB8888) {
            s = temp = SDL_ConvertSurface(s, SDL_PIXELFORMAT_ARGB8888);
        }
        cursor->frames[i] = s ? alloc_cursor(SDL_SYSTEM_CURSOR_COUNT, s, hot_x, hot_y) : NULL;
        SDL_DestroySurface(temp);
        if (!cursor->frames[i]) {
            cursor->num_frames = i;
            free_cursor(cursor);
            return NULL;
        }
        cursor->durations[i] = frames[i].duration;
        cursor->num_frames = i + 1;
    }
    link_cursor(cursor);
    return cursor;
}

const char *SDLOP_GetCSSCursorName(SDL_SystemCursor id, const char **fallback_name)
{
    /* https://www.w3.org/TR/css-ui-4/#cursor (SDL_GetCSSCursorName) */
    switch (id) {
    case SDL_SYSTEM_CURSOR_DEFAULT: return "default";
    case SDL_SYSTEM_CURSOR_TEXT: return "text";
    case SDL_SYSTEM_CURSOR_WAIT: return "wait";
    case SDL_SYSTEM_CURSOR_CROSSHAIR: return "crosshair";
    case SDL_SYSTEM_CURSOR_PROGRESS: return "progress";
    case SDL_SYSTEM_CURSOR_NWSE_RESIZE:
        if (fallback_name) {
            *fallback_name = "nw-resize"; /* only a single arrow */
        }
        return "nwse-resize";
    case SDL_SYSTEM_CURSOR_NESW_RESIZE:
        if (fallback_name) {
            *fallback_name = "ne-resize";
        }
        return "nesw-resize";
    case SDL_SYSTEM_CURSOR_EW_RESIZE:
        if (fallback_name) {
            *fallback_name = "col-resize";
        }
        return "ew-resize";
    case SDL_SYSTEM_CURSOR_NS_RESIZE:
        if (fallback_name) {
            *fallback_name = "row-resize";
        }
        return "ns-resize";
    case SDL_SYSTEM_CURSOR_MOVE: return "all-scroll";
    case SDL_SYSTEM_CURSOR_NOT_ALLOWED: return "not-allowed";
    case SDL_SYSTEM_CURSOR_POINTER: return "pointer";
    case SDL_SYSTEM_CURSOR_NW_RESIZE: return "nw-resize";
    case SDL_SYSTEM_CURSOR_N_RESIZE: return "n-resize";
    case SDL_SYSTEM_CURSOR_NE_RESIZE: return "ne-resize";
    case SDL_SYSTEM_CURSOR_E_RESIZE: return "e-resize";
    case SDL_SYSTEM_CURSOR_SE_RESIZE: return "se-resize";
    case SDL_SYSTEM_CURSOR_S_RESIZE: return "s-resize";
    case SDL_SYSTEM_CURSOR_SW_RESIZE: return "sw-resize";
    case SDL_SYSTEM_CURSOR_W_RESIZE: return "w-resize";
    default: return "default";
    }
}

SDL_Cursor *SDL_CreateSystemCursor(SDL_SystemCursor id)
{
    if (!sdlop.video || !sdlop.video->CreateCursor) {
        SDL_SetError("CreateSystemCursor is not currently supported");
        return NULL;
    }
    if ((int)id < 0 || id >= SDL_SYSTEM_CURSOR_COUNT) {
        SDL_SetError("Unhandled SDL_SystemCursor");
        return NULL;
    }
    ensure_cursors();
    SDL_Cursor *cursor = alloc_cursor(id, NULL, 0, 0);
    if (cursor) {
        link_cursor(cursor);
    }
    return cursor;
}

bool SDL_SetCursor(SDL_Cursor *cursor)
{
    ensure_cursors();
    if (cursor == cur_cursor) {
        return true;
    }
    if (cursor) {
        if (cursor != def_cursor) {
            SDL_Cursor *found;
            for (found = cursors; found; found = found->next) {
                if (found == cursor) {
                    break;
                }
            }
            if (!found) {
                return SDL_SetError("Cursor not associated with the current mouse");
            }
        }
        if (cursor->num_frames > 0) {
            cursor->current_frame = 0;
            cursor->last_update = SDL_GetTicks();
        }
        cur_cursor = cursor;
    }
    SDLOP_RedrawCursor();
    return true;
}

SDL_Cursor *SDL_GetCursor(void)
{
    ensure_cursors();
    return cur_cursor;
}

SDL_Cursor *SDL_GetDefaultCursor(void)
{
    ensure_cursors();
    return def_cursor;
}

void SDL_DestroyCursor(SDL_Cursor *cursor)
{
    if (!cursor || cursor == def_cursor) {
        return;
    }
    if (cursor == cur_cursor) {
        SDL_SetCursor(def_cursor);
    }
    for (SDL_Cursor *prev = NULL, *curr = cursors; curr; prev = curr, curr = curr->next) {
        if (curr == cursor) {
            if (prev) {
                prev->next = curr->next;
            } else {
                cursors = curr->next;
            }
            free_cursor(curr);
            return;
        }
    }
}

bool SDL_ShowCursor(void)
{
    ensure_cursors();
    if (cursor_hidden) {
        cursor_hidden = false;
        SDLOP_RedrawCursor();
    }
    return true;
}

bool SDL_HideCursor(void)
{
    ensure_cursors();
    if (!cursor_hidden) {
        cursor_hidden = true;
        SDLOP_RedrawCursor();
    }
    return true;
}

bool SDL_CursorVisible(void)
{
    /* the pointer counts as visible until SDL_HideCursor() asks otherwise;
       before any cursor API call there is no cursor object, but the driver
       may already be drawing one (stock SDL3 seeds a default cursor at video
       init, SDLop creates it lazily) */
    if (!cursors_initialized) {
        ensure_cursors();
    }
    return !cursor_hidden;
}
