/*
  SDLop - HarmonyOS / OpenHarmony OpenGL ES via EGL.

  The EGL entry points come from the shared dlopen loader (sdlop_egl_dyn.c) and
  the config/context logic follows the offscreen backend (sdlop_offscreen_gl.c),
  with the two things this platform does differently:

  - The display is EGL_DEFAULT_DISPLAY and the surface is created straight from
    the OHNativeWindow the XComponent handed us. There is no Khronos platform
    token for OHOS (no EGL_PLATFORM_OHOS in any registry header), which is why
    the legacy eglGetDisplay path is used instead of
    SDLOP_EGL_PlatformDisplay().
  - 8/8/8/8 is the floor for the colour buffer, not 5/6/5: an EGL config without
    alpha has been reported to make eglCreateWindowSurface fail with
    EGL_BAD_MATCH on this platform (PvZ-Portable PR #508), and the cost is
    nothing on a GPU whose framebuffer is BGRA8888 anyway.

  Upstream SDL3 gets the same effect through its generic SDL_EGL_* layer
  (SDL_openharmonyopengl.c); SDLop has no such layer, so it is written here.

  Portions Copyright (C) 1997-2026 Sam Lantinga <slouken@libsdl.org> (SDL3).
  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/
#include "sdlop_ohos_internal.h"
#include "../sdlop_egl_dyn.h"

#if SDLOP_HAVE_EGL

#include <stdlib.h>
#include <string.h>

static struct
{
    bool tried;
    bool available;
    EGLDisplay dpy;
    EGLConfig config;
    EGLSurface surface;
    EGLContext context;
    /* Our own reference on the OHNativeWindow gl.surface was created from
     * (NULL with no surface). Held for the surface's lifetime: the identity
     * comparison in EnsureSurface then cannot be fooled by a freed pointer
     * recycled at the same address, and the window cannot die under a live
     * EGL surface. Released after eglDestroySurface, never before. */
    OHNativeWindow *surface_window;
    int swap_interval;
    int surface_w, surface_h;
} gl;

static void ohos_gl_reset(void)
{
    if (gl.dpy != EGL_NO_DISPLAY && gl.dpy) {
        SDLOP_EGL_eglMakeCurrent(gl.dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (gl.surface != EGL_NO_SURFACE) {
            SDLOP_EGL_eglDestroySurface(gl.dpy, gl.surface);
        }
        if (gl.surface_window) {
            OH_NativeWindow_NativeObjectUnreference(gl.surface_window);
        }
        SDLOP_EGL_eglTerminate(gl.dpy);
    }
    memset(&gl, 0, sizeof(gl));
    gl.dpy = EGL_NO_DISPLAY;
    gl.surface = EGL_NO_SURFACE;
    gl.context = EGL_NO_CONTEXT;
}

static bool ohos_gl_init_display(void)
{
    if (gl.tried) {
        return gl.available;
    }
    gl.tried = true;
    gl.dpy = EGL_NO_DISPLAY;
    gl.surface = EGL_NO_SURFACE;
    gl.context = EGL_NO_CONTEXT;

    if (!SDLOP_EGL_LoadSymbols()) {
        return false;
    }
    EGLDisplay dpy = SDLOP_EGL_eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (dpy == EGL_NO_DISPLAY) {
        SDLOP_EGL_UnloadSymbols();
        return SDL_SetError("ohos: eglGetDisplay failed: 0x%x", SDLOP_EGL_eglGetError());
    }
    if (!SDLOP_EGL_eglInitialize(dpy, NULL, NULL)) {
        SDLOP_EGL_UnloadSymbols();
        return SDL_SetError("ohos: eglInitialize failed: 0x%x", SDLOP_EGL_eglGetError());
    }
    gl.dpy = dpy;
    gl.available = true;
    return true;
}

/* GLES has no 2.1: a request above 2.0 without an ES profile means desktop GL,
 * which this platform does not offer, so the ES API is bound unconditionally
 * (the SDK ships libGLESv1_CM/v3 only). */
static EGLConfig ohos_gl_choose_config(void)
{
    if (gl.config) {
        return gl.config;
    }
    EGLint attribs[32];
    int n = 0;
    attribs[n++] = EGL_SURFACE_TYPE;
    attribs[n++] = EGL_WINDOW_BIT;
    attribs[n++] = EGL_RENDERABLE_TYPE;
    /* Remembered by index for the retry below: this is attribs[3], and
     * writing the ES2 bit one slot late (attribs[5], the EGL_RGB_BUFFER
     * value) corrupts the attribute list instead of relaxing it. */
    const int renderable_index = n;
#ifdef EGL_OPENGL_ES3_BIT
    attribs[n++] = EGL_OPENGL_ES3_BIT;
#else
    attribs[n++] = EGL_OPENGL_ES2_BIT;
#endif
    attribs[n++] = EGL_COLOR_BUFFER_TYPE;
    attribs[n++] = EGL_RGB_BUFFER;
    /* At least 8 bits of alpha: see the file comment for why this is a floor. */
    attribs[n++] = EGL_RED_SIZE;
    attribs[n++] = SDL_max(sdlop_glattrs.red_size, 8);
    attribs[n++] = EGL_GREEN_SIZE;
    attribs[n++] = SDL_max(sdlop_glattrs.green_size, 8);
    attribs[n++] = EGL_BLUE_SIZE;
    attribs[n++] = SDL_max(sdlop_glattrs.blue_size, 8);
    attribs[n++] = EGL_ALPHA_SIZE;
    attribs[n++] = SDL_max(sdlop_glattrs.alpha_size, 8);
    if (sdlop_glattrs.depth_size) {
        attribs[n++] = EGL_DEPTH_SIZE;
        attribs[n++] = sdlop_glattrs.depth_size;
    }
    if (sdlop_glattrs.stencil_size) {
        attribs[n++] = EGL_STENCIL_SIZE;
        attribs[n++] = sdlop_glattrs.stencil_size;
    }
    if (sdlop_glattrs.multisamplesamples) {
        attribs[n++] = EGL_SAMPLE_BUFFERS;
        attribs[n++] = 1;
        attribs[n++] = EGL_SAMPLES;
        attribs[n++] = sdlop_glattrs.multisamplesamples;
    }
    attribs[n++] = EGL_NONE;

    EGLConfig config = NULL;
    EGLint num = 0;
    if (!SDLOP_EGL_eglChooseConfig(gl.dpy, attribs, &config, 1, &num) || num == 0 || !config) {
        /* Relax the extras once: an app asking for 16 bits of depth on a phone
         * that has 24 should still get a context. */
        attribs[renderable_index] = EGL_OPENGL_ES2_BIT; /* in case ES3 was the bit that matched nothing */
        if (!SDLOP_EGL_eglChooseConfig(gl.dpy, attribs, &config, 1, &num) || num == 0 || !config) {
            SDL_SetError("ohos: no matching EGL config (0x%x)", SDLOP_EGL_eglGetError());
            return NULL;
        }
    }
    gl.config = config;
    return config;
}

/* Create (or recreate) the window surface for the current native window. Safe
 * to call repeatedly: it is what the resize path and MakeCurrent both use. */
bool SDLOP_OHOS_GL_EnsureSurface(SDL_Window *window)
{
    if (!window) {
        return SDL_SetError("ohos: GL surface needs a window");
    }
    if (!ohos_gl_init_display()) {
        return false;
    }
    OHNativeWindow *native = SDLOP_OHOS_GetWindowNativeWindow(window);
    if (!native) {
        return SDL_SetError("ohos: no XComponent surface yet (create the window after the page has loaded)");
    }

    const int w = sdlop_ohos.surface_w > 0 ? sdlop_ohos.surface_w : window->w;
    const int h = sdlop_ohos.surface_h > 0 ? sdlop_ohos.surface_h : window->h;
    /* Reuse needs identity as well as size: a rotation or backgrounding
     * can replace the OHNativeWindow at the same pixel size, and the
     * existing EGLSurface would still be bound to the old (possibly dead)
     * window. gl.surface_window is our own held reference, so the
     * comparison cannot be fooled by a recycled pointer either. */
    if (gl.surface != EGL_NO_SURFACE && gl.surface_window == native && gl.surface_w == w && gl.surface_h == h) {
        OH_NativeWindow_NativeObjectUnreference(native);
        return true; /* same window, same size: the existing surface is still valid */
    }
    if (gl.surface != EGL_NO_SURFACE) {
        if (SDLOP_EGL_eglGetCurrentSurface(EGL_DRAW) == gl.surface) {
            SDLOP_EGL_eglMakeCurrent(gl.dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        }
        SDLOP_EGL_eglDestroySurface(gl.dpy, gl.surface);
        gl.surface = EGL_NO_SURFACE;
        if (gl.surface_window) {
            OH_NativeWindow_NativeObjectUnreference(gl.surface_window);
            gl.surface_window = NULL;
        }
    }

    EGLConfig config = ohos_gl_choose_config();
    if (!config) {
        OH_NativeWindow_NativeObjectUnreference(native);
        return false;
    }
    /* Render buffer geometry first: a window whose buffer size does not match the
     * surface it is asked to present is the usual cause of a black screen on this
     * platform rather than an error return. */
    (void)OH_NativeWindow_NativeWindowHandleOpt(native, SET_BUFFER_GEOMETRY, w, h);

    const EGLint surface_attribs[] = { EGL_NONE };
    /* EGLNativeWindowType is OHNativeWindow * on this platform and an X11 Window
     * in the desktop headers this file is also syntax-checked against, hence the
     * integer hop. */
    gl.surface = SDLOP_EGL_eglCreateWindowSurface(gl.dpy, config, (EGLNativeWindowType)(uintptr_t)native,
                                                 surface_attribs);
    if (gl.surface == EGL_NO_SURFACE) {
        OH_NativeWindow_NativeObjectUnreference(native);
        return SDL_SetError("ohos: eglCreateWindowSurface failed: 0x%x (an 8/8/8/8 config and a live XComponent surface are both required)",
                            SDLOP_EGL_eglGetError());
    }
    /* Keep our reference for the surface's lifetime (released by
     * SDLOP_OHOS_GL_RetireSurface, or by the recreate path above) instead
     * of dropping it here: it is the identity EnsureSurface compares
     * against, and it pins the window while an EGL surface binds it. */
    gl.surface_window = native;
    gl.surface_w = w;
    gl.surface_h = h;
    return true;
}

/* The XComponent surface is gone (page hidden, rotation, ability destroyed):
 * anything bound to it must be released before the next frame is attempted. */
void SDLOP_OHOS_GL_RetireSurface(void)
{
    if (!gl.available || gl.surface == EGL_NO_SURFACE) {
        return;
    }
    SDLOP_EGL_eglMakeCurrent(gl.dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, gl.context);
    SDLOP_EGL_eglDestroySurface(gl.dpy, gl.surface);
    gl.surface = EGL_NO_SURFACE;
    /* Only now may our reference on its window go: destroying an EGL
     * surface whose native window already died is the EGL_BAD_NATIVE_WINDOW
     * path this function exists to avoid. */
    if (gl.surface_window) {
        OH_NativeWindow_NativeObjectUnreference(gl.surface_window);
        gl.surface_window = NULL;
    }
    gl.surface_w = gl.surface_h = 0;
}

void *SDLOP_OHOS_GL_CreateContext(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    if (!SDLOP_OHOS_GL_EnsureSurface(window)) {
        return NULL;
    }
    if (!SDLOP_EGL_eglBindAPI(EGL_OPENGL_ES_API)) {
        SDL_SetError("ohos: eglBindAPI(EGL_OPENGL_ES_API) failed: 0x%x", SDLOP_EGL_eglGetError());
        return NULL;
    }
    EGLint attribs[8];
    int n = 0;
    attribs[n++] = EGL_CONTEXT_CLIENT_VERSION;
    attribs[n++] = sdlop_glattrs.major_version >= 3 ? 3 : 2; /* libGLESv3.so is what the NDK ships */
    if (sdlop_glattrs.flags & SDL_GL_CONTEXT_DEBUG_FLAG) {
        attribs[n++] = EGL_CONTEXT_FLAGS_KHR;
        attribs[n++] = EGL_CONTEXT_OPENGL_DEBUG_BIT_KHR;
    }
    attribs[n++] = EGL_NONE;

    EGLContext ctx = SDLOP_EGL_eglCreateContext(gl.dpy, gl.config, EGL_NO_CONTEXT, attribs);
    if (ctx == EGL_NO_CONTEXT) {
        attribs[1] = 2; /* the device may be ES2-only; the request is a floor */
        ctx = SDLOP_EGL_eglCreateContext(gl.dpy, gl.config, EGL_NO_CONTEXT, attribs);
    }
    if (ctx == EGL_NO_CONTEXT) {
        SDL_SetError("ohos: eglCreateContext failed: 0x%x", SDLOP_EGL_eglGetError());
        return NULL;
    }
    if (!SDLOP_EGL_eglMakeCurrent(gl.dpy, gl.surface, gl.surface, ctx)) {
        SDLOP_EGL_eglDestroyContext(gl.dpy, ctx);
        SDL_SetError("ohos: eglMakeCurrent failed: 0x%x", SDLOP_EGL_eglGetError());
        return NULL;
    }
    gl.context = ctx;
    return (void *)ctx;
}

bool SDLOP_OHOS_GL_MakeCurrent(SDLop_VideoDevice *device, SDL_Window *window, void *context)
{
    (void)device;
    if (!gl.available) {
        return SDL_SetError("ohos: OpenGL not initialized");
    }
    if (!context) {
        return SDLOP_EGL_eglMakeCurrent(gl.dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT) ? true
                                                                                                 : SDL_SetError("ohos: eglMakeCurrent failed");
    }
    /* A rotation or a background round-trip replaces the surface, and an
     * application that only calls MakeCurrent would otherwise keep drawing into
     * a destroyed one, which EGL reports as nothing at all. EnsureSurface
     * validates window identity and size even when a surface exists, so it
     * runs unconditionally (its valid case is two comparisons). */
    if (!SDLOP_OHOS_GL_EnsureSurface(window)) {
        return false;
    }
    if (!SDLOP_EGL_eglMakeCurrent(gl.dpy, gl.surface, gl.surface, (EGLContext)context)) {
        return SDL_SetError("ohos: eglMakeCurrent failed: 0x%x", SDLOP_EGL_eglGetError());
    }
    return true;
}

bool SDLOP_OHOS_GL_SwapBuffers(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    if (!gl.available || gl.surface == EGL_NO_SURFACE) {
        return SDL_SetError("ohos: no EGL surface to swap (the XComponent surface is not available)");
    }
    if (!SDLOP_EGL_eglSwapBuffers(gl.dpy, gl.surface)) {
        return SDL_SetError("ohos: eglSwapBuffers failed: 0x%x", SDLOP_EGL_eglGetError());
    }
    (void)window;
    return true;
}

void SDLOP_OHOS_GL_DeleteContext(SDLop_VideoDevice *device, void *context)
{
    (void)device;
    if (!gl.available || !context) {
        return;
    }
    if (SDLOP_EGL_eglGetCurrentContext() == (EGLContext)context) {
        SDLOP_EGL_eglMakeCurrent(gl.dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    }
    SDLOP_EGL_eglDestroyContext(gl.dpy, (EGLContext)context);
    if (gl.context == (EGLContext)context) {
        gl.context = EGL_NO_CONTEXT;
    }
}

bool SDLOP_OHOS_GL_SetSwapInterval(SDLop_VideoDevice *device, int interval)
{
    (void)device;
    if (!gl.available) {
        return SDL_SetError("ohos: OpenGL not initialized");
    }
    if (!SDLOP_EGL_eglSwapInterval(gl.dpy, interval)) {
        /* Vertical sync is the compositor's decision on a phone; record the
         * request rather than failing an app that sets it unconditionally. */
        SDL_LogVerbose(SDL_LOG_CATEGORY_VIDEO, "ohos: eglSwapInterval(%d) failed: 0x%x", interval,
                       SDLOP_EGL_eglGetError());
    }
    gl.swap_interval = interval;
    return true;
}

bool SDLOP_OHOS_GL_GetSwapInterval(SDLop_VideoDevice *device, int *interval)
{
    (void)device;
    *interval = gl.swap_interval;
    return true;
}

void *SDLOP_OHOS_EGL_GetWindowSurface(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device; (void)window;
    if (gl.surface == EGL_NO_SURFACE) {
        (void)SDLOP_OHOS_GL_EnsureSurface(window);
    }
    return (void *)gl.surface;
}

#else /* !SDLOP_HAVE_EGL */

bool SDLOP_OHOS_GL_EnsureSurface(SDL_Window *window)
{
    (void)window;
    return SDL_SetError("ohos: built without EGL headers");
}

void SDLOP_OHOS_GL_RetireSurface(void)
{
}

void *SDLOP_OHOS_GL_CreateContext(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device; (void)window;
    SDL_SetError("ohos: built without EGL headers");
    return NULL;
}

bool SDLOP_OHOS_GL_MakeCurrent(SDLop_VideoDevice *device, SDL_Window *window, void *context)
{
    (void)device; (void)window; (void)context;
    return SDL_SetError("ohos: built without EGL headers");
}

bool SDLOP_OHOS_GL_SwapBuffers(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device; (void)window;
    return SDL_SetError("ohos: built without EGL headers");
}

void SDLOP_OHOS_GL_DeleteContext(SDLop_VideoDevice *device, void *context)
{
    (void)device; (void)context;
}

bool SDLOP_OHOS_GL_SetSwapInterval(SDLop_VideoDevice *device, int interval)
{
    (void)device; (void)interval;
    return SDL_SetError("ohos: built without EGL headers");
}

bool SDLOP_OHOS_GL_GetSwapInterval(SDLop_VideoDevice *device, int *interval)
{
    (void)device;
    *interval = 0;
    return true;
}

void *SDLOP_OHOS_EGL_GetWindowSurface(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device; (void)window;
    return NULL;
}

#endif /* SDLOP_HAVE_EGL */
