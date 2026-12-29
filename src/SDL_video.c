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

static SDLop_VideoDevice *const video_drivers[] = {
#if SDLop_VIDEO_ANDROID
    &SDLop_android_device,
#endif
#if SDLop_VIDEO_OHOS
    &SDLop_ohos_device,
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
#if SDLop_VIDEO_KOLIBRI
    &SDLop_kolibri_device,
#endif
    &SDLop_dummy_device,
    /* Explicit-only (SDL_VIDEODRIVER=offscreen): listed after dummy so the
     * automatic fallback still ends at dummy, as before. */
    &SDLop_offscreen_device,
};

#define SDLOP_NUM_VIDEO_DRIVERS ((int)SDL_arraysize(video_drivers))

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
            if (strcasecmp(video_drivers[i]->name, driver) == 0) {
                if (video_drivers[i]->Init(video_drivers[i])) {
                    sdlop.video = video_drivers[i];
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
        if (video_drivers[i]->Init(video_drivers[i])) {
            sdlop.video = video_drivers[i];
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
/* Public window API                                                   */
/* ------------------------------------------------------------------ */

static struct
{
    const char *property_name;
    SDL_WindowFlags flag;
    bool invert_value;
} window_flag_props[] = {
    { SDL_PROP_WINDOW_CREATE_ALWAYS_ON_TOP_BOOLEAN, SDL_WINDOW_ALWAYS_ON_TOP, false },
    { SDL_PROP_WINDOW_CREATE_BORDERLESS_BOOLEAN, SDL_WINDOW_BORDERLESS, false },
    { SDL_PROP_WINDOW_CREATE_FOCUSABLE_BOOLEAN, SDL_WINDOW_NOT_FOCUSABLE, true },
    { SDL_PROP_WINDOW_CREATE_FULLSCREEN_BOOLEAN, SDL_WINDOW_FULLSCREEN, false },
    { SDL_PROP_WINDOW_CREATE_HIDDEN_BOOLEAN, SDL_WINDOW_HIDDEN, false },
    { SDL_PROP_WINDOW_CREATE_HIGH_PIXEL_DENSITY_BOOLEAN, SDL_WINDOW_HIGH_PIXEL_DENSITY, false },
    { SDL_PROP_WINDOW_CREATE_MAXIMIZED_BOOLEAN, SDL_WINDOW_MAXIMIZED, false },
    { SDL_PROP_WINDOW_CREATE_MENU_BOOLEAN, SDL_WINDOW_POPUP_MENU, false },
    { SDL_PROP_WINDOW_CREATE_METAL_BOOLEAN, SDL_WINDOW_METAL, false },
    { SDL_PROP_WINDOW_CREATE_MINIMIZED_BOOLEAN, SDL_WINDOW_MINIMIZED, false },
    { SDL_PROP_WINDOW_CREATE_MODAL_BOOLEAN, SDL_WINDOW_MODAL, false },
    { SDL_PROP_WINDOW_CREATE_MOUSE_GRABBED_BOOLEAN, SDL_WINDOW_MOUSE_GRABBED, false },
    { SDL_PROP_WINDOW_CREATE_OPENGL_BOOLEAN, SDL_WINDOW_OPENGL, false },
    { SDL_PROP_WINDOW_CREATE_RESIZABLE_BOOLEAN, SDL_WINDOW_RESIZABLE, false },
    { SDL_PROP_WINDOW_CREATE_TRANSPARENT_BOOLEAN, SDL_WINDOW_TRANSPARENT, false },
    { SDL_PROP_WINDOW_CREATE_TOOLTIP_BOOLEAN, SDL_WINDOW_TOOLTIP, false },
    { SDL_PROP_WINDOW_CREATE_UTILITY_BOOLEAN, SDL_WINDOW_UTILITY, false },
    { SDL_PROP_WINDOW_CREATE_VULKAN_BOOLEAN, SDL_WINDOW_VULKAN, false },
};

static SDL_WindowFlags window_flags_from_props(SDL_PropertiesID props)
{
    SDL_WindowFlags flags = (SDL_WindowFlags)SDL_GetNumberProperty(props, SDL_PROP_WINDOW_CREATE_FLAGS_NUMBER, 0);
    for (size_t i = 0; i < SDL_arraysize(window_flag_props); ++i) {
        if (window_flag_props[i].invert_value) {
            if (!SDL_GetBooleanProperty(props, window_flag_props[i].property_name, true)) {
                flags |= window_flag_props[i].flag;
            }
        } else if (SDL_GetBooleanProperty(props, window_flag_props[i].property_name, false)) {
            flags |= window_flag_props[i].flag;
        }
    }
    return flags;
}

bool SDLOP_WindowValid(SDL_Window *window)
{
    if (window) {
        for (SDL_Window *w = sdlop.windows; w; w = w->next) {
            if (w == window) {
                return true;
            }
        }
    }
    return false;
}

SDL_Window *SDL_CreateWindowWithProperties(SDL_PropertiesID props)
{
    if (!sdlop.init_done || !sdlop.video) {
        /* stock SDL3 initializes the video subsystem on demand here */
        if (!SDL_Init(SDL_INIT_VIDEO)) {
            return NULL;
        }
        if (!sdlop.video) {
            SDL_SetError("Video subsystem not initialized");
            return NULL;
        }
    }
    const char *title = SDL_GetStringProperty(props, SDL_PROP_WINDOW_CREATE_TITLE_STRING, NULL);
    int x = (int)SDL_GetNumberProperty(props, SDL_PROP_WINDOW_CREATE_X_NUMBER, SDL_WINDOWPOS_UNDEFINED);
    int y = (int)SDL_GetNumberProperty(props, SDL_PROP_WINDOW_CREATE_Y_NUMBER, SDL_WINDOWPOS_UNDEFINED);
    int w = (int)SDL_GetNumberProperty(props, SDL_PROP_WINDOW_CREATE_WIDTH_NUMBER, 0);
    int h = (int)SDL_GetNumberProperty(props, SDL_PROP_WINDOW_CREATE_HEIGHT_NUMBER, 0);
    SDL_Window *parent = (SDL_Window *)SDL_GetPointerProperty(props, SDL_PROP_WINDOW_CREATE_PARENT_POINTER, NULL);
    SDL_WindowFlags flags = window_flags_from_props(props);
    bool undefined_x = false, undefined_y = false;

    if ((flags & SDL_WINDOW_MODAL) && !SDLOP_WindowValid(parent)) {
        SDL_SetError("Modal windows must specify a parent window");
        return NULL;
    }
    bool popup = (flags & (SDL_WINDOW_TOOLTIP | SDL_WINDOW_POPUP_MENU)) != 0;
    if (popup) {
        if (!sdlop.video->supports_popups) {
            SDL_Unsupported();
            return NULL;
        }
        if (!SDLOP_WindowValid(parent)) {
            SDL_SetError("Tooltip and popup menu windows must specify a parent window");
            return NULL;
        }
        flags &= ~(SDL_WINDOW_MINIMIZED | SDL_WINDOW_MAXIMIZED | SDL_WINDOW_FULLSCREEN | SDL_WINDOW_BORDERLESS);
    }
    SDL_WindowFlags type_flags = flags & (SDL_WINDOW_UTILITY | SDL_WINDOW_TOOLTIP | SDL_WINDOW_POPUP_MENU | SDL_WINDOW_MODAL);
    if (type_flags & (type_flags - 1)) {
        SDL_SetError("Conflicting window type flags specified: 0x%.8x", (unsigned int)type_flags);
        return NULL;
    }
    SDL_WindowFlags graphics_flags = flags & (SDL_WINDOW_OPENGL | SDL_WINDOW_METAL | SDL_WINDOW_VULKAN);
    if (graphics_flags & (graphics_flags - 1)) {
        SDL_SetError("Conflicting window graphics flags specified: 0x%.8x", (unsigned int)graphics_flags);
        return NULL;
    }
    if (flags & SDL_WINDOW_METAL) {
        SDL_SetError("Metal support is either not configured in SDL or not available in current SDL video driver (%s) or platform", sdlop.video->name);
        return NULL;
    }
    if ((flags & SDL_WINDOW_OPENGL) && !SDLOP_GL_CanCreateWindow()) {
        /* Keep a specific reason if the driver gave one (e.g. an explicit GPU
         * selector that matched nothing); otherwise say what stock SDL says. */
        const char *why = SDL_GetError();
        if (!why || !*why) {
            SDL_SetError("OpenGL support is either not configured in SDL or not available in current SDL video driver (%s) or platform", sdlop.video->name);
        }
        return NULL;
    }
    if ((flags & SDL_WINDOW_VULKAN) && !SDLOP_Vulkan_CanCreateWindow()) {
        SDL_SetError("Vulkan support is either not configured in SDL or not available in current SDL video driver (%s) or platform", sdlop.video->name);
        return NULL;
    }

    if (w < 1) {
        w = 1;
    }
    if (h < 1) {
        h = 1;
    }
    int popup_x = x, popup_y = y;
    if (popup) {
        /* x/y are relative to the parent */
        x = parent->x + popup_x;
        y = parent->y + popup_y;
    } else if (SDL_WINDOWPOS_ISUNDEFINED(x) || SDL_WINDOWPOS_ISUNDEFINED(y) ||
               SDL_WINDOWPOS_ISCENTERED(x) || SDL_WINDOWPOS_ISCENTERED(y)) {
        SDL_DisplayID displayID = 0;
        SDL_Rect bounds;
        if ((SDL_WINDOWPOS_ISUNDEFINED(x) || SDL_WINDOWPOS_ISCENTERED(x)) && (x & 0xFFFF)) {
            displayID = (SDL_DisplayID)(x & 0xFFFF);
        } else if ((SDL_WINDOWPOS_ISUNDEFINED(y) || SDL_WINDOWPOS_ISCENTERED(y)) && (y & 0xFFFF)) {
            displayID = (SDL_DisplayID)(y & 0xFFFF);
        }
        if (displayID == 0 || SDLOP_GetDisplayIndexById(displayID) < 0) {
            displayID = SDL_GetPrimaryDisplay();
        }
        SDL_zero(bounds);
        SDL_GetDisplayUsableBounds(displayID, &bounds);
        if (w > bounds.w || h > bounds.h) {
            SDL_GetDisplayBounds(displayID, &bounds);
        }
        if (SDL_WINDOWPOS_ISCENTERED(x) || SDL_WINDOWPOS_ISUNDEFINED(x)) {
            undefined_x = SDL_WINDOWPOS_ISUNDEFINED(x);
            x = bounds.x + (bounds.w - w) / 2;
        }
        if (SDL_WINDOWPOS_ISCENTERED(y) || SDL_WINDOWPOS_ISUNDEFINED(y)) {
            undefined_y = SDL_WINDOWPOS_ISUNDEFINED(y);
            y = bounds.y + (bounds.h - h) / 2;
        }
    }

    SDL_Window *window = (SDL_Window *)calloc(1, sizeof(*window));
    if (!window) {
        SDL_OutOfMemory();
        return NULL;
    }
    window->id = ++sdlop.next_window_id;
    window->title = strdup(title ? title : "");
    window->w = w;
    window->h = h;
    window->x = x;
    window->y = y;
    window->undefined_x = undefined_x;
    window->undefined_y = undefined_y;
    window->popup_offset_x = popup_x;
    window->popup_offset_y = popup_y;
    window->display_scale = 1.0f;
    window->opacity = 1.0f;
    window->parent = parent;
    /* grabs are applied once the window is shown (SDL_FinishWindowCreation) */
    window->pending_flags = flags & (SDL_WINDOW_MOUSE_GRABBED | SDL_WINDOW_KEYBOARD_GRABBED);
    flags &= ~(SDL_WINDOW_MOUSE_GRABBED | SDL_WINDOW_KEYBOARD_GRABBED);
    window->flags = flags | SDL_WINDOW_HIDDEN; /* shown below unless HIDDEN */
    window->clear_r = 0x20;
    window->clear_g = 0x20;
    window->clear_b = 0x28;

    if (!sdlop.video->CreateWindow(sdlop.video, window)) {
        free(window->title);
        free(window);
        return NULL; /* driver sets error */
    }

    SDLOP_AddWindow(window);
    SDLOP_UpdateWindowDisplay(window);
    if (sdlop.video->AcceptDragAndDrop) {
        sdlop.video->AcceptDragAndDrop(window, SDLOP_IsAcceptingDragAndDrop());
    }

    if (!(flags & SDL_WINDOW_HIDDEN)) {
        SDL_ShowWindow(window);
    }
    SDL_ClearError();
    return window;
}

SDL_Window *SDL_CreateWindow(const char *title, int w, int h, SDL_WindowFlags flags)
{
    SDL_PropertiesID props = SDL_CreateProperties();
    if (title && *title) {
        SDL_SetStringProperty(props, SDL_PROP_WINDOW_CREATE_TITLE_STRING, title);
    }
    SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_WIDTH_NUMBER, w);
    SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_HEIGHT_NUMBER, h);
    SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_FLAGS_NUMBER, (Sint64)flags);
    SDL_Window *window = SDL_CreateWindowWithProperties(props);
    SDL_DestroyProperties(props);
    return window;
}

SDL_Window *SDL_CreatePopupWindow(SDL_Window *parent, int offset_x, int offset_y, int w, int h, SDL_WindowFlags flags)
{
    if (!(flags & (SDL_WINDOW_TOOLTIP | SDL_WINDOW_POPUP_MENU))) {
        SDL_SetError("Popup windows must specify either the 'SDL_WINDOW_TOOLTIP' or the 'SDL_WINDOW_POPUP_MENU' flag");
        return NULL;
    }
    SDL_PropertiesID props = SDL_CreateProperties();
    SDL_SetPointerProperty(props, SDL_PROP_WINDOW_CREATE_PARENT_POINTER, parent);
    SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_X_NUMBER, offset_x);
    SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_Y_NUMBER, offset_y);
    SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_WIDTH_NUMBER, w);
    SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_HEIGHT_NUMBER, h);
    SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_FLAGS_NUMBER, (Sint64)flags);
    SDL_Window *window = SDL_CreateWindowWithProperties(props);
    SDL_DestroyProperties(props);
    return window;
}

void SDL_DestroyWindow(SDL_Window *window)
{
    if (!SDLOP_WindowValid(window)) {
        return;
    }
    window->is_destroying = true;

    /* children (popups, transient windows) go first */
    for (;;) {
        SDL_Window *child = NULL;
        for (SDL_Window *w = sdlop.windows; w; w = w->next) {
            if (w->parent == window) {
                child = w;
                break;
            }
        }
        if (!child) {
            break;
        }
        SDL_DestroyWindow(child);
    }

    SDLOP_SendWindowEvent(window, SDL_EVENT_WINDOW_DESTROYED, 0, 0);
    SDLOP_UpdateFullscreenMode(window, false); /* the desktop mode comes back */
    /* as stock SDL: a GL context current on this window is released (the
     * context itself stays valid for another window) */
    if (SDL_GL_GetCurrentWindow() == window) {
        SDL_GL_MakeCurrent(window, NULL);
    }
    SDLOP_GL_NotifyWindowDestroyed(window);
    SDLOP_Vulkan_NotifyWindowDestroyed(window);
    if (window->surface) {
        /* drivers that own the pixel storage null this out themselves;
         * otherwise (dummy RAM buffers) free it here */
        SDL_DestroySurface(window->surface);
        window->surface = NULL;
    }
    if (sdlop.video && sdlop.video->SetWindowModal && (window->flags & SDL_WINDOW_MODAL)) {
        sdlop.video->SetWindowModal(sdlop.video, window, false);
    }
    if (sdlop.grabbed_window == window) {
        sdlop.grabbed_window = NULL;
    }
    if (sdlop.video) {
        sdlop.video->DestroyWindow(sdlop.video, window);
    }
    SDLOP_RemoveWindow(window);
    SDL_DestroyProperties(window->props);
    if (window->text_input_props) {
        SDL_DestroyProperties(window->text_input_props);
    }
    SDL_DestroySurface(window->icon);
    free(window->title);
    free(window);
}

SDL_WindowID SDL_GetWindowID(SDL_Window *window)
{
    return window ? window->id : 0;
}

SDL_Window *SDL_GetWindowFromID(SDL_WindowID id)
{
    for (SDL_Window *w = sdlop.windows; w; w = w->next) {
        if (w->id == id) {
            return w;
        }
    }
    return NULL;
}

SDL_WindowFlags SDL_GetWindowFlags(SDL_Window *window)
{
    return window ? window->flags : 0;
}

bool SDL_SetWindowTitle(SDL_Window *window, const char *title)
{
    if (!window) {
        return SDL_SetError("Invalid window");
    }
    char *dup = strdup(title ? title : "");
    if (!dup) {
        return SDL_OutOfMemory();
    }
    free(window->title);
    window->title = dup;
    if (sdlop.video && sdlop.video->SetWindowTitle) {
        return sdlop.video->SetWindowTitle(sdlop.video, window);
    }
    return true;
}

const char *SDL_GetWindowTitle(SDL_Window *window)
{
    return window ? window->title : "";
}

bool SDL_SetWindowSize(SDL_Window *window, int w, int h)
{
    if (!window) {
        return SDL_SetError("Invalid window");
    }
    if (w <= 0) {
        return SDL_InvalidParamError("w");
    }
    if (h <= 0) {
        return SDL_InvalidParamError("h");
    }
    /* aspect first, then the size limits win (stock order) */
    float new_aspect = w / (float)h;
    if (window->max_aspect > 0.0f && new_aspect > window->max_aspect) {
        w = (int)SDL_roundf(h * window->max_aspect);
    } else if (window->min_aspect > 0.0f && new_aspect < window->min_aspect) {
        h = (int)SDL_roundf(w / window->min_aspect);
    }
    if (window->min_w && w < window->min_w) {
        w = window->min_w;
    }
    if (window->max_w && w > window->max_w) {
        w = window->max_w;
    }
    if (window->min_h && h < window->min_h) {
        h = window->min_h;
    }
    if (window->max_h && h > window->max_h) {
        h = window->max_h;
    }
    window->w = w;
    window->h = h;
    bool ok = true;
    if (sdlop.video && sdlop.video->SetWindowSize) {
        ok = sdlop.video->SetWindowSize(sdlop.video, window);
    }
    if (ok) {
        SDLOP_GL_NotifyWindowResized(window);
    }
    return ok;
}

bool SDL_GetWindowSize(SDL_Window *window, int *w, int *h)
{
    if (!window) {
        return SDL_SetError("Invalid window");
    }
    if (w) {
        *w = window->w;
    }
    if (h) {
        *h = window->h;
    }
    return true;
}

bool SDL_SetWindowPosition(SDL_Window *window, int x, int y)
{
    if (!window) {
        return SDL_SetError("Invalid window");
    }
    if (SDL_WINDOWPOS_ISUNDEFINED(x) || SDL_WINDOWPOS_ISUNDEFINED(y) ||
        SDL_WINDOWPOS_ISCENTERED(x) || SDL_WINDOWPOS_ISCENTERED(y)) {
        return true; /* compositor decides placement */
    }
    if (SDLOP_WINDOW_IS_POPUP(window) && window->parent) {
        /* popup coordinates are relative to the parent (stock) */
        window->popup_offset_x = x;
        window->popup_offset_y = y;
        x += window->parent->x;
        y += window->parent->y;
    }
    window->x = x;
    window->y = y;
    bool ok = true;
    if (sdlop.video && sdlop.video->SetWindowPosition) {
        ok = sdlop.video->SetWindowPosition(sdlop.video, window);
    }
    /* keep window->displayID and the DISPLAY_CHANGED event in sync with
     * where the window actually landed */
    SDLOP_UpdateWindowDisplay(window);
    return ok;
}

bool SDL_GetWindowPosition(SDL_Window *window, int *x, int *y)
{
    if (!window) {
        return SDL_SetError("Invalid window");
    }
    int px = 0, py = 0;
    if (SDLOP_WINDOW_IS_POPUP(window) && window->parent) {
        px = window->parent->x;
        py = window->parent->y;
    }
    if (x) {
        *x = window->x - px;
    }
    if (y) {
        *y = window->y - py;
    }
    return true;
}

void SDLOP_OnWindowMoved(SDL_Window *window)
{
    if (SDLOP_WINDOW_IS_POPUP(window) && window->parent) {
        window->popup_offset_x = window->x - window->parent->x;
        window->popup_offset_y = window->y - window->parent->y;
    }
    /* popups follow their parent (stock X11/Wayland behaviour) */
    for (SDL_Window *w = sdlop.windows; w; w = w->next) {
        if (w->parent == window && SDLOP_WINDOW_IS_POPUP(w) && !w->is_destroying) {
            const int nx = window->x + w->popup_offset_x;
            const int ny = window->y + w->popup_offset_y;
            if (nx != w->x || ny != w->y) {
                w->x = nx;
                w->y = ny;
                if (sdlop.video && sdlop.video->SetWindowPosition) {
                    sdlop.video->SetWindowPosition(sdlop.video, w);
                }
                SDLOP_OnWindowMoved(w);
            }
        }
    }
}

bool SDL_ShowWindow(SDL_Window *window)
{
    if (!window) {
        return SDL_SetError("Invalid window");
    }
    if (window->flags & SDL_WINDOW_HIDDEN) {
        window->flags &= ~SDL_WINDOW_HIDDEN;
        if (window->flags & SDL_WINDOW_FULLSCREEN) {
            SDLOP_UpdateFullscreenMode(window, true);
        }
        if (sdlop.video && sdlop.video->ShowWindow) {
            sdlop.video->ShowWindow(sdlop.video, window);
        }
        SDLOP_SendWindowEvent(window, SDL_EVENT_WINDOW_SHOWN, 0, 0);
        if ((window->flags & SDL_WINDOW_MODAL) && sdlop.video && sdlop.video->SetWindowModal) {
            sdlop.video->SetWindowModal(sdlop.video, window, true);
        }
        /* grabs requested while hidden take effect now */
        SDL_WindowFlags pending = window->pending_flags;
        window->pending_flags = 0;
        if (pending & SDL_WINDOW_MOUSE_GRABBED) {
            SDL_SetWindowMouseGrab(window, true);
        }
        if (pending & SDL_WINDOW_KEYBOARD_GRABBED) {
            SDL_SetWindowKeyboardGrab(window, true);
        }
    }
    return true;
}

bool SDL_HideWindow(SDL_Window *window)
{
    if (!window) {
        return SDL_SetError("Invalid window");
    }
    if (!(window->flags & SDL_WINDOW_HIDDEN)) {
        /* grabs come back when the window is shown again */
        window->pending_flags |= window->flags & (SDL_WINDOW_MOUSE_GRABBED | SDL_WINDOW_KEYBOARD_GRABBED);
        if (window->flags & (SDL_WINDOW_MOUSE_GRABBED | SDL_WINDOW_KEYBOARD_GRABBED)) {
            window->flags &= ~(SDL_WINDOW_MOUSE_GRABBED | SDL_WINDOW_KEYBOARD_GRABBED);
            SDLOP_UpdateWindowGrab(window);
        }
        window->flags |= SDL_WINDOW_HIDDEN;
        SDLOP_UpdateFullscreenMode(window, false);
        if (sdlop.video && sdlop.video->HideWindow) {
            sdlop.video->HideWindow(sdlop.video, window);
        }
        SDLOP_SendWindowEvent(window, SDL_EVENT_WINDOW_HIDDEN, 0, 0);
    }
    return true;
}

bool SDL_MinimizeWindow(SDL_Window *window)
{
    if (!window) {
        return SDL_SetError("Invalid window");
    }
    if (sdlop.video && sdlop.video->MinimizeWindow) {
        sdlop.video->MinimizeWindow(sdlop.video, window);
    }
    return true;
}

bool SDL_MaximizeWindow(SDL_Window *window)
{
    if (!window) {
        return SDL_SetError("Invalid window");
    }
    if (sdlop.video && sdlop.video->MaximizeWindow) {
        sdlop.video->MaximizeWindow(sdlop.video, window);
    }
    return true;
}

bool SDL_RestoreWindow(SDL_Window *window)
{
    if (!window) {
        return SDL_SetError("Invalid window");
    }
    if (sdlop.video && sdlop.video->RestoreWindow) {
        sdlop.video->RestoreWindow(sdlop.video, window);
    }
    return true;
}

bool SDL_SetWindowFullscreen(SDL_Window *window, bool fullscreen)
{
    if (!window) {
        return SDL_SetError("Invalid window");
    }
    bool want = (window->flags & SDL_WINDOW_FULLSCREEN) != 0;
    if (fullscreen == want) {
        return true; /* already in the requested state */
    }
    if (fullscreen) {
        window->flags |= SDL_WINDOW_FULLSCREEN;
        /* exclusive mode first, so the window is fitted to it */
        SDLOP_UpdateFullscreenMode(window, true);
    } else {
        window->flags &= ~SDL_WINDOW_FULLSCREEN;
    }
    if (sdlop.video && sdlop.video->SetWindowFullscreen) {
        if (!sdlop.video->SetWindowFullscreen(sdlop.video, window)) {
            /* revert on failure */
            if (fullscreen) {
                window->flags &= ~SDL_WINDOW_FULLSCREEN;
                SDLOP_UpdateFullscreenMode(window, false);
            } else {
                window->flags |= SDL_WINDOW_FULLSCREEN;
            }
            return false;
        }
    }
    if (!fullscreen) {
        SDLOP_UpdateFullscreenMode(window, false);
    }
    return true;
}

bool SDL_SetWindowFullscreenMode(SDL_Window *window, const SDL_DisplayMode *mode)
{
    if (!window) {
        return SDL_SetError("Invalid window");
    }
    if (mode) {
        if (mode->w <= 0 || mode->h <= 0) {
            /* w/h <= 0 means borderless fullscreen desktop mode */
            window->has_fullscreen_mode = false;
            memset(&window->fullscreen_mode, 0, sizeof(window->fullscreen_mode));
        } else {
            SDL_DisplayMode stored = *mode;
            if (stored.displayID == 0) {
                stored.displayID = (window->flags & SDL_WINDOW_FULLSCREEN) && window->displayID
                    ? window->displayID
                    : SDL_GetPrimaryDisplay();
            }
            SDLOP_FinalizeDisplayMode(&stored);
            window->fullscreen_mode = stored;
            window->has_fullscreen_mode = true;
        }
    } else {
        window->has_fullscreen_mode = false;
        memset(&window->fullscreen_mode, 0, sizeof(window->fullscreen_mode));
    }

    /* if fullscreen is in effect, re-apply so the mode takes hold now */
    if (window->flags & SDL_WINDOW_FULLSCREEN) {
        SDLOP_UpdateFullscreenMode(window, true);
    }
    if ((window->flags & SDL_WINDOW_FULLSCREEN) != 0 && sdlop.video && sdlop.video->SetWindowFullscreen) {
        if (!sdlop.video->SetWindowFullscreen(sdlop.video, window)) {
            return false; /* driver sets error */
        }
        SDLOP_UpdateWindowDisplay(window);
    }
    return true;
}

const SDL_DisplayMode *SDL_GetWindowFullscreenMode(SDL_Window *window)
{
    if (!window || !window->has_fullscreen_mode) {
        return NULL;
    }
    return &window->fullscreen_mode;
}

bool SDL_RaiseWindow(SDL_Window *window)
{
    if (!window) {
        return SDL_SetError("Invalid window");
    }
    if (sdlop.video && sdlop.video->RaiseWindow) {
        sdlop.video->RaiseWindow(sdlop.video, window);
    }
    return true;
}

const char *SDL_GetCurrentVideoDriver(void)
{
    return sdlop.video ? sdlop.video->name : NULL;
}

int SDL_GetNumVideoDrivers(void)
{
    return SDLOP_NUM_VIDEO_DRIVERS;
}

const char *SDL_GetVideoDriver(int index)
{
    if (index >= 0 && index < SDLOP_NUM_VIDEO_DRIVERS) {
        return video_drivers[index]->name;
    }
    return NULL;
}

void SDLop_SetWindowClearColor(SDL_Window *window, Uint8 r, Uint8 g, Uint8 b)
{
    if (!window) {
        return;
    }
    window->clear_r = r;
    window->clear_g = g;
    window->clear_b = b;
    if (sdlop.video && sdlop.video->SetWindowClearColor) {
        sdlop.video->SetWindowClearColor(sdlop.video, window);
    }
}

float SDLCALL SDL_GetWindowDisplayScale(SDL_Window *window)
{
    if (!window) {
        SDL_SetError("Invalid window");
        return 1.0f;
    }
    return window->display_scale;
}

