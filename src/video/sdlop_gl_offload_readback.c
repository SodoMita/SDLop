/*
  SDLop - GL offload readback + top-down XRGB8888 copy,
  split from sdlop_gl_offload.c (one topic per file).

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/

#include "sdlop_gl_offload.h"
#include "sdlop_egl_dyn.h"
#include "sdlop_gl_offload_internal.h"

#ifdef SDLop_VIDEO_KMSDRM
#include "kmsdrm/sdlop_kmsdrm_dyn.h"
#include <gbm.h>
#endif

#include <ctype.h>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#if !defined(_MSC_VER) /* MSVC has no <strings.h>; the build force-includes sdlop_msvc_compat.h */
#include <strings.h>
#endif
#include <unistd.h>

#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__)
#include <emmintrin.h>
#if defined(__GNUC__) || defined(__clang__)
#include <tmmintrin.h>
#define SDLOP_HAVE_SSSE3_TARGET 1
#endif
#endif


/* ------------------------------------------------------------------ */
/* Readback + top-down XRGB8888 copy                                   */
/* ------------------------------------------------------------------ */


static inline uint32_t rgba_word_to_xrgb(uint32_t v);
static inline uint32_t rgb_bytes_to_xrgb(const uint8_t *p);

#if defined(__x86_64__) || defined(_M_X64)
static void rgba_row_to_xrgb_sse2(const uint8_t *src, uint32_t *dst, int n)
{
    const __m128i mask_r = _mm_set1_epi32(0x000000FF);
    const __m128i mask_g = _mm_set1_epi32(0x0000FF00);
    const __m128i mask_b = _mm_set1_epi32(0x00FF0000);
    const __m128i alpha = _mm_set1_epi32((int)0xFF000000u);
    int x = 0;
    for (; x + 4 <= n; x += 4) {
        __m128i v = _mm_loadu_si128((const __m128i *)(src + (size_t)x * 4u));
        __m128i r = _mm_slli_epi32(_mm_and_si128(v, mask_r), 16);
        __m128i g = _mm_and_si128(v, mask_g);
        __m128i b = _mm_srli_epi32(_mm_and_si128(v, mask_b), 16);
        __m128i out = _mm_or_si128(alpha, _mm_or_si128(r, _mm_or_si128(g, b)));
        _mm_storeu_si128((__m128i *)(dst + x), out);
    }
    for (; x < n; x++) {
        dst[x] = rgba_word_to_xrgb(((const uint32_t *)src)[x]);
    }
}

/* the same swizzle, alpha kept (SDL_WINDOW_TRANSPARENT targets) */
static void rgba_row_to_argb_sse2(const uint8_t *src, uint32_t *dst, int n)
{
    const __m128i mask_rb = _mm_set1_epi32(0x00FF00FF);
    const __m128i mask_ga = _mm_set1_epi32((int)0xFF00FF00u);
    int x = 0;
    for (; x + 4 <= n; x += 4) {
        __m128i v = _mm_loadu_si128((const __m128i *)(src + (size_t)x * 4u));
        __m128i rb = _mm_and_si128(v, mask_rb); /* 00BB00RR */
        rb = _mm_or_si128(_mm_slli_epi32(rb, 16), _mm_srli_epi32(rb, 16)); /* 00RR00BB */
        __m128i out = _mm_or_si128(_mm_and_si128(v, mask_ga), _mm_and_si128(rb, mask_rb));
        _mm_storeu_si128((__m128i *)(dst + x), out);
    }
    for (; x < n; x++) {
        const uint32_t v = ((const uint32_t *)src)[x];
        dst[x] = (v & 0xFF00FF00u) | ((v & 0x000000FFu) << 16) | ((v >> 16) & 0x000000FFu);
    }
}
#endif

#if defined(SDLOP_HAVE_SSSE3_TARGET)
__attribute__((target("ssse3")))
static void rgb_row_to_xrgb_ssse3(const uint8_t *src, uint32_t *dst, int n)
{
    const __m128i shuffle = _mm_setr_epi8(2, 1, 0, -1, 5, 4, 3, -1,
                                          8, 7, 6, -1, 11, 10, 9, -1);
    const __m128i alpha = _mm_set1_epi32((int)0xFF000000u);
    int x = 0;
    /* A 16-byte load for 4 RGB pixels reads 4 bytes past the group. Keep at
     * least one following pixel in the row so the load stays in bounds (the
     * last few pixels are handled scalar below). This also keeps ASan clean
     * for callers that pass a tightly-sized source buffer. */
    for (; x + 5 <= n; x += 4) {
        __m128i v = _mm_loadu_si128((const __m128i *)(src + (size_t)x * 3u));
        __m128i out = _mm_or_si128(_mm_shuffle_epi8(v, shuffle), alpha);
        _mm_storeu_si128((__m128i *)(dst + x), out);
    }
    for (; x < n; x++) {
        dst[x] = rgb_bytes_to_xrgb(src + (size_t)x * 3u);
    }
}

static bool have_ssse3(void)
{
    static int cached = -1;
    if (cached < 0) {
        cached = __builtin_cpu_supports("ssse3") ? 1 : 0;
    }
    return cached != 0;
}
#endif

static inline uint32_t rgba_word_to_xrgb(uint32_t v)
{
    return 0xFF000000u |
           ((v & 0x000000FFu) << 16) |
           (v & 0x0000FF00u) |
           ((v >> 16) & 0x000000FFu);
}

static inline uint32_t rgb_bytes_to_xrgb(const uint8_t *p)
{
    return 0xFF000000u |
           ((uint32_t)p[0] << 16) |
           ((uint32_t)p[1] << 8) |
           (uint32_t)p[2];
}

void SDLOP_GLOffload_FlipCopyToXRGB8888(const uint8_t *src_bottom_up,
                                        int src_w, int src_h,
                                        SDLOP_GLOffloadPixelFormat src_format,
                                        void *dst_pixels, int dst_pitch,
                                        int dst_w, int dst_h)
{
    SDLOP_GLOffload_FlipCopyToARGB8888(src_bottom_up, src_w, src_h, src_format, dst_pixels, dst_pitch, dst_w, dst_h,
                                       false);
}

void SDLOP_GLOffload_FlipCopyToARGB8888(const uint8_t *src_bottom_up,
                                        int src_w, int src_h,
                                        SDLOP_GLOffloadPixelFormat src_format,
                                        void *dst_pixels, int dst_pitch,
                                        int dst_w, int dst_h, bool keep_alpha)
{
    if (!src_bottom_up || !dst_pixels || src_w <= 0 || src_h <= 0 ||
        dst_w <= 0 || dst_h <= 0 || dst_pitch <= 0) {
        return;
    }
    int copy_w = src_w < dst_w ? src_w : dst_w;
    int copy_h = src_h < dst_h ? src_h : dst_h;
    int src_bpp = (src_format == SDLOP_GL_OFFLOAD_RGB888) ? 3 : 4;
    size_t src_stride = (size_t)src_w * (size_t)src_bpp;
    size_t row_bytes = (size_t)copy_w * 4u;
    uint8_t *dst_base = (uint8_t *)dst_pixels;

    for (int y = 0; y < copy_h; y++) {
        /* Bottom-up GL row (src_h - 1 - y) maps to top-down dst row y. */
        const uint8_t *src_row = src_bottom_up + (size_t)(src_h - 1 - y) * src_stride;
        uint8_t *dst_row = dst_base + (size_t)y * (size_t)dst_pitch;

        if (src_format == SDLOP_GL_OFFLOAD_BGRA8888) {
            memcpy(dst_row, src_row, row_bytes); /* the source's alpha as is */
        } else if (src_format == SDLOP_GL_OFFLOAD_RGBA8888 && keep_alpha) {
#if defined(__x86_64__) || defined(_M_X64)
            rgba_row_to_argb_sse2(src_row, (uint32_t *)dst_row, copy_w);
#else
            const uint32_t *src32 = (const uint32_t *)src_row;
            uint32_t *dst32 = (uint32_t *)dst_row;
            for (int x = 0; x < copy_w; x++) {
                dst32[x] = (rgba_word_to_xrgb(src32[x]) & 0x00FFFFFFu) | (src32[x] & 0xFF000000u);
            }
#endif
        } else if (src_format == SDLOP_GL_OFFLOAD_RGBA8888) {
#if defined(__x86_64__) || defined(_M_X64)
            rgba_row_to_xrgb_sse2(src_row, (uint32_t *)dst_row, copy_w);
#else
            const uint32_t *src32 = (const uint32_t *)src_row;
            uint32_t *dst32 = (uint32_t *)dst_row;
            for (int x = 0; x < copy_w; x++) {
                dst32[x] = rgba_word_to_xrgb(src32[x]);
            }
#endif
        } else { /* RGB888: no alpha to keep (opaque) */
#if defined(SDLOP_HAVE_SSSE3_TARGET)
            if (have_ssse3()) {
                rgb_row_to_xrgb_ssse3(src_row, (uint32_t *)dst_row, copy_w);
            } else
#endif
            {
                const uint8_t *src8 = src_row;
                uint32_t *dst32 = (uint32_t *)dst_row;
                for (int x = 0; x < copy_w; x++) {
                    dst32[x] = rgb_bytes_to_xrgb(src8 + (size_t)x * 3u);
                }
            }
        }
    }
}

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

#endif /* SDLOP_HAVE_EGL */
