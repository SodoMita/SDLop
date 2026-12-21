/* SDLop - GL offload framebuffer readback (+ no-EGL stubs). Split
   from sdlop_gl_offload.c at its section banners. */
#include "sdlop_gl_offload_internal.h"

#if SDLOP_HAVE_EGL

bool SDLOP_GLOffload_ReadToXRGB8888(SDLOP_GLOffloadContext *ctx,
                                    SDLOP_GLOffloadSurface *surf,
                                    void *dst_pixels, int dst_pitch,
                                    int dst_w, int dst_h)
{
    return SDLOP_GLOffload_ReadToARGB8888(ctx, surf, dst_pixels, dst_pitch, dst_w, dst_h, false);
}

bool SDLOP_GLOffload_ReadToARGB8888(SDLOP_GLOffloadContext *ctx,
                                    SDLOP_GLOffloadSurface *surf,
                                    void *dst_pixels, int dst_pitch,
                                    int dst_w, int dst_h, bool keep_alpha)
{
    if (!offload.available || offload.dpy == EGL_NO_DISPLAY || !ctx || !surf || !dst_pixels) {
        return SDL_SetError("Invalid offload readback arguments");
    }

    SDLOP_PFN_glReadPixels p_read = (SDLOP_PFN_glReadPixels)lookup_gl_proc("glReadPixels");
    SDLOP_PFN_glGetIntegerv p_getiv = (SDLOP_PFN_glGetIntegerv)lookup_gl_proc("glGetIntegerv");
    SDLOP_PFN_glPixelStorei p_pixstore = (SDLOP_PFN_glPixelStorei)lookup_gl_proc("glPixelStorei");
    SDLOP_PFN_glBindFramebuffer p_bindfb = (SDLOP_PFN_glBindFramebuffer)lookup_gl_proc("glBindFramebuffer");
    SDLOP_PFN_glGetError p_geterr = (SDLOP_PFN_glGetError)lookup_gl_proc("glGetError");

    if (!p_read) {
        return SDL_SetError("glReadPixels not available for offload readback");
    }

    /* Pick the driver's preferred read format when available. NVIDIA's
     * GLES implementation reports GL_RGB, which moves 25% less data than
     * RGBA. The hint is for benchmarking/tuning. */
    unsigned int read_format = 0;
    const char *fmt_hint = SDL_GetHint("SDLOP_GL_READ_FORMAT");
    if (fmt_hint && *fmt_hint) {
        if (strcasecmp(fmt_hint, "rgb") == 0) {
            read_format = GL_RGB_;
        } else if (strcasecmp(fmt_hint, "bgra") == 0) {
            read_format = GL_BGRA_;
        } else if (strcasecmp(fmt_hint, "rgba") == 0) {
            read_format = GL_RGBA_;
        }
    }
    if (keep_alpha && read_format == GL_RGB_) {
        read_format = 0; /* RGB has no alpha: use a four-channel format */
    }
    if (!read_format) {
        if (!offload.read_format_checked) {
            offload.read_format_checked = true;
            offload.read_format = GL_RGBA_;
            if (p_getiv) {
                int impl_fmt = 0;
                if (p_geterr) {
                    for (int i = 0; i < 16 && p_geterr() != GL_NO_ERROR_; i++) {}
                }
                p_getiv(GL_IMPLEMENTATION_COLOR_READ_FORMAT_, &impl_fmt);
                if ((!p_geterr || p_geterr() == GL_NO_ERROR_) &&
                    (impl_fmt == GL_RGB_ || impl_fmt == GL_RGBA_ || impl_fmt == GL_BGRA_)) {
                    offload.read_format = (unsigned int)impl_fmt;
                }
            }
        }
        read_format = offload.read_format;
        if (keep_alpha && read_format == GL_RGB_) {
            read_format = GL_RGBA_; /* always supported, keeps alpha */
        }
    }

    size_t needed = (size_t)surf->w * (size_t)surf->h * 4u;
    if (needed > offload.staging_cap) {
        uint8_t *buf = (uint8_t *)realloc(offload.staging, needed);
        if (!buf) {
            return SDL_OutOfMemory();
        }
        offload.staging = buf;
        offload.staging_cap = needed;
    }

    /* Ensure the target context + surface is current; restore afterwards if we switched. */
    SavedEGLState saved;
    bool switched = false;
    if (!SDLOP_EGL_eglGetCurrentContext ||
        !SDLOP_EGL_eglGetCurrentSurface ||
        SDLOP_EGL_eglGetCurrentContext() != ctx->egl_ctx ||
        SDLOP_EGL_eglGetCurrentSurface(EGL_READ) != surf->egl_surface) {
        save_egl_state(&saved);
        if (!SDLOP_GLOffload_MakeCurrent(ctx, surf)) {
            return false;
        }
        switched = true;
    }

    /* Temporarily ensure framebuffer 0 is bound for reading and packing is tight. */
    int prev_fbo = 0;
    unsigned int fbo_target = GL_FRAMEBUFFER_;
    bool restore_fbo = false;
    if (p_getiv && p_bindfb) {
        if (p_geterr) {
            for (int i = 0; i < 16 && p_geterr() != GL_NO_ERROR_; i++) {}
        }
        p_getiv(GL_READ_FRAMEBUFFER_BINDING_, &prev_fbo);
        if (p_geterr && p_geterr() == GL_INVALID_ENUM_) {
            p_getiv(GL_FRAMEBUFFER_BINDING_, &prev_fbo);
            fbo_target = GL_FRAMEBUFFER_;
        } else {
            fbo_target = GL_READ_FRAMEBUFFER_;
        }
        if (prev_fbo != 0) {
            p_bindfb(fbo_target, 0);
            restore_fbo = true;
        }
    }

    int prev_align = 4;
    int cur_align = 4;
    int prev_rowlen = 0;
    bool restore_rowlen = false;
    if (p_getiv && p_pixstore) {
        p_getiv(GL_PACK_ALIGNMENT_, &prev_align);
        cur_align = prev_align;
        int want_align = (read_format == GL_RGB_) ? 1 : 4;
        if (prev_align != want_align) {
            p_pixstore(GL_PACK_ALIGNMENT_, want_align);
            cur_align = want_align;
        }
        if (p_geterr) {
            for (int i = 0; i < 16 && p_geterr() != GL_NO_ERROR_; i++) {}
        }
        p_getiv(GL_PACK_ROW_LENGTH_, &prev_rowlen);
        if ((!p_geterr || p_geterr() == GL_NO_ERROR_) && prev_rowlen != 0) {
            p_pixstore(GL_PACK_ROW_LENGTH_, 0);
            restore_rowlen = true;
        }
    }

    /* glReadPixels is a synchronizing operation: an explicit glFinish()
     * only adds a redundant round trip. */
    if (p_geterr) {
        for (int i = 0; i < 16 && p_geterr() != GL_NO_ERROR_; i++) {}
    }
    p_read(0, 0, surf->w, surf->h, read_format, GL_UNSIGNED_BYTE_, offload.staging);
    unsigned int read_err = p_geterr ? p_geterr() : GL_NO_ERROR_;
    if (read_err != GL_NO_ERROR_ && read_format != GL_RGBA_) {
        /* Some drivers advertise/accept a format only for certain
         * framebuffer configurations; fall back to the portable one. */
        read_format = GL_RGBA_;
        if (p_pixstore && cur_align != 4) {
            p_pixstore(GL_PACK_ALIGNMENT_, 4);
            cur_align = 4;
        }
        if (p_geterr) {
            for (int i = 0; i < 16 && p_geterr() != GL_NO_ERROR_; i++) {}
        }
        p_read(0, 0, surf->w, surf->h, read_format, GL_UNSIGNED_BYTE_, offload.staging);
        read_err = p_geterr ? p_geterr() : GL_NO_ERROR_;
    }
    if (read_err != GL_NO_ERROR_) {
        SDL_SetError("glReadPixels failed for offload readback: 0x%x", read_err);
    }

    /* Restore GL packing + FBO state cleanly. */
    if (p_pixstore) {
        if (cur_align != prev_align) {
            p_pixstore(GL_PACK_ALIGNMENT_, prev_align);
        }
        if (restore_rowlen) {
            p_pixstore(GL_PACK_ROW_LENGTH_, prev_rowlen);
        }
    }
    if (restore_fbo) {
        p_bindfb(fbo_target, (unsigned int)prev_fbo);
    }

#ifdef SDLop_VIDEO_KMSDRM
    if (!surf->is_pbuffer && !surf->is_prime && surf->gbm_surf) {
        SDLOP_EGL_eglSwapBuffers(offload.dpy, surf->egl_surface);
        struct gbm_bo *bo = SDLOP_GBM_gbm_surface_lock_front_buffer(surf->gbm_surf);
        if (bo) {
            SDLOP_GBM_gbm_surface_release_buffer(surf->gbm_surf, bo);
        }
    }
#endif

    if (switched) {
        restore_egl_state(&saved);
    }

    if (read_err != GL_NO_ERROR_) {
        return false;
    }

    SDLOP_GLOffloadPixelFormat src_format =
        (read_format == GL_BGRA_) ? SDLOP_GL_OFFLOAD_BGRA8888 :
        (read_format == GL_RGB_)  ? SDLOP_GL_OFFLOAD_RGB888 :
                                    SDLOP_GL_OFFLOAD_RGBA8888;
    SDLOP_GLOffload_FlipCopyToARGB8888(offload.staging, surf->w, surf->h, src_format,
                                        dst_pixels, dst_pitch, dst_w, dst_h, keep_alpha);
    return read_err == GL_NO_ERROR_;
}

void SDLOP_GLOffload_Shutdown(void)
{
    if (offload.dpy != EGL_NO_DISPLAY && SDLOP_EGL_eglTerminate) {
        if (SDLOP_EGL_eglMakeCurrent) {
            SDLOP_EGL_eglMakeCurrent(offload.dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        }
        SDLOP_EGL_eglTerminate(offload.dpy);
        offload.dpy = EGL_NO_DISPLAY;
    }
#ifdef SDLop_VIDEO_KMSDRM
    if (offload.gbm_dev && SDLOP_GBM_gbm_device_destroy) {
        SDLOP_GBM_gbm_device_destroy(offload.gbm_dev);
        offload.gbm_dev = NULL;
    }
    if (offload.gbm_ref_held) {
        SDLOP_GBM_UnloadSymbols();
        offload.gbm_ref_held = false;
    }
#endif
    if (offload.render_fd >= 0) {
        close(offload.render_fd);
        offload.render_fd = -1;
    }
    if (offload.egl_ref_held) {
        SDLOP_EGL_UnloadSymbols();
        offload.egl_ref_held = false;
    }
    if (offload.gl_fallback_lib) {
        dlclose(offload.gl_fallback_lib);
        offload.gl_fallback_lib = NULL;
    }
    free(offload.staging);
    offload.staging = NULL;
    offload.staging_cap = 0;

    offload.probed = false;
    offload.available = false;
    offload.prefer_gbm = false;
    offload.is_pbuffer = false;
    offload.gbm_visual_id = 0;
    offload.gl_fallback_tried = false;
    offload.read_format_checked = false;
    offload.read_format = 0;
    offload.desc[0] = '\0';
}

#else /* !SDLOP_HAVE_EGL */

void SDLOP_GLOffload_SetPreferGBM(bool prefer)
{
    (void)prefer;
}

bool SDLOP_GLOffload_HasGBM(void)
{
    return false;
}

const char *SDLOP_GLOffload_QueryCurrentRenderer(void)
{
    return NULL;
}

bool SDLOP_GLOffload_HasHardwareGPU(void)
{
    return false;
}

const char *SDLOP_GLOffload_GetGPUDescription(void)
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
