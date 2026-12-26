/*
  SDLop - Headless GPU OpenGL offload for software-rendered outputs.

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/

#ifdef SDLop_VIDEO_KMSDRM
#include "kmsdrm/sdlop_kmsdrm_dyn.h"
#include <gbm.h>
#endif

#include <ctype.h>
#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <unistd.h>

#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__)
#include <emmintrin.h>
#if defined(__GNUC__) || defined(__clang__)
#include <tmmintrin.h>
#include <dirent.h>
#endif
#endif

#include "sdlop_gl_offload_internal.h"

#if SDLOP_HAVE_EGL
SDLOP_GLOffloadState sdlop_gl_offload = { .render_fd = -1 };
#endif

/* ------------------------------------------------------------------ */
/* Policy + string helpers                                             */
/* ------------------------------------------------------------------ */

SDLOP_GLOffloadPolicy SDLOP_GLOffload_GetPolicy(void)
{
    /* SDL_SetHint or the environment; the GL option before the global one */
    static const char *const names[] = { SDLOP_HINT_GL_OFFLOAD, SDLOP_HINT_OFFLOAD, NULL };
    const char *v = SDLOP_HintFirst(names);
    if (!v || !*v || strcasecmp(v, "auto") == 0) {
        return SDLOP_GL_OFFLOAD_AUTO;
    }
    if (strcmp(v, "0") == 0 || strcasecmp(v, "off") == 0 ||
        strcasecmp(v, "false") == 0 || strcasecmp(v, "no") == 0) {
        return SDLOP_GL_OFFLOAD_NEVER;
    }
    if (strcmp(v, "1") == 0 || strcasecmp(v, "on") == 0 ||
        strcasecmp(v, "true") == 0 || strcasecmp(v, "yes") == 0 ||
        strcasecmp(v, "force") == 0) {
        return SDLOP_GL_OFFLOAD_FORCE;
    }
    return SDLOP_GL_OFFLOAD_AUTO;
}

static bool strcasestr_ascii(const char *haystack, const char *needle)
{
    if (!haystack || !needle || !*needle) {
        return false;
    }
    size_t nlen = strlen(needle);
    for (const char *p = haystack; *p; p++) {
        size_t i = 0;
        while (i < nlen && p[i] &&
               tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) {
            i++;
        }
        if (i == nlen) {
            return true;
        }
    }
    return false;
}

bool SDLOP_GLOffload_IsSoftwareRenderer(const char *renderer)
{
    if (!renderer || !*renderer) {
        return false;
    }
    if (strcasestr_ascii(renderer, "llvmpipe") ||
        strcasestr_ascii(renderer, "softpipe") ||
        strcasestr_ascii(renderer, "swrast") ||
        strcasestr_ascii(renderer, "software rasterizer") ||
        strcasestr_ascii(renderer, "openswr") ||
        strcasestr_ascii(renderer, "lavapipe")) {
        return true;
    }
    /* Match "SWR" as a whole token (e.g. "SWR ..." or "Mesa SWR") without
     * false-positives on arbitrary hardware names. */
    for (const char *p = renderer; *p; p++) {
        if ((p == renderer || (!isalnum((unsigned char)p[-1]) && p[-1] != '_')) &&
            tolower((unsigned char)p[0]) == 's' &&
            tolower((unsigned char)p[1]) == 'w' &&
            tolower((unsigned char)p[2]) == 'r' &&
            !isalnum((unsigned char)p[3]) && p[3] != '_') {
            return true;
        }
    }
    return false;
}

#if SDLOP_HAVE_EGL

SDL_FunctionPointer SDLOP_lookup_gl_proc(const char *proc)
{
    if (!proc) {
        return NULL;
    }
    if (SDLOP_EGL_eglGetProcAddress) {
        SDL_FunctionPointer fn = SDLOP_EGL_eglGetProcAddress(proc);
        if (fn) {
            return fn;
        }
    }
    void *sym = dlsym(RTLD_DEFAULT, proc);
    if (sym) {
        return (SDL_FunctionPointer)(uintptr_t)sym;
    }
    if (!sdlop_gl_offload.gl_fallback_tried) {
        sdlop_gl_offload.gl_fallback_tried = true;
        static const char *const candidates[] = {
#ifdef __OHOS__
            /* The OHOS NDK's ES library is libGLESv3.so; it ships no
             * libGLESv2.so at all (upstream SDL3's HarmonyOS build notes the
             * same thing), so this has to be tried first here. */
            "libGLESv3.so",
#endif
            "libGLESv2.so.2",
            "libGLESv2.so",
            "libGL.so.1",
            "libGL.so",
        };
        for (size_t i = 0; i < sizeof(candidates) / sizeof(candidates[0]); i++) {
            sdlop_gl_offload.gl_fallback_lib = dlopen(candidates[i], RTLD_LAZY | RTLD_LOCAL);
            if (sdlop_gl_offload.gl_fallback_lib) {
                break;
            }
        }
    }
    if (sdlop_gl_offload.gl_fallback_lib) {
        sym = dlsym(sdlop_gl_offload.gl_fallback_lib, proc);
        if (sym) {
            return (SDL_FunctionPointer)(uintptr_t)sym;
        }
    }
    return NULL;
}

SDL_FunctionPointer SDLOP_GLOffload_GetProcAddress(const char *proc)
{
    return SDLOP_lookup_gl_proc(proc);
}

const char *SDLOP_GLOffload_QueryCurrentRenderer(void)
{
    SDLOP_PFN_glGetString p_glGetString =
        (SDLOP_PFN_glGetString)SDLOP_lookup_gl_proc("glGetString");
    if (!p_glGetString) {
        return NULL;
    }
    return (const char *)p_glGetString(GL_RENDERER_);
}

/* ------------------------------------------------------------------ */
/* EGL config picking                                                  */
/* ------------------------------------------------------------------ */

bool SDLOP_pick_offload_config(EGLDisplay dpy,
                                uint32_t api,
                                bool is_pbuffer,
                                uint32_t visual_id,
                                int r, int g, int b, int a,
                                int depth, int stencil, int samples,
                                EGLConfig *out)
{
    EGLint renderable;
    if (api == EGL_OPENGL_API) {
        renderable = EGL_OPENGL_BIT;
    } else {
        renderable = SDLOP_EGL_ESRenderableType(dpy);
    }

    EGLint attribs[28];
    int n = 0;
    attribs[n++] = EGL_SURFACE_TYPE;    attribs[n++] = is_pbuffer ? EGL_PBUFFER_BIT : EGL_WINDOW_BIT;
    attribs[n++] = EGL_RENDERABLE_TYPE; attribs[n++] = renderable;
    attribs[n++] = EGL_COLOR_BUFFER_TYPE; attribs[n++] = EGL_RGB_BUFFER;
    attribs[n++] = EGL_RED_SIZE;        attribs[n++] = r;
    attribs[n++] = EGL_GREEN_SIZE;      attribs[n++] = g;
    attribs[n++] = EGL_BLUE_SIZE;       attribs[n++] = b;
    attribs[n++] = EGL_ALPHA_SIZE;      attribs[n++] = a;
    attribs[n++] = EGL_DEPTH_SIZE;      attribs[n++] = depth;
    attribs[n++] = EGL_STENCIL_SIZE;    attribs[n++] = stencil;
    if (samples > 0) {
        attribs[n++] = EGL_SAMPLE_BUFFERS; attribs[n++] = 1;
        attribs[n++] = EGL_SAMPLES;        attribs[n++] = samples;
    }
    attribs[n++] = EGL_NONE;

    EGLConfig configs[128];
    EGLint num = 0;
    if (!SDLOP_EGL_eglChooseConfig(dpy, attribs, configs, 128, &num) || num == 0) {
        return false;
    }

    int best = -1;
    int32_t best_diff = INT32_MAX;
    for (int i = 0; i < num; i++) {
        if (!is_pbuffer && visual_id != 0) {
            EGLint vis = 0;
            if (!SDLOP_EGL_eglGetConfigAttrib(dpy, configs[i], EGL_NATIVE_VISUAL_ID, &vis) ||
                (uint32_t)vis != visual_id) {
                continue;
            }
        }
        static const EGLint sattrs[] = {
            EGL_RED_SIZE, EGL_GREEN_SIZE, EGL_BLUE_SIZE, EGL_ALPHA_SIZE,
            EGL_DEPTH_SIZE, EGL_STENCIL_SIZE
        };
        const int svals[] = { r, g, b, a, depth, stencil };
        int32_t diff = 0;
        bool ok = true;
        for (size_t j = 0; j < sizeof(sattrs) / sizeof(sattrs[0]); j++) {
            EGLint val = 0;
            if (!SDLOP_EGL_eglGetConfigAttrib(dpy, configs[i], sattrs[j], &val)) {
                ok = false;
                break;
            }
            diff += (val >= svals[j]) ? (val - svals[j]) : (svals[j] - val);
        }
        if (!ok) {
            continue;
        }
        if (best == -1 || diff < best_diff) {
            best = i;
            best_diff = diff;
        }
    }
    if (best < 0) {
        return false;
    }
    *out = configs[best];
    return true;
}

static EGLConfig config_for_offload_context(SDLOP_GLOffloadContext *ctx)
{
    EGLConfig cfg = NULL;
    EGLint id = 0;
    if (SDLOP_EGL_eglQueryContext(sdlop_gl_offload.dpy, ctx->egl_ctx, EGL_CONFIG_ID, &id)) {
        EGLint attribs[3] = { EGL_CONFIG_ID, id, EGL_NONE };
        EGLConfig cfgs[1];
        EGLint num = 0;
        if (SDLOP_EGL_eglChooseConfig(sdlop_gl_offload.dpy, attribs, cfgs, 1, &num) && num == 1) {
            return cfgs[0];
        }
    }
    uint32_t vis = sdlop_gl_offload.is_pbuffer ? 0 : sdlop_gl_offload.gbm_visual_id;
    if (SDLOP_pick_offload_config(sdlop_gl_offload.dpy, ctx->api, sdlop_gl_offload.is_pbuffer, vis,
                            sdlop_glattrs.red_size, sdlop_glattrs.green_size,
                            sdlop_glattrs.blue_size, sdlop_glattrs.alpha_size,
                            sdlop_glattrs.depth_size, sdlop_glattrs.stencil_size,
                            sdlop_glattrs.multisamplesamples, &cfg)) {
        return cfg;
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Context and surface lifecycle                                       */
/* ------------------------------------------------------------------ */

#endif /* SDLOP_HAVE_EGL */

int SDLOP_GLOffload_BuildContextAttribs(uint32_t egl_api,
                                        int major_version,
                                        int minor_version,
                                        int profile_mask,
                                        int flags,
                                        int *attribs,
                                        int max_attribs)
{
    if (!attribs || max_attribs < 10) {
        return -1;
    }
    int n = 0;
    if (egl_api == EGL_OPENGL_API) {
        int ctx_flags = 0;
        attribs[n++] = EGL_CONTEXT_MAJOR_VERSION_KHR; attribs[n++] = major_version;
        attribs[n++] = EGL_CONTEXT_MINOR_VERSION_KHR; attribs[n++] = minor_version;
        attribs[n++] = EGL_CONTEXT_OPENGL_PROFILE_MASK_KHR;
        attribs[n++] = (profile_mask & SDL_GL_CONTEXT_PROFILE_COMPATIBILITY)
            ? EGL_CONTEXT_OPENGL_COMPATIBILITY_PROFILE_BIT_KHR
            : EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT_KHR;
        if (flags & SDL_GL_CONTEXT_DEBUG_FLAG) {
            ctx_flags |= EGL_CONTEXT_OPENGL_DEBUG_BIT_KHR;
        }
        if (flags & SDL_GL_CONTEXT_FORWARD_COMPATIBLE_FLAG) {
            ctx_flags |= EGL_CONTEXT_OPENGL_FORWARD_COMPATIBLE_BIT_KHR;
        }
        if (ctx_flags != 0) {
            attribs[n++] = EGL_CONTEXT_FLAGS_KHR;
            attribs[n++] = ctx_flags;
        }
    } else {
        /* as stock SDL_egl.c: X.0 through the EGL 1.3 client version, X.Y
         * through EGL_KHR_create_context (which the debug flag below needs
         * anyway); the old "3 or 2" mapping turned ES 1.1 into ES 3.x and
         * let impossible versions succeed */
        if (minor_version == 0) {
            attribs[n++] = EGL_CONTEXT_CLIENT_VERSION;
            attribs[n++] = major_version > 1 ? major_version : 1;
        } else {
            attribs[n++] = EGL_CONTEXT_MAJOR_VERSION_KHR; attribs[n++] = major_version;
            attribs[n++] = EGL_CONTEXT_MINOR_VERSION_KHR; attribs[n++] = minor_version;
        }
        if (flags & SDL_GL_CONTEXT_DEBUG_FLAG) {
            attribs[n++] = EGL_CONTEXT_FLAGS_KHR;
            attribs[n++] = EGL_CONTEXT_OPENGL_DEBUG_BIT_KHR;
        }
    }
    return n;
}

#if SDLOP_HAVE_EGL

SDLOP_GLOffloadContext *SDLOP_GLOffload_CreateContext(uint32_t egl_api,
                                                      SDLOP_GLOffloadContext *share_ctx)
{
    if (!SDLOP_GLOffload_HasHardwareGPU()) {
        SDL_SetError("No hardware GPU available for headless GL offload");
        return NULL;
    }
    if (!SDLOP_EGL_eglBindAPI(egl_api)) {
        SDL_SetError("Offload eglBindAPI failed: 0x%x", SDLOP_EGL_eglGetError());
        return NULL;
    }

    EGLConfig config = NULL;
    uint32_t vis = sdlop_gl_offload.is_pbuffer ? 0 : sdlop_gl_offload.gbm_visual_id;
    if (!SDLOP_pick_offload_config(sdlop_gl_offload.dpy, egl_api, sdlop_gl_offload.is_pbuffer, vis,
                            sdlop_glattrs.red_size, sdlop_glattrs.green_size,
                            sdlop_glattrs.blue_size, sdlop_glattrs.alpha_size,
                            sdlop_glattrs.depth_size, sdlop_glattrs.stencil_size,
                            sdlop_glattrs.multisamplesamples, &config)) {
        SDL_SetError("Offload eglChooseConfig found no matching config");
        return NULL;
    }

    int base_attribs[16];
    int n = SDLOP_GLOffload_BuildContextAttribs(egl_api,
                                                sdlop_glattrs.major_version,
                                                sdlop_glattrs.minor_version,
                                                sdlop_glattrs.profile_mask,
                                                sdlop_glattrs.flags,
                                                base_attribs,
                                                (int)(sizeof(base_attribs) / sizeof(base_attribs[0])));
    if (n < 0) {
        return NULL;
    }

    EGLint ctx_attribs[64];
    for (int i = 0; i < n; i++) {
        ctx_attribs[i] = (EGLint)base_attribs[i];
    }
    n = SDLOP_EGL_AppendUserAttribs(true, sdlop_gl_offload.dpy, config, ctx_attribs, n,
                                    (int)(sizeof(ctx_attribs) / sizeof(ctx_attribs[0])));
    if (n < 0) {
        return NULL;
    }

    EGLContext share = share_ctx ? share_ctx->egl_ctx : EGL_NO_CONTEXT;
    EGLContext egl_ctx = SDLOP_EGL_eglCreateContext(sdlop_gl_offload.dpy, config, share, ctx_attribs);
    if (egl_ctx == EGL_NO_CONTEXT) {
        SDL_SetError("Offload eglCreateContext failed: 0x%x", SDLOP_EGL_eglGetError());
        return NULL;
    }

    SDLOP_GLOffloadContext *ctx = (SDLOP_GLOffloadContext *)calloc(1, sizeof(*ctx));
    if (!ctx) {
        SDLOP_EGL_eglDestroyContext(sdlop_gl_offload.dpy, egl_ctx);
        SDL_OutOfMemory();
        return NULL;
    }
    ctx->egl_ctx = egl_ctx;
    ctx->api = egl_api;

    /* Update reported channel/buffer sizes from the chosen GPU config. */
    EGLint val = 0;
    if (SDLOP_EGL_eglGetConfigAttrib(sdlop_gl_offload.dpy, config, EGL_RED_SIZE, &val)) {
        sdlop_glattrs.red_size = val;
    }
    if (SDLOP_EGL_eglGetConfigAttrib(sdlop_gl_offload.dpy, config, EGL_GREEN_SIZE, &val)) {
        sdlop_glattrs.green_size = val;
    }
    if (SDLOP_EGL_eglGetConfigAttrib(sdlop_gl_offload.dpy, config, EGL_BLUE_SIZE, &val)) {
        sdlop_glattrs.blue_size = val;
    }
    if (SDLOP_EGL_eglGetConfigAttrib(sdlop_gl_offload.dpy, config, EGL_ALPHA_SIZE, &val)) {
        sdlop_glattrs.alpha_size = val;
    }
    if (SDLOP_EGL_eglGetConfigAttrib(sdlop_gl_offload.dpy, config, EGL_DEPTH_SIZE, &val)) {
        sdlop_glattrs.depth_size = val;
    }
    if (SDLOP_EGL_eglGetConfigAttrib(sdlop_gl_offload.dpy, config, EGL_STENCIL_SIZE, &val)) {
        sdlop_glattrs.stencil_size = val;
    }
    sdlop_glattrs.accelerated_visual = 1;
    return ctx;
}

SDLOP_GLOffloadContext *SDLOP_GLOffload_CreateContextAuto(SDLOP_GLOffloadContext *share_ctx)
{
    if (sdlop_glattrs.profile_mask & SDL_GL_CONTEXT_PROFILE_ES) {
        return SDLOP_GLOffload_CreateContext(EGL_OPENGL_ES_API, share_ctx);
    }
    SDLOP_GLOffloadContext *ctx = SDLOP_GLOffload_CreateContext(EGL_OPENGL_API, share_ctx);
    if (!ctx && sdlop_glattrs.profile_mask == 0) {
        ctx = SDLOP_GLOffload_CreateContext(EGL_OPENGL_ES_API, share_ctx);
    }
    return ctx;
}

void SDLOP_GLOffload_DeleteContext(SDLOP_GLOffloadContext *ctx)
{
    if (!ctx) {
        return;
    }
    if (sdlop_gl_offload.available && sdlop_gl_offload.dpy != EGL_NO_DISPLAY) {
        if (SDLOP_EGL_eglGetCurrentContext &&
            SDLOP_EGL_eglGetCurrentContext() == ctx->egl_ctx) {
            SDLOP_EGL_eglMakeCurrent(sdlop_gl_offload.dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        }
        SDLOP_EGL_eglDestroyContext(sdlop_gl_offload.dpy, ctx->egl_ctx);
    }
    free(ctx);
}

SDLOP_GLOffloadSurface *SDLOP_GLOffload_CreateSurface(SDLOP_GLOffloadContext *ctx, int w, int h)
{
    if (!sdlop_gl_offload.available || sdlop_gl_offload.dpy == EGL_NO_DISPLAY || !ctx) {
        SDL_SetError("Offload display/context not initialized");
        return NULL;
    }
    if (w < 1) {
        w = 1;
    }
    if (h < 1) {
        h = 1;
    }

    EGLConfig config = config_for_offload_context(ctx);
    if (!config) {
        SDL_SetError("No EGL config for offload context");
        return NULL;
    }

    SDLOP_GLOffloadSurface *surf = (SDLOP_GLOffloadSurface *)calloc(1, sizeof(*surf));
    if (!surf) {
        SDL_OutOfMemory();
        return NULL;
    }
    surf->w = w;
    surf->h = h;
    surf->is_pbuffer = sdlop_gl_offload.is_pbuffer;

    if (sdlop_gl_offload.is_pbuffer) {
        EGLint pb_attribs[] = {
            EGL_WIDTH,  w,
            EGL_HEIGHT, h,
            EGL_NONE
        };
        surf->egl_surface = SDLOP_EGL_eglCreatePbufferSurface(sdlop_gl_offload.dpy, config, pb_attribs);
        if (surf->egl_surface == EGL_NO_SURFACE) {
            SDL_SetError("Offload eglCreatePbufferSurface(%dx%d) failed: 0x%x",
                         w, h, SDLOP_EGL_eglGetError());
            free(surf);
            return NULL;
        }
    } else {
#ifdef SDLop_VIDEO_KMSDRM
        surf->gbm_surf = SDLOP_GBM_gbm_surface_create(sdlop_gl_offload.gbm_dev, (uint32_t)w, (uint32_t)h,
                                                      sdlop_gl_offload.gbm_visual_id, GBM_BO_USE_RENDERING);
        if (!surf->gbm_surf) {
            SDL_SetError("Offload gbm_surface_create(%dx%d) failed", w, h);
            free(surf);
            return NULL;
        }
        surf->egl_surface = SDLOP_EGL_eglCreateWindowSurface(sdlop_gl_offload.dpy, config,
                                                             (EGLNativeWindowType)surf->gbm_surf, NULL);
        if (surf->egl_surface == EGL_NO_SURFACE) {
            SDL_SetError("Offload eglCreateWindowSurface(%dx%d) failed: 0x%x",
                         w, h, SDLOP_EGL_eglGetError());
            SDLOP_GBM_gbm_surface_destroy(surf->gbm_surf);
            free(surf);
            return NULL;
        }
        if (SDLOP_EGL_eglSurfaceAttrib) {
            SDLOP_EGL_eglSurfaceAttrib(sdlop_gl_offload.dpy, surf->egl_surface,
                                       EGL_SWAP_BEHAVIOR, EGL_BUFFER_PRESERVED);
        }
#else
        SDL_SetError("Offload GBM surface unavailable in this build");
        free(surf);
        return NULL;
#endif
    }
    return surf;
}

void SDLOP_GLOffload_DestroySurface(SDLOP_GLOffloadSurface *surf)
{
    if (!surf) {
        return;
    }
    if (sdlop_gl_offload.available && sdlop_gl_offload.dpy != EGL_NO_DISPLAY) {
        if (SDLOP_EGL_eglGetCurrentSurface &&
            (SDLOP_EGL_eglGetCurrentSurface(EGL_DRAW) == surf->egl_surface ||
             SDLOP_EGL_eglGetCurrentSurface(EGL_READ) == surf->egl_surface)) {
            SDLOP_EGL_eglMakeCurrent(sdlop_gl_offload.dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        }
        if (surf->egl_surface != EGL_NO_SURFACE) {
            SDLOP_EGL_eglDestroySurface(sdlop_gl_offload.dpy, surf->egl_surface);
        }
    }
#ifdef SDLop_VIDEO_KMSDRM
    if (surf->gbm_surf) {
        SDLOP_GBM_gbm_surface_destroy(surf->gbm_surf);
    }
#endif
    free(surf);
}

bool SDLOP_GLOffload_ResizeSurface(SDLOP_GLOffloadContext *ctx,
                                   SDLOP_GLOffloadSurface **surf,
                                   int w, int h)
{
    if (!surf) {
        return false;
    }
    if (w < 1) {
        w = 1;
    }
    if (h < 1) {
        h = 1;
    }
    if (*surf && (*surf)->w == w && (*surf)->h == h) {
        return true;
    }
    if (!ctx) {
        return false;
    }

    bool was_current = (SDLOP_EGL_eglGetCurrentContext &&
                        SDLOP_EGL_eglGetCurrentContext() == ctx->egl_ctx &&
                        *surf &&
                        SDLOP_EGL_eglGetCurrentSurface &&
                        SDLOP_EGL_eglGetCurrentSurface(EGL_DRAW) == (*surf)->egl_surface);

    SDLOP_GLOffloadSurface *next = ( *surf && (*surf)->is_prime )
        ? SDLOP_GLOffload_CreatePrimeSurface(ctx, w, h)
        : SDLOP_GLOffload_CreateSurface(ctx, w, h);
    if (!next) {
        return false;
    }
    if (was_current) {
        if (!SDLOP_GLOffload_MakeCurrent(ctx, next)) {
            SDLOP_GLOffload_DestroySurface(next);
            return false;
        }
    }
    SDLOP_GLOffload_DestroySurface(*surf);
    *surf = next;
    return true;
}

SDLOP_GLOffloadSurface *SDLOP_GLOffload_CreatePrimeSurface(SDLOP_GLOffloadContext *ctx, int w, int h)
{
#ifdef SDLop_VIDEO_KMSDRM
    if (!sdlop_gl_offload.available || sdlop_gl_offload.dpy == EGL_NO_DISPLAY || sdlop_gl_offload.is_pbuffer ||
        !sdlop_gl_offload.gbm_dev || !ctx) {
        return NULL;
    }
    if (w < 1) {
        w = 1;
    }
    if (h < 1) {
        h = 1;
    }
    EGLConfig config = config_for_offload_context(ctx);
    if (!config) {
        return NULL;
    }

    const uint32_t usages[2] = {
        GBM_BO_USE_RENDERING | GBM_BO_USE_SCANOUT | GBM_BO_USE_LINEAR,
        GBM_BO_USE_RENDERING | GBM_BO_USE_LINEAR,
    };

    for (int ui = 0; ui < 2; ui++) {
        if (!SDLOP_GBM_gbm_device_is_format_supported(sdlop_gl_offload.gbm_dev, sdlop_gl_offload.gbm_visual_id, usages[ui])) {
            continue;
        }
        struct gbm_surface *gs = SDLOP_GBM_gbm_surface_create(sdlop_gl_offload.gbm_dev,
                                                              (uint32_t)w, (uint32_t)h,
                                                              sdlop_gl_offload.gbm_visual_id, usages[ui]);
        if (!gs) {
            continue;
        }
        EGLSurface es = SDLOP_EGL_eglCreateWindowSurface(sdlop_gl_offload.dpy, config,
                                                         (EGLNativeWindowType)gs, NULL);
        if (es == EGL_NO_SURFACE) {
            SDLOP_GBM_gbm_surface_destroy(gs);
            continue;
        }
        SDLOP_GLOffloadSurface *surf = (SDLOP_GLOffloadSurface *)calloc(1, sizeof(*surf));
        if (!surf) {
            SDLOP_EGL_eglDestroySurface(sdlop_gl_offload.dpy, es);
            SDLOP_GBM_gbm_surface_destroy(gs);
            SDL_OutOfMemory();
            return NULL;
        }
        surf->w = w;
        surf->h = h;
        surf->is_pbuffer = false;
        surf->is_prime = true;
        surf->gbm_surf = gs;
        surf->egl_surface = es;
        if (SDLOP_EGL_eglSurfaceAttrib) {
            SDLOP_EGL_eglSurfaceAttrib(sdlop_gl_offload.dpy, surf->egl_surface,
                                       EGL_SWAP_BEHAVIOR, EGL_BUFFER_PRESERVED);
        }
        return surf;
    }
    return NULL;
#else
    (void)ctx;
    (void)w;
    (void)h;
    return NULL;
#endif
}

bool SDLOP_GLOffload_IsPrimeSurface(const SDLOP_GLOffloadSurface *surf)
{
    return surf && surf->is_prime;
}

struct gbm_bo *SDLOP_GLOffload_SwapAndLockPrimeBO(SDLOP_GLOffloadContext *ctx,
                                                  SDLOP_GLOffloadSurface *surf)
{
#ifdef SDLop_VIDEO_KMSDRM
    if (!sdlop_gl_offload.available || sdlop_gl_offload.dpy == EGL_NO_DISPLAY || !ctx || !surf ||
        !surf->is_prime || !surf->gbm_surf || surf->egl_surface == EGL_NO_SURFACE) {
        return NULL;
    }
    if (!SDLOP_EGL_eglGetCurrentContext ||
        !SDLOP_EGL_eglGetCurrentSurface ||
        SDLOP_EGL_eglGetCurrentContext() != ctx->egl_ctx ||
        SDLOP_EGL_eglGetCurrentSurface(EGL_DRAW) != surf->egl_surface) {
        if (!SDLOP_GLOffload_MakeCurrent(ctx, surf)) {
            return NULL;
        }
    }
    if (!SDLOP_EGL_eglSwapBuffers(sdlop_gl_offload.dpy, surf->egl_surface)) {
        SDL_SetError("Offload eglSwapBuffers failed: 0x%x", SDLOP_EGL_eglGetError());
        return NULL;
    }
    struct gbm_bo *bo = SDLOP_GBM_gbm_surface_lock_front_buffer(surf->gbm_surf);
    if (!bo) {
        SDL_SetError("Offload gbm_surface_lock_front_buffer failed");
    }
    return bo;
#else
    (void)ctx;
    (void)surf;
    return NULL;
#endif
}

void SDLOP_GLOffload_ReleasePrimeBO(SDLOP_GLOffloadSurface *surf, struct gbm_bo *bo)
{
#ifdef SDLop_VIDEO_KMSDRM
    if (surf && surf->gbm_surf && bo && SDLOP_GBM_gbm_surface_release_buffer) {
        SDLOP_GBM_gbm_surface_release_buffer(surf->gbm_surf, bo);
    }
#else
    (void)surf;
    (void)bo;
#endif
}

void SDLOP_GLOffload_GetSurfaceSize(const SDLOP_GLOffloadSurface *surf, int *w, int *h)
{
    if (w) {
        *w = surf ? surf->w : 0;
    }
    if (h) {
        *h = surf ? surf->h : 0;
    }
}

bool SDLOP_GLOffload_MakeCurrent(SDLOP_GLOffloadContext *ctx, SDLOP_GLOffloadSurface *surf)
{
    if (!sdlop_gl_offload.available || sdlop_gl_offload.dpy == EGL_NO_DISPLAY) {
        return SDL_SetError("Offload EGL display not initialized");
    }
    if (!ctx) {
        SDLOP_EGL_eglMakeCurrent(sdlop_gl_offload.dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        return true;
    }
    if (!SDLOP_EGL_eglBindAPI(ctx->api)) {
        return SDL_SetError("Offload eglBindAPI failed: 0x%x", SDLOP_EGL_eglGetError());
    }
    EGLSurface egl_surf = surf ? surf->egl_surface : EGL_NO_SURFACE;
    if (!SDLOP_EGL_eglMakeCurrent(sdlop_gl_offload.dpy, egl_surf, egl_surf, ctx->egl_ctx)) {
        return SDL_SetError("Offload eglMakeCurrent failed: 0x%x", SDLOP_EGL_eglGetError());
    }
    return true;
}

void SDLOP_GLOffload_Shutdown(void)
{
    if (sdlop_gl_offload.dpy != EGL_NO_DISPLAY && SDLOP_EGL_eglTerminate) {
        if (SDLOP_EGL_eglMakeCurrent) {
            SDLOP_EGL_eglMakeCurrent(sdlop_gl_offload.dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        }
        SDLOP_EGL_eglTerminate(sdlop_gl_offload.dpy);
        sdlop_gl_offload.dpy = EGL_NO_DISPLAY;
    }
#ifdef SDLop_VIDEO_KMSDRM
    if (sdlop_gl_offload.gbm_dev && SDLOP_GBM_gbm_device_destroy) {
        SDLOP_GBM_gbm_device_destroy(sdlop_gl_offload.gbm_dev);
        sdlop_gl_offload.gbm_dev = NULL;
    }
    if (sdlop_gl_offload.gbm_ref_held) {
        SDLOP_GBM_UnloadSymbols();
        sdlop_gl_offload.gbm_ref_held = false;
    }
#endif
    if (sdlop_gl_offload.render_fd >= 0) {
        close(sdlop_gl_offload.render_fd);
        sdlop_gl_offload.render_fd = -1;
    }
    if (sdlop_gl_offload.egl_ref_held) {
        SDLOP_EGL_UnloadSymbols();
        sdlop_gl_offload.egl_ref_held = false;
    }
    if (sdlop_gl_offload.gl_fallback_lib) {
        dlclose(sdlop_gl_offload.gl_fallback_lib);
        sdlop_gl_offload.gl_fallback_lib = NULL;
    }
    free(sdlop_gl_offload.staging);
    sdlop_gl_offload.staging = NULL;
    sdlop_gl_offload.staging_cap = 0;

    sdlop_gl_offload.probed = false;
    sdlop_gl_offload.available = false;
    sdlop_gl_offload.prefer_gbm = false;
    sdlop_gl_offload.is_pbuffer = false;
    sdlop_gl_offload.gbm_visual_id = 0;
    sdlop_gl_offload.gl_fallback_tried = false;
    sdlop_gl_offload.read_format_checked = false;
    sdlop_gl_offload.read_format = 0;
    sdlop_gl_offload.desc[0] = '\0';
}

#else /* !SDLOP_HAVE_EGL */



const char *SDLOP_GLOffload_QueryCurrentRenderer(void)
{
    return NULL;
}



SDLOP_GLOffloadContext *SDLOP_GLOffload_CreateContext(uint32_t egl_api, SDLOP_GLOffloadContext *share_ctx)
{
    (void)egl_api;
    (void)share_ctx;
    SDL_SetError("GPU present offload is unavailable without EGL");
    return NULL;
}

SDLOP_GLOffloadContext *SDLOP_GLOffload_CreateContextAuto(SDLOP_GLOffloadContext *share_ctx)
{
    (void)share_ctx;
    SDL_SetError("GPU present offload is unavailable without EGL");
    return NULL;
}

void SDLOP_GLOffload_DeleteContext(SDLOP_GLOffloadContext *ctx)
{
    (void)ctx;
}

SDLOP_GLOffloadSurface *SDLOP_GLOffload_CreateSurface(SDLOP_GLOffloadContext *ctx, int w, int h)
{
    (void)ctx; (void)w; (void)h;
    SDL_SetError("GPU present offload is unavailable without EGL");
    return NULL;
}

SDLOP_GLOffloadSurface *SDLOP_GLOffload_CreatePrimeSurface(SDLOP_GLOffloadContext *ctx, int w, int h)
{
    (void)ctx; (void)w; (void)h;
    SDL_SetError("GPU present offload is unavailable without EGL");
    return NULL;
}

bool SDLOP_GLOffload_ResizeSurface(SDLOP_GLOffloadContext *ctx, SDLOP_GLOffloadSurface **surf, int w, int h)
{
    (void)ctx; (void)surf; (void)w; (void)h;
    return SDL_SetError("GPU present offload is unavailable without EGL");
}

void SDLOP_GLOffload_DestroySurface(SDLOP_GLOffloadSurface *surf)
{
    (void)surf;
}

void SDLOP_GLOffload_GetSurfaceSize(const SDLOP_GLOffloadSurface *surf, int *w, int *h)
{
    (void)surf;
    if (w) {
        *w = 0;
    }
    if (h) {
        *h = 0;
    }
}

bool SDLOP_GLOffload_IsPrimeSurface(const SDLOP_GLOffloadSurface *surf)
{
    (void)surf;
    return false;
}

struct gbm_bo *SDLOP_GLOffload_SwapAndLockPrimeBO(SDLOP_GLOffloadContext *ctx, SDLOP_GLOffloadSurface *surf)
{
    (void)ctx; (void)surf;
    return NULL;
}

void SDLOP_GLOffload_ReleasePrimeBO(SDLOP_GLOffloadSurface *surf, struct gbm_bo *bo)
{
    (void)surf; (void)bo;
}

bool SDLOP_GLOffload_MakeCurrent(SDLOP_GLOffloadContext *ctx, SDLOP_GLOffloadSurface *surf)
{
    if (!ctx && !surf) {
        return true;
    }
    return SDL_SetError("GPU present offload is unavailable without EGL");
}

SDL_FunctionPointer SDLOP_GLOffload_GetProcAddress(const char *proc)
{
    (void)proc;
    return NULL;
}

bool SDLOP_GLOffload_ReadToXRGB8888(SDLOP_GLOffloadContext *ctx, SDLOP_GLOffloadSurface *surf,
                                    void *dst_pixels, int dst_pitch, int dst_w, int dst_h)
{
    (void)ctx; (void)surf; (void)dst_pixels; (void)dst_pitch; (void)dst_w; (void)dst_h;
    return SDL_SetError("GL offload readback is unavailable without EGL");
}

bool SDLOP_GLOffload_ReadToARGB8888(SDLOP_GLOffloadContext *ctx, SDLOP_GLOffloadSurface *surf,
                                    void *dst_pixels, int dst_pitch, int dst_w, int dst_h, bool keep_alpha)
{
    (void)ctx; (void)surf; (void)dst_pixels; (void)dst_pitch; (void)dst_w; (void)dst_h; (void)keep_alpha;
    return SDL_SetError("GL offload readback is unavailable without EGL");
}

void SDLOP_GLOffload_Shutdown(void)
{
}

#endif /* SDLOP_HAVE_EGL */
