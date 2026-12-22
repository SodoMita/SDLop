/*
  SDLop - SDL_stdinc.h runtime: ctype, math and libc forwarders.
  Memory lives in SDL_malloc.c, sorting in SDL_qsort.c, pseudo-random
  numbers in SDL_random.c, checksums/hashes in SDL_crc.c, strings/
  UTF-8/printf in SDL_string.c, iconv in SDL_iconv.c (SDL3 src/stdlib
  layout).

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

