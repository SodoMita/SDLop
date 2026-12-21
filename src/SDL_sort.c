/* SDLop - sorting (SDL_qsort, SDL_stdinc.h). Split from SDL_stdlib.c. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "internal/sdlop_internal.h"

#include <ctype.h>
#include <errno.h>
#ifndef SDLOP_HAVE_ICONV
#  if !defined(_WIN32) && defined(__has_include)
#    if __has_include(<iconv.h>)
#      define SDLOP_HAVE_ICONV 1
#    else
#      define SDLOP_HAVE_ICONV 0
#    endif
#  else
#    define SDLOP_HAVE_ICONV 0
#  endif
#endif
#if !defined(_WIN32) && SDLOP_HAVE_ICONV
#ifndef SDL_USE_LIBICONV
/* FreeBSD: use base iconv rather than ports libiconv unless requested */
#define LIBICONV_PLUG 1
#endif
#include <iconv.h>
#endif
#include <math.h>
#include <stdarg.h>
#include <stddef.h>
#include <wchar.h>
#include <wctype.h>

/* SDL_stdinc.h maps these to the libc names; we define the real symbols */
#undef SDL_memcpy
#undef SDL_memmove
#undef SDL_memset

#ifndef _WIN32
/* MinGW defines `environ` as a macro over its CRT's __imp_environ, so
 * declaring it here trips clang's -Winconsistent-dllimport. The Win32
 * environment is read through the CRT instead (see SDLOP_EnvironmentQuit). */
extern char **environ;
#endif

/* ------------------------------------------------------------------ */
/* Sorting                                                             */
/* ------------------------------------------------------------------ */

void SDL_qsort(void *base, size_t nmemb, size_t size, SDL_CompareCallback compare)
{
    if (base && compare && size) {
        qsort(base, nmemb, size, compare);
    }
}

#if !defined(SDLOP_WEB)
typedef struct
{
    SDL_CompareCallback_r compare;
    void *userdata;
} QsortCtx;

static int qsort_r_tramp(const void *a, const void *b, void *arg)
{
    QsortCtx *ctx = (QsortCtx *)arg;
    return ctx->compare(ctx->userdata, a, b);
}
#else
/* wasi-libc has no qsort_r(): an in-place quicksort does the same job (SDL3
 * carries a fallback for the same reason).
 *
 * The partition is three-way - smaller than, equal to and greater than the
 * pivot - and the pivot is a copy of an element rather than one of the
 * elements being moved. A two-way partition cannot get past a run of equal
 * keys: every element lands on the same side of the pivot and the recursion
 * shrinks by one element per pass, so sorting 10k copies of the same int does
 * ~50M comparisons instead of ~10k. */
static void web_qsort_swap(char *a, char *b, size_t size)
{
    size_t i;
    for (i = 0; i < size; i++) {
        const char t = a[i];
        a[i] = b[i];
        b[i] = t;
    }
}

static void web_qsort_r_rec(char *a, size_t nmemb, size_t size,
                            SDL_CompareCallback_r compare, void *userdata, char *pivot)
{
    while (nmemb > 1) {
        char *lo = a;
        char *mid = a + (nmemb / 2) * size;
        char *hi = a + (nmemb - 1) * size;
        /* median of three, so a sorted or reversed run does not hand the
         * extreme element to the partition */
        if (compare(userdata, lo, mid) > 0) {
            web_qsort_swap(lo, mid, size);
        }
        if (compare(userdata, mid, hi) > 0) {
            web_qsort_swap(mid, hi, size);
            if (compare(userdata, lo, mid) > 0) {
                web_qsort_swap(lo, mid, size);
            }
        }
        SDL_memcpy(pivot, mid, size);

        size_t lt = 0;      /* [0, lt)   smaller than the pivot */
        size_t i = 0;       /* [lt, i)   equal to the pivot */
        size_t gt = nmemb;  /* [gt, n)   greater than the pivot */
        while (i < gt) {
            char *elem = a + i * size;
            const int c = compare(userdata, elem, pivot);
            if (c < 0) {
                if (i != lt) {
                    web_qsort_swap(elem, a + lt * size, size);
                }
                lt++;
                i++;
            } else if (c > 0) {
                gt--;
                if (i != gt) {
                    web_qsort_swap(elem, a + gt * size, size);
                }
            } else {
                i++;
            }
        }
        /* [lt, gt) are all equal to the pivot and are in place already */
        const size_t left_count = lt;
        const size_t right_count = nmemb - gt;
        if (left_count < right_count) {
            web_qsort_r_rec(a, left_count, size, compare, userdata, pivot);
            a += gt * size;
            nmemb = right_count;
        } else {
            web_qsort_r_rec(a + gt * size, right_count, size, compare, userdata, pivot);
            nmemb = left_count;
        }
    }
}

static void web_qsort_r(void *base, size_t nmemb, size_t size, SDL_CompareCallback_r compare, void *userdata)
{
    char stack_pivot[64];
    char *pivot = stack_pivot;

    if (nmemb < 2) {
        return;
    }
    if (size > sizeof(stack_pivot)) {
        pivot = (char *)SDL_malloc(size);
        if (!pivot) {
            /* no room for a pivot copy: an insertion sort is still correct,
             * just slow, and it only happens when memory is gone */
            char *a = (char *)base;
            for (size_t i = 1; i < nmemb; i++) {
                for (size_t j = i; j > 0 && compare(userdata, a + (j - 1) * size, a + j * size) > 0; j--) {
                    web_qsort_swap(a + (j - 1) * size, a + j * size, size);
                }
            }
            return;
        }
    }
    web_qsort_r_rec((char *)base, nmemb, size, compare, userdata, pivot);
    if (pivot != stack_pivot) {
        SDL_free(pivot);
    }
}
#endif

void SDL_qsort_r(void *base, size_t nmemb, size_t size, SDL_CompareCallback_r compare, void *userdata)
{
    if (base && compare && size) {
#if defined(SDLOP_WEB)
        web_qsort_r(base, nmemb, size, compare, userdata);
#else
        QsortCtx ctx = { compare, userdata };
        qsort_r(base, nmemb, size, qsort_r_tramp, &ctx);
#endif
    }
}

void *SDL_bsearch_r(const void *key, const void *base, size_t nmemb, size_t size,
                    SDL_CompareCallback_r compare, void *userdata)
{
    if (!key || !base || !compare || !size) {
        return NULL;
    }
    size_t lo = 0, hi = nmemb;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        const void *elem = (const char *)base + mid * size;
        int r = compare(userdata, key, elem);
        if (r < 0) {
            hi = mid;
        } else if (r > 0) {
            lo = mid + 1;
        } else {
            return (void *)elem;
        }
    }
    return NULL;
}

static int SDLCALL bsearch_tramp(void *userdata, const void *a, const void *b)
{
    return ((SDL_CompareCallback)(SDL_FunctionPointer)userdata)(a, b);
}

void *SDL_bsearch(const void *key, const void *base, size_t nmemb, size_t size, SDL_CompareCallback compare)
{
    if (!compare) {
        return NULL;
    }
    return SDL_bsearch_r(key, base, nmemb, size, bsearch_tramp, (void *)(SDL_FunctionPointer)compare);
}
