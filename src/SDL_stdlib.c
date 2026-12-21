/*
  SDLop - SDL_stdinc.h runtime: memory, ctype, math, environment, sorting,
  pseudo-random numbers and checksums. Strings/UTF-8/printf live in
  SDL_string.c, iconv in SDL_iconv.c (SDL3 src/stdlib layout).

  Thin wrappers over the C library wherever libc already has SDL3's exact
  semantics; the rest (ASCII-only ctype, strl*, UTF-8 stepping, the LCG of
  SDL_rand, crc16/crc32/murmur3, SDL_Environment) follows SDL3's
  src/stdlib so results are bit-identical to stock SDL3.

  Parts adapted from SDL3 (src/stdlib/SDL_string.c, SDL_random.c,
  SDL_crc16.c, SDL_crc32.c, SDL_murmur3.c, SDL_iconv.c),
  Copyright (C) 1997-2026 Sam Lantinga, zlib license.

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/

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
/* Memory                                                              */
/* ------------------------------------------------------------------ */

static void *SDLCALL real_malloc(size_t size) { return malloc(size); }
static void *SDLCALL real_calloc(size_t n, size_t size) { return calloc(n, size); }
static void *SDLCALL real_realloc(void *mem, size_t size) { return realloc(mem, size); }
static void SDLCALL real_free(void *mem) { free(mem); }

static struct
{
    SDL_malloc_func malloc_func;
    SDL_calloc_func calloc_func;
    SDL_realloc_func realloc_func;
    SDL_free_func free_func;
} s_mem = { real_malloc, real_calloc, real_realloc, real_free };

void *SDL_malloc(size_t size)
{
    if (!size) {
        size = 1; /* SDL3: never returns NULL for 0 bytes */
    }
    void *mem = s_mem.malloc_func(size);
    if (!mem) {
        SDL_OutOfMemory();
    }
    return mem;
}

void *SDL_calloc(size_t nmemb, size_t size)
{
    if (!nmemb || !size) {
        nmemb = size = 1;
    }
    void *mem = s_mem.calloc_func(nmemb, size);
    if (!mem) {
        SDL_OutOfMemory();
    }
    return mem;
}

void *SDL_realloc(void *mem, size_t size)
{
    if (!size) {
        size = 1;
    }
    void *r = s_mem.realloc_func(mem, size);
    if (!r) {
        SDL_OutOfMemory();
    }
    return r;
}

void SDL_free(void *mem)
{
    if (mem) {
        s_mem.free_func(mem);
    }
}

void SDL_GetOriginalMemoryFunctions(SDL_malloc_func *malloc_func, SDL_calloc_func *calloc_func,
                                    SDL_realloc_func *realloc_func, SDL_free_func *free_func)
{
    if (malloc_func) *malloc_func = real_malloc;
    if (calloc_func) *calloc_func = real_calloc;
    if (realloc_func) *realloc_func = real_realloc;
    if (free_func) *free_func = real_free;
}

void SDL_GetMemoryFunctions(SDL_malloc_func *malloc_func, SDL_calloc_func *calloc_func,
                            SDL_realloc_func *realloc_func, SDL_free_func *free_func)
{
    if (malloc_func) *malloc_func = s_mem.malloc_func;
    if (calloc_func) *calloc_func = s_mem.calloc_func;
    if (realloc_func) *realloc_func = s_mem.realloc_func;
    if (free_func) *free_func = s_mem.free_func;
}

bool SDL_SetMemoryFunctions(SDL_malloc_func malloc_func, SDL_calloc_func calloc_func,
                            SDL_realloc_func realloc_func, SDL_free_func free_func)
{
    if (!malloc_func) return SDL_InvalidParamError("malloc_func");
    if (!calloc_func) return SDL_InvalidParamError("calloc_func");
    if (!realloc_func) return SDL_InvalidParamError("realloc_func");
    if (!free_func) return SDL_InvalidParamError("free_func");
    s_mem.malloc_func = malloc_func;
    s_mem.calloc_func = calloc_func;
    s_mem.realloc_func = realloc_func;
    s_mem.free_func = free_func;
    return true;
}

int SDL_GetNumAllocations(void)
{
    return -1; /* allocation tracking is not compiled in (same as SDL3 release builds) */
}

void *SDL_aligned_alloc(size_t alignment, size_t size)
{
    /* SDL3 layout: over-allocate through SDL_malloc, store the original
     * pointer just below the aligned block (so SDL_SetMemoryFunctions
     * allocators work and SDL_aligned_free pairs with them). */
    if (alignment < sizeof(void *)) {
        alignment = sizeof(void *);
    }
    if ((alignment & (alignment - 1)) != 0) {
        SDL_SetError("alignment must be a power of two");
        return NULL;
    }
    size_t padding = alignment - (size % alignment);
    if (padding == alignment) {
        padding = 0;
    }
    size_t total;
#ifdef _MSC_VER
    /* MSVC has no __builtin_add_overflow; <intsafe.h> equivalents are not
       usable from C. Both operands are size_t, so the sum wrapped exactly
       when it came out smaller than either addend. */
    total = size + padding;
    if (total < size) {
        SDL_OutOfMemory();
        return NULL;
    }
    {
        const size_t extra = alignment + sizeof(void *);
        const size_t prev = total;
        total += extra;
        if (total < prev) {
            SDL_OutOfMemory();
            return NULL;
        }
    }
#else
    if (__builtin_add_overflow(size, padding, &total) ||
        __builtin_add_overflow(total, alignment + sizeof(void *), &total)) {
        SDL_OutOfMemory();
        return NULL;
    }
#endif
    Uint8 *original = (Uint8 *)SDL_malloc(total);
    if (!original) {
        return NULL;
    }
    uintptr_t addr = ((uintptr_t)original + sizeof(void *) + alignment - 1) & ~(uintptr_t)(alignment - 1);
    ((void **)addr)[-1] = original;
    return (void *)addr;
}

void SDL_aligned_free(void *mem)
{
    if (mem) {
        SDL_free(((void **)mem)[-1]);
    }
}

void *SDL_memcpy(void *dst, const void *src, size_t len)
{
    return memcpy(dst, src, len);
}

void *SDL_memmove(void *dst, const void *src, size_t len)
{
    return memmove(dst, src, len);
}

void *SDL_memset(void *dst, int c, size_t len)
{
    return memset(dst, c, len);
}

void *SDL_memset4(void *dst, Uint32 val, size_t dwords)
{
    Uint32 *p = (Uint32 *)dst;
    for (size_t i = 0; i < dwords; i++) {
        p[i] = val;
    }
    return dst;
}

/* ------------------------------------------------------------------ */
/* ctype: ASCII only, locale independent (SDL3 semantics)              */
/* ------------------------------------------------------------------ */

int SDL_isalpha(int x) { return ((x >= 'A') && (x <= 'Z')) || ((x >= 'a') && (x <= 'z')); }
int SDL_isdigit(int x) { return (x >= '0') && (x <= '9'); }
int SDL_isalnum(int x) { return SDL_isalpha(x) || SDL_isdigit(x); }
int SDL_isxdigit(int x) { return SDL_isdigit(x) || ((x >= 'A') && (x <= 'F')) || ((x >= 'a') && (x <= 'f')); }
int SDL_isblank(int x) { return (x == ' ') || (x == '\t'); }
int SDL_iscntrl(int x) { return ((x >= 0) && (x <= 31)) || (x == 127); }
int SDL_isspace(int x) { return (x == ' ') || ((x >= '\t') && (x <= '\r')); }
int SDL_isupper(int x) { return (x >= 'A') && (x <= 'Z'); }
int SDL_islower(int x) { return (x >= 'a') && (x <= 'z'); }
int SDL_isprint(int x) { return (x >= ' ') && (x < '\x7f'); }
int SDL_isgraph(int x) { return SDL_isprint(x) && (x != ' '); }
int SDL_ispunct(int x) { return SDL_isgraph(x) && !SDL_isalnum(x); }
int SDL_toupper(int x) { return SDL_islower(x) ? (x - 'a' + 'A') : x; }
int SDL_tolower(int x) { return SDL_isupper(x) ? (x - 'A' + 'a') : x; }

/* ------------------------------------------------------------------ */
/* libc forwarders (identical semantics)                               */
/* ------------------------------------------------------------------ */

int SDL_abs(int x)
{
    return abs(x);
}

int SDL_memcmp(const void *s1, const void *s2, size_t len)
{
    return memcmp(s1, s2, len);
}

size_t SDL_wcslen(const wchar_t *wstr)
{
    return wcslen(wstr);
}

size_t SDL_wcsnlen(const wchar_t *wstr, size_t maxlen)
{
    return wcsnlen(wstr, maxlen);
}

int SDL_wcscmp(const wchar_t *str1, const wchar_t *str2)
{
    return wcscmp(str1, str2);
}

int SDL_wcsncmp(const wchar_t *str1, const wchar_t *str2, size_t maxlen)
{
    return wcsncmp(str1, str2, maxlen);
}

int SDL_wcscasecmp(const wchar_t *str1, const wchar_t *str2)
{
    return wcscasecmp(str1, str2);
}

int SDL_wcsncasecmp(const wchar_t *str1, const wchar_t *str2, size_t maxlen)
{
    return wcsncasecmp(str1, str2, maxlen);
}

long SDL_wcstol(const wchar_t *str, wchar_t **endp, int base)
{
    return wcstol(str, endp, base);
}

size_t SDL_strlen(const char *str)
{
    return strlen(str);
}

size_t SDL_strnlen(const char *str, size_t maxlen)
{
    return strnlen(str, maxlen);
}

char * SDL_strstr(const char *haystack, const char *needle)
{
    return (char *)strstr(haystack, needle);
}

char * SDL_strcasestr(const char *haystack, const char *needle)
{
    return (char *)strcasestr(haystack, needle);
}

char * SDL_strtok_r(char *str, const char *delim, char **saveptr)
{
#ifdef _MSC_VER
    /* strtok_r is POSIX; the MSVC spelling is strtok_s with the same
       signature (str, delim, context). */
    return strtok_s(str, delim, saveptr);
#else
    return strtok_r(str, delim, saveptr);
#endif
}

int SDL_atoi(const char *str)
{
    return atoi(str);
}

double SDL_atof(const char *str)
{
    return atof(str);
}

long SDL_strtol(const char *str, char **endp, int base)
{
    return strtol(str, endp, base);
}

unsigned long SDL_strtoul(const char *str, char **endp, int base)
{
    return strtoul(str, endp, base);
}

long long SDL_strtoll(const char *str, char **endp, int base)
{
    return strtoll(str, endp, base);
}

unsigned long long SDL_strtoull(const char *str, char **endp, int base)
{
    return strtoull(str, endp, base);
}

double SDL_strtod(const char *str, char **endp)
{
    return strtod(str, endp);
}

int SDL_strcmp(const char *str1, const char *str2)
{
    return strcmp(str1, str2);
}

int SDL_strncmp(const char *str1, const char *str2, size_t maxlen)
{
    return strncmp(str1, str2, maxlen);
}

int SDL_strcasecmp(const char *str1, const char *str2)
{
    return strcasecmp(str1, str2);
}

int SDL_strncasecmp(const char *str1, const char *str2, size_t maxlen)
{
    return strncasecmp(str1, str2, maxlen);
}

char * SDL_strpbrk(const char *str, const char *breakset)
{
    return (char *)strpbrk(str, breakset);
}

int SDL_vsscanf(const char *text, const char *fmt, va_list ap)
{
    return vsscanf(text, fmt, ap);
}

double SDL_acos(double x)
{
    return acos(x);
}

float SDL_acosf(float x)
{
    return acosf(x);
}

double SDL_asin(double x)
{
    return asin(x);
}

float SDL_asinf(float x)
{
    return asinf(x);
}

double SDL_atan(double x)
{
    return atan(x);
}

float SDL_atanf(float x)
{
    return atanf(x);
}

double SDL_atan2(double y, double x)
{
    return atan2(y, x);
}

float SDL_atan2f(float y, float x)
{
    return atan2f(y, x);
}

double SDL_ceil(double x)
{
    return ceil(x);
}

float SDL_ceilf(float x)
{
    return ceilf(x);
}

double SDL_copysign(double x, double y)
{
    return copysign(x, y);
}

float SDL_copysignf(float x, float y)
{
    return copysignf(x, y);
}

double SDL_cos(double x)
{
    return cos(x);
}

float SDL_cosf(float x)
{
    return cosf(x);
}

double SDL_exp(double x)
{
    return exp(x);
}

float SDL_expf(float x)
{
    return expf(x);
}

double SDL_fabs(double x)
{
    return fabs(x);
}

float SDL_fabsf(float x)
{
    return fabsf(x);
}

double SDL_floor(double x)
{
    return floor(x);
}

float SDL_floorf(float x)
{
    return floorf(x);
}

double SDL_trunc(double x)
{
    return trunc(x);
}

float SDL_truncf(float x)
{
    return truncf(x);
}

double SDL_fmod(double x, double y)
{
    return fmod(x, y);
}

float SDL_fmodf(float x, float y)
{
    return fmodf(x, y);
}

double SDL_log(double x)
{
    return log(x);
}

float SDL_logf(float x)
{
    return logf(x);
}

double SDL_log10(double x)
{
    return log10(x);
}

float SDL_log10f(float x)
{
    return log10f(x);
}

double SDL_modf(double x, double *y)
{
    return modf(x, y);
}

float SDL_modff(float x, float *y)
{
    return modff(x, y);
}

double SDL_pow(double x, double y)
{
    return pow(x, y);
}

float SDL_powf(float x, float y)
{
    return powf(x, y);
}

double SDL_round(double x)
{
    return round(x);
}

float SDL_roundf(float x)
{
    return roundf(x);
}

long SDL_lround(double x)
{
    return lround(x);
}

long SDL_lroundf(float x)
{
    return lroundf(x);
}

double SDL_scalbn(double x, int n)
{
    return scalbn(x, n);
}

float SDL_scalbnf(float x, int n)
{
    return scalbnf(x, n);
}

double SDL_sin(double x)
{
    return sin(x);
}

float SDL_sinf(float x)
{
    return sinf(x);
}

double SDL_sqrt(double x)
{
    return sqrt(x);
}

float SDL_sqrtf(float x)
{
    return sqrtf(x);
}

double SDL_tan(double x)
{
    return tan(x);
}

float SDL_tanf(float x)
{
    return tanf(x);
}

int SDL_isinf(double x) { return isinf(x); }
int SDL_isinff(float x) { return isinf(x); }
int SDL_isnan(double x) { return isnan(x); }
int SDL_isnanf(float x) { return isnan(x); }

char *SDL_strchr(const char *str, int c) { return (char *)strchr(str, c); }
char *SDL_strrchr(const char *str, int c) { return (char *)strrchr(str, c); }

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

/* ------------------------------------------------------------------ */
/* Pseudo-random numbers (SDL3's LCG: same sequences for same seeds)   */
/* ------------------------------------------------------------------ */

static Uint64 SDL_rand_state;
static bool SDL_rand_initialized;

void SDL_srand(Uint64 seed)
{
    if (!seed) {
        seed = SDL_GetPerformanceCounter();
    }
    SDL_rand_state = seed;
    SDL_rand_initialized = true;
}

Uint32 SDL_rand_bits_r(Uint64 *state)
{
    if (!state) {
        return 0;
    }
    *state = *state * 0xff1cd035ul + 0x05;
    return (Uint32)(*state >> 32);
}

Sint32 SDL_rand_r(Uint64 *state, Sint32 n)
{
    if (n < 0) {
        return 0;
    }
    Uint64 val = (Uint64)SDL_rand_bits_r(state) * (Uint64)n;
    return (Sint32)(val >> 32);
}

float SDL_randf_r(Uint64 *state)
{
    return (float)(SDL_rand_bits_r(state) >> (32 - 24)) * 0x1p-24f;
}

Sint32 SDL_rand(Sint32 n)
{
    if (!SDL_rand_initialized) {
        SDL_srand(0);
    }
    return SDL_rand_r(&SDL_rand_state, n);
}

float SDL_randf(void)
{
    if (!SDL_rand_initialized) {
        SDL_srand(0);
    }
    return SDL_randf_r(&SDL_rand_state);
}

Uint32 SDL_rand_bits(void)
{
    if (!SDL_rand_initialized) {
        SDL_srand(0);
    }
    return SDL_rand_bits_r(&SDL_rand_state);
}

/* ------------------------------------------------------------------ */
/* Checksums / hashes (SDL3 algorithms, do not change)                 */
/* ------------------------------------------------------------------ */

static Uint16 crc16_for_byte(Uint8 r)
{
    Uint16 crc = 0;
    for (int i = 0; i < 8; ++i) {
        crc = (Uint16)((((crc ^ r) & 1) ? 0xA001 : 0) ^ (crc >> 1));
        r >>= 1;
    }
    return crc;
}

Uint16 SDL_crc16(Uint16 crc, const void *data, size_t len)
{
    for (size_t i = 0; i < len; ++i) {
        crc = (Uint16)(crc16_for_byte((Uint8)crc ^ ((const Uint8 *)data)[i]) ^ (crc >> 8));
    }
    return crc;
}

static Uint32 crc32_for_byte(Uint32 r)
{
    for (int i = 0; i < 8; ++i) {
        r = ((r & 1) ? 0 : (Uint32)0xEDB88320L) ^ (r >> 1);
    }
    return r ^ (Uint32)0xFF000000L;
}

Uint32 SDL_crc32(Uint32 crc, const void *data, size_t len)
{
    for (size_t i = 0; i < len; ++i) {
        crc = crc32_for_byte((Uint8)crc ^ ((const Uint8 *)data)[i]) ^ (crc >> 8);
    }
    return crc;
}

static inline Uint32 murmur_32_scramble(Uint32 k)
{
    k *= 0xcc9e2d51;
    k = (k << 15) | (k >> 17);
    k *= 0x1b873593;
    return k;
}

Uint32 SDL_murmur3_32(const void *data, size_t len, Uint32 seed)
{
    const Uint8 *bytes = (const Uint8 *)data;
    Uint32 hash = seed;
    Uint32 k;
    for (size_t i = len >> 2; i--;) {
        memcpy(&k, bytes, sizeof(Uint32));
        k = SDL_Swap32LE(k);
        bytes += sizeof(Uint32);
        hash ^= murmur_32_scramble(k);
        hash = (hash << 13) | (hash >> 19);
        hash = hash * 5 + 0xe6546b64;
    }
    size_t left = (len & 3);
    if (left) {
        k = 0;
        for (size_t i = left; i--;) {
            k <<= 8;
            k |= bytes[i];
        }
        hash ^= murmur_32_scramble(k);
    }
    hash ^= (Uint32)len;
    hash ^= hash >> 16;
    hash *= 0x85ebca6b;
    hash ^= hash >> 13;
    hash *= 0xc2b2ae35;
    hash ^= hash >> 16;
    return hash;
}

/* ------------------------------------------------------------------ */
/* Environment                                                         */
/* ------------------------------------------------------------------ */

struct SDL_Environment
{
    SDLOP_MUTEX_T lock;
    char **vars;   /* "name=value", owned */
    int count, capacity;
};

static SDL_Environment *SDL_environment;
static SDLOP_ONCE_T env_once = SDLOP_ONCE_INIT;

static int env_find(SDL_Environment *env, const char *name, size_t namelen)
{
    for (int i = 0; i < env->count; i++) {
        if (strncmp(env->vars[i], name, namelen) == 0 && env->vars[i][namelen] == '=') {
            return i;
        }
    }
    return -1;
}

static bool env_put(SDL_Environment *env, const char *name, const char *value, bool overwrite)
{
    size_t namelen = strlen(name);
    int idx = env_find(env, name, namelen);
    if (idx >= 0 && !overwrite) {
        return true;
    }
    size_t vlen = strlen(value);
    char *s = (char *)SDL_malloc(namelen + vlen + 2);
    if (!s) {
        return false;
    }
    memcpy(s, name, namelen);
    s[namelen] = '=';
    memcpy(s + namelen + 1, value, vlen + 1);
    if (idx >= 0) {
        SDL_free(env->vars[idx]);
        env->vars[idx] = s;
        return true;
    }
    if (env->count == env->capacity) {
        int cap = env->capacity ? env->capacity * 2 : 64;
        char **nv = (char **)SDL_realloc(env->vars, (size_t)cap * sizeof(char *));
        if (!nv) {
            SDL_free(s);
            return false;
        }
        env->vars = nv;
        env->capacity = cap;
    }
    env->vars[env->count++] = s;
    return true;
}

SDL_Environment *SDL_CreateEnvironment(bool populated)
{
    SDL_Environment *env = (SDL_Environment *)SDL_calloc(1, sizeof(*env));
    if (!env) {
        return NULL;
    }
    SDLOP_MUTEX_INIT_PLAIN(&env->lock);
    if (populated && environ) {
        for (char **e = environ; *e; e++) {
            const char *eq = strchr(*e, '=');
            if (!eq || eq == *e) {
                continue;
            }
            char *name = SDL_strndup(*e, (size_t)(eq - *e));
            if (name) {
                env_put(env, name, eq + 1, false);
                SDL_free(name);
            }
        }
    }
    return env;
}

static void env_init_once(void)
{
    SDL_environment = SDL_CreateEnvironment(true);
}

SDL_Environment *SDL_GetEnvironment(void)
{
    SDLOP_ONCE(&env_once, env_init_once);
    return SDL_environment;
}

const char *SDL_GetEnvironmentVariable(SDL_Environment *env, const char *name)
{
    if (!env) {
        SDL_InvalidParamError("env");
        return NULL;
    }
    if (!name || !*name) {
        return NULL;
    }
    const char *result = NULL;
    SDLOP_MUTEX_LOCK(&env->lock);
    int idx = env_find(env, name, strlen(name));
    if (idx >= 0) {
        /* SDL3: valid until the variable changes (we keep the string alive
         * in a per-thread-unsafe way, same as SDL3's documented contract) */
        result = env->vars[idx] + strlen(name) + 1;
    }
    SDLOP_MUTEX_UNLOCK(&env->lock);
    return result;
}

char **SDL_GetEnvironmentVariables(SDL_Environment *env)
{
    if (!env) {
        SDL_InvalidParamError("env");
        return NULL;
    }
    SDLOP_MUTEX_LOCK(&env->lock);
    size_t size = (size_t)(env->count + 1) * sizeof(char *);
    for (int i = 0; i < env->count; i++) {
        size += strlen(env->vars[i]) + 1;
    }
    char **result = (char **)SDL_malloc(size);
    if (result) {
        char *strings = (char *)(result + env->count + 1);
        for (int i = 0; i < env->count; i++) {
            size_t len = strlen(env->vars[i]) + 1;
            memcpy(strings, env->vars[i], len);
            result[i] = strings;
            strings += len;
        }
        result[env->count] = NULL;
    }
    SDLOP_MUTEX_UNLOCK(&env->lock);
    return result;
}

bool SDL_SetEnvironmentVariable(SDL_Environment *env, const char *name, const char *value, bool overwrite)
{
    if (!env) {
        return SDL_InvalidParamError("env");
    }
    if (!name || !*name || strchr(name, '=')) {
        return SDL_InvalidParamError("name");
    }
    if (!value) {
        return SDL_InvalidParamError("value");
    }
    SDLOP_MUTEX_LOCK(&env->lock);
    bool ok = env_put(env, name, value, overwrite);
    SDLOP_MUTEX_UNLOCK(&env->lock);
    return ok;
}

bool SDL_UnsetEnvironmentVariable(SDL_Environment *env, const char *name)
{
    if (!env) {
        return SDL_InvalidParamError("env");
    }
    if (!name || !*name || strchr(name, '=')) {
        return SDL_InvalidParamError("name");
    }
    SDLOP_MUTEX_LOCK(&env->lock);
    int idx = env_find(env, name, strlen(name));
    if (idx >= 0) {
        SDL_free(env->vars[idx]);
        env->vars[idx] = env->vars[--env->count];
    }
    SDLOP_MUTEX_UNLOCK(&env->lock);
    return true;
}

void SDL_DestroyEnvironment(SDL_Environment *env)
{
    if (!env || env == SDL_environment) {
        return;
    }
    for (int i = 0; i < env->count; i++) {
        SDL_free(env->vars[i]);
    }
    SDL_free(env->vars);
    SDLOP_MUTEX_DESTROY(&env->lock);
    SDL_free(env);
}

/* SDL_Quit() hook: rebuild the process-wide environment block on the next
 * SDL_Init() so it re-snapshots the real environment (utils b0e7d28 moved
 * this to SDL_getenv.c; PR4 keeps the environment in SDL_stdlib.c). */
void SDLOP_EnvironmentQuit(void)
{
    SDL_Environment *env = SDL_environment;

    if (env) {
        SDL_environment = NULL;
        /* SDL_DestroyEnvironment refuses to destroy the global env (it
           compares against the global pointer), so tear it down by hand. */
        for (int i = 0; i < env->count; i++) {
            SDL_free(env->vars[i]);
        }
        SDL_free(env->vars);
        SDLOP_MUTEX_DESTROY(&env->lock);
        SDL_free(env);
    }

    env_once = (SDLOP_ONCE_T)SDLOP_ONCE_INIT;
}

const char *SDL_getenv(const char *name)
{
    return SDL_GetEnvironmentVariable(SDL_GetEnvironment(), name);
}

const char *SDL_getenv_unsafe(const char *name)
{
    if (!name || !*name) {
        return NULL;
    }
    return getenv(name);
}

int SDL_setenv_unsafe(const char *name, const char *value, int overwrite)
{
    if (!name || !*name || strchr(name, '=') || !value) {
        return -1;
    }
    if (SDL_environment) {
        SDL_SetEnvironmentVariable(SDL_environment, name, value, overwrite != 0);
    }
    return setenv(name, value, overwrite);
}

int SDL_unsetenv_unsafe(const char *name)
{
    if (!name || !*name || strchr(name, '=')) {
        return -1;
    }
    if (SDL_environment) {
        SDL_UnsetEnvironmentVariable(SDL_environment, name);
    }
    return unsetenv(name);
}
