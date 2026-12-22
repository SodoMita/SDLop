/* SDLop - X11 GLX backend, split from sdlop_x11_gl.c (SDL3 layout). Zlib license, see LICENSE. */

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

*/

#include "sdlop_x11_gl_internal.h"
#include "../sdlop_egl_dyn.h"
#include "../sdlop_gl_offload.h"


/* ------------------------------------------------------------------ */
/* GLX                                                                 */
/* ------------------------------------------------------------------ */

/* Only the handful of GLX/Xlib entry points SDLop needs, declared here so
 * the build needs no GL headers (everything is dlopen-ed). */

#define GLX_BUFFER_SIZE_                     2
#define GLX_DOUBLEBUFFER_                    5
#define GLX_STEREO_                          6
#define GLX_RED_SIZE_                        8
#define GLX_GREEN_SIZE_                      9
#define GLX_BLUE_SIZE_                       10
#define GLX_ALPHA_SIZE_                      11
#define GLX_DEPTH_SIZE_                      12
#define GLX_STENCIL_SIZE_                    13
#define GLX_ACCUM_RED_SIZE_                  14
#define GLX_ACCUM_GREEN_SIZE_                15
#define GLX_ACCUM_BLUE_SIZE_                 16
#define GLX_ACCUM_ALPHA_SIZE_                17
#define GLX_X_VISUAL_TYPE_                   0x22
#define GLX_TRUE_COLOR_                      0x8002
#define GLX_DRAWABLE_TYPE_                   0x8010
#define GLX_RENDER_TYPE_                     0x8011
#define GLX_X_RENDERABLE_                    0x8012
#define GLX_VISUAL_ID_                       0x800B
#define GLX_WINDOW_BIT_                      0x0001
#define GLX_RGBA_BIT_                        0x0001
#define GLX_RGBA_FLOAT_BIT_ARB_              0x0004
#define GLX_RGBA_TYPE_                       0x8014
#define GLX_SAMPLE_BUFFERS_                  100000
#define GLX_SAMPLES_                         100001
#define GLX_FRAMEBUFFER_SRGB_CAPABLE_ARB_    0x20B2
#define GLX_CONTEXT_MAJOR_VERSION_ARB_       0x2091
#define GLX_CONTEXT_MINOR_VERSION_ARB_       0x2092
#define GLX_CONTEXT_FLAGS_ARB_               0x2094
#define GLX_CONTEXT_PROFILE_MASK_ARB_        0x9126
#define GLX_CONTEXT_CORE_PROFILE_BIT_ARB_    0x0001
#define GLX_CONTEXT_COMPATIBILITY_PROFILE_BIT_ARB_ 0x0002
#define GLX_CONTEXT_ES_PROFILE_BIT_EXT_      0x0004 /* == SDL_GL_CONTEXT_PROFILE_ES */
#define GLX_CONTEXT_RELEASE_BEHAVIOR_ARB_    0x2097
#define GLX_CONTEXT_RELEASE_BEHAVIOR_NONE_ARB_ 0
#define GLX_CONTEXT_RELEASE_BEHAVIOR_FLUSH_ARB_ 0x2098
#define GLX_CONTEXT_RESET_NOTIFICATION_STRATEGY_ARB_ 0x8256
#define GLX_NO_RESET_NOTIFICATION_ARB_       0x8261
#define GLX_LOSE_CONTEXT_ON_RESET_ARB_       0x8252
#define GLX_CONTEXT_OPENGL_NO_ERROR_ARB_     0x31B3

X11GLXState x11_glx;

static int x11_glx_error_code;

static int x11_glx_trap_handler(XDisplay_ *dpy, XErrorEvent_ *ev)
{
    (void)dpy;
    if (!x11_glx_error_code) {
        x11_glx_error_code = ev->error_code ? ev->error_code : -1;
    }
    return 0;
}

/* Xlib's default error handler exit()s the process: GLX requests that can
 * legitimately fail (context version not supported, ...) run trapped. */
static XErrorHandler_ x11_glx_trap_begin(void)
{
    x11_glx.XSync(x11_glx.dpy, 0);
    x11_glx_error_code = 0;
    return x11_glx.XSetErrorHandler(x11_glx_trap_handler);
}

static int x11_glx_trap_end(XErrorHandler_ old)
{
    x11_glx.XSync(x11_glx.dpy, 0);
    x11_glx.XSetErrorHandler(old);
    return x11_glx_error_code;
}

 bool x11_force_egl(void)
{
    return SDL_GetHintBoolean(SDL_HINT_VIDEO_FORCE_EGL, false);
}

static void *x11_glx_sym(const char *name)
{
    void *p = dlsym(x11_glx.lib, name);
    if (!p && x11_glx.GetProcAddress) {
        p = (void *)x11_glx.GetProcAddress((const unsigned char *)name);
    }
    return p;
}

/* Load libGL, open the private display, query GLX. The outcome is cached:
 * a system without GLX keeps using EGL without retrying every context. */
 bool x11_glx_init(void)
{
    if (x11_glx.usable) {
        return true;
    }
    if (x11_glx.tried) {
        return SDL_SetError("GLX is not available");
    }
    x11_glx.tried = true;

    if (!x11_glx.lib) {
        const char *name = SDL_GetHint(SDL_HINT_OPENGL_LIBRARY);
        if (name && *name) {
            x11_glx.lib = dlopen(name, RTLD_NOW | RTLD_GLOBAL);
        } else {
            x11_glx.lib = dlopen("libGL.so.1", RTLD_NOW | RTLD_GLOBAL);
            if (!x11_glx.lib) {
                x11_glx.lib = dlopen("libGLX.so.0", RTLD_NOW | RTLD_GLOBAL);
            }
        }
        if (!x11_glx.lib) {
            return SDL_SetError("Couldn't load libGL for GLX: %s", dlerror());
        }
    }
#define GLX_LOAD(field, name)                                         \
    do {                                                              \
        *(void **)&x11_glx.field = dlsym(x11_glx.lib, name);                  \
        if (!x11_glx.field) {                                             \
            return SDL_SetError("libGL lacks %s", name);              \
        }                                                             \
    } while (0)
    GLX_LOAD(QueryExtension, "glXQueryExtension");
    GLX_LOAD(QueryVersion, "glXQueryVersion");
    GLX_LOAD(QueryExtensionsString, "glXQueryExtensionsString");
    GLX_LOAD(ChooseFBConfig, "glXChooseFBConfig");
    GLX_LOAD(GetFBConfigAttrib, "glXGetFBConfigAttrib");
    GLX_LOAD(CreateNewContext, "glXCreateNewContext");
    GLX_LOAD(DestroyContext, "glXDestroyContext");
    GLX_LOAD(MakeCurrent, "glXMakeCurrent");
    GLX_LOAD(SwapBuffers, "glXSwapBuffers");
    GLX_LOAD(GetCurrentContext, "glXGetCurrentContext");
    GLX_LOAD(GetCurrentDrawable, "glXGetCurrentDrawable");
    *(void **)&x11_glx.GetProcAddress = dlsym(x11_glx.lib, "glXGetProcAddressARB");
    if (!x11_glx.GetProcAddress) {
        GLX_LOAD(GetProcAddress, "glXGetProcAddress");
    }
#undef GLX_LOAD

    XDisplay_ *dpy = x11_open_private_xlib_display();
    if (!dpy) {
        return false;
    }
    *(void **)&x11_glx.XSetErrorHandler = dlsym(sdlop_xlib_handle, "XSetErrorHandler");
    *(void **)&x11_glx.XSync = dlsym(sdlop_xlib_handle, "XSync");
    *(void **)&x11_glx.XFree = dlsym(sdlop_xlib_handle, "XFree");
    if (!x11_glx.XSetErrorHandler || !x11_glx.XSync || !x11_glx.XFree) {
        return SDL_SetError("libX11 lacks XSetErrorHandler/XSync/XFree");
    }
    int ev = 0, err = 0, major = 0, minor = 0;
    if (!x11_glx.QueryExtension(dpy, &err, &ev) || !x11_glx.QueryVersion(dpy, &major, &minor)) {
        return SDL_SetError("X server has no GLX extension");
    }
    if (major < 1 || (major == 1 && minor < 3)) {
        return SDL_SetError("GLX %d.%d is too old (1.3 needed)", major, minor);
    }
    x11_glx.dpy = dpy;
    x11_glx.screen = SDLOP_X11_GetScreenNumber();
    const char *ext = x11_glx.QueryExtensionsString(dpy, x11_glx.screen);
    if (x11_has_extension(ext, "GLX_ARB_create_context")) {
        *(void **)&x11_glx.CreateContextAttribsARB = x11_glx_sym("glXCreateContextAttribsARB");
        x11_glx.has_create_context = x11_glx.CreateContextAttribsARB != NULL;
        x11_glx.has_create_context_profile = x11_has_extension(ext, "GLX_ARB_create_context_profile");
    }
    if (x11_has_extension(ext, "GLX_EXT_swap_control")) {
        *(void **)&x11_glx.SwapIntervalEXT = x11_glx_sym("glXSwapIntervalEXT");
        x11_glx.has_swap_ext = x11_glx.SwapIntervalEXT != NULL;
        x11_glx.has_swap_tear = x11_glx.has_swap_ext && x11_has_extension(ext, "GLX_EXT_swap_control_tear");
    }
    if (x11_has_extension(ext, "GLX_MESA_swap_control")) {
        *(void **)&x11_glx.SwapIntervalMESA = x11_glx_sym("glXSwapIntervalMESA");
        x11_glx.has_swap_mesa = x11_glx.SwapIntervalMESA != NULL;
    }
    if (x11_has_extension(ext, "GLX_SGI_swap_control")) {
        *(void **)&x11_glx.SwapIntervalSGI = x11_glx_sym("glXSwapIntervalSGI");
        x11_glx.has_swap_sgi = x11_glx.SwapIntervalSGI != NULL;
    }
    x11_glx.has_srgb = x11_has_extension(ext, "GLX_ARB_framebuffer_sRGB") || x11_has_extension(ext, "GLX_EXT_framebuffer_sRGB");
    x11_glx.has_float = x11_has_extension(ext, "GLX_ARB_fbconfig_float");
    if (x11_glx.has_create_context) {
        /* the ES bit and the other attributes are only meaningful through
         * glXCreateContextAttribsARB (the ES bit also needs the profile mask) */
        x11_glx.has_es_profile = x11_glx.has_create_context_profile && x11_has_extension(ext, "GLX_EXT_create_context_es_profile");
        x11_glx.has_es2_profile = x11_glx.has_create_context_profile && x11_has_extension(ext, "GLX_EXT_create_context_es2_profile");
        x11_glx.has_robustness = x11_has_extension(ext, "GLX_ARB_create_context_robustness");
        x11_glx.has_no_error = x11_has_extension(ext, "GLX_ARB_create_context_no_error");
        x11_glx.has_flush_control = x11_has_extension(ext, "GLX_ARB_context_flush_control");
    }
    x11_glx.usable = true;
    SDL_LogInfo(SDL_LOG_CATEGORY_VIDEO, "SDLop GLX %d.%d on X11 (create_context=%d es=%s swap=%s)", major, minor,
                x11_glx.has_create_context,
                x11_glx.has_es_profile ? "all" : x11_glx.has_es2_profile ? "2.0" : "none",
                x11_glx.has_swap_ext ? "EXT" : x11_glx.has_swap_mesa ? "MESA" : x11_glx.has_swap_sgi ? "SGI" : "none");
    return true;
}

/* GLXFBConfig for the current SDL_GL_* attributes.
 *
 * glXChooseFBConfig treats the sizes as minimums and returns the matches in
 * the driver's preference order; stock SDL3 (X11_GL_GetVisual) and GLFW take
 * the driver's best match, and Mesa puts configs without alpha / depth /
 * stencil first when none is asked for, so a request for RGB888 with depth 0
 * gets exactly that. The first config whose visual is usable as a window
 * visual is picked here.
 *
 * `visual` != 0 restricts the choice to configs of that X visual: a GL
 * context must match its window's visual (glXMakeCurrent fails with
 * BadMatch otherwise), and the window was created with the visual of the
 * config chosen for the same attributes (SDLOP_X11_GL_ChooseWindowVisual),
 * so this normally lands on the same config. Windows created without
 * SDL_WINDOW_OPENGL keep the root visual and get the best config on it.
 * When the attributes changed after the window was created and no config of
 * its visual satisfies them, the best config on any compatible visual is
 * used, which is what stock does (it takes the first config regardless of
 * the window's visual); Mesa accepts a context config of the window's depth
 * on that drawable. */
 bool x11_glx_no_match; /* the last x11_glx_pick_config: no config fits the attributes */

 bool x11_glx_pick_config(xcb_visualid_t visual, GLXFBConfig_ *out, xcb_visualid_t *out_visual, bool prefer_argb)
{
    x11_glx_no_match = false;
    int attribs[64];
    int n = 0;
    attribs[n++] = GLX_X_RENDERABLE_;  attribs[n++] = 1;
    attribs[n++] = GLX_DRAWABLE_TYPE_; attribs[n++] = GLX_WINDOW_BIT_;
    attribs[n++] = GLX_RENDER_TYPE_;
    attribs[n++] = (sdlop_glattrs.floatbuffers && x11_glx.has_float) ? GLX_RGBA_FLOAT_BIT_ARB_ : GLX_RGBA_BIT_;
    attribs[n++] = GLX_RED_SIZE_;      attribs[n++] = sdlop_glattrs.red_size;
    attribs[n++] = GLX_GREEN_SIZE_;    attribs[n++] = sdlop_glattrs.green_size;
    attribs[n++] = GLX_BLUE_SIZE_;     attribs[n++] = sdlop_glattrs.blue_size;
    if (sdlop_glattrs.alpha_size) {
        attribs[n++] = GLX_ALPHA_SIZE_; attribs[n++] = sdlop_glattrs.alpha_size;
    }
    if (sdlop_glattrs.buffer_size) {
        attribs[n++] = GLX_BUFFER_SIZE_; attribs[n++] = sdlop_glattrs.buffer_size;
    }
    attribs[n++] = GLX_DOUBLEBUFFER_;  attribs[n++] = sdlop_glattrs.doublebuffer ? 1 : 0;
    attribs[n++] = GLX_DEPTH_SIZE_;    attribs[n++] = sdlop_glattrs.depth_size;
    if (sdlop_glattrs.stencil_size) {
        attribs[n++] = GLX_STENCIL_SIZE_; attribs[n++] = sdlop_glattrs.stencil_size;
    }
    if (sdlop_glattrs.accum_red) {
        attribs[n++] = GLX_ACCUM_RED_SIZE_; attribs[n++] = sdlop_glattrs.accum_red;
    }
    if (sdlop_glattrs.accum_green) {
        attribs[n++] = GLX_ACCUM_GREEN_SIZE_; attribs[n++] = sdlop_glattrs.accum_green;
    }
    if (sdlop_glattrs.accum_blue) {
        attribs[n++] = GLX_ACCUM_BLUE_SIZE_; attribs[n++] = sdlop_glattrs.accum_blue;
    }
    if (sdlop_glattrs.accum_alpha) {
        attribs[n++] = GLX_ACCUM_ALPHA_SIZE_; attribs[n++] = sdlop_glattrs.accum_alpha;
    }
    if (sdlop_glattrs.stereo) {
        attribs[n++] = GLX_STEREO_; attribs[n++] = 1;
    }
    if (sdlop_glattrs.multisamplebuffers || sdlop_glattrs.multisamplesamples) {
        attribs[n++] = GLX_SAMPLE_BUFFERS_; attribs[n++] = sdlop_glattrs.multisamplebuffers ? sdlop_glattrs.multisamplebuffers : 1;
        attribs[n++] = GLX_SAMPLES_;        attribs[n++] = sdlop_glattrs.multisamplesamples;
    }
    if (sdlop_glattrs.framebuffer_srgb_capable && x11_glx.has_srgb) {
        attribs[n++] = GLX_FRAMEBUFFER_SRGB_CAPABLE_ARB_; attribs[n++] = 1;
    }
    attribs[n++] = 0; /* None */

    int num = 0;
    GLXFBConfig_ *configs = x11_glx.ChooseFBConfig(x11_glx.dpy, x11_glx.screen, attribs, &num);
    if (!configs || num <= 0) {
        if (configs) {
            x11_glx.XFree(configs);
        }
        x11_glx_no_match = true;
        return SDL_SetError("Couldn't find matching GLX visual: no framebuffer config satisfies the SDL_GL_* "
                            "attributes");
    }
    int exact = -1, compatible = -1;
    xcb_visualid_t compatible_vid = 0;
    /* SDL_WINDOW_TRANSPARENT: the first config on an ARGB visual, as stock's
     * X11_GL_GetVisual(transparent) */
    for (int i = 0; prefer_argb && !visual && i < num; i++) {
        int vid = 0;
        if (x11_glx.GetFBConfigAttrib(x11_glx.dpy, configs[i], GLX_VISUAL_ID_, &vid) == 0 &&
            SDLOP_X11_IsARGBVisual((xcb_visualid_t)vid)) {
            *out = configs[i];
            if (out_visual) {
                *out_visual = (xcb_visualid_t)vid;
            }
            x11_glx.XFree(configs);
            return true;
        }
    }
    for (int i = 0; i < num && exact < 0; i++) {
        int vid = 0;
        if (x11_glx.GetFBConfigAttrib(x11_glx.dpy, configs[i], GLX_VISUAL_ID_, &vid) != 0 || vid == 0) {
            continue;
        }
        if (visual && (xcb_visualid_t)vid == visual) {
            exact = i;
        } else if (compatible < 0 && (SDLOP_X11_IsARGBVisual(visual) ? SDLOP_X11_IsARGBVisual((xcb_visualid_t)vid)
                                                                     : SDLOP_X11_IsCompatibleVisual((xcb_visualid_t)vid))) {
            compatible = i;
            compatible_vid = (xcb_visualid_t)vid;
            if (!visual) {
                break;
            }
        }
    }
    const int pick = exact >= 0 ? exact : compatible;
    if (pick >= 0) {
        *out = configs[pick];
        if (out_visual) {
            *out_visual = exact >= 0 ? visual : compatible_vid;
        }
        if (visual && exact < 0) {
            SDL_LogDebug(SDL_LOG_CATEGORY_VIDEO,
                         "SDLop: no GLX config of window visual 0x%x fits the GL attributes, using visual 0x%x's",
                         (unsigned)visual, (unsigned)compatible_vid);
        }
    }
    x11_glx.XFree(configs);
    if (pick < 0) {
        return SDL_SetError("No GLX config has a usable window visual");
    }
    return true;
}

 void *x11_glx_CreateContext(xcb_visualid_t visual)
{
    const bool es = sdlop_glattrs.profile_mask == SDL_GL_CONTEXT_PROFILE_ES;
    GLXFBConfig_ config = NULL;
    if (!x11_glx_pick_config(visual, &config, NULL, false)) {
        return NULL;
    }
    GLXContext_ share = NULL;
    if (sdlop_glattrs.share_with_current_context) {
        X11GLContext *cur = (X11GLContext *)SDLOP_GL_CurrentContext();
        if (cur && cur->backend == X11GL_BACKEND_GLX) {
            share = cur->glx_ctx;
        }
    }

    GLXContext_ ctx = NULL;
    XErrorHandler_ old = x11_glx_trap_begin();
    /* same rule as stock SDL: plain 1.x/2.x requests without profile or
     * flags get a legacy context, everything else goes through
     * GLX_ARB_create_context */
    const bool legacy = sdlop_glattrs.major_version < 3 && sdlop_glattrs.profile_mask == 0 &&
                        sdlop_glattrs.flags == 0 && !sdlop_glattrs.no_error &&
                        sdlop_glattrs.reset_notification == SDL_GL_CONTEXT_RESET_NO_NOTIFICATION &&
                        sdlop_glattrs.release_behavior == SDL_GL_CONTEXT_RELEASE_BEHAVIOR_FLUSH;
    if (legacy || !x11_glx.has_create_context) {
        ctx = x11_glx.CreateNewContext(x11_glx.dpy, config, GLX_RGBA_TYPE_, share, 1);
    } else {
        int attribs[24];
        int n = 0;
        attribs[n++] = GLX_CONTEXT_MAJOR_VERSION_ARB_; attribs[n++] = sdlop_glattrs.major_version;
        attribs[n++] = GLX_CONTEXT_MINOR_VERSION_ARB_; attribs[n++] = sdlop_glattrs.minor_version;
        if (es) {
            attribs[n++] = GLX_CONTEXT_PROFILE_MASK_ARB_;
            attribs[n++] = GLX_CONTEXT_ES_PROFILE_BIT_EXT_;
        } else if (sdlop_glattrs.profile_mask && x11_glx.has_create_context_profile) {
            attribs[n++] = GLX_CONTEXT_PROFILE_MASK_ARB_;
            attribs[n++] = (sdlop_glattrs.profile_mask & SDL_GL_CONTEXT_PROFILE_COMPATIBILITY)
                               ? GLX_CONTEXT_COMPATIBILITY_PROFILE_BIT_ARB_
                               : GLX_CONTEXT_CORE_PROFILE_BIT_ARB_;
        }
        /* SDL_GL_CONTEXT_*_FLAG values equal the GLX_CONTEXT_*_BIT_ARB bits;
         * ROBUST_ACCESS is only defined with the robustness extension and
         * forward-compatible only for desktop GL 3.0+ */
        int flags = sdlop_glattrs.flags;
        if (!x11_glx.has_robustness) {
            flags &= ~SDL_GL_CONTEXT_ROBUST_ACCESS_FLAG;
        }
        if (es) {
            flags &= ~SDL_GL_CONTEXT_FORWARD_COMPATIBLE_FLAG;
        }
        if (flags) {
            attribs[n++] = GLX_CONTEXT_FLAGS_ARB_; attribs[n++] = flags;
        }
        /* the rest only when the extension exists and the value is not the
         * default, like stock */
        if (x11_glx.has_flush_control && sdlop_glattrs.release_behavior == SDL_GL_CONTEXT_RELEASE_BEHAVIOR_NONE) {
            attribs[n++] = GLX_CONTEXT_RELEASE_BEHAVIOR_ARB_;
            attribs[n++] = GLX_CONTEXT_RELEASE_BEHAVIOR_NONE_ARB_;
        }
        if (x11_glx.has_robustness && sdlop_glattrs.reset_notification == SDL_GL_CONTEXT_RESET_LOSE_CONTEXT) {
            attribs[n++] = GLX_CONTEXT_RESET_NOTIFICATION_STRATEGY_ARB_;
            attribs[n++] = GLX_LOSE_CONTEXT_ON_RESET_ARB_;
        }
        if (x11_glx.has_no_error && sdlop_glattrs.no_error) {
            attribs[n++] = GLX_CONTEXT_OPENGL_NO_ERROR_ARB_; attribs[n++] = 1;
        }
        attribs[n++] = 0;
        ctx = x11_glx.CreateContextAttribsARB(x11_glx.dpy, config, share, 1, attribs);
    }
    const int xerr = x11_glx_trap_end(old);
    if (!ctx || xerr) {
        if (ctx) {
            x11_glx.DestroyContext(x11_glx.dpy, ctx);
        }
        SDL_SetError("Couldn't create GLX context for OpenGL%s %d.%d%s (X error %d)", es ? " ES" : "",
                     sdlop_glattrs.major_version, sdlop_glattrs.minor_version,
                     (sdlop_glattrs.profile_mask & SDL_GL_CONTEXT_PROFILE_CORE) ? " core" : "", xerr);
        return NULL;
    }
    X11GLContext *glctx = (X11GLContext *)calloc(1, sizeof(*glctx));
    if (!glctx) {
        x11_glx.DestroyContext(x11_glx.dpy, ctx);
        SDL_OutOfMemory();
        return NULL;
    }
    glctx->backend = X11GL_BACKEND_GLX;
    glctx->glx_ctx = ctx;
    return glctx;
}

static void x11_glx_apply_swap_interval(GLXDrawable_ drawable)
{
    if (x11_glx.has_swap_ext && drawable) {
        x11_glx.SwapIntervalEXT(x11_glx.dpy, drawable, x11_swap_interval);
    } else if (x11_glx.has_swap_mesa) {
        x11_glx.SwapIntervalMESA((unsigned int)(x11_swap_interval < 0 ? 1 : x11_swap_interval));
    } else if (x11_glx.has_swap_sgi && x11_swap_interval > 0) {
        x11_glx.SwapIntervalSGI(x11_swap_interval);
    }
}

 bool x11_glx_MakeCurrent(SDL_Window *window, X11GLContext *glctx)
{
    if (!x11_glx.usable) {
        return glctx ? SDL_SetError("GLX is not initialized") : true;
    }
    GLXDrawable_ drawable = 0;
    if (glctx && window) {
        drawable = SDLOP_X11_GetWindowXID(window);
        if (!drawable) {
            return SDL_SetError("Invalid window for GL");
        }
    }
    XErrorHandler_ old = x11_glx_trap_begin();
    const int ok = x11_glx.MakeCurrent(x11_glx.dpy, drawable, glctx ? (GLXContext_)glctx->glx_ctx : NULL);
    const int xerr = x11_glx_trap_end(old);
    if (!ok || xerr) {
        return SDL_SetError("glXMakeCurrent failed (X error %d)", xerr);
    }
    if (window) {
        SDLOP_X11_SetGLActive(window, glctx != NULL);
    }
    if (glctx && drawable) {
        x11_glx_apply_swap_interval(drawable);
    }
    return true;
}

 void x11_glx_DeleteContext(X11GLContext *glctx)
{
    if (x11_glx.usable && glctx->glx_ctx) {
        if (x11_glx.GetCurrentContext() == glctx->glx_ctx) {
            x11_glx.MakeCurrent(x11_glx.dpy, 0, NULL);
        }
        x11_glx.DestroyContext(x11_glx.dpy, (GLXContext_)glctx->glx_ctx);
        x11_glx.XSync(x11_glx.dpy, 0);
    }
    free(glctx);
}

 bool x11_glx_SwapBuffers(SDL_Window *window)
{
    xcb_window_t xid = SDLOP_X11_GetWindowXID(window);
    if (!x11_glx.usable || xid == XCB_WINDOW_NONE) {
        return SDL_SetError("Window has no GL context");
    }
    x11_glx.SwapBuffers(x11_glx.dpy, xid);
    return true;
}

 void x11_glx_Quit(void)
{
    if (x11_glx.usable && x11_glx.GetCurrentContext()) {
        x11_glx.MakeCurrent(x11_glx.dpy, 0, NULL);
    }
    void *lib = x11_glx.lib;
    memset(&x11_glx, 0, sizeof(x11_glx));
    x11_glx.lib = lib; /* see the struct: libGL stays loaded */
}

