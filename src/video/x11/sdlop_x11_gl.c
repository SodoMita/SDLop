/*
  SDLop - X11 OpenGL support: GLX and EGL.

  Backend per context, as stock SDL3's X11 driver chooses it:
    - GLX (libGL.so.1, else libGLX.so.0) for desktop OpenGL. This is what
      applications built against stock SDL3 expect: GLEW and other loaders
      call glXGetCurrentDisplay()/glXGetProcAddress() and fail on an EGL
      context ("GLEW_ERROR_NO_GLX_DISPLAY").
    - GLX also for OpenGL ES when the server has
      GLX_EXT_create_context_es_profile (any ES version) or the older
      GLX_EXT_create_context_es2_profile (ES 2.0 only), with
      GLX_ARB_create_context(_profile): the ES bit goes into
      GLX_CONTEXT_PROFILE_MASK_ARB. No EGL detour on drivers whose GLX
      path is the fast one. ES requests the driver refuses fall back to
      EGL, as do ES 1.x on es2-only servers.
    - EGL when SDL_HINT_VIDEO_FORCE_EGL ("SDL_VIDEO_FORCE_EGL") is true,
      for ES when SDL_HINT_OPENGL_ES_DRIVER ("SDL_OPENGL_ES_DRIVER") is
      true (both env or SDL_SetHint, as in stock), and as a fallback when
      GLX is unusable (no libGL, no GLX extension, no framebuffer config
      for SDLop's window visual). Never when GLX works but no config
      satisfies the SDL_GL_* attributes: SDL_GL_CreateContext fails then,
      as in stock, instead of silently dropping what EGL can't express
      (stereo, accumulation, float, sRGB, exact buffer size).

  Framebuffer config: the driver's best glXChooseFBConfig match for the
  SDL_GL_* sizes, and SDL_WINDOW_OPENGL windows are created with its X
  visual (stock SDL3's X11_GL_GetVisual), so e.g. RGB888 + depth 0 is
  honoured; see x11_glx_pick_config.

  GLX context attributes, each sent only when the extension is present:
  GLX_ARB_create_context_robustness (SDL_GL_CONTEXT_ROBUST_ACCESS_FLAG,
  SDL_GL_CONTEXT_RESET_NOTIFICATION), GLX_ARB_create_context_no_error
  (SDL_GL_CONTEXT_NO_ERROR), GLX_ARB_context_flush_control
  (SDL_GL_CONTEXT_RELEASE_BEHAVIOR). Swap control: EXT (+ _tear for
  adaptive vsync, interval -1), MESA, SGI.

  GLX runs on a private Xlib connection (libX11 dlopen-ed on demand): X
  window ids are server-global, so it renders into SDLop's xcb windows.

  EGL display selection, best first:
    1. EGL_PLATFORM_XCB_EXT on SDLop's own xcb connection (Mesa >= 21)
    2. EGL_PLATFORM_X11_EXT on the private Xlib connection
    3. eglGetDisplay(Display *)
  SDLOP_X11_EGL_PLATFORM=sdlop_x11 skips (1), which is how (2) is tested.

  Without a GPU Mesa routes all of this to llvmpipe.

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/

#include "sdlop_x11_gl_internal.h"
#include "../sdlop_egl_dyn.h"
#include "../sdlop_gl_offload.h"


#ifndef EGL_PLATFORM_X11_EXT
#define EGL_PLATFORM_X11_EXT 0x31D5
#endif
#ifndef EGL_PLATFORM_X11_SCREEN_EXT
#define EGL_PLATFORM_X11_SCREEN_EXT 0x31D6
#endif
#ifndef EGL_PLATFORM_XCB_EXT
#define EGL_PLATFORM_XCB_EXT 0x31DC
#endif
#ifndef EGL_PLATFORM_XCB_SCREEN_EXT
#define EGL_PLATFORM_XCB_SCREEN_EXT 0x31DE
#endif
#ifndef EGL_OPENGL_ES3_BIT
#define EGL_OPENGL_ES3_BIT 0x0040
#endif

static bool current_is_glx(void);

/* private Xlib connection: GLX, and the EGL_PLATFORM_X11 fallback */
typedef struct _XDisplay XDisplay_;
typedef XDisplay_ *(*PFN_XOpenDisplay_)(const char *);
typedef int (*PFN_XCloseDisplay_)(XDisplay_ *);
 void *sdlop_xlib_handle;
 XDisplay_ *sdlop_xlib_display;
static PFN_XCloseDisplay_ p_XCloseDisplay;

#if SDLOP_HAVE_EGL
static EGLDisplay egl_display = EGL_NO_DISPLAY;
static bool egl_initialized;
static bool egl_loaded;
#else
static const bool egl_initialized = false;
#endif
 int x11_swap_interval = 0;

 bool x11_has_extension(const char *list, const char *ext)
{
    if (!list) {
        return false;
    }
    size_t n = strlen(ext);
    for (const char *p = list; (p = strstr(p, ext)) != NULL; p += n) {
        if ((p == list || p[-1] == ' ') && (p[n] == ' ' || p[n] == '\0')) {
            return true;
        }
    }
    return false;
}

 XDisplay_ *x11_open_private_xlib_display(void)
{
    if (sdlop_xlib_display) {
        return sdlop_xlib_display;
    }
    if (!sdlop_xlib_handle) {
        const char *name = SDL_GetHint("SDLOP_LIB_X11");
        sdlop_xlib_handle = dlopen(name && *name ? name : "libX11.so.6", RTLD_NOW | RTLD_LOCAL);
        if (!sdlop_xlib_handle) {
            SDL_SetError("OpenGL on X11 needs libX11 (GLX, or EGL without EGL_EXT_platform_xcb): %s", dlerror());
            return NULL;
        }
    }
    PFN_XOpenDisplay_ open_display = (PFN_XOpenDisplay_)dlsym(sdlop_xlib_handle, "XOpenDisplay");
    p_XCloseDisplay = (PFN_XCloseDisplay_)dlsym(sdlop_xlib_handle, "XCloseDisplay");
    if (!open_display || !p_XCloseDisplay) {
        SDL_SetError("libX11 lacks XOpenDisplay/XCloseDisplay");
        return NULL;
    }
    sdlop_xlib_display = open_display(NULL);
    if (!sdlop_xlib_display) {
        SDL_SetError("XOpenDisplay failed for the OpenGL connection");
    }
    return sdlop_xlib_display;
}

#if SDLOP_HAVE_EGL

static bool ensure_egl_display(void)
{
    if (egl_initialized) {
        return true;
    }
    if (!egl_loaded) {
        if (!SDLOP_EGL_LoadSymbols()) {
            return false;
        }
        egl_loaded = true;
    }
    xcb_connection_t *conn = SDLOP_X11_GetConnection();
    if (!conn) {
        return SDL_SetError("X11 connection not available");
    }
    const char *client_ext = SDLOP_EGL_eglQueryString(EGL_NO_DISPLAY, EGL_EXTENSIONS);
    PFNEGLGETPLATFORMDISPLAYEXTPROC get_platform_display =
        (PFNEGLGETPLATFORMDISPLAYEXTPROC)SDLOP_EGL_eglGetProcAddress("eglGetPlatformDisplayEXT");
    const char *force = SDL_GetHint("SDLOP_X11_EGL_PLATFORM");
    bool allow_xcb = !(force && strcmp(force, "x11") == 0);
    const char *platform = "?";

    if (get_platform_display && allow_xcb && x11_has_extension(client_ext, "EGL_EXT_platform_xcb")) {
        EGLint attribs[] = { EGL_PLATFORM_XCB_SCREEN_EXT, SDLOP_X11_GetScreenNumber(), EGL_NONE };
        egl_display = SDLOP_EGL_PlatformDisplay(EGL_PLATFORM_XCB_EXT, conn, attribs);
        platform = "xcb";
    }
    if (egl_display == EGL_NO_DISPLAY) {
        XDisplay_ *dpy = x11_open_private_xlib_display();
        if (!dpy) {
            return false;
        }
        if (get_platform_display && (x11_has_extension(client_ext, "EGL_EXT_platform_x11") ||
                                     x11_has_extension(client_ext, "EGL_KHR_platform_x11"))) {
            EGLint attribs[] = { EGL_PLATFORM_X11_SCREEN_EXT, SDLOP_X11_GetScreenNumber(), EGL_NONE };
            egl_display = SDLOP_EGL_PlatformDisplay(EGL_PLATFORM_X11_EXT, dpy, attribs);
            platform = "x11";
        }
        if (egl_display == EGL_NO_DISPLAY) {
            egl_display = SDLOP_EGL_eglGetDisplay((EGLNativeDisplayType)dpy);
            platform = "x11 (legacy)";
        }
    }
    if (egl_display == EGL_NO_DISPLAY) {
        return SDL_SetError("eglGetDisplay failed for X11");
    }
    EGLint major = 0, minor = 0;
    if (!SDLOP_EGL_eglInitialize(egl_display, &major, &minor)) {
        egl_display = EGL_NO_DISPLAY;
        return SDL_SetError("eglInitialize failed: 0x%x", SDLOP_EGL_eglGetError());
    }
    egl_initialized = true;
    SDL_LogInfo(SDL_LOG_CATEGORY_VIDEO, "SDLop EGL %d.%d on X11, platform %s (%s)", major, minor, platform,
                SDLOP_EGL_eglQueryString(egl_display, EGL_VENDOR));
    return true;
}

static bool pick_config(EGLConfig *out, EGLenum api, xcb_visualid_t visual)
{
    EGLint renderable;
    if (api == EGL_OPENGL_API) {
        renderable = EGL_OPENGL_BIT;
    } else {
        renderable = SDLOP_EGL_ESRenderableType(egl_display);
    }
    EGLint attribs[24];
    int n = 0;
    attribs[n++] = EGL_SURFACE_TYPE;    attribs[n++] = EGL_WINDOW_BIT;
    attribs[n++] = EGL_RENDERABLE_TYPE; attribs[n++] = renderable;
    attribs[n++] = EGL_RED_SIZE;        attribs[n++] = sdlop_glattrs.red_size;
    attribs[n++] = EGL_GREEN_SIZE;      attribs[n++] = sdlop_glattrs.green_size;
    attribs[n++] = EGL_BLUE_SIZE;       attribs[n++] = sdlop_glattrs.blue_size;
    attribs[n++] = EGL_ALPHA_SIZE;      attribs[n++] = sdlop_glattrs.alpha_size;
    attribs[n++] = EGL_DEPTH_SIZE;      attribs[n++] = sdlop_glattrs.depth_size;
    attribs[n++] = EGL_STENCIL_SIZE;    attribs[n++] = sdlop_glattrs.stencil_size;
    if (sdlop_glattrs.multisamplesamples > 0) {
        attribs[n++] = EGL_SAMPLE_BUFFERS; attribs[n++] = 1;
        attribs[n++] = EGL_SAMPLES;        attribs[n++] = sdlop_glattrs.multisamplesamples;
    }
    attribs[n++] = EGL_NONE;

    EGLConfig configs[64];
    EGLint num = 0;
    if (!SDLOP_EGL_eglChooseConfig(egl_display, attribs, configs, 64, &num) || num == 0) {
        return SDL_SetError("eglChooseConfig found no matching config");
    }
    /* the first config (EGL's preference order) on the window's visual: a
     * config with a different native visual can fail eglCreateWindowSurface
     * with EGL_BAD_MATCH */
    for (EGLint i = 0; i < num; i++) {
        EGLint vid = 0;
        if (SDLOP_EGL_eglGetConfigAttrib(egl_display, configs[i], EGL_NATIVE_VISUAL_ID, &vid) &&
            (xcb_visualid_t)vid == visual) {
            *out = configs[i];
            return true;
        }
    }
    *out = configs[0];
    return true;
}

static void *egl_CreateContext(xcb_visualid_t visual)
{
    if (!ensure_egl_display()) {
        return NULL;
    }
    /* GLES has no 2.1: a 2.1 (or higher) request without an ES profile means
     * desktop GL, like SDL2. Only bare 2.0 stays GLES. */
    bool want_desktop_gl =
        (sdlop_glattrs.profile_mask & SDL_GL_CONTEXT_PROFILE_CORE) != 0 ||
        ((sdlop_glattrs.profile_mask & SDL_GL_CONTEXT_PROFILE_ES) == 0 &&
         (sdlop_glattrs.major_version > 2 ||
          (sdlop_glattrs.major_version == 2 && sdlop_glattrs.minor_version > 0)));
    EGLenum api = want_desktop_gl ? EGL_OPENGL_API : EGL_OPENGL_ES_API;
    if (!SDLOP_EGL_eglBindAPI(api)) {
        SDL_SetError("eglBindAPI failed: 0x%x", SDLOP_EGL_eglGetError());
        return NULL;
    }
    EGLConfig config;
    if (!pick_config(&config, api, visual)) {
        return NULL;
    }
    EGLint ctx_attribs[64];
    int n = 0;
    if (api == EGL_OPENGL_API) {
        ctx_attribs[n++] = EGL_CONTEXT_MAJOR_VERSION_KHR; ctx_attribs[n++] = sdlop_glattrs.major_version;
        ctx_attribs[n++] = EGL_CONTEXT_MINOR_VERSION_KHR; ctx_attribs[n++] = sdlop_glattrs.minor_version;
        ctx_attribs[n++] = EGL_CONTEXT_OPENGL_PROFILE_MASK_KHR;
        ctx_attribs[n++] = (sdlop_glattrs.profile_mask & SDL_GL_CONTEXT_PROFILE_COMPATIBILITY)
                               ? EGL_CONTEXT_OPENGL_COMPATIBILITY_PROFILE_BIT_KHR
                               : EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT_KHR;
        if (sdlop_glattrs.flags & SDL_GL_CONTEXT_DEBUG_FLAG) {
            ctx_attribs[n++] = EGL_CONTEXT_OPENGL_DEBUG; ctx_attribs[n++] = EGL_TRUE;
        }
        if (sdlop_glattrs.flags & SDL_GL_CONTEXT_FORWARD_COMPATIBLE_FLAG) {
            ctx_attribs[n++] = EGL_CONTEXT_OPENGL_FORWARD_COMPATIBLE; ctx_attribs[n++] = EGL_TRUE;
        }
    } else {
        n = SDLOP_EGL_AppendESVersion(egl_display, ctx_attribs, n);
        if (n < 0) {
            return NULL;
        }
    }
    n = SDLOP_EGL_AppendUserAttribs(true, egl_display, config, ctx_attribs, n, (int)SDL_arraysize(ctx_attribs));
    if (n < 0) {
        return NULL;
    }

    EGLContext share = EGL_NO_CONTEXT;
    if (sdlop_glattrs.share_with_current_context) {
        SDL_GLContext cur = SDLOP_GL_CurrentContext();
        if (cur && ((X11GLContext *)cur)->backend == X11GL_BACKEND_EGL) {
            share = ((X11GLContext *)cur)->ctx;
        }
    }
    EGLContext ctx = SDLOP_EGL_eglCreateContext(egl_display, config, share, ctx_attribs);
    if (ctx == EGL_NO_CONTEXT) {
        SDL_SetError("eglCreateContext failed: 0x%x", SDLOP_EGL_eglGetError());
        return NULL;
    }
    X11GLContext *glctx = (X11GLContext *)calloc(1, sizeof(*glctx));
    if (!glctx) {
        SDLOP_EGL_eglDestroyContext(egl_display, ctx);
        SDL_OutOfMemory();
        return NULL;
    }
    glctx->backend = X11GL_BACKEND_EGL;
    glctx->ctx = ctx;
    glctx->api = api;
    return glctx;
}

static bool config_for_context(X11GLContext *glctx, EGLConfig *out, xcb_visualid_t visual)
{
    EGLint id = 0;
    if (SDLOP_EGL_eglQueryContext(egl_display, glctx->ctx, EGL_CONFIG_ID, &id)) {
        EGLint attribs[3] = { EGL_CONFIG_ID, id, EGL_NONE };
        EGLint num = 0;
        if (SDLOP_EGL_eglChooseConfig(egl_display, attribs, out, 1, &num) && num == 1) {
            return true;
        }
    }
    return pick_config(out, glctx->api, visual);
}

static bool egl_MakeCurrent(SDL_Window *window, X11GLContext *context)
{
    if (!ensure_egl_display()) {
        return false;
    }
    if (!context) {
        SDLOP_EGL_eglMakeCurrent(egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (window) {
            SDLOP_X11_SetGLActive(window, false);
        }
        return true;
    }
    X11GLContext *glctx = (X11GLContext *)context;
    if (!SDLOP_EGL_eglBindAPI(glctx->api)) {
        return SDL_SetError("eglBindAPI failed: 0x%x", SDLOP_EGL_eglGetError());
    }
    EGLSurface surface = EGL_NO_SURFACE;
    if (window) {
        void **slot = SDLOP_X11_GetGLSurfaceSlot(window);
        xcb_window_t xid = SDLOP_X11_GetWindowXID(window);
        if (!slot || xid == XCB_WINDOW_NONE) {
            return SDL_SetError("Invalid window for GL");
        }
        if (!*slot) {
            EGLConfig config;
            if (!config_for_context(glctx, &config, SDLOP_X11_GetWindowVisual(window))) {
                return false;
            }
            /* legacy entry point takes the XID by value on both platforms */
            EGLint surf_attribs[64];
            if (SDLOP_EGL_AppendUserAttribs(false, egl_display, config, surf_attribs, 0,
                                            (int)SDL_arraysize(surf_attribs)) < 0) {
                return false;
            }
            *slot = SDLOP_EGL_eglCreateWindowSurface(egl_display, config, (EGLNativeWindowType)xid, surf_attribs);
            if (*slot == EGL_NO_SURFACE) {
                *slot = NULL;
                return SDL_SetError("eglCreateWindowSurface failed: 0x%x", SDLOP_EGL_eglGetError());
            }
        }
        surface = (EGLSurface)*slot;
        SDLOP_X11_SetGLActive(window, true);
    }
    if (!SDLOP_EGL_eglMakeCurrent(egl_display, surface, surface, glctx->ctx)) {
        return SDL_SetError("eglMakeCurrent failed: 0x%x", SDLOP_EGL_eglGetError());
    }
    if (surface != EGL_NO_SURFACE) {
        SDLOP_EGL_eglSwapInterval(egl_display, x11_swap_interval);
    }
    return true;
}

/* SDL_EGL_GetCurrentDisplay / GetCurrentConfig / GetWindowSurface */
void *SDLOP_X11_EGL_GetDisplay(SDLop_VideoDevice *device)
{
    (void)device;
    if (current_is_glx()) {
        return NULL; /* SDL_EGL_* report "not EGL" for GLX contexts */
    }
    return egl_initialized ? (void *)egl_display : NULL;
}

void *SDLOP_X11_EGL_GetConfig(SDLop_VideoDevice *device)
{
    (void)device;
    X11GLContext *cur = (X11GLContext *)SDLOP_GL_CurrentContext();
    EGLConfig config;
    if (!egl_initialized || !cur || cur->backend != X11GL_BACKEND_EGL ||
        !config_for_context(cur, &config, SDLOP_X11_GetWindowVisual(SDL_GL_GetCurrentWindow()))) {
        return NULL;
    }
    return (void *)config;
}

void *SDLOP_X11_EGL_GetWindowSurface(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    if (current_is_glx()) {
        return NULL;
    }
    void **slot = SDLOP_X11_GetGLSurfaceSlot(window);
    return slot ? *slot : NULL;
}

static bool egl_SwapBuffers(SDL_Window *window)
{
    void **slot = SDLOP_X11_GetGLSurfaceSlot(window);
    if (!slot || !*slot) {
        return SDL_SetError("Window has no GL surface");
    }
    /* Mesa's X11 platform tracks drawable size itself: no resize hook */
    if (!SDLOP_EGL_eglSwapBuffers(egl_display, (EGLSurface)*slot)) {
        return SDL_SetError("eglSwapBuffers failed: 0x%x", SDLOP_EGL_eglGetError());
    }
    return true;
}

static void egl_DeleteContext(X11GLContext *glctx)
{
    if (!glctx) {
        return;
    }
    if (egl_initialized) {
        if (SDLOP_EGL_eglGetCurrentContext() == glctx->ctx) {
            SDLOP_EGL_eglMakeCurrent(egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        }
        SDLOP_EGL_eglDestroyContext(egl_display, glctx->ctx);
    }
    free(glctx);
}

static void egl_WindowDestroyed(SDL_Window *window)
{
    void **slot = SDLOP_X11_GetGLSurfaceSlot(window);
    if (slot && *slot) {
        if (egl_initialized) {
            /* EGL forbids destroying a current surface out from under us */
            SDLOP_EGL_eglMakeCurrent(egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
            SDLOP_EGL_eglDestroySurface(egl_display, (EGLSurface)*slot);
        }
        *slot = NULL;
    }
    SDLOP_X11_SetGLActive(window, false);
}

static SDL_FunctionPointer egl_GetProcAddress(const char *proc)
{
    if (!egl_loaded) {
        if (!SDLOP_EGL_LoadSymbols()) {
            return NULL;
        }
        egl_loaded = true;
    }
    SDL_FunctionPointer fn = SDLOP_EGL_eglGetProcAddress(proc);
    if (fn) {
        return fn;
    }
    return (SDL_FunctionPointer)dlsym(RTLD_DEFAULT, proc);
}

static bool egl_SetSwapInterval(int interval)
{
    if (interval < 0) {
        return SDL_SetError("Adaptive vsync (-1) is not supported");
    }
    x11_swap_interval = interval;
    if (egl_initialized) {
        SDLOP_EGL_eglSwapInterval(egl_display, interval);
    }
    return true;
}

/* driver shutdown: terminate EGL and drop our libEGL reference so a later
 * SDL_Init starts from scratch */
static void egl_Quit(void)
{
    if (egl_initialized) {
        SDLOP_EGL_eglMakeCurrent(egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        SDLOP_EGL_eglTerminate(egl_display);
    }
    egl_display = EGL_NO_DISPLAY;
    egl_initialized = false;
    if (egl_loaded) {
        SDLOP_EGL_UnloadSymbols();
        egl_loaded = false;
    }
}

#else /* !SDLOP_HAVE_EGL */

static void *egl_CreateContext(xcb_visualid_t visual)
{
    (void)visual;
    SDL_SetError("EGL support was not built in");
    return NULL;
}

static bool egl_MakeCurrent(SDL_Window *window, X11GLContext *glctx)
{
    (void)window;
    (void)glctx;
    return SDL_SetError("EGL support was not built in");
}

static bool egl_SwapBuffers(SDL_Window *window)
{
    (void)window;
    return SDL_SetError("EGL support was not built in");
}

static void egl_DeleteContext(X11GLContext *glctx)
{
    free(glctx);
}

static void egl_WindowDestroyed(SDL_Window *window)
{
    (void)window;
}

static SDL_FunctionPointer egl_GetProcAddress(const char *proc)
{
    (void)proc;
    return NULL;
}

static bool egl_SetSwapInterval(int interval)
{
    (void)interval;
    return SDL_SetError("EGL support was not built in");
}

static void egl_Quit(void)
{
}

#endif /* SDLOP_HAVE_EGL */

/* ------------------------------------------------------------------ */
/* Backend dispatch (driver entry points)                              */
/* ------------------------------------------------------------------ */

/* Whether a new context with the current attributes goes to GLX (may load
 * GLX). Same decision as stock's X11_GL_UseEGL, except that ES versions are
 * not capped at what GL_ARB_ES{2,3}_compatibility suggests: the driver is
 * asked, and a refused request falls back to EGL in CreateContext. */
static bool want_glx(void)
{
    if (x11_force_egl()) {
        return false;
    }
    if (sdlop_glattrs.profile_mask != SDL_GL_CONTEXT_PROFILE_ES) {
        return x11_glx_init();
    }
    if (SDL_GetHintBoolean(SDL_HINT_OPENGL_ES_DRIVER, false)) {
        return false;
    }
    if (!x11_glx_init()) {
        return false;
    }
    if (x11_glx.has_es_profile) {
        return true;
    }
    /* GLX_EXT_create_context_es2_profile alone only defines ES 2.0 */
    if (x11_glx.has_es2_profile && sdlop_glattrs.major_version == 2 && sdlop_glattrs.minor_version == 0) {
        return true;
    }
    return SDL_SetError("GLX has no OpenGL ES %d.%d profile", sdlop_glattrs.major_version, sdlop_glattrs.minor_version);
}

static bool current_is_glx(void)
{
    X11GLContext *cur = (X11GLContext *)SDLOP_GL_CurrentContext();
    return cur && cur->backend == X11GL_BACKEND_GLX;
}

xcb_visualid_t SDLOP_X11_GL_ChooseWindowVisual(bool transparent)
{
    /* the generic offload path never renders into the X drawable */
    if (SDLOP_GLOffload_GetPolicy() == SDLOP_GL_OFFLOAD_FORCE && SDLOP_GLOffload_HasHardwareGPU()) {
        return 0;
    }
    /* Probing GLX must not leave an error behind for a window that is
     * created fine (no libGL / no GLX: the default visual is used and
     * SDL_GL_CreateContext reports the problem later). */
    char saved[256];
    SDL_strlcpy(saved, SDL_GetError(), sizeof(saved));
    xcb_visualid_t visual = 0;
    GLXFBConfig_ config = NULL;
    /* EGL contexts keep the default visual: EGL's configs carry the visual
     * of the window they are created for, so pick_config honours the
     * request on it already */
    if (want_glx() && x11_glx_pick_config(0, &config, &visual, transparent)) {
        SDL_LogDebug(SDL_LOG_CATEGORY_VIDEO, "SDLop: GL window visual 0x%x (default 0x%x)", (unsigned)visual,
                     (unsigned)SDLOP_X11_GetVisual());
    } else {
        visual = 0;
    }
    if (saved[0]) {
        SDL_SetError("%s", saved);
    } else {
        SDL_ClearError();
    }
    return visual;
}

void *SDLOP_X11_GL_CreateContext(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    const xcb_visualid_t visual = window ? SDLOP_X11_GetWindowVisual(window) : SDLOP_X11_GetVisual();
    /* A forced GL offload must use the generic headless-GPU path in
     * SDL_gl.c rather than GLX/EGL rendering into the X11 drawable. */
    if (SDLOP_GLOffload_GetPolicy() == SDLOP_GL_OFFLOAD_FORCE &&
        SDLOP_GLOffload_HasHardwareGPU()) {
        SDL_SetError("GL offload forced; X11 native GL disabled");
        return NULL;
    }
    const bool es = sdlop_glattrs.profile_mask == SDL_GL_CONTEXT_PROFILE_ES;
    if (want_glx()) {
        GLXFBConfig_ probe = NULL;
        if (x11_glx_pick_config(visual, &probe, NULL, false)) {
            void *ctx = x11_glx_CreateContext(visual);
            if (ctx || !es) {
                /* desktop GL: a refused version is the answer, as in stock */
                return ctx;
            }
            /* the driver advertises ES over GLX but not this version */
            SDL_LogInfo(SDL_LOG_CATEGORY_VIDEO, "SDLop: %s, trying EGL", SDL_GetError());
            SDL_ClearError();
            return egl_CreateContext(visual);
        }
        if (x11_glx_no_match) {
            /* GLX works but nothing satisfies the requested sizes/buffers:
             * fail like stock (X11_GL_GetVisual). EGL has no stereo, accum,
             * float or sRGB attributes and would hand out a context without
             * them as if the request had been met. */
            return NULL;
        }
    }
    if (!x11_force_egl() && (!es || !SDL_GetHintBoolean(SDL_HINT_OPENGL_ES_DRIVER, false))) {
        /* GLX unusable here: say why, then try EGL */
        SDL_LogInfo(SDL_LOG_CATEGORY_VIDEO, "SDLop: GLX not used (%s), using EGL", SDL_GetError());
        SDL_ClearError();
    }
    return egl_CreateContext(visual);
}

bool SDLOP_X11_GL_MakeCurrent(SDLop_VideoDevice *device, SDL_Window *window, void *context)
{
    (void)device;
    X11GLContext *glctx = (X11GLContext *)context;
    if (!glctx) {
        /* release whatever is current */
        bool ok = true;
        if (x11_glx.usable && x11_glx.GetCurrentContext()) {
            ok = x11_glx_MakeCurrent(window, NULL);
        }
        if (egl_initialized) {
            ok = egl_MakeCurrent(window, NULL) && ok;
        }
        if (window) {
            SDLOP_X11_SetGLActive(window, false);
        }
        return ok;
    }
    if (glctx->backend == X11GL_BACKEND_GLX) {
#if SDLOP_HAVE_EGL
        if (egl_initialized && SDLOP_EGL_eglGetCurrentContext() != EGL_NO_CONTEXT) {
            SDLOP_EGL_eglMakeCurrent(egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        }
#endif
        return x11_glx_MakeCurrent(window, glctx);
    }
    if (x11_glx.usable && x11_glx.GetCurrentContext()) {
        x11_glx.MakeCurrent(x11_glx.dpy, 0, NULL);
    }
    return egl_MakeCurrent(window, glctx);
}

bool SDLOP_X11_GL_SwapBuffers(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    const bool ok = current_is_glx() ? x11_glx_SwapBuffers(window) : egl_SwapBuffers(window);
    if (ok) {
        SDLOP_X11_HandlePresent(window);
    }
    return ok;
}

void SDLOP_X11_GL_DeleteContext(SDLop_VideoDevice *device, void *context)
{
    (void)device;
    X11GLContext *glctx = (X11GLContext *)context;
    if (!glctx) {
        return;
    }
    if (glctx->backend == X11GL_BACKEND_GLX) {
        x11_glx_DeleteContext(glctx);
    } else {
        egl_DeleteContext(glctx);
    }
}

void SDLOP_X11_GL_WindowDestroyed(SDL_Window *window)
{
    /* the window is destroyed on SDLop's xcb connection right after this:
     * release it on the GLX connection first and wait for the server, or
     * Mesa may still reference the drawable */
    if (x11_glx.usable) {
        xcb_window_t xid = SDLOP_X11_GetWindowXID(window);
        if (xid != XCB_WINDOW_NONE && x11_glx.GetCurrentDrawable() == xid) {
            x11_glx.MakeCurrent(x11_glx.dpy, 0, NULL);
        }
        x11_glx.XSync(x11_glx.dpy, 0);
    }
    egl_WindowDestroyed(window);
}

SDL_FunctionPointer SDLOP_X11_GL_GetProcAddress(SDLop_VideoDevice *device, const char *proc)
{
    (void)device;
    X11GLContext *cur = (X11GLContext *)SDLOP_GL_CurrentContext();
    bool use_glx = cur ? cur->backend == X11GL_BACKEND_GLX : want_glx();
    if (use_glx) {
        SDL_FunctionPointer fn = (SDL_FunctionPointer)x11_glx.GetProcAddress((const unsigned char *)proc);
        if (fn) {
            return fn;
        }
        return (SDL_FunctionPointer)dlsym(x11_glx.lib, proc);
    }
    SDL_ClearError();
    return egl_GetProcAddress(proc);
}

bool SDLOP_X11_GL_SetSwapInterval(SDLop_VideoDevice *device, int interval)
{
    (void)device;
    if (current_is_glx()) {
        if (interval < 0 && !x11_glx.has_swap_tear) {
            return SDL_SetError("Adaptive vsync (-1) needs GLX_EXT_swap_control_tear");
        }
        /* same order and results as stock SDL3 (SDL_x11opengl.c) */
        if (x11_glx.has_swap_ext) {
            GLXDrawable_ drawable = x11_glx.GetCurrentDrawable();
            if (!drawable) {
                return SDL_SetError("No current GLX drawable");
            }
            x11_glx.SwapIntervalEXT(x11_glx.dpy, drawable, interval);
        } else if (x11_glx.has_swap_mesa) {
            if (x11_glx.SwapIntervalMESA((unsigned int)interval) != 0) {
                return SDL_SetError("glXSwapIntervalMESA failed");
            }
        } else if (x11_glx.has_swap_sgi) {
            /* 0 is invalid for SGI: stock passes it through and reports
             * the failure, so do we */
            if (x11_glx.SwapIntervalSGI(interval) != 0) {
                return SDL_SetError("glXSwapIntervalSGI failed");
            }
        } else {
            return SDL_Unsupported();
        }
        x11_swap_interval = interval;
        return true;
    }
    return egl_SetSwapInterval(interval);
}

bool SDLOP_X11_GL_GetSwapInterval(SDLop_VideoDevice *device, int *interval)
{
    (void)device;
    *interval = x11_swap_interval;
    return true;
}

/* driver shutdown: terminate EGL, release GLX, drop libEGL and the private
 * Xlib connection so a later SDL_Init starts from scratch */
void SDLOP_X11_GL_Quit(void)
{
    x11_glx_Quit();
    egl_Quit();
    if (sdlop_xlib_display && p_XCloseDisplay) {
        p_XCloseDisplay(sdlop_xlib_display);
    }
    sdlop_xlib_display = NULL;
    x11_swap_interval = 0;
}
