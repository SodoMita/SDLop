/*
  SDLop - offscreen OpenGL support via EGL (no window system).

  Stock SDL3's offscreen driver does the same thing (SDL_offscreenopengles.c):
  it picks an EGL device, creates one pbuffer surface per window sized like the
  window, and SDL_GL_SwapWindow is eglSwapBuffers on that pbuffer. Nothing is
  read back and nothing is copied anywhere -- there is no display to copy to.
  The framebuffer simply lives in the driver.

  This is deliberately NOT the generic GL offload in SDL_gl.c, which exists to
  render on a GPU and copy the result into somebody else's software buffer
  (a KMS dumb buffer or a wl_shm pool). Offscreen has no such buffer, so the
  offload path would add a useless readback -- and on a software renderer it
  would be a CPU render copied into RAM by the CPU. Both are avoided by taking
  the EGL device directly.

  Like stock SDL3, the first EGL device that initializes is used and there is
  no hardware filter: on a GPU-less machine that is Mesa's
  EGL_MESA_device_software (llvmpipe), which is exactly what lets this driver
  provide GL at all. Which renderer was picked is reported through the device
  description so it is never mistaken for a GPU.

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/

#include "internal/sdlop_internal.h"

#include "../sdlop_egl_dyn.h"
#include "../sdlop_gl_offload.h"

#if SDLOP_HAVE_EGL

#include <stdlib.h>
#include <string.h>

#define OFFSCREEN_MAX_EGL_DEVICES 16

typedef struct OffscreenWindowData
{
    EGLSurface surface;
    EGLConfig config;
} OffscreenWindowData;

static struct
{
    bool tried;
    bool available;
    EGLDisplay dpy;
    bool is_software;
    int swap_interval;
    char desc[192];
} gl;

static void offscreen_gl_reset(void)
{
    if (gl.dpy != EGL_NO_DISPLAY && gl.dpy) {
        SDLOP_EGL_eglMakeCurrent(gl.dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        SDLOP_EGL_eglTerminate(gl.dpy);
    }
    memset(&gl, 0, sizeof(gl));
    gl.dpy = EGL_NO_DISPLAY;
}

/* Ask EGL for a config with the attributes the app requested. Returns
 * EGL_NO_CONFIG_KHR when nothing matches, like SDL_EGL_ChooseConfig. */
static EGLConfig offscreen_choose_config(EGLDisplay dpy, EGLenum api)
{
    const int renderable = (api == EGL_OPENGL_API) ? EGL_OPENGL_BIT : EGL_OPENGL_ES2_BIT;
    EGLint attribs[32];
    int n = 0;
    attribs[n++] = EGL_SURFACE_TYPE;
    attribs[n++] = EGL_PBUFFER_BIT;
    attribs[n++] = EGL_RENDERABLE_TYPE;
    attribs[n++] = renderable;
    attribs[n++] = EGL_COLOR_BUFFER_TYPE;
    attribs[n++] = EGL_RGB_BUFFER;
    attribs[n++] = EGL_RED_SIZE;
    attribs[n++] = sdlop_glattrs.red_size ? sdlop_glattrs.red_size : 5;
    attribs[n++] = EGL_GREEN_SIZE;
    attribs[n++] = sdlop_glattrs.green_size ? sdlop_glattrs.green_size : 6;
    attribs[n++] = EGL_BLUE_SIZE;
    attribs[n++] = sdlop_glattrs.blue_size ? sdlop_glattrs.blue_size : 5;
    if (sdlop_glattrs.alpha_size) {
        attribs[n++] = EGL_ALPHA_SIZE;
        attribs[n++] = sdlop_glattrs.alpha_size;
    }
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
    if (!SDLOP_EGL_eglChooseConfig(dpy, attribs, &config, 1, &num) || num == 0) {
        return NULL;
    }
    return config;
}

/* Enumerate EGL devices and bind the first one that initializes. No hardware
 * filter on purpose: see the file comment. */
static bool offscreen_gl_init(void)
{
    if (gl.tried) {
        return gl.available;
    }
    gl.tried = true;
    gl.dpy = EGL_NO_DISPLAY;

    if (!SDLOP_EGL_LoadSymbols()) {
        return false;
    }
    PFNEGLQUERYDEVICESEXTPROC query_devices =
        (PFNEGLQUERYDEVICESEXTPROC)SDLOP_EGL_eglGetProcAddress("eglQueryDevicesEXT");
    PFNEGLQUERYDEVICESTRINGEXTPROC query_dev_str =
        (PFNEGLQUERYDEVICESTRINGEXTPROC)SDLOP_EGL_eglGetProcAddress("eglQueryDeviceStringEXT");
    if (!query_devices) {
        SDLOP_EGL_UnloadSymbols();
        return false;
    }

    EGLDeviceEXT devices[OFFSCREEN_MAX_EGL_DEVICES];
    EGLint num_devices = 0;
    if (!query_devices(OFFSCREEN_MAX_EGL_DEVICES, devices, &num_devices) || num_devices <= 0) {
        SDLOP_EGL_UnloadSymbols();
        return false;
    }

    for (EGLint i = 0; i < num_devices; i++) {
        EGLDisplay dpy = SDLOP_EGL_PlatformDisplay(EGL_PLATFORM_DEVICE_EXT, devices[i], NULL);
        if (dpy == EGL_NO_DISPLAY) {
            continue;
        }
        if (!SDLOP_EGL_eglInitialize(dpy, NULL, NULL)) {
            SDLOP_EGL_eglTerminate(dpy);
            continue;
        }

        /* Name the renderer so a software device is never mistaken for a GPU:
         * the window surface tests and README both key off this. */
        const char *renderer = SDLOP_EGL_eglQueryString(dpy, EGL_RENDERER_EXT);
        const char *dev_exts = query_dev_str ? query_dev_str(devices[i], EGL_EXTENSIONS) : NULL;
        gl.is_software = SDLOP_GLOffload_IsSoftwareRenderer(renderer) ||
                         (dev_exts && strstr(dev_exts, "EGL_MESA_device_software") != NULL);
        snprintf(gl.desc, sizeof(gl.desc), "%s%s", renderer ? renderer : "unknown renderer",
                 gl.is_software ? " (software)" : "");
        gl.dpy = dpy;
        gl.available = true;
        return true;
    }

    SDLOP_EGL_UnloadSymbols();
    return false;
}

/* GLES has no 2.1: a 2.1+ request without an ES profile means desktop GL, as
 * in SDL2 and in the Wayland/EGL driver. Only a bare 2.0 stays GLES. */
static uint32_t offscreen_egl_api(void)
{
    const bool want_desktop_gl =
        (sdlop_glattrs.profile_mask & SDL_GL_CONTEXT_PROFILE_CORE) != 0 ||
        ((sdlop_glattrs.profile_mask & SDL_GL_CONTEXT_PROFILE_ES) == 0 &&
         (sdlop_glattrs.major_version > 2 ||
          (sdlop_glattrs.major_version == 2 && sdlop_glattrs.minor_version > 0)));
    return want_desktop_gl ? EGL_OPENGL_API : EGL_OPENGL_ES_API;
}

static bool offscreen_gl_create_window_surface(SDL_Window *window)
{
    if (!offscreen_gl_init()) {
        return SDL_SetError("offscreen: no EGL device available for OpenGL");
    }
    OffscreenWindowData *wd = (OffscreenWindowData *)window->driverdata;
    if (!wd) {
        wd = (OffscreenWindowData *)calloc(1, sizeof(*wd));
        if (!wd) {
            return SDL_OutOfMemory();
        }
        wd->surface = EGL_NO_SURFACE;
        window->driverdata = wd;
    }
    if (wd->surface != EGL_NO_SURFACE) {
        return true;
    }

    const uint32_t api = offscreen_egl_api();
    if (!SDLOP_EGL_eglBindAPI(api)) {
        return SDL_SetError("offscreen: eglBindAPI failed: 0x%x", SDLOP_EGL_eglGetError());
    }
    EGLConfig config = offscreen_choose_config(gl.dpy, api);
    if (!config) {
        return SDL_SetError("offscreen: no EGL config for this request");
    }

    const EGLint attribs[] = {
        EGL_WIDTH, window->w > 0 ? window->w : 1,
        EGL_HEIGHT, window->h > 0 ? window->h : 1,
        EGL_NONE
    };
    wd->surface = SDLOP_EGL_eglCreatePbufferSurface(gl.dpy, config, attribs);
    if (wd->surface == EGL_NO_SURFACE) {
        return SDL_SetError("offscreen: eglCreatePbufferSurface failed: 0x%x", SDLOP_EGL_eglGetError());
    }
    wd->config = config;
    return true;
}

static void *offscreen_GL_CreateContext(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    if (!window) {
        SDL_SetError("Invalid window");
        return NULL;
    }
    if (!offscreen_gl_create_window_surface(window)) {
        return NULL;
    }
    OffscreenWindowData *wd = (OffscreenWindowData *)window->driverdata;

    const bool is_es = offscreen_egl_api() == EGL_OPENGL_ES_API;
    EGLint attribs[16];
    int n = 0;
    if (is_es) {
        attribs[n++] = EGL_CONTEXT_CLIENT_VERSION;
        attribs[n++] = sdlop_glattrs.major_version ? sdlop_glattrs.major_version : 2;
    } else {
        attribs[n++] = EGL_CONTEXT_MAJOR_VERSION_KHR;
        attribs[n++] = sdlop_glattrs.major_version;
        attribs[n++] = EGL_CONTEXT_MINOR_VERSION_KHR;
        attribs[n++] = sdlop_glattrs.minor_version;
        if (sdlop_glattrs.profile_mask & SDL_GL_CONTEXT_PROFILE_CORE) {
            attribs[n++] = EGL_CONTEXT_OPENGL_PROFILE_MASK_KHR;
            attribs[n++] = EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT_KHR;
        }
    }
    /* Same forwarding as SDLOP_Wayland_GL_CreateContext: DEBUG and
     * FORWARD_COMPATIBLE are context flags, not profile bits. */
    if (!is_es) {
        EGLint ctx_flags = 0;
        if (sdlop_glattrs.flags & SDL_GL_CONTEXT_DEBUG_FLAG) {
            ctx_flags |= EGL_CONTEXT_OPENGL_DEBUG_BIT_KHR;
        }
        if (sdlop_glattrs.flags & SDL_GL_CONTEXT_FORWARD_COMPATIBLE_FLAG) {
            ctx_flags |= EGL_CONTEXT_OPENGL_FORWARD_COMPATIBLE_BIT_KHR;
        }
        if (ctx_flags) {
            attribs[n++] = EGL_CONTEXT_FLAGS_KHR;
            attribs[n++] = ctx_flags;
        }
    } else if (sdlop_glattrs.flags & SDL_GL_CONTEXT_DEBUG_FLAG) {
        attribs[n++] = EGL_CONTEXT_FLAGS_KHR;
        attribs[n++] = EGL_CONTEXT_OPENGL_DEBUG_BIT_KHR;
    }
    attribs[n++] = EGL_NONE;

    EGLContext ctx = SDLOP_EGL_eglCreateContext(gl.dpy, wd->config, EGL_NO_CONTEXT, attribs);
    if (ctx == EGL_NO_CONTEXT) {
        SDL_SetError("offscreen: eglCreateContext failed: 0x%x", SDLOP_EGL_eglGetError());
        return NULL;
    }
    if (!SDLOP_EGL_eglMakeCurrent(gl.dpy, wd->surface, wd->surface, ctx)) {
        SDLOP_EGL_eglDestroyContext(gl.dpy, ctx);
        SDL_SetError("offscreen: eglMakeCurrent failed: 0x%x", SDLOP_EGL_eglGetError());
        return NULL;
    }
    return (void *)ctx;
}

static bool offscreen_GL_MakeCurrent(SDLop_VideoDevice *device, SDL_Window *window, void *context)
{
    (void)device;
    if (!gl.available) {
        return SDL_SetError("offscreen: OpenGL not initialized");
    }
    if (!context) {
        return SDLOP_EGL_eglMakeCurrent(gl.dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT) ? true
                                                                                                 : SDL_SetError("offscreen: eglMakeCurrent failed");
    }
    EGLSurface surface = EGL_NO_SURFACE;
    if (window) {
        OffscreenWindowData *wd = (OffscreenWindowData *)window->driverdata;
        surface = wd ? wd->surface : EGL_NO_SURFACE;
    }
    if (!SDLOP_EGL_eglMakeCurrent(gl.dpy, surface, surface, (EGLContext)context)) {
        return SDL_SetError("offscreen: eglMakeCurrent failed: 0x%x", SDLOP_EGL_eglGetError());
    }
    return true;
}

static bool offscreen_GL_SwapBuffers(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    OffscreenWindowData *wd = window ? (OffscreenWindowData *)window->driverdata : NULL;
    if (!gl.available || !wd || wd->surface == EGL_NO_SURFACE) {
        return SDL_SetError("offscreen: no OpenGL surface to swap");
    }
    /* eglSwapBuffers on a pbuffer is a no-op that only validates the current
     * context -- stock SDL3 does exactly this (OFFSCREEN_GLES_SwapWindow).
     * Nothing is copied: there is no display to copy to. */
    if (!SDLOP_EGL_eglSwapBuffers(gl.dpy, wd->surface)) {
        return SDL_SetError("offscreen: eglSwapBuffers failed: 0x%x", SDLOP_EGL_eglGetError());
    }
    return true;
}

static void offscreen_GL_DeleteContext(SDLop_VideoDevice *device, void *context)
{
    (void)device;
    if (!gl.available || !context) {
        return;
    }
    if (SDLOP_EGL_eglGetCurrentContext() == (EGLContext)context) {
        SDLOP_EGL_eglMakeCurrent(gl.dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    }
    SDLOP_EGL_eglDestroyContext(gl.dpy, (EGLContext)context);
}

static SDL_FunctionPointer offscreen_GL_GetProcAddress(SDLop_VideoDevice *device, const char *proc)
{
    (void)device;
    if (!offscreen_gl_init()) {
        return NULL;
    }
    /* eglGetProcAddress resolves both core and extension entry points once a
     * context has been current, which is how this driver always creates them. */
    return (SDL_FunctionPointer)SDLOP_EGL_eglGetProcAddress(proc);
}

static bool offscreen_GL_SetSwapInterval(SDLop_VideoDevice *device, int interval)
{
    (void)device;
    if (!gl.available) {
        return SDL_SetError("offscreen: OpenGL not initialized");
    }
    /* A pbuffer is never presented, so there is no swap timing to configure.
     * Report the request back instead of failing: apps set this unconditionally
     * at startup and would otherwise abort on a working context. */
    (void)SDLOP_EGL_eglSwapInterval(gl.dpy, interval);
    gl.swap_interval = interval;
    return true;
}

static bool offscreen_GL_GetSwapInterval(SDLop_VideoDevice *device, int *interval)
{
    (void)device;
    *interval = gl.swap_interval;
    return true;
}

/* A pbuffer's size is fixed when it is created, so a resized window needs a new
 * one. SDL_GL_GetDrawableSize follows the window, and stock SDL3 creates the
 * pbuffer only once, at window creation, so a resize leaves it stale and
 * silently clips rendering. Rebuild it here instead. */
void SDLOP_Offscreen_GL_ResizeWindow(SDL_Window *window)
{
    if (!gl.available || !window) {
        return;
    }
    OffscreenWindowData *wd = (OffscreenWindowData *)window->driverdata;
    if (!wd || wd->surface == EGL_NO_SURFACE) {
        return;
    }
    /* Rebind afterwards: the old surface may be current, and a window that
     * keeps rendering after a resize must not end up on a destroyed surface
     * (every GL call would silently write nowhere). */
    EGLContext current = EGL_NO_CONTEXT;
    const bool was_current = SDLOP_EGL_eglGetCurrentSurface(EGL_DRAW) == wd->surface;
    if (was_current) {
        current = SDLOP_EGL_eglGetCurrentContext();
        SDLOP_EGL_eglMakeCurrent(gl.dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    }
    SDLOP_EGL_eglDestroySurface(gl.dpy, wd->surface);
    wd->surface = EGL_NO_SURFACE;
    if (offscreen_gl_create_window_surface(window) && was_current && current != EGL_NO_CONTEXT) {
        SDLOP_EGL_eglMakeCurrent(gl.dpy, wd->surface, wd->surface, current);
    }
}

void SDLOP_Offscreen_GL_DestroyWindow(SDL_Window *window)
{
    if (!window) {
        return;
    }
    OffscreenWindowData *wd = (OffscreenWindowData *)window->driverdata;
    if (!wd) {
        return;
    }
    if (gl.available && wd->surface != EGL_NO_SURFACE) {
        if (SDLOP_EGL_eglGetCurrentSurface(EGL_DRAW) == wd->surface) {
            SDLOP_EGL_eglMakeCurrent(gl.dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        }
        SDLOP_EGL_eglDestroySurface(gl.dpy, wd->surface);
        wd->surface = EGL_NO_SURFACE;
    }
    free(wd);
    window->driverdata = NULL;
}

void SDLOP_Offscreen_GL_Init(SDLop_VideoDevice *device)
{
    if (!offscreen_gl_init()) {
        return; /* no EGL device: leave the hooks NULL so GL reports unsupported */
    }
    device->GL_CreateContext = offscreen_GL_CreateContext;
    device->GL_MakeCurrent = offscreen_GL_MakeCurrent;
    device->GL_SwapBuffers = offscreen_GL_SwapBuffers;
    device->GL_DeleteContext = offscreen_GL_DeleteContext;
    device->GL_GetProcAddress = offscreen_GL_GetProcAddress;
    device->GL_SetSwapInterval = offscreen_GL_SetSwapInterval;
    device->GL_GetSwapInterval = offscreen_GL_GetSwapInterval;

    SDL_LogInfo(SDL_LOG_CATEGORY_VIDEO, "SDLop: offscreen OpenGL via EGL (%s)", gl.desc);
}

void SDLOP_Offscreen_GL_Quit(void)
{
    offscreen_gl_reset();
    SDLOP_EGL_UnloadSymbols();
}

#else /* !SDLOP_HAVE_EGL */

void SDLOP_Offscreen_GL_Init(SDLop_VideoDevice *device)
{
    (void)device;
}

void SDLOP_Offscreen_GL_Quit(void)
{
}

void SDLOP_Offscreen_GL_ResizeWindow(SDL_Window *window)
{
    (void)window;
}

void SDLOP_Offscreen_GL_DestroyWindow(SDL_Window *window)
{
    (void)window;
}

#endif /* SDLOP_HAVE_EGL */
