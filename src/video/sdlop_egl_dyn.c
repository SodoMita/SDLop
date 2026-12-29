/*
  SDLop - libEGL dlopen loader (SDL3-style dynamic loading).

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/

#include "internal/sdlop_internal.h"
#include "sdlop_egl_dyn.h"

#if SDLOP_HAVE_EGL

#include <dlfcn.h>
#include <stdlib.h>

#define SDLOP_EGL_SYM(rc, fn, params) SDLOP_DYNEGL_##fn SDLOP_EGL_##fn = NULL;
#include "sdlop_egl_sym.h"
#undef SDLOP_EGL_SYM

static void *egl_lib = NULL;
static int egl_load_refcount = 0;

bool SDLOP_EGL_LoadSymbols(void)
{
    if (egl_lib) {
        egl_load_refcount++;
        return true;
    }

    const char *libname = SDL_GetHint("SDLOP_LIB_EGL");
    if (!libname || !libname[0]) {
#if defined(__OHOS__)
        /* The OHOS NDK ships an unversioned libEGL.so; there is no libEGL.so.1
         * in its sysroot, so the desktop default would fail every GL request
         * with "Could not load libEGL.so.1". Same reasoning as the SDK's
         * libGLESv3.so (not libGLESv2.so) for the ES entry points. */
        libname = "libEGL.so";
#else
        libname = "libEGL.so.1";
#endif
    }
    /* RTLD_NODELETE: unloading libEGL at shutdown tears Mesa's loader state
     * down before its own atexit/descriptor data is finished with, which shows
     * up as a leak of Mesa's internal per-device block (2696 bytes on Mesa
     * 25.0.7) reported through an unsymbolizable frame -- the library is gone
     * by the time LeakSanitizer walks the stack. Keeping the pages mapped
     * costs a few hundred KB at exit and makes shutdown well-defined; upstream
     * SDL3 likewise never unloads the EGL library. */
    egl_lib = dlopen(libname, RTLD_NOW | RTLD_LOCAL | RTLD_NODELETE);
    if (!egl_lib) {
        const char *err = dlerror();
        return SDL_SetError("Could not load %s: %s", libname, err ? err : "unknown error");
    }

    bool ok = true;
#define SDLOP_EGL_SYM(rc, fn, params)                                  \
    SDLOP_EGL_##fn = (SDLOP_DYNEGL_##fn)(uintptr_t)dlsym(egl_lib, #fn); \
    if (!SDLOP_EGL_##fn) {                                             \
        if (ok) {                                                      \
            SDL_SetError("Could not load symbol %s from %s", #fn, libname); \
        }                                                              \
        ok = false;                                                    \
    }
#include "sdlop_egl_sym.h"
#undef SDLOP_EGL_SYM

    if (!ok) {
        /* leave no pointers into the closed library */
#define SDLOP_EGL_SYM(rc, fn, params) SDLOP_EGL_##fn = NULL;
#include "sdlop_egl_sym.h"
#undef SDLOP_EGL_SYM
        dlclose(egl_lib);
        egl_lib = NULL;
        return false; /* error already set: first missing symbol */
    }
    egl_load_refcount = 1;
    return true;
}

void SDLOP_EGL_UnloadSymbols(void)
{
    if (!egl_lib || --egl_load_refcount > 0) {
        return;
    }
    egl_load_refcount = 0;
#define SDLOP_EGL_SYM(rc, fn, params) SDLOP_EGL_##fn = NULL;
#include "sdlop_egl_sym.h"
#undef SDLOP_EGL_SYM
    /* Drop the entry points but keep the library mapped: it was opened with
     * RTLD_NODELETE, so Mesa's loader state stays coherent until exit. */
    dlclose(egl_lib);
    egl_lib = NULL;
}

/* ------------------------------------------------------------------ */
/* SDL_EGL_SetAttributeCallbacks support (shared by the EGL drivers)   */
/* ------------------------------------------------------------------ */

EGLDisplay SDLOP_EGL_PlatformDisplay(EGLenum platform, void *native, const EGLint *sdl_attribs)
{
    SDL_EGLAttribArrayCallback platform_cb = NULL;
    void *userdata = NULL;
    SDLOP_GetEGLAttributeCallbacks(&platform_cb, NULL, NULL, &userdata);

    PFNEGLGETPLATFORMDISPLAYEXTPROC get_ext =
        (PFNEGLGETPLATFORMDISPLAYEXTPROC)SDLOP_EGL_eglGetProcAddress("eglGetPlatformDisplayEXT");
    if (!platform_cb) {
        return get_ext ? get_ext(platform, native, sdl_attribs) : EGL_NO_DISPLAY;
    }

    SDL_EGLAttrib *user = platform_cb(userdata);
    if (!user) {
        SDL_SetError("EGL platform attribute callback returned NULL pointer");
        return EGL_NO_DISPLAY;
    }
    /* SDL's own attributes (e.g. the X screen) first, then the app's */
    EGLAttrib merged[64];
    int n = 0;
    for (const EGLint *a = sdl_attribs; a && *a != EGL_NONE && n + 3 < 64; a += 2) {
        merged[n++] = a[0];
        merged[n++] = a[1];
    }
    for (const SDL_EGLAttrib *a = user; *a != EGL_NONE; a += 2) {
        if (n + 3 >= 64) {
            SDL_free(user);
            SDL_SetError("EGL platform attribute callback returned too many attributes");
            return EGL_NO_DISPLAY;
        }
        merged[n++] = (EGLAttrib)a[0];
        merged[n++] = (EGLAttrib)a[1];
    }
    merged[n] = EGL_NONE;
    SDL_free(user);

    /* EGL 1.5 core takes EGLAttrib lists; the EXT entry point EGLint ones */
    typedef EGLDisplay (*PFN_getplatformdisplay)(EGLenum, void *, const EGLAttrib *);
    PFN_getplatformdisplay get_core = (PFN_getplatformdisplay)SDLOP_EGL_eglGetProcAddress("eglGetPlatformDisplay");
    if (get_core) {
        return get_core(platform, native, merged);
    }
    if (get_ext) {
        EGLint narrow[64];
        for (int i = 0; i <= n; ++i) {
            narrow[i] = (EGLint)merged[i];
        }
        return get_ext(platform, native, narrow);
    }
    return EGL_NO_DISPLAY;
}

int SDLOP_EGL_AppendUserAttribs(bool context, EGLDisplay display, EGLConfig config, EGLint *attribs, int n,
                                int max)
{
    SDL_EGLIntArrayCallback surface_cb = NULL, context_cb = NULL;
    void *userdata = NULL;
    SDLOP_GetEGLAttributeCallbacks(NULL, &surface_cb, &context_cb, &userdata);
    SDL_EGLIntArrayCallback cb = context ? context_cb : surface_cb;
    if (cb) {
        SDL_EGLint *user = cb(userdata, (SDL_EGLDisplay)display, (SDL_EGLConfig)config);
        if (!user) {
            SDL_SetError("EGL %s attribute callback returned NULL pointer", context ? "context" : "surface");
            return -1;
        }
        for (const SDL_EGLint *a = user; *a != EGL_NONE; a += 2) {
            if (n + 3 >= max) {
                SDL_free(user);
                SDL_SetError("EGL %s attribute callback returned too many attributes",
                             context ? "context" : "surface");
                return -1;
            }
            attribs[n++] = a[0];
            attribs[n++] = a[1];
        }
        SDL_free(user);
    }
    attribs[n] = EGL_NONE;
    return n;
}

#ifndef EGL_OPENGL_ES3_BIT
#define EGL_OPENGL_ES3_BIT 0x0040
#endif
#ifndef EGL_CONTEXT_MAJOR_VERSION_KHR
#define EGL_CONTEXT_MAJOR_VERSION_KHR 0x3098
#endif
#ifndef EGL_CONTEXT_MINOR_VERSION_KHR
#define EGL_CONTEXT_MINOR_VERSION_KHR 0x30FB
#endif

static bool display_has_extension(EGLDisplay display, const char *ext)
{
    const char *list = SDLOP_EGL_eglQueryString(display, EGL_EXTENSIONS);
    const size_t len = SDL_strlen(ext);
    for (const char *p = list; p && (p = SDL_strstr(p, ext)) != NULL; p += len) {
        if ((p == list || p[-1] == ' ') && (p[len] == ' ' || p[len] == '\0')) {
            return true;
        }
    }
    return false;
}

EGLint SDLOP_EGL_ESRenderableType(EGLDisplay display)
{
    if (sdlop_glattrs.major_version >= 3 && display_has_extension(display, "EGL_KHR_create_context")) {
        return EGL_OPENGL_ES3_BIT;
    }
    if (sdlop_glattrs.major_version >= 2) {
        return EGL_OPENGL_ES2_BIT;
    }
    return EGL_OPENGL_ES_BIT;
}

int SDLOP_EGL_AppendESVersion(EGLDisplay display, EGLint *attribs, int n)
{
    if (sdlop_glattrs.minor_version == 0) {
        /* EGL 1.3 core: only the major version can be given */
        attribs[n++] = EGL_CONTEXT_CLIENT_VERSION;
        attribs[n++] = sdlop_glattrs.major_version > 1 ? sdlop_glattrs.major_version : 1;
    } else if (display_has_extension(display, "EGL_KHR_create_context")) {
        attribs[n++] = EGL_CONTEXT_MAJOR_VERSION_KHR; attribs[n++] = sdlop_glattrs.major_version;
        attribs[n++] = EGL_CONTEXT_MINOR_VERSION_KHR; attribs[n++] = sdlop_glattrs.minor_version;
    } else {
        SDL_SetError("Could not create EGL context (context attributes are not supported)");
        return -1;
    }
    return n;
}

#else /* !SDLOP_HAVE_EGL */

bool SDLOP_EGL_LoadSymbols(void)
{
    return SDL_SetError("EGL support was not built in");
}

void SDLOP_EGL_UnloadSymbols(void)
{
}

#endif /* SDLOP_HAVE_EGL */
