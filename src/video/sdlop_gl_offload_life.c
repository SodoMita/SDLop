/* SDLop - GL offload context/surface lifecycle. Split from
   sdlop_gl_offload.c at its section banners. */
#include "sdlop_gl_offload_internal.h"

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
    uint32_t vis = offload.is_pbuffer ? 0 : offload.gbm_visual_id;
    if (!pick_offload_config(offload.dpy, egl_api, offload.is_pbuffer, vis,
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
    n = SDLOP_EGL_AppendUserAttribs(true, offload.dpy, config, ctx_attribs, n,
                                    (int)(sizeof(ctx_attribs) / sizeof(ctx_attribs[0])));
    if (n < 0) {
        return NULL;
    }

    EGLContext share = share_ctx ? share_ctx->egl_ctx : EGL_NO_CONTEXT;
    EGLContext egl_ctx = SDLOP_EGL_eglCreateContext(offload.dpy, config, share, ctx_attribs);
    if (egl_ctx == EGL_NO_CONTEXT) {
        SDL_SetError("Offload eglCreateContext failed: 0x%x", SDLOP_EGL_eglGetError());
        return NULL;
    }

    SDLOP_GLOffloadContext *ctx = (SDLOP_GLOffloadContext *)calloc(1, sizeof(*ctx));
    if (!ctx) {
        SDLOP_EGL_eglDestroyContext(offload.dpy, egl_ctx);
        SDL_OutOfMemory();
        return NULL;
    }
    ctx->egl_ctx = egl_ctx;
    ctx->api = egl_api;

    /* Update reported channel/buffer sizes from the chosen GPU config. */
    EGLint val = 0;
    if (SDLOP_EGL_eglGetConfigAttrib(offload.dpy, config, EGL_RED_SIZE, &val)) {
        sdlop_glattrs.red_size = val;
    }
    if (SDLOP_EGL_eglGetConfigAttrib(offload.dpy, config, EGL_GREEN_SIZE, &val)) {
        sdlop_glattrs.green_size = val;
    }
    if (SDLOP_EGL_eglGetConfigAttrib(offload.dpy, config, EGL_BLUE_SIZE, &val)) {
        sdlop_glattrs.blue_size = val;
    }
    if (SDLOP_EGL_eglGetConfigAttrib(offload.dpy, config, EGL_ALPHA_SIZE, &val)) {
        sdlop_glattrs.alpha_size = val;
    }
    if (SDLOP_EGL_eglGetConfigAttrib(offload.dpy, config, EGL_DEPTH_SIZE, &val)) {
        sdlop_glattrs.depth_size = val;
    }
    if (SDLOP_EGL_eglGetConfigAttrib(offload.dpy, config, EGL_STENCIL_SIZE, &val)) {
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
    if (offload.available && offload.dpy != EGL_NO_DISPLAY) {
        if (SDLOP_EGL_eglGetCurrentContext &&
            SDLOP_EGL_eglGetCurrentContext() == ctx->egl_ctx) {
            SDLOP_EGL_eglMakeCurrent(offload.dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        }
        SDLOP_EGL_eglDestroyContext(offload.dpy, ctx->egl_ctx);
    }
    free(ctx);
}

SDLOP_GLOffloadSurface *SDLOP_GLOffload_CreateSurface(SDLOP_GLOffloadContext *ctx, int w, int h)
{
    if (!offload.available || offload.dpy == EGL_NO_DISPLAY || !ctx) {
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
    surf->is_pbuffer = offload.is_pbuffer;

    if (offload.is_pbuffer) {
        EGLint pb_attribs[] = {
            EGL_WIDTH,  w,
            EGL_HEIGHT, h,
            EGL_NONE
        };
        surf->egl_surface = SDLOP_EGL_eglCreatePbufferSurface(offload.dpy, config, pb_attribs);
        if (surf->egl_surface == EGL_NO_SURFACE) {
            SDL_SetError("Offload eglCreatePbufferSurface(%dx%d) failed: 0x%x",
                         w, h, SDLOP_EGL_eglGetError());
            free(surf);
            return NULL;
        }
    } else {
#ifdef SDLop_VIDEO_KMSDRM
        surf->gbm_surf = SDLOP_GBM_gbm_surface_create(offload.gbm_dev, (uint32_t)w, (uint32_t)h,
                                                      offload.gbm_visual_id, GBM_BO_USE_RENDERING);
        if (!surf->gbm_surf) {
            SDL_SetError("Offload gbm_surface_create(%dx%d) failed", w, h);
            free(surf);
            return NULL;
        }
        surf->egl_surface = SDLOP_EGL_eglCreateWindowSurface(offload.dpy, config,
                                                             (EGLNativeWindowType)surf->gbm_surf, NULL);
        if (surf->egl_surface == EGL_NO_SURFACE) {
            SDL_SetError("Offload eglCreateWindowSurface(%dx%d) failed: 0x%x",
                         w, h, SDLOP_EGL_eglGetError());
            SDLOP_GBM_gbm_surface_destroy(surf->gbm_surf);
            free(surf);
            return NULL;
        }
        if (SDLOP_EGL_eglSurfaceAttrib) {
            SDLOP_EGL_eglSurfaceAttrib(offload.dpy, surf->egl_surface,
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
    if (offload.available && offload.dpy != EGL_NO_DISPLAY) {
        if (SDLOP_EGL_eglGetCurrentSurface &&
            (SDLOP_EGL_eglGetCurrentSurface(EGL_DRAW) == surf->egl_surface ||
             SDLOP_EGL_eglGetCurrentSurface(EGL_READ) == surf->egl_surface)) {
            SDLOP_EGL_eglMakeCurrent(offload.dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        }
        if (surf->egl_surface != EGL_NO_SURFACE) {
            SDLOP_EGL_eglDestroySurface(offload.dpy, surf->egl_surface);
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
    if (!offload.available || offload.dpy == EGL_NO_DISPLAY || offload.is_pbuffer ||
        !offload.gbm_dev || !ctx) {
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
        if (!SDLOP_GBM_gbm_device_is_format_supported(offload.gbm_dev, offload.gbm_visual_id, usages[ui])) {
            continue;
        }
        struct gbm_surface *gs = SDLOP_GBM_gbm_surface_create(offload.gbm_dev,
                                                              (uint32_t)w, (uint32_t)h,
                                                              offload.gbm_visual_id, usages[ui]);
        if (!gs) {
            continue;
        }
        EGLSurface es = SDLOP_EGL_eglCreateWindowSurface(offload.dpy, config,
                                                         (EGLNativeWindowType)gs, NULL);
        if (es == EGL_NO_SURFACE) {
            SDLOP_GBM_gbm_surface_destroy(gs);
            continue;
        }
        SDLOP_GLOffloadSurface *surf = (SDLOP_GLOffloadSurface *)calloc(1, sizeof(*surf));
        if (!surf) {
            SDLOP_EGL_eglDestroySurface(offload.dpy, es);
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
            SDLOP_EGL_eglSurfaceAttrib(offload.dpy, surf->egl_surface,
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
    if (!offload.available || offload.dpy == EGL_NO_DISPLAY || !ctx || !surf ||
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
    if (!SDLOP_EGL_eglSwapBuffers(offload.dpy, surf->egl_surface)) {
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
    if (!offload.available || offload.dpy == EGL_NO_DISPLAY) {
        return SDL_SetError("Offload EGL display not initialized");
    }
    if (!ctx) {
        SDLOP_EGL_eglMakeCurrent(offload.dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        return true;
    }
    if (!SDLOP_EGL_eglBindAPI(ctx->api)) {
        return SDL_SetError("Offload eglBindAPI failed: 0x%x", SDLOP_EGL_eglGetError());
    }
    EGLSurface egl_surf = surf ? surf->egl_surface : EGL_NO_SURFACE;
    if (!SDLOP_EGL_eglMakeCurrent(offload.dpy, egl_surf, egl_surf, ctx->egl_ctx)) {
        return SDL_SetError("Offload eglMakeCurrent failed: 0x%x", SDLOP_EGL_eglGetError());
    }
    return true;
}

/* ------------------------------------------------------------------ */
/* Readback + top-down XRGB8888 copy                                   */
/* ------------------------------------------------------------------ */

#endif /* SDLOP_HAVE_EGL */
