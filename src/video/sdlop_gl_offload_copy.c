/* SDLop - GL offload pixel copy (FlipCopy to XRGB/ARGB8888). Split
   from sdlop_gl_offload.c; pure helpers, no EGL needed. */
#include "sdlop_gl_offload_internal.h"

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
