/*
  SDLop - HarmonyOS / OpenHarmony window and surface lifecycle.

  Ported in shape from SDL3's SDL_openharmonywindow.c (libsdl-org/SDL#16281,
  zlib licensed) plus this tree's src/video/android/sdlop_android_window.c, and
  it is the file where the two platforms diverge most:

  - Android hands the native window over JNI and the Java Surface owns its
    lifetime; here the XComponent callback hands over an OHNativeWindow pointer
    that belongs to the *component*, so SDLop must take its own reference before
    anything else can hold it across threads.
  - The ArkUI docs state the OH_NativeXComponent_* accessors are not cross-thread
    callable ("上述接口不支持跨线程访问"). Nothing in this file calls them: the
    NAPI layer reads size and surface identity on the ArkUI thread, and what
    reaches the application thread is a refcounted pointer and two integers.

  Portions Copyright (C) 1997-2026 Sam Lantinga <slouken@libsdl.org> (SDL3).
  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/
#include "sdlop_ohos_internal.h"

/* Declared before oh_window.h on purpose: window_manager/oh_window.h includes
 * multimodalinput/oh_input_manager.h, which uses OH_PixelmapNative in
 * OH_Input_GetCursorInfo() without including the header that declares it. The
 * shipped NDK gets away with it because other kit headers land first; pulling
 * the declaration in here keeps every include path well-defined, including the
 * reduced header set tools/fetch_ohos_headers.sh assembles for the syntax check
 * (which is exactly where such a gap would otherwise show up as a mystery). */
#include <multimedia/image_framework/image/pixelmap_native.h>
#include <window_manager/oh_window.h>

#include <string.h>

typedef struct SDLOP_OhosWindowData
{
    OHNativeWindow *native_window; /* our own reference, released at destroy */
} SDLOP_OhosWindowData;

/* ------------------------------------------------------------------ */
/* Surface ownership                                                   */
/* ------------------------------------------------------------------ */

/* ArkUI thread. The pointer arrives with the component's reference; ours is
 * taken first so the object survives the callback returning, and the reference
 * we were holding on the previous surface is dropped only after the new one is
 * installed (an app thread reading in between therefore always sees a live
 * window, never a freed one). */
bool SDLOP_OHOS_AttachSurface(OHNativeWindow *raw)
{
    if (!raw) {
        return false;
    }
    if (OH_NativeWindow_NativeObjectReference(raw) != 0) {
        return SDL_SetError("ohos: OH_NativeWindow_NativeObjectReference failed");
    }
    pthread_mutex_lock(&sdlop_ohos.window_mutex);
    OHNativeWindow *old = sdlop_ohos.native_window;
    if (old == raw) {
        /* Re-attach of the surface already held (a repeated CREATED, say):
         * the state owns a reference, so the one just taken is handed
         * straight back - keeping it leaked one reference per re-attach. */
        pthread_mutex_unlock(&sdlop_ohos.window_mutex);
        OH_NativeWindow_NativeObjectUnreference(raw);
        return true;
    }
    sdlop_ohos.native_window = raw;
    pthread_mutex_unlock(&sdlop_ohos.window_mutex);
    if (old) {
        OH_NativeWindow_NativeObjectUnreference(old);
    }
    return true;
}

/* ArkUI thread, from OnSurfaceDestroyed. The consumer side (EGL surface, Vulkan
 * swapchain) is retired by SDLOP_OHOS_RefreshWindowSurface() running on the
 * application thread when it pops the event, so all that happens here is that
 * further acquires start returning NULL. */
void SDLOP_OHOS_DetachSurface(void)
{
    pthread_mutex_lock(&sdlop_ohos.window_mutex);
    OHNativeWindow *old = sdlop_ohos.native_window;
    sdlop_ohos.native_window = NULL;
    pthread_mutex_unlock(&sdlop_ohos.window_mutex);
    if (old) {
        OH_NativeWindow_NativeObjectUnreference(old);
    }
}

OHNativeWindow *SDLOP_OHOS_AcquireNativeWindow(void)
{
    pthread_mutex_lock(&sdlop_ohos.window_mutex);
    OHNativeWindow *window = sdlop_ohos.native_window;
    if (window && OH_NativeWindow_NativeObjectReference(window) != 0) {
        /* Owned-reference contract: a pointer whose reference failed to be
 * taken must not be handed out, or the caller's unconditional
 * release drops a reference it never took. NULL means "no surface". */
        window = NULL;
    }
    pthread_mutex_unlock(&sdlop_ohos.window_mutex);
    return window;
}

/* ------------------------------------------------------------------ */
/* Window                                                              */
/* ------------------------------------------------------------------ */

bool SDLOP_OHOS_CreateWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    if (sdlop_ohos.window) {
        return SDL_SetError("ohos: HarmonyOS supports one window (it is the XComponent's)");
    }

    SDLOP_OhosWindowData *data = (SDLOP_OhosWindowData *)SDL_calloc(1, sizeof(*data));
    if (!data) {
        return false;
    }

    /* Position and size belong to the ArkUI layout: the app asked for a window,
     * and what it gets is whatever the XComponent node was laid out as. The
     * values set here are the current best knowledge, corrected by the next
     * SURFACE_CHANGED (sdlop_ohos.c's ohos_HandleResize). */
    window->x = 0;
    window->y = 0;
    const float density = atomic_load_explicit(&sdlop_ohos.pixel_density, memory_order_acquire);
    if (sdlop_ohos.surface_w > 0 && sdlop_ohos.surface_h > 0) {
        window->w = density > 0.0f ? (int)(sdlop_ohos.surface_w / density) : sdlop_ohos.surface_w;
        window->h = density > 0.0f ? (int)(sdlop_ohos.surface_h / density) : sdlop_ohos.surface_h;
    }

    data->native_window = SDLOP_OHOS_AcquireNativeWindow(); /* NULL until the surface arrives */
    window->driverdata = data;
    sdlop_ohos.window = window;

    /* No window-manager calls yet: the window id is only knowable once the
     * ability's main window exists, and SDL_CreateWindow can run before the
     * ArkTS side has reported it (the app thread may even start first). Title
     * and bars are applied when the id arrives; see ohos_window_id_arrived(). */
    sdlop.keyboard_focus = window;
    sdlop.mouse_focus = window;
    window->flags |= SDL_WINDOW_INPUT_FOCUS | SDL_WINDOW_MOUSE_FOCUS;
    return true;
}

void SDLOP_OHOS_DestroyWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    SDLOP_OhosWindowData *data = (SDLOP_OhosWindowData *)window->driverdata;
    if (data) {
        if (data->native_window) {
            OH_NativeWindow_NativeObjectUnreference(data->native_window);
        }
        SDL_free(data);
        window->driverdata = NULL;
    }
    if (sdlop_ohos.window == window) {
        sdlop_ohos.window = NULL;
    }
}

void SDLOP_OHOS_RefreshWindowSurface(SDL_Window *window)
{
    if (!window) {
        return;
    }
    SDLOP_OhosWindowData *data = (SDLOP_OhosWindowData *)window->driverdata;
    if (!data) {
        return;
    }

    OHNativeWindow *next = SDLOP_OHOS_AcquireNativeWindow();
    if (next == data->native_window) {
        /* Unchanged (or still no surface): hand the just-acquired reference
         * straight back - returning without releasing it leaked one per call. */
        if (next) {
            OH_NativeWindow_NativeObjectUnreference(next);
        }
        return;
    }

    /* Order matters: the GL surface has to go before the window reference,
     * because eglDestroySurface on a surface whose native window is already
     * dead is what upstream reports as EGL_BAD_NATIVE_WINDOW (0x300B). */
    SDLOP_OHOS_GL_RetireSurface();
    if (data->native_window) {
        OH_NativeWindow_NativeObjectUnreference(data->native_window);
    }
    data->native_window = next;
}

OHNativeWindow *SDLOP_OHOS_GetWindowNativeWindow(SDL_Window *window)
{
    SDLOP_OhosWindowData *data = (SDLOP_OhosWindowData *)(window ? window->driverdata : NULL);
    if (data && data->native_window) {
        /* Owned, like the fallback below: callers release unconditionally,
         * so the common path must take its own reference instead of handing
         * out the window's (whose release would steal the window's reference
         * and free the surface under it). A failed reference reads as "no
         * surface", exactly as in SDLOP_OHOS_AcquireNativeWindow. */
        if (OH_NativeWindow_NativeObjectReference(data->native_window) != 0) {
            return NULL;
        }
        return data->native_window;
    }
    /* A Vulkan/EGL create can legitimately happen before the window was
     * attached to a surface (or after a rotation replaced it), so fall back to
     * the shared state rather than failing on ordering alone. */
    return SDLOP_OHOS_AcquireNativeWindow();
}

/* ------------------------------------------------------------------ */
/* Show / hide                                                         */
/* ------------------------------------------------------------------ */

/* There is no C API that hides a page's XComponent - visibility is the ArkUI
 * node's business - so these only maintain SDL's own state and events, exactly
 * as the Android backend does for a SurfaceView. A window on this platform is
 * visible when its surface exists, which SURFACE_CREATED/DESTROYED already
 * reports; SDL_ShowWindow()/SDL_HideWindow() therefore cannot do more than keep
 * the flags truthful. */
void SDLOP_OHOS_ShowWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    window->flags &= ~SDL_WINDOW_HIDDEN;
    SDLOP_SendWindowEvent(window, SDL_EVENT_WINDOW_SHOWN, 0, 0);
    /* OH_WindowManager_ShowWindow() is a real API, but for the window that is
     * already the ability's main window it is a no-op, and calling it with an
     * id of 0 would be guessing. Left for the 2-in-1 multi-window work. */
}

void SDLOP_OHOS_HideWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    window->flags |= SDL_WINDOW_HIDDEN;
    SDLOP_SendWindowEvent(window, SDL_EVENT_WINDOW_HIDDEN, 0, 0);
}

/* ------------------------------------------------------------------ */
/* Window-manager properties (C APIs, @since 15)                        */
/* ------------------------------------------------------------------ */

/* These all address the window by id, which the ArkTS side reports through
 * window.getWindowProperties().id into SDLOP_OHOS_WindowId() below. Until it is
 * known, every one of these is a silent no-op rather than a failure: the id
 * arrives asynchronously and an app that sets a title at startup would
 * otherwise see an error for a condition it cannot avoid. */
static int32_t ohos_window_id_or_zero(void)
{
    return atomic_load_explicit(&sdlop_ohos.window_id, memory_order_acquire);
}

void SDLOP_OHOS_SetWindowId(int32_t window_id)
{
    const int32_t previous = atomic_exchange_explicit(&sdlop_ohos.window_id, window_id, memory_order_acq_rel);
    if (window_id == 0 || window_id == previous) {
        return;
    }
    /* This runs on the ArkUI thread: SDL_Window and its flags belong to the
     * application thread and must not be read here. The fullscreen and
     * keep-screen-on requests are mirrored into atomics by their app-thread
     * drivers for exactly this replay. Late arrival: both were made
     * against no id. */
    if (atomic_load_explicit(&sdlop_ohos.system_bars_hidden, memory_order_acquire)) {
        SDLOP_OHOS_SetSystemBars(false, false);
    }
    if (atomic_load_explicit(&sdlop_ohos.keep_screen_on_requested, memory_order_acquire)) {
        const int32_t rc = OH_WindowManager_SetWindowKeepScreenOn(window_id, true);
        if (rc != 0) {
            SDL_LogVerbose(SDL_LOG_CATEGORY_VIDEO, "ohos: replaying keep-screen-on when the window id arrived failed (%d)", (int)rc);
        }
    }
}

int32_t SDLOP_OHOS_WindowId(void)
{
    return ohos_window_id_or_zero();
}

bool SDLOP_OHOS_SetSystemBars(bool status_bar, bool navigation_bar)
{
    const int32_t id = ohos_window_id_or_zero();
    if (!id) {
        return true; /* applied when the id arrives */
    }
    const int32_t r1 = OH_WindowManager_SetWindowStatusBarEnabled(id, status_bar, false);
    const int32_t r2 = OH_WindowManager_SetWindowNavigationBarEnabled(id, navigation_bar, false);
    if (r1 != 0 || r2 != 0) {
        /* Failure is reported, not logged-and-forgotten: the fullscreen
         * driver hook propagates this, and SDL_SetWindowFullscreen
         * claiming success for bars that are still visible would lie. */
        return SDL_SetError("ohos: OH_WindowManager_SetWindowStatusBarEnabled/NavigationBarEnabled failed (%d, %d)", (int)r1, (int)r2);
    }
    return true;
}

bool SDLOP_OHOS_SetKeepScreenOn(bool keep_on)
{
    /* Recorded either way: with no id yet the request is deferred and
     * replayed by SDLOP_OHOS_SetWindowId when the id arrives (the
     * fullscreen path has always done this; keep-screen-on did not,
     * so an early SDL_SuspendScreenSaver silently never applied). */
    atomic_store_explicit(&sdlop_ohos.keep_screen_on_requested, keep_on, memory_order_release);
    const int32_t id = ohos_window_id_or_zero();
    if (!id) {
        return true; /* deferred, not dropped */
    }
    const int32_t rc = OH_WindowManager_SetWindowKeepScreenOn(id, keep_on);
    if (rc != 0) {
        return SDL_SetError("ohos: OH_WindowManager_SetWindowKeepScreenOn failed (%d)", (int)rc);
    }
    return true;
}
