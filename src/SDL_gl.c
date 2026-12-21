/*
  SDLop - OpenGL context API (dispatches to the video driver, with a
  platform-agnostic headless GPU offload fallback in SDL_gl.c).

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/

#include "internal/sdlop_internal.h"

#ifndef SDLOP_WEB
#include "video/sdlop_gl_offload.h"
#endif

static bool glattrs_initialized;

/* current context tracking */
SDL_GLContext current_context;
SDL_Window *current_window;
#include "internal/sdlop_gl_internal.h"

/*
  SDLop - OpenGL context API (dispatches to the video driver, with a
  platform-agnostic headless GPU offload fallback in SDL_gl.c).

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/

#include "internal/sdlop_internal.h"

#ifndef SDLOP_WEB
#include "video/sdlop_gl_offload.h"
#endif

SDLOP_GLAttributes sdlop_glattrs;
static bool glattrs_initialized;

/* current context tracking */
SDL_GLContext current_context;
SDL_Window *current_window;

void init_glattrs(void)
{
    if (glattrs_initialized) {
        return;
    }
    /* SDL3 defaults */
    sdlop_glattrs.red_size = 8;
    sdlop_glattrs.green_size = 8;
    sdlop_glattrs.blue_size = 8;
    sdlop_glattrs.alpha_size = 0;
    sdlop_glattrs.buffer_size = 0;
    sdlop_glattrs.doublebuffer = 1;
    sdlop_glattrs.depth_size = 16; /* SDL3 default */
    sdlop_glattrs.stencil_size = 0;
    sdlop_glattrs.stereo = 0;
    sdlop_glattrs.multisamplebuffers = 0;
    sdlop_glattrs.multisamplesamples = 0;
    sdlop_glattrs.major_version = 2;
    sdlop_glattrs.minor_version = 0;
    sdlop_glattrs.flags = 0;
    sdlop_glattrs.profile_mask = 0;
    sdlop_glattrs.share_with_current_context = 0;
    sdlop_glattrs.framebuffer_srgb_capable = 0;
    sdlop_glattrs.floatbuffers = 0;
    sdlop_glattrs.release_behavior = SDL_GL_CONTEXT_RELEASE_BEHAVIOR_FLUSH;
    sdlop_glattrs.reset_notification = SDL_GL_CONTEXT_RESET_NO_NOTIFICATION;
    sdlop_glattrs.no_error = 0;
    sdlop_glattrs.accelerated_visual = -1;
    glattrs_initialized = true;
}

/* SDL_EGL_SetAttributeCallbacks (read by the EGL drivers) */
static SDL_EGLAttribArrayCallback egl_platform_cb;
static SDL_EGLIntArrayCallback egl_surface_cb;
static SDL_EGLIntArrayCallback egl_context_cb;
static void *egl_cb_userdata;

void SDLOP_GetEGLAttributeCallbacks(SDL_EGLAttribArrayCallback *platform, SDL_EGLIntArrayCallback *surface,
                                    SDL_EGLIntArrayCallback *context, void **userdata)
{
    if (platform) {
        *platform = egl_platform_cb;
    }
    if (surface) {
        *surface = egl_surface_cb;
    }
    if (context) {
        *context = egl_context_cb;
    }
    if (userdata) {
        *userdata = egl_cb_userdata;
    }
}

void SDL_EGL_SetAttributeCallbacks(SDL_EGLAttribArrayCallback platformAttribCallback,
                                   SDL_EGLIntArrayCallback surfaceAttribCallback,
                                   SDL_EGLIntArrayCallback contextAttribCallback, void *userdata)
{
    if (!sdlop.video) {
        return; /* stock: ignored before SDL_Init(VIDEO) */
    }
    egl_platform_cb = platformAttribCallback;
    egl_surface_cb = surfaceAttribCallback;
    egl_context_cb = contextAttribCallback;
    egl_cb_userdata = userdata;
}

void SDL_GL_ResetAttributes(void)
{
    /* stock also forgets the EGL attribute callbacks here */
    egl_platform_cb = NULL;
    egl_surface_cb = NULL;
    egl_context_cb = NULL;
    egl_cb_userdata = NULL;
    glattrs_initialized = false;
    init_glattrs();
}

SDL_EGLDisplay SDL_EGL_GetCurrentDisplay(void)
{
    if (!sdlop.video) {
        SDL_SetError("Video subsystem has not been initialized");
        return NULL;
    }
    void *dpy = sdlop.video->EGL_GetDisplay ? sdlop.video->EGL_GetDisplay(sdlop.video) : NULL;
    if (!dpy) {
        SDL_SetError("There is no current EGL display");
    }
    return (SDL_EGLDisplay)dpy;
}

SDL_EGLConfig SDL_EGL_GetCurrentConfig(void)
{
    if (!sdlop.video) {
        SDL_SetError("Video subsystem has not been initialized");
        return NULL;
    }
    if (!sdlop.video->EGL_GetDisplay || !sdlop.video->EGL_GetDisplay(sdlop.video)) {
        SDL_SetError("There is no current EGL display");
        return NULL;
    }
    return (SDL_EGLConfig)(sdlop.video->EGL_GetConfig ? sdlop.video->EGL_GetConfig(sdlop.video) : NULL);
}

SDL_EGLSurface SDL_EGL_GetWindowSurface(SDL_Window *window)
{
    if (!sdlop.video) {
        SDL_SetError("Video subsystem has not been initialized");
        return NULL;
    }
    if (!sdlop.video->EGL_GetDisplay || !sdlop.video->EGL_GetDisplay(sdlop.video)) {
        SDL_SetError("There is no current EGL display");
        return NULL;
    }
    if (!SDLOP_WindowValid(window)) {
        SDL_SetError("Invalid window");
        return NULL;
    }
    return (SDL_EGLSurface)(sdlop.video->EGL_GetWindowSurface ? sdlop.video->EGL_GetWindowSurface(sdlop.video, window)
                                                              : NULL);
}

SDL_FunctionPointer SDL_EGL_GetProcAddress(const char *proc)
{
    if (!sdlop.video) {
        SDL_SetError("Video subsystem has not been initialized");
        return NULL;
    }
    if (!sdlop.video->EGL_GetDisplay || !sdlop.video->EGL_GetDisplay(sdlop.video) ||
        !sdlop.video->GL_GetProcAddress) {
        SDL_SetError("No EGL library has been loaded");
        return NULL;
    }
    if (!proc) {
        SDL_SetError("Parameter '%s' is invalid", "proc");
        return NULL;
    }
    /* the EGL drivers resolve through eglGetProcAddress, then the
     * process symbol table (where libEGL's own entry points live) */
    return sdlop.video->GL_GetProcAddress(sdlop.video, proc);
}

/* SDL_GL_ExtensionSupported: ported from SDL 3.4.20 */
#define SDLOP_GL_EXTENSIONS 0x1F03
#define SDLOP_GL_VERSION 0x1F02
#define SDLOP_GL_NUM_EXTENSIONS 0x821D

bool SDL_GL_ExtensionSupported(const char *extension)
{
    typedef const unsigned char *(*PFN_glGetString)(unsigned int);
    typedef const unsigned char *(*PFN_glGetStringi)(unsigned int, unsigned int);
    typedef void (*PFN_glGetIntegerv)(unsigned int, int *);

    if (!extension || *extension == '\0' || SDL_strchr(extension, ' ')) {
        return false; /* extension names have no spaces */
    }
    /* a hint/environment variable named after the extension can veto it */
    const char *override = SDL_GetHint(extension);
    if (override && *override == '0') {
        return false;
    }
    if (!current_context) {
        return false; /* glGetString needs a current context */
    }
    PFN_glGetString get_string = (PFN_glGetString)SDL_GL_GetProcAddress("glGetString");
    if (!get_string) {
        return false;
    }
    const char *version = (const char *)get_string(SDLOP_GL_VERSION);
    /* GLES and the WebGL bridge identify the API as "OpenGL ES 3.x ...";
     * skip the prefix before parsing so GLES 3 uses indexed extension strings
     * instead of the removed glGetString(GL_EXTENSIONS) query. */
    const char *version_number = version;
    if (version && SDL_strncmp(version, "OpenGL ES ", 10) == 0) {
        version_number = version + 10;
    }
    if (version_number && SDL_atoi(version_number) >= 3) {
        PFN_glGetStringi get_stringi = (PFN_glGetStringi)SDL_GL_GetProcAddress("glGetStringi");
        PFN_glGetIntegerv get_integerv = (PFN_glGetIntegerv)SDL_GL_GetProcAddress("glGetIntegerv");
        if (!get_stringi || !get_integerv) {
            return false;
        }
        int num = 0;
        get_integerv(SDLOP_GL_NUM_EXTENSIONS, &num);
        for (int i = 0; i < num; i++) {
            const char *e = (const char *)get_stringi(SDLOP_GL_EXTENSIONS, (unsigned int)i);
            if (e && SDL_strcmp(e, extension) == 0) {
                return true;
            }
        }
        return false;
    }
    const char *extensions = (const char *)get_string(SDLOP_GL_EXTENSIONS);
    if (!extensions) {
        return false;
    }
    const size_t len = SDL_strlen(extension);
    for (const char *start = extensions;;) {
        const char *where = SDL_strstr(start, extension);
        if (!where) {
            break;
        }
        const char *terminator = where + len;
        if ((where == extensions || where[-1] == ' ') && (*terminator == ' ' || *terminator == '\0')) {
            return true;
        }
        start = terminator;
    }
    return false;
}

bool SDL_GL_SetAttribute(SDL_GLAttr attr, int value)
{
    init_glattrs();
    switch (attr) {
    case SDL_GL_RED_SIZE: sdlop_glattrs.red_size = value; break;
    case SDL_GL_GREEN_SIZE: sdlop_glattrs.green_size = value; break;
    case SDL_GL_BLUE_SIZE: sdlop_glattrs.blue_size = value; break;
    case SDL_GL_ALPHA_SIZE: sdlop_glattrs.alpha_size = value; break;
    case SDL_GL_BUFFER_SIZE: sdlop_glattrs.buffer_size = value; break;
    case SDL_GL_DOUBLEBUFFER: sdlop_glattrs.doublebuffer = value; break;
    case SDL_GL_DEPTH_SIZE: sdlop_glattrs.depth_size = value; break;
    case SDL_GL_STENCIL_SIZE: sdlop_glattrs.stencil_size = value; break;
    case SDL_GL_ACCUM_RED_SIZE: sdlop_glattrs.accum_red = value; break;
    case SDL_GL_ACCUM_GREEN_SIZE: sdlop_glattrs.accum_green = value; break;
    case SDL_GL_ACCUM_BLUE_SIZE: sdlop_glattrs.accum_blue = value; break;
    case SDL_GL_ACCUM_ALPHA_SIZE: sdlop_glattrs.accum_alpha = value; break;
    case SDL_GL_STEREO: sdlop_glattrs.stereo = value; break;
    case SDL_GL_MULTISAMPLEBUFFERS: sdlop_glattrs.multisamplebuffers = value; break;
    case SDL_GL_MULTISAMPLESAMPLES: sdlop_glattrs.multisamplesamples = value; break;
    case SDL_GL_CONTEXT_MAJOR_VERSION: sdlop_glattrs.major_version = value; break;
    case SDL_GL_CONTEXT_MINOR_VERSION: sdlop_glattrs.minor_version = value; break;
    case SDL_GL_CONTEXT_FLAGS: sdlop_glattrs.flags = value; break;
    case SDL_GL_CONTEXT_PROFILE_MASK: sdlop_glattrs.profile_mask = value; break;
    case SDL_GL_SHARE_WITH_CURRENT_CONTEXT: sdlop_glattrs.share_with_current_context = value; break;
    case SDL_GL_FRAMEBUFFER_SRGB_CAPABLE: sdlop_glattrs.framebuffer_srgb_capable = value; break;
    case SDL_GL_FLOATBUFFERS: sdlop_glattrs.floatbuffers = value; break;
    /* used by GLX (stock passes them only when the GLX extension exists) */
    case SDL_GL_CONTEXT_RELEASE_BEHAVIOR: sdlop_glattrs.release_behavior = value; break;
    case SDL_GL_CONTEXT_RESET_NOTIFICATION: sdlop_glattrs.reset_notification = value; break;
    case SDL_GL_CONTEXT_NO_ERROR: sdlop_glattrs.no_error = value; break;
    case SDL_GL_ACCELERATED_VISUAL: sdlop_glattrs.accelerated_visual = value; break;
    case SDL_GL_RETAINED_BACKING:
    case SDL_GL_EGL_PLATFORM:
        break; /* accepted, not acted upon */
    default:
        return SDL_SetError("Unknown OpenGL attribute: %d", (int)attr);
    }
    return true;
}


bool SDL_GL_GetAttribute(SDL_GLAttr attr, int *value)
{
    init_glattrs();
    if (!value) {
        return SDL_SetError("NULL value pointer");
    }
    /* A driver that knows what its live context really is answers for the
     * version/profile it created: the attributes the app requested are not the
     * same thing, because they stay behind after a context is destroyed or
     * replaced. Every other driver leaves this to the requested attributes. */
    if (sdlop.video && sdlop.video->GL_GetAttribute &&
        sdlop.video->GL_GetAttribute(sdlop.video, attr, value)) {
        return true;
    }
    /* framebuffer properties come from the current context, as in stock */
    if (query_realised_attribute(attr, value)) {
        return true;
    }
    switch (attr) {
    case SDL_GL_RED_SIZE: *value = sdlop_glattrs.red_size; break;
    case SDL_GL_GREEN_SIZE: *value = sdlop_glattrs.green_size; break;
    case SDL_GL_BLUE_SIZE: *value = sdlop_glattrs.blue_size; break;
    case SDL_GL_ALPHA_SIZE: *value = sdlop_glattrs.alpha_size; break;
    case SDL_GL_BUFFER_SIZE: *value = sdlop_glattrs.buffer_size; break;
    case SDL_GL_DOUBLEBUFFER: *value = sdlop_glattrs.doublebuffer; break;
    case SDL_GL_DEPTH_SIZE: *value = sdlop_glattrs.depth_size; break;
    case SDL_GL_STENCIL_SIZE: *value = sdlop_glattrs.stencil_size; break;
    case SDL_GL_ACCUM_RED_SIZE: *value = sdlop_glattrs.accum_red; break;
    case SDL_GL_ACCUM_GREEN_SIZE: *value = sdlop_glattrs.accum_green; break;
    case SDL_GL_ACCUM_BLUE_SIZE: *value = sdlop_glattrs.accum_blue; break;
    case SDL_GL_ACCUM_ALPHA_SIZE: *value = sdlop_glattrs.accum_alpha; break;
    case SDL_GL_STEREO: *value = sdlop_glattrs.stereo; break;
    case SDL_GL_MULTISAMPLEBUFFERS: *value = sdlop_glattrs.multisamplebuffers; break;
    case SDL_GL_MULTISAMPLESAMPLES: *value = sdlop_glattrs.multisamplesamples; break;
    case SDL_GL_CONTEXT_MAJOR_VERSION: *value = sdlop_glattrs.major_version; break;
    case SDL_GL_CONTEXT_MINOR_VERSION: *value = sdlop_glattrs.minor_version; break;
    case SDL_GL_CONTEXT_FLAGS: *value = sdlop_glattrs.flags; break;
    case SDL_GL_CONTEXT_PROFILE_MASK: *value = sdlop_glattrs.profile_mask; break;
    case SDL_GL_FRAMEBUFFER_SRGB_CAPABLE: *value = sdlop_glattrs.framebuffer_srgb_capable; break;
    case SDL_GL_FLOATBUFFERS: *value = sdlop_glattrs.floatbuffers; break;
    case SDL_GL_CONTEXT_RELEASE_BEHAVIOR: *value = sdlop_glattrs.release_behavior; break;
    case SDL_GL_CONTEXT_RESET_NOTIFICATION: *value = sdlop_glattrs.reset_notification; break;
    case SDL_GL_CONTEXT_NO_ERROR: *value = sdlop_glattrs.no_error; break;
    case SDL_GL_ACCELERATED_VISUAL: *value = sdlop_glattrs.accelerated_visual >= 0 ? sdlop_glattrs.accelerated_visual : 0; break;
    default:
        return SDL_SetError("Unknown OpenGL attribute: %d", (int)attr);
    }
    return true;
}

bool SDL_GL_LoadLibrary(const char *path)
{
    (void)path;
    /* EGL/GLES are loaded by the active video driver or offload layer on first use. */
    return true;
}

void SDL_GL_UnloadLibrary(void)
{
}
