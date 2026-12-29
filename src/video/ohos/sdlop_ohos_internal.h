/*
  SDLop - HarmonyOS / OpenHarmony video driver, internal state.

  Ported in shape from SDL3's src/video/openharmony + src/core/openharmony
  (libsdl-org/SDL#16281, zlib licensed) and from this tree's Android backend
  (src/video/android), which supplies the architecture: one window, one
  surface, an SPSC ring + eventfd between the OS callback thread and the
  application thread.

  Two deliberate departures from the Android backend:

  - There is no evdev here at all. HarmonyOS apps run in a sandbox with no
    /dev/input, and on Huawei devices the kernel is not Linux (HongMeng), so
    the raw-input worker is not merely unpermitted, it does not exist. Input
    arrives through ArkUI's XComponent callbacks, which are absolute and
    are documented as not cross-thread callable.
  - Anything the OHOS NDK exposes as a C API is used directly instead of
    round-tripping through ArkTS/NAPI (window manager, display manager,
    pasteboard, native window buffer queue). Only what genuinely has no C
    surface - soft keyboard, permission prompts, ability lifecycle - goes
    over NAPI.

  Portions Copyright (C) 1997-2026 Sam Lantinga <slouken@libsdl.org> (SDL3).
  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/
#ifndef SDLOP_OHOS_INTERNAL_H
#define SDLOP_OHOS_INTERNAL_H

#include "internal/sdlop_internal.h"
#include "internal/sdlop_ring.h"

/* Forward declaration only: including
 * <ace/xcomponent/native_interface_xcomponent.h> here would put its two
 * file-scope const definitions (OH_XCOMPONENT_ID_LEN_MAX,
 * OH_MAX_TOUCH_POINTS_NUMBER - external linkage in C) into every TU that
 * includes this header, and the link then fails with duplicate symbols.
 * Only sdlop_ohos_napi.c includes the full header. */
typedef struct OH_NativeXComponent OH_NativeXComponent;
#include <native_window/external_window.h>
#include <napi/native_api.h>
#include <node_api.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Largest UTF-8 payload SDL's text-input event carries (SDL_TEXTINPUT uses a
 * 32-byte buffer plus NUL). Longer runs are split across events, so the ring
 * element stays fixed-size. */
#define SDLOP_OHOS_TEXT_MAX 32

typedef enum SDLOP_OhosEventType
{
    SDLOP_OHOS_EVENT_SURFACE_CREATED,  /* data1=w data2=h (may be 0 until CHANGED) */
    SDLOP_OHOS_EVENT_SURFACE_CHANGED,  /* data1=w data2=h */
    SDLOP_OHOS_EVENT_SURFACE_DESTROYED,
    SDLOP_OHOS_EVENT_FOCUS_GAINED,     /* XComponent RegisterFocusEventCallback */
    SDLOP_OHOS_EVENT_FOCUS_LOST,       /* XComponent RegisterBlurEventCallback */
    SDLOP_OHOS_EVENT_FOREGROUND,       /* UIAbility onForeground / onDidForeground */
    SDLOP_OHOS_EVENT_BACKGROUND,       /* UIAbility onBackground / onDidBackground */
    SDLOP_OHOS_EVENT_DESTROY,          /* UIAbility onDestroy */
    SDLOP_OHOS_EVENT_LOW_MEMORY,       /* UIAbility onMemoryLevel(critical) */
    /* No THEME event: SDLop_VideoDevice has a GetSystemTheme hook but no setter,
     * and the ArkUI colour-mode callback has nowhere to deliver a change. Wiring
     * it needs a core API, so theme is left alone rather than half-done. */
    SDLOP_OHOS_EVENT_TOUCH,            /* action, pointer_id, x, y, pressure, ts */
    SDLOP_OHOS_EVENT_KEY,              /* down, data1 = OH KEY_*, ts */
    SDLOP_OHOS_EVENT_MOUSE,            /* action, data1 = button mask, x, y, ts */
    SDLOP_OHOS_EVENT_WHEEL,            /* x = vertical, y = horizontal axis */
    SDLOP_OHOS_EVENT_TEXT              /* text[] = UTF-8 from the IME */
} SDLOP_OhosEventType;

/* The touch/mouse/key actions are copied out of the OS event struct on the
 * callback thread rather than stored as OH enums, so the ring element does not
 * depend on SDK enum spelling. */
enum
{
    SDLOP_OHOS_ACT_DOWN,
    SDLOP_OHOS_ACT_UP,
    SDLOP_OHOS_ACT_MOVE,
    SDLOP_OHOS_ACT_CANCEL,
    SDLOP_OHOS_ACT_HOVER_ENTER,
    SDLOP_OHOS_ACT_HOVER_LEAVE,
    SDLOP_OHOS_ACT_BUTTON_PRESS,
    SDLOP_OHOS_ACT_BUTTON_RELEASE,
    SDLOP_OHOS_ACT_NONE
};

typedef struct SDLOP_OhosEvent
{
    SDLOP_OhosEventType type;
    int32_t action;
    int32_t pointer_id;
    float x, y, pressure;
    int32_t data1, data2;
    bool down;
    Uint64 timestamp_ns;   /* always 0: OH timestamps have no documented
                              unit/epoch (see sdlop_ohos_napi.c) */
    char text[SDLOP_OHOS_TEXT_MAX + 1];
} SDLOP_OhosEvent;

/* Shared between the ArkUI (NAPI) thread and the application thread.
 *
 * Threading rules, from the OHOS docs ("上述接口不支持跨线程访问"):
 * every OH_NativeXComponent_* call happens on the thread that registered the
 * callbacks - the ArkUI main thread - and never on the application thread.
 * What crosses the boundary is data only: SDLOP_OhosEvent records copied into
 * the ring, and an OHNativeWindow pointer that is refcounted and swapped
 * under window_mutex so the render thread can hold a stable reference. */
typedef struct SDLOP_OhosState
{
    /* One-time runtime init (ring / eventfd / density). Idempotent, and
     * callable from either thread; `init_claimed` is the guard. window_mutex
     * is NOT part of it: it carries a static initializer (sdlop_ohos.c) so a
     * surface callback can lock it before this runs. */
    _Atomic bool init_claimed;
    _Atomic bool runtime_ready;
    _Atomic bool shutting_down;
    _Atomic bool main_started; /* the app thread has been spawned, once */

    /* Statically initialized (PTHREAD_MUTEX_INITIALIZER), never by
     * InitRuntime: OnSurfaceCreated can take this lock before the runtime -
     * or the app thread - exists, and pthread_mutex_init on a mutex another
     * thread may already hold is undefined. */
    pthread_mutex_t window_mutex;
    OHNativeWindow *native_window; /* NULL until a surface exists */
    uint64_t surface_id;
    int surface_w, surface_h;

    OH_NativeXComponent *xcomponent; /* owned by ArkUI; dead after surface destroy */
    _Atomic int32_t window_id;       /* for OH_WindowManager_* calls; 0 = unknown */
    _Atomic bool system_bars_hidden; /* SDL_WINDOW_FULLSCREEN as requested by the
                                        app; written on the app thread, read on
                                        the ArkUI thread by SDLOP_OHOS_SetWindowId */
    _Atomic bool keep_screen_on_requested; /* SDL_SuspendScreenSaver state, same deal */

    SDL_Window *window;   /* the single SDL_Window */
    SDL_DisplayID display_id;
    _Atomic float pixel_density; /* surface px / logical px */

    _Atomic bool screen_keyboard_shown;
    _Atomic bool relative_mouse;

    SDLOP_Ring event_ring;
    SDLOP_OhosEvent event_storage[512];
    int event_fd; /* eventfd, signalled on push; -1 until init */
} SDLOP_OhosState;

extern SDLOP_OhosState sdlop_ohos;

/* --- sdlop_ohos.c -------------------------------------------------- */
void SDLOP_OHOS_InitRuntime(void);
void SDLOP_OHOS_PushEvent(const SDLOP_OhosEvent *ev); /* any thread */

/* --- sdlop_ohos_window.c ------------------------------------------- */
bool SDLOP_OHOS_CreateWindow(SDLop_VideoDevice *device, SDL_Window *window);
void SDLOP_OHOS_DestroyWindow(SDLop_VideoDevice *device, SDL_Window *window);
void SDLOP_OHOS_ShowWindow(SDLop_VideoDevice *device, SDL_Window *window);
void SDLOP_OHOS_HideWindow(SDLop_VideoDevice *device, SDL_Window *window);
void SDLOP_OHOS_RefreshWindowSurface(SDL_Window *window);
/* Both return a reference the CALLER owns (release with
 * OH_NativeWindow_NativeObjectUnreference()), or NULL when there is no
 * surface - or taking the reference failed. No borrowed returns: every
 * caller releases unconditionally, and a borrowed pointer on one path
 * beside an owned one on another is how the window's own reference gets
 * stolen (premature free) or leaked. */
OHNativeWindow *SDLOP_OHOS_AcquireNativeWindow(void);
/* The window's current surface: its own reference if RefreshWindowSurface
 * has installed one, else the shared state. Owned, as above. */
OHNativeWindow *SDLOP_OHOS_GetWindowNativeWindow(SDL_Window *window);
/* Surface ownership, called on the ArkUI thread from the XComponent callbacks.
 * Attach takes its own reference on the window ArkUI handed over (that pointer
 * belongs to the component, not to us) and retires the previous one; Detach
 * drops it. Both publish under window_mutex, which is what makes
 * SDLOP_OHOS_AcquireNativeWindow() safe from the application thread. */
bool SDLOP_OHOS_AttachSurface(OHNativeWindow *raw);
void SDLOP_OHOS_DetachSurface(void);
/* The window id the OH_WindowManager_* C APIs address, reported by the ArkTS
 * side (window.getWindowProperties().id) once the ability's main window exists.
 * 0 means "not yet", and everything that needs an id is a documented no-op
 * until then instead of a spurious failure. */
void SDLOP_OHOS_SetWindowId(int32_t window_id);
int32_t SDLOP_OHOS_WindowId(void);
/* System-bar visibility (SDL_WINDOW_FULLSCREEN) and the screen-on request
 * behind SDL_SuspendScreenSaver(); both are C APIs at API 15, so unlike SDL3's
 * OpenHarmony port these need no ArkTS round trip. */
bool SDLOP_OHOS_SetSystemBars(bool status_bar, bool navigation_bar);
bool SDLOP_OHOS_SetKeepScreenOn(bool keep_on);

/* --- sdlop_ohos_vulkan.c ------------------------------------------- */
bool SDLOP_OHOS_Vulkan_CreateSurface(SDLop_VideoDevice *device, SDL_Window *window, void *instance,
                                     const void *allocator, Uint64 *surface);
const char *const *SDLOP_OHOS_Vulkan_GetInstanceExtensions(SDLop_VideoDevice *device, Uint32 *count);

/* --- sdlop_ohos_opengl.c ------------------------------------------- */
void *SDLOP_OHOS_GL_CreateContext(SDLop_VideoDevice *device, SDL_Window *window);
/* The EGL window surface is created lazily (there is none until the XComponent
 * surface exists) and must be dropped when the surface goes away: an EGL
 * surface on a dead OHNativeWindow fails every later call with EGL_BAD_NATIVE_
 * WINDOW rather than reporting anything useful. */
bool SDLOP_OHOS_GL_EnsureSurface(SDL_Window *window);
void SDLOP_OHOS_GL_RetireSurface(void);
bool SDLOP_OHOS_GL_MakeCurrent(SDLop_VideoDevice *device, SDL_Window *window, void *context);
bool SDLOP_OHOS_GL_SwapBuffers(SDLop_VideoDevice *device, SDL_Window *window);
void SDLOP_OHOS_GL_DeleteContext(SDLop_VideoDevice *device, void *context);
bool SDLOP_OHOS_GL_SetSwapInterval(SDLop_VideoDevice *device, int interval);
bool SDLOP_OHOS_GL_GetSwapInterval(SDLop_VideoDevice *device, int *interval);
void *SDLOP_OHOS_EGL_GetWindowSurface(SDLop_VideoDevice *device, SDL_Window *window);

/* --- sdlop_ohos_clipboard.c ---------------------------------------- */
bool SDLOP_OHOS_SetClipboardData(SDLop_VideoDevice *device);
void *SDLOP_OHOS_GetClipboardData(SDLop_VideoDevice *device, const char *mime_type, size_t *size);
bool SDLOP_OHOS_HasClipboardData(SDLop_VideoDevice *device, const char *mime_type);
const char *const *SDLOP_OHOS_GetTextMimeTypes(SDLop_VideoDevice *device, size_t *num_mime_types);

/* --- src/core/ohos/sdlop_ohos_napi.c -------------------------------
 * The ArkTS/NAPI half: module registration, XComponent callback wiring and the
 * handful of things with no C API at all - the soft keyboard (only
 * @ohos.inputMethod in ArkTS) and the permission prompts. Everything else the
 * driver needs is a C API and does not come here. */
bool SDLOP_OHOS_ShowScreenKeyboard(int input_type, int cap_type); /* app thread */
void SDLOP_OHOS_HideScreenKeyboard(void);                          /* app thread */
/* The application entry point, registered by the main module (src/main/ohos) so
 * this file never has to know what SDL_main looks like. LaunchApp starts it once,
 * on the first surface - which is also the earliest point an SDL app can draw. */
void SDLOP_OHOS_SetAppEntry(int (*fn)(int argc, char **argv), int argc, char **argv);
/* Spawns the application thread once the first surface exists (called from
 * the ArkUI thread inside OnSurfaceCreated). */
void SDLOP_OHOS_LaunchApp(void);

#ifdef __cplusplus
}
#endif

#endif /* SDLOP_OHOS_INTERNAL_H */
