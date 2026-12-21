/* SDLop - surface stretching (SDL3 src/video/SDL_stretch.c, C
   paths). Split from SDL_blit.c at its section banner. */
#include "internal/sdlop_internal.h"
#include "internal/sdlop_pixels.h"
#include "internal/sdlop_surface.h"

typedef enum
{
    ACCESS_INDEX_SUB, /* INDEX1/2/4 (source only) */
    ACCESS_INDEX8,
    ACCESS_RGB,
    ACCESS_RGBA,
    ACCESS_10BIT,
    ACCESS_LARGE /* > 32 bits per pixel, float blitter only */
} PixelAccess;

/* ------------------------------------------------------------------ */
/* SDL_StretchSurface (SDL3 src/video/SDL_stretch.c, C paths)          */
/* ------------------------------------------------------------------ */

static bool SDL_StretchSurfaceUncheckedNearest(SDL_Surface *src, const SDL_Rect *srcrect, SDL_Surface *dst, const SDL_Rect *dstrect);
static bool SDL_StretchSurfaceUncheckedLinear(SDL_Surface *src, const SDL_Rect *srcrect, SDL_Surface *dst, const SDL_Rect *dstrect);

bool SDL_StretchSurface(SDL_Surface *src, const SDL_Rect *srcrect, SDL_Surface *dst, const SDL_Rect *dstrect, SDL_ScaleMode scaleMode)
{
    bool result;
    int src_locked;
    int dst_locked;
    SDL_Rect full_src;
    SDL_Rect full_dst;

    if (!SDL_SurfaceValid(src)) {
        return SDL_InvalidParamError("src");
    }
    if (!SDL_SurfaceValid(dst)) {
        return SDL_InvalidParamError("dst");
    }

    if (src->format != dst->format) {
        // Slow!
        SDL_Surface *src_tmp = SDL_ConvertSurfaceAndColorspace(src, dst->format, SI(dst)->palette, SI(dst)->colorspace, SI(dst)->props);
        if (!src_tmp) {
            return false;
        }
        result = SDL_StretchSurface(src_tmp, srcrect, dst, dstrect, scaleMode);
        SDL_DestroySurface(src_tmp);
        return result;
    }

    if (SDL_ISPIXELFORMAT_FOURCC(src->format)) {
        return SDL_SetError("SDLop does not support FOURCC (YUV) surfaces");
    }

    switch (scaleMode) {
    case SDL_SCALEMODE_NEAREST:
        break;
    case SDL_SCALEMODE_LINEAR:
        break;
    case SDL_SCALEMODE_PIXELART:
        scaleMode = SDL_SCALEMODE_NEAREST;
        break;
    default:
        return SDL_InvalidParamError("scaleMode");
    }

    if (scaleMode == SDL_SCALEMODE_LINEAR) {
        if (SDL_BYTESPERPIXEL(src->format) != 4 || src->format == SDL_PIXELFORMAT_ARGB2101010) {
            return SDL_SetError("Wrong format");
        }
    } else if (SDL_BITSPERPIXEL(src->format) < 8 || SDL_BYTESPERPIXEL(src->format) > 4) {
        return SDL_SetError("Wrong format");
    }

    // Verify the blit rectangles
    if (srcrect) {
        if ((srcrect->x < 0) || (srcrect->y < 0) ||
            ((srcrect->x + srcrect->w) > src->w) ||
            ((srcrect->y + srcrect->h) > src->h)) {
            return SDL_SetError("Invalid source blit rectangle");
        }
    } else {
        full_src.x = 0;
        full_src.y = 0;
        full_src.w = src->w;
        full_src.h = src->h;
        srcrect = &full_src;
    }
    if (dstrect) {
        if ((dstrect->x < 0) || (dstrect->y < 0) ||
            ((dstrect->x + dstrect->w) > dst->w) ||
            ((dstrect->y + dstrect->h) > dst->h)) {
            return SDL_SetError("Invalid destination blit rectangle");
        }
    } else {
        full_dst.x = 0;
        full_dst.y = 0;
        full_dst.w = dst->w;
        full_dst.h = dst->h;
        dstrect = &full_dst;
    }

    if (dstrect->w <= 0 || dstrect->h <= 0) {
        return true;
    }
    if (srcrect->w <= 0 || srcrect->h <= 0) {
        return true;
    }

    if (srcrect->w > SDL_MAX_UINT16 || srcrect->h > SDL_MAX_UINT16 ||
        dstrect->w > SDL_MAX_UINT16 || dstrect->h > SDL_MAX_UINT16) {
        return SDL_SetError("Size too large for scaling");
    }

    // Lock the destination if it's in hardware
    dst_locked = 0;
    if (SDL_MUSTLOCK(dst)) {
        if (!SDL_LockSurface(dst)) {
            return SDL_SetError("Unable to lock destination surface");
        }
        dst_locked = 1;
    }
    // Lock the source if it's in hardware
    src_locked = 0;
    if (SDL_MUSTLOCK(src)) {
        if (!SDL_LockSurface(src)) {
            if (dst_locked) {
                SDL_UnlockSurface(dst);
            }
            return SDL_SetError("Unable to lock source surface");
        }
        src_locked = 1;
    }

    if (scaleMode == SDL_SCALEMODE_NEAREST) {
        result = SDL_StretchSurfaceUncheckedNearest(src, srcrect, dst, dstrect);
    } else {
        result = SDL_StretchSurfaceUncheckedLinear(src, srcrect, dst, dstrect);
    }

    // We need to unlock the surfaces if they're locked
    if (dst_locked) {
        SDL_UnlockSurface(dst);
    }
    if (src_locked) {
        SDL_UnlockSurface(src);
    }

    return result;
}

#define PRECISION 7

#define FIXED_POINT(i) ((Uint32)(i) << 16)
#define SRC_INDEX(fp)  ((Uint32)(fp) >> 16)
#define INTEGER(fp)    ((Uint32)(fp) >> PRECISION)
#define FRAC(fp)       ((Uint32)((fp) >> (16 - PRECISION)) & ((1 << PRECISION) - 1))
#define FRAC_ZERO      0
#define FRAC_ONE       (1 << PRECISION)
#define FP_ONE         FIXED_POINT(1)

static void get_scaler_datas(int src_nb, int dst_nb, Sint64 *fp_start, int *fp_step, int *left_pad, int *right_pad)
{
    int step = FIXED_POINT(src_nb) / (dst_nb); // source step in fixed point
    int x0 = FP_ONE / 2;                       // dst first pixel center at 0.5 in fixed point
    Sint64 fp_sum;
    int i;
    // Use this code for perfect match with pixman
    Sint64 tmp[2];
    tmp[0] = (Sint64)step * (x0 >> 16);
    tmp[1] = (Sint64)step * (x0 & 0xFFFF);
    x0 = (int)(tmp[0] + ((tmp[1] + 0x8000) >> 16)); // x0 == (step + 1) / 2
    // -= 0.5, get back the pixel origin, in source coordinates
    x0 -= FP_ONE / 2;

    *fp_start = x0;
    *fp_step = step;
    *left_pad = 0;
    *right_pad = 0;

    fp_sum = x0;
    for (i = 0; i < dst_nb; i++) {
        if (fp_sum < 0) {
            *left_pad += 1;
        } else {
            int index = SRC_INDEX(fp_sum);
            if (index > src_nb - 2) {
                *right_pad += 1;
            }
        }
        fp_sum += step;
    }
}

typedef struct color_t
{
    Uint8 a;
    Uint8 b;
    Uint8 c;
    Uint8 d;
} color_t;

static SDL_INLINE void INTERPOL(const Uint32 *src_x0, const Uint32 *src_x1, int frac0, int frac1, Uint32 *dst)
{
    const color_t *c0 = (const color_t *)src_x0;
    const color_t *c1 = (const color_t *)src_x1;
    color_t *cx = (color_t *)dst;
    cx->a = (Uint8)INTEGER(frac1 * c0->a + frac0 * c1->a);
    cx->b = (Uint8)INTEGER(frac1 * c0->b + frac0 * c1->b);
    cx->c = (Uint8)INTEGER(frac1 * c0->c + frac0 * c1->c);
    cx->d = (Uint8)INTEGER(frac1 * c0->d + frac0 * c1->d);
}

static SDL_INLINE void INTERPOL_BILINEAR(const Uint32 *s0, const Uint32 *s1, int frac_w0, int frac_h0, int frac_h1, Uint32 *dst)
{
    Uint32 tmp[2];
    unsigned int frac_w1 = FRAC_ONE - frac_w0;

    // Vertical first, store to 'tmp'
    INTERPOL(s0, s1, frac_h0, frac_h1, tmp);
    INTERPOL(s0 + 1, s1 + 1, frac_h0, frac_h1, tmp + 1);

    // Horizontal, store to 'dst'
    INTERPOL(tmp, tmp + 1, frac_w0, (int)frac_w1, dst);
}

static bool scale_mat(const Uint32 *src, int src_w, int src_h, int src_pitch, Uint32 *dst, int dst_w, int dst_h, int dst_pitch)
{
    int i;
    Sint64 fp_sum_h;
    int fp_step_h, left_pad_h, right_pad_h;
    Sint64 fp_sum_w;
    int fp_step_w, left_pad_w, right_pad_w;
    Sint64 fp_sum_w_init;
    int left_pad_w_init, right_pad_w_init, dst_gap, middle_init;
    get_scaler_datas(src_h, dst_h, &fp_sum_h, &fp_step_h, &left_pad_h, &right_pad_h);
    get_scaler_datas(src_w, dst_w, &fp_sum_w, &fp_step_w, &left_pad_w, &right_pad_w);
    fp_sum_w_init = fp_sum_w + left_pad_w * fp_step_w;
    left_pad_w_init = left_pad_w;
    right_pad_w_init = right_pad_w;
    dst_gap = dst_pitch - 4 * dst_w;
    middle_init = dst_w - left_pad_w - right_pad_w;

    /* a 1-pixel wide/high source has no right neighbour: SDL3 reads
     * src_w - 2 == -1 there; clamp to a duplicate of the only column */
    Uint32 *edge = NULL;
    if (src_w < 2 || src_h < 2) {
        const int ew = SDL_max(src_w, 2), eh = SDL_max(src_h, 2);
        edge = (Uint32 *)SDL_malloc((size_t)ew * eh * 4);
        if (!edge) {
            return false;
        }
        for (int y = 0; y < eh; ++y) {
            for (int x = 0; x < ew; ++x) {
                edge[y * ew + x] = *(const Uint32 *)((const Uint8 *)src + (size_t)SDL_min(y, src_h - 1) * src_pitch + (size_t)SDL_min(x, src_w - 1) * 4);
            }
        }
        src = edge;
        src_pitch = ew * 4;
        src_w = ew;
        src_h = eh;
    }

    for (i = 0; i < dst_h; i++) {
        int index_h, frac_h0, frac_h1, middle;
        const Uint32 *src_h0, *src_h1;
        int no_padding;
        Uint64 incr_h0, incr_h1;

        no_padding = !(i < left_pad_h || i > dst_h - 1 - right_pad_h);
        index_h = SRC_INDEX(fp_sum_h);
        frac_h0 = FRAC(fp_sum_h);

        index_h = no_padding ? index_h : (i < left_pad_h ? 0 : src_h - 1);
        frac_h0 = no_padding ? frac_h0 : 0;
        incr_h1 = no_padding ? src_pitch : 0;
        incr_h0 = (Uint64)index_h * src_pitch;

        src_h0 = (const Uint32 *)((const Uint8 *)src + incr_h0);
        src_h1 = (const Uint32 *)((const Uint8 *)src_h0 + incr_h1);

        fp_sum_h += fp_step_h;

        frac_h1 = FRAC_ONE - frac_h0;
        fp_sum_w = fp_sum_w_init;
        right_pad_w = right_pad_w_init;
        left_pad_w = left_pad_w_init;
        middle = middle_init;

        while (left_pad_w--) {
            INTERPOL_BILINEAR(src_h0, src_h1, FRAC_ZERO, frac_h0, frac_h1, dst);
            dst += 1;
        }

        while (middle--) {
            const Uint32 *s_00_01;
            const Uint32 *s_10_11;
            int index_w = 4 * SRC_INDEX(fp_sum_w);
            int frac_w = FRAC(fp_sum_w);
            fp_sum_w += fp_step_w;

            s_00_01 = (const Uint32 *)((const Uint8 *)src_h0 + index_w);
            s_10_11 = (const Uint32 *)((const Uint8 *)src_h1 + index_w);

            INTERPOL_BILINEAR(s_00_01, s_10_11, frac_w, frac_h0, frac_h1, dst);

            dst += 1;
        }

        while (right_pad_w--) {
            int index_w = 4 * (src_w - 2);
            const Uint32 *s_00_01 = (const Uint32 *)((const Uint8 *)src_h0 + index_w);
            const Uint32 *s_10_11 = (const Uint32 *)((const Uint8 *)src_h1 + index_w);
            INTERPOL_BILINEAR(s_00_01, s_10_11, FRAC_ONE, frac_h0, frac_h1, dst);
            dst += 1;
        }
        dst = (Uint32 *)((Uint8 *)dst + dst_gap);
    }
    SDL_free(edge);
    return true;
}

static bool SDL_StretchSurfaceUncheckedLinear(SDL_Surface *s, const SDL_Rect *srcrect, SDL_Surface *d, const SDL_Rect *dstrect)
{
    int src_pitch = s->pitch;
    int dst_pitch = d->pitch;
    const Uint32 *src = (const Uint32 *)((const Uint8 *)s->pixels + srcrect->x * 4 + srcrect->y * src_pitch);
    Uint32 *dst = (Uint32 *)((Uint8 *)d->pixels + dstrect->x * 4 + dstrect->y * dst_pitch);
    return scale_mat(src, srcrect->w, srcrect->h, src_pitch, dst, dstrect->w, dstrect->h, dst_pitch);
}

static bool SDL_StretchSurfaceUncheckedNearest(SDL_Surface *s, const SDL_Rect *srcrect, SDL_Surface *d, const SDL_Rect *dstrect)
{
    const int src_w = srcrect->w, src_h = srcrect->h;
    const int dst_w = dstrect->w, dst_h = dstrect->h;
    const int src_pitch = s->pitch, dst_pitch = d->pitch;
    const int bpp = SDL_BYTESPERPIXEL(d->format);
    const Uint8 *src_ptr = (const Uint8 *)s->pixels + srcrect->x * bpp + srcrect->y * src_pitch;
    Uint8 *dst = (Uint8 *)d->pixels + dstrect->x * bpp + dstrect->y * dst_pitch;
    const Uint64 incy = ((Uint64)src_h << 16) / dst_h;
    const Uint64 incx = ((Uint64)src_w << 16) / dst_w;
    Uint64 posy = incy / 2;

    for (int i = 0; i < dst_h; i++) {
        const Uint8 *src_h0 = src_ptr + (posy >> 16) * src_pitch;
        Uint8 *out = dst;
        Uint64 posx = incx / 2;
        posy += incy;
        for (int n = 0; n < dst_w; ++n) {
            const Uint8 *p = src_h0 + bpp * (posx >> 16);
            posx += incx;
            switch (bpp) {
            case 4:
                *(Uint32 *)out = *(const Uint32 *)p;
                break;
            case 2:
                *(Uint16 *)out = *(const Uint16 *)p;
                break;
            case 3:
                out[0] = p[0];
                out[1] = p[1];
                out[2] = p[2];
                break;
            default:
                *out = *p;
                break;
            }
            out += bpp;
        }
        dst += dst_pitch;
    }
    return true;
}
