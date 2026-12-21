/* SDLop - web WebGL context entry points and device vtable.
   Split from sdlop_web.c at its section banners. */
#include "video/web/sdlop_web_internal.h"

#if SDLOP_WEB

/* ------------------------------------------------------------------ */
/* WebGL                                                               */
/* ------------------------------------------------------------------ */

void *web_GL_CreateContext(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    WebWindowData *d = (WebWindowData *)window->driverdata;
    if (!d) {
        SDL_SetError("No window data");
        return NULL;
    }
    const int major = sdlop_glattrs.major_version;
    const int minor = sdlop_glattrs.minor_version;
    const int profile = sdlop_glattrs.profile_mask;
    if (profile != 0 && profile != SDL_GL_CONTEXT_PROFILE_ES) {
        SDL_SetError("The web video driver only supports OpenGL ES profiles");
        return NULL;
    }
    if (major > 3 || (major == 3 && minor > 0)) {
        SDL_SetError("The web video driver supports OpenGL ES 3.0 at most");
        return NULL;
    }
    if (d->gl_context || (d->sw_context && !d->sw_context_is_app)) {
        /* One canvas holds one WebGL context. A second CreateContext on this
         * window would mint a new host id over the same canvas object - its
         * own registry and error state over shared GL state - and destroying
         * either context would loseContext() the canvas for both. Refuse.
         * The software presenter counts: presenting a surface before any app
         * context exists makes sw_ensure_gl() create one (sw_context with
         * sw_context_is_app false), and that context is already bound to the
         * same canvas. */
        SDL_SetError("This window already has a WebGL context");
        return NULL;
    }
    const bool want_es3 = major >= 3;
    /* ES 3 maps to WebGL 2. Requesting it must select WebGL 2 (and fail
     * honestly if the browser cannot provide it); the runtime never silently
     * downgrades a requested API. The software presenter uses GLES2-compatible
     * shaders and reuses the window's WebGL context when one already exists. */
    const int webgl_major = want_es3 ? 2 : 1;
    int gl = sdlop_host_gl_create(d->host, webgl_major,
                                  sdlop_glattrs.alpha_size > 0,
                                  sdlop_glattrs.depth_size > 0,
                                  sdlop_glattrs.stencil_size > 0,
                                  sdlop_glattrs.multisamplebuffers > 0);
    if (gl <= 0) {
        /* the runtime creates exactly the context it was asked for, or none */
        SDL_SetError("WebGL context creation failed");
        return NULL;
    }
    if (!sdlop_host_gl_make_current(gl)) {
        sdlop_host_gl_destroy(gl);
        SDL_SetError("WebGL make-current failed");
        return NULL;
    }
    /* Report the realized version, not the requested one: requesting ES 2.1
     * still gets WebGL 1 (ES 2.0), and requesting below ES 2.0 still gets
     * ES 2.0. Storing the request would make SDL_GL_GetAttribute() echo an
     * attribute the driver never realized. */
    if (!web_gl_context_remember((void *)(intptr_t)gl,
                                 webgl_major == 2 ? 3 : 2,
                                 0)) {
        /* cannot track the realized version: fail context creation rather
         * than letting SDL_GL_GetAttribute() fall through to the requested
         * attributes and report a version the driver never realized. */
        sdlop_host_gl_destroy(gl);
        SDL_SetError("WebGL context version tracking failed");
        return NULL;
    }
    /* the realized API, not the request: ES 1.x also gets ES 2.0 (the
     * presenter's blit-shader choice reads this) */
    d->gl_major = webgl_major == 2 ? 3 : 2;
    d->gl_context = gl;
    return (void *)(intptr_t)gl;
}

/* Drawable size: what SDL_GetWindowSizeInPixels() and SDL_GetWindowPixelDensity()
 * report, i.e. the canvas backing store. */
void web_GetWindowSizeInPixels(SDLop_VideoDevice *device, SDL_Window *window, int *w, int *h)
{
    (void)device;
    web_window_pixel_size(window, w, h);
}

/* SDL_GL_GetAttribute() for the version: report the ES version that really is
 * current, not the attributes the app last set. The app sets its request before
 * SDL_GL_CreateContext() and the attributes live on afterwards, so a refused
 * ES 3.1 request would otherwise be reported as the version in use - which is
 * exactly the kind of "silent downgrade" that has an app link ES 3 entry
 * points into a WebGL 1 context. */
bool web_GL_GetAttribute(SDLop_VideoDevice *device, SDL_GLAttr attr, int *value)
{
    (void)device;
    int major, minor;
    /* no NULL check here: the only caller, SDL_GL_GetAttribute(), rejects a
     * NULL value pointer before it ever reaches this hook */
    switch (attr) {
    case SDL_GL_CONTEXT_MAJOR_VERSION:
    case SDL_GL_CONTEXT_MINOR_VERSION:
        if (web_gl_context_version(SDLOP_GL_CurrentContext(), &major, &minor)) {
            *value = (attr == SDL_GL_CONTEXT_MAJOR_VERSION) ? major : minor;
            return true;
        }
        return false; /* no context of this driver: the default applies */
    case SDL_GL_CONTEXT_PROFILE_MASK:
        if (web_gl_context_version(SDLOP_GL_CurrentContext(), &major, &minor)) {
            /* WebGL is OpenGL ES, whatever else was asked for */
            *value = SDL_GL_CONTEXT_PROFILE_ES;
            return true;
        }
        return false;
    default:
        return false;
    }
}

bool web_GL_MakeCurrent(SDLop_VideoDevice *device, SDL_Window *window, void *context)
{
    (void)device;
    (void)window;
    if (!sdlop_host_gl_make_current((int)(intptr_t)context)) {
        return SDL_SetError("WebGL make-current failed");
    }
    return true;
}

bool web_GL_SwapBuffers(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    (void)window;
    return true; /* the browser composites at frame boundaries */
}

void web_GL_DeleteContext(SDLop_VideoDevice *device, void *context)
{
    (void)device;
    int gl = (int)(intptr_t)context;
    web_gl_context_forget(context);
    sdlop_host_gl_destroy(gl);
    /* the strings of *this* context are not valid any more - the ones another
     * live context handed out still are */
    SDLOP_WebGLStringRelease(gl);
    for (SDL_Window *w = sdlop.windows; w; w = w->next) {
        WebWindowData *d = (WebWindowData *)w->driverdata;
        if (d && d->gl_context == gl) {
            d->gl_context = 0;
            d->gl_major = 0;
            if (d->sw_context == gl && d->sw_context_is_app) {
                d->sw_context = 0;
                d->sw_context_is_app = false;
                d->sw_gl_ready = false;
                d->sw_tex = d->sw_vbo = d->sw_prog = 0;
            }
        }
    }
}

SDL_FunctionPointer web_GL_GetProcAddress(SDLop_VideoDevice *device, const char *proc)
{
    (void)device;
    if (SDLOP_WebGLProcMajor(proc) >= 3) {
        /* An ES 3 entry point exists only on a WebGL 2 context. There is no
         * "probably": with no context current, or one this driver did not
         * create, the answer is NULL. Handing out a pointer that would quietly
         * do nothing lets an app believe it linked ES 3 and run its ES 3 path
         * on a WebGL 1 context - the one failure mode that is impossible to
         * debug from the app side. */
        const int current = sdlop_host_gl_get_current();
        if (!current) {
            return NULL;
        }
        for (SDL_Window *window = sdlop.windows; window; window = window->next) {
            WebWindowData *d = (WebWindowData *)window->driverdata;
            if (d && d->gl_context == current) {
                /* the software presenter's own context is a WebGL 1 context:
                 * it answers only while an app context is not current */
                return d->gl_major >= 3 ? (SDL_FunctionPointer)SDLOP_WebGLGetProcAddress(proc)
                                        : NULL;
            }
        }
        return NULL;
    }
    return (SDL_FunctionPointer)SDLOP_WebGLGetProcAddress(proc);
}

bool web_GL_SetSwapInterval(SDLop_VideoDevice *device, int interval)
{
    (void)device;
    swap_interval = interval;
    return true;
}

bool web_GL_GetSwapInterval(SDLop_VideoDevice *device, int *interval)
{
    (void)device;
    *interval = swap_interval;
    return true;
}

SDLop_VideoDevice SDLop_web_device = {
    .name = "web",
    .GetWindowSizeInPixels = web_GetWindowSizeInPixels,
    .Init = web_Init,
    .Quit = web_Quit,
    .CreateWindow = web_CreateWindow,
    .DestroyWindow = web_DestroyWindow,
    .ShowWindow = web_ShowWindow,
    .HideWindow = web_HideWindow,
    .SetWindowTitle = web_SetWindowTitle,
    .SetWindowSize = web_SetWindowSize,
    .SetWindowPosition = web_SetWindowPosition,
    .MinimizeWindow = web_MinimizeWindow,
    .MaximizeWindow = web_MaximizeWindow,
    .RestoreWindow = web_RestoreWindow,
    .SetWindowFullscreen = web_SetWindowFullscreen,
    .RaiseWindow = web_RaiseWindow,
    .SetWindowClearColor = web_SetWindowClearColor,
    .SetWindowRelativeMouseMode = web_SetWindowRelativeMouseMode,
    .PumpEvents = web_PumpEvents,
    .GetEventFD = web_GetEventFD,
    .CreateWindowFramebuffer = web_CreateWindowFramebuffer,
    .UpdateWindowFramebuffer = web_UpdateWindowFramebuffer,
    .DestroyWindowFramebuffer = web_DestroyWindowFramebuffer,
    .GL_CreateContext = web_GL_CreateContext,
    .GL_MakeCurrent = web_GL_MakeCurrent,
    .GL_GetAttribute = web_GL_GetAttribute,
    .GL_SwapBuffers = web_GL_SwapBuffers,
    .GL_DeleteContext = web_GL_DeleteContext,
    .GL_GetProcAddress = web_GL_GetProcAddress,
    .GL_SetSwapInterval = web_GL_SetSwapInterval,
    .GL_GetSwapInterval = web_GL_GetSwapInterval,
    .Vulkan_CreateSurface = NULL, /* no Vulkan on the web */
    .Vulkan_GetInstanceExtensions = NULL,
};

#endif /* SDLOP_WEB */
