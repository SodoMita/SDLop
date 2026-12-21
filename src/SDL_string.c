/* SDLop - strings, UTF-8, printf/scanf (SDL_stdinc.h). Split from
   SDL_stdlib.c at its section banners so each part compiles alone. */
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
/* Strings                                                             */
/* ------------------------------------------------------------------ */

size_t SDL_strlcpy(char *dst, const char *src, size_t maxlen)
{
    size_t srclen = strlen(src);
    if (maxlen > 0) {
        size_t len = SDL_min(srclen, maxlen - 1);
        memcpy(dst, src, len);
        dst[len] = '\0';
    }
    return srclen;
}

size_t SDL_strlcat(char *dst, const char *src, size_t maxlen)
{
    size_t dstlen = strlen(dst);
    size_t srclen = strlen(src);
    if (dstlen < maxlen) {
        SDL_strlcpy(dst + dstlen, src, maxlen - dstlen);
    }
    return dstlen + srclen;
}

#define UTF8_IsLeadByte(c)     ((c) >= 0xC0 && (c) <= 0xF4)
#define UTF8_IsTrailingByte(c) ((c) >= 0x80 && (c) <= 0xBF)

static size_t UTF8_GetTrailingBytes(unsigned char c)
{
    if (c >= 0xC0 && c <= 0xDF) {
        return 1;
    } else if (c >= 0xE0 && c <= 0xEF) {
        return 2;
    } else if (c >= 0xF0 && c <= 0xF4) {
        return 3;
    }
    return 0;
}

size_t SDL_utf8strlcpy(char *dst, const char *src, size_t dst_bytes)
{
    size_t bytes = 0;
    if (dst_bytes > 0) {
        size_t src_bytes = strlen(src);
        bytes = SDL_min(src_bytes, dst_bytes - 1);
        if (bytes) {
            unsigned char c = (unsigned char)src[bytes - 1];
            if (UTF8_IsLeadByte(c)) {
                --bytes;
            } else if (UTF8_IsTrailingByte(c)) {
                for (size_t i = bytes - 1; i != 0; --i) {
                    c = (unsigned char)src[i];
                    size_t trailing_bytes = UTF8_GetTrailingBytes(c);
                    if (trailing_bytes) {
                        if ((bytes - i) != (trailing_bytes + 1)) {
                            bytes = i;
                        }
                        break;
                    }
                }
            }
            memcpy(dst, src, bytes);
        }
        dst[bytes] = '\0';
    }
    return bytes;
}

char *SDL_strdup(const char *str)
{
    size_t len = strlen(str) + 1;
    char *s = (char *)SDL_malloc(len);
    if (s) {
        memcpy(s, str, len);
    }
    return s;
}

char *SDL_strndup(const char *str, size_t maxlen)
{
    size_t len = strnlen(str, maxlen);
    char *s = (char *)SDL_malloc(len + 1);
    if (s) {
        memcpy(s, str, len);
        s[len] = '\0';
    }
    return s;
}

char *SDL_strrev(char *str)
{
    size_t len = strlen(str);
    char *a = str, *b = str + len - 1;
    if (len) {
        while (a < b) {
            char c = *a;
            *a++ = *b;
            *b-- = c;
        }
    }
    return str;
}

char *SDL_strupr(char *str)
{
    for (char *s = str; *s; s++) {
        *s = (char)SDL_toupper((unsigned char)*s);
    }
    return str;
}

char *SDL_strlwr(char *str)
{
    for (char *s = str; *s; s++) {
        *s = (char)SDL_tolower((unsigned char)*s);
    }
    return str;
}

char *SDL_strnstr(const char *haystack, const char *needle, size_t maxlen)
{
    size_t length = strlen(needle);
    if (length == 0) {
        return (char *)haystack;
    }
    while (maxlen >= length && *haystack) {
        if (strncmp(haystack, needle, length) == 0) {
            return (char *)haystack;
        }
        ++haystack;
        --maxlen;
    }
    return NULL;
}

static char *ulltoa_impl(unsigned long long value, char *str, int radix)
{
    static const char digits[] = "0123456789abcdefghijklmnopqrstuvwxyz";
    char *p = str;
    if (radix < 2 || radix > 36) {
        radix = 10;
    }
    do {
        *p++ = digits[value % (unsigned)radix];
        value /= (unsigned)radix;
    } while (value);
    *p = '\0';
    return SDL_strrev(str);
}

static char *lltoa_impl(long long value, char *str, int radix)
{
    if (value < 0) {
        *str = '-';
        ulltoa_impl(0ULL - (unsigned long long)value, str + 1, radix);
        return str;
    }
    return ulltoa_impl((unsigned long long)value, str, radix);
}

char *SDL_itoa(int value, char *str, int radix) { return lltoa_impl(value, str, radix); }
char *SDL_uitoa(unsigned int value, char *str, int radix) { return ulltoa_impl(value, str, radix); }
char *SDL_ltoa(long value, char *str, int radix) { return lltoa_impl(value, str, radix); }
char *SDL_ultoa(unsigned long value, char *str, int radix) { return ulltoa_impl(value, str, radix); }
char *SDL_lltoa(long long value, char *str, int radix) { return lltoa_impl(value, str, radix); }
char *SDL_ulltoa(unsigned long long value, char *str, int radix) { return ulltoa_impl(value, str, radix); }

/* wide strings */
size_t SDL_wcslcpy(wchar_t *dst, const wchar_t *src, size_t maxlen)
{
    size_t srclen = wcslen(src);
    if (maxlen > 0) {
        size_t len = SDL_min(srclen, maxlen - 1);
        memcpy(dst, src, len * sizeof(wchar_t));
        dst[len] = L'\0';
    }
    return srclen;
}

size_t SDL_wcslcat(wchar_t *dst, const wchar_t *src, size_t maxlen)
{
    size_t dstlen = wcslen(dst);
    size_t srclen = wcslen(src);
    if (dstlen < maxlen) {
        SDL_wcslcpy(dst + dstlen, src, maxlen - dstlen);
    }
    return dstlen + srclen;
}

wchar_t *SDL_wcsdup(const wchar_t *wstr)
{
    size_t size = (wcslen(wstr) + 1) * sizeof(wchar_t);
    wchar_t *s = (wchar_t *)SDL_malloc(size);
    if (s) {
        memcpy(s, wstr, size);
    }
    return s;
}

wchar_t *SDL_wcsstr(const wchar_t *haystack, const wchar_t *needle)
{
    return (wchar_t *)wcsstr(haystack, needle);
}

wchar_t *SDL_wcsnstr(const wchar_t *haystack, const wchar_t *needle, size_t maxlen)
{
    size_t length = wcslen(needle);
    if (length == 0) {
        return (wchar_t *)haystack;
    }
    while (maxlen >= length && *haystack) {
        if (wcsncmp(haystack, needle, length) == 0) {
            return (wchar_t *)haystack;
        }
        ++haystack;
        --maxlen;
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* UTF-8                                                               */
/* ------------------------------------------------------------------ */

char *SDL_UCS4ToUTF8(Uint32 codepoint, char *dst)
{
    if (!dst) {
        return NULL;
    }
    if (codepoint > 0x10FFFF || (codepoint >= 0xD800 && codepoint <= 0xDFFF)) {
        codepoint = SDL_INVALID_UNICODE_CODEPOINT;
    }
    Uint8 *p = (Uint8 *)dst;
    if (codepoint <= 0x7F) {
        *p = (Uint8)codepoint;
        ++dst;
    } else if (codepoint <= 0x7FF) {
        p[0] = 0xC0 | (Uint8)((codepoint >> 6) & 0x1F);
        p[1] = 0x80 | (Uint8)(codepoint & 0x3F);
        dst += 2;
    } else if (codepoint <= 0xFFFF) {
        p[0] = 0xE0 | (Uint8)((codepoint >> 12) & 0x0F);
        p[1] = 0x80 | (Uint8)((codepoint >> 6) & 0x3F);
        p[2] = 0x80 | (Uint8)(codepoint & 0x3F);
        dst += 3;
    } else {
        p[0] = 0xF0 | (Uint8)((codepoint >> 18) & 0x07);
        p[1] = 0x80 | (Uint8)((codepoint >> 12) & 0x3F);
        p[2] = 0x80 | (Uint8)((codepoint >> 6) & 0x3F);
        p[3] = 0x80 | (Uint8)(codepoint & 0x3F);
        dst += 4;
    }
    return dst;
}

static Uint32 StepUTF8(const char **_str, const size_t slen)
{
    const Uint8 *str = (const Uint8 *)*_str;
    const Uint32 octet = (Uint32)(slen ? *str : 0);

    if (octet == 0) {
        return 0;
    } else if ((octet & 0x80) == 0) {
        (*_str)++;
        return octet;
    } else if (((octet & 0xE0) == 0xC0) && (slen >= 2)) {
        const Uint8 str1 = str[1];
        if ((str1 & 0xC0) == 0x80) {
            const Uint32 result = ((octet & 0x1F) << 6) | (str1 & 0x3F);
            if (result >= 0x0080) {
                *_str += 2;
                return result;
            }
        }
    } else if (((octet & 0xF0) == 0xE0) && (slen >= 3)) {
        const Uint8 str1 = str[1];
        const Uint8 str2 = str[2];
        if (((str1 & 0xC0) == 0x80) && ((str2 & 0xC0) == 0x80)) {
            const Uint32 result = ((octet & 0x0F) << 12) | ((Uint32)(str1 & 0x3F) << 6) | (Uint32)(str2 & 0x3F);
            if (result >= 0x800 && (result < 0xD800 || result > 0xDFFF)) {
                *_str += 3;
                return result;
            }
        }
    } else if (((octet & 0xF8) == 0xF0) && (slen >= 4)) {
        const Uint8 str1 = str[1];
        const Uint8 str2 = str[2];
        const Uint8 str3 = str[3];
        if (((str1 & 0xC0) == 0x80) && ((str2 & 0xC0) == 0x80) && ((str3 & 0xC0) == 0x80)) {
            const Uint32 result = ((octet & 0x07) << 18) | ((Uint32)(str1 & 0x3F) << 12) |
                                  ((Uint32)(str2 & 0x3F) << 6) | (Uint32)(str3 & 0x3F);
            if (result >= 0x10000) {
                *_str += 4;
                return result;
            }
        }
    }
    (*_str)++;
    return SDL_INVALID_UNICODE_CODEPOINT;
}

Uint32 SDL_StepUTF8(const char **pstr, size_t *pslen)
{
    if (!pslen) {
        return StepUTF8(pstr, 4);
    }
    const char *origstr = *pstr;
    const Uint32 result = StepUTF8(pstr, *pslen);
    *pslen -= (size_t)(*pstr - origstr);
    return result;
}

Uint32 SDL_StepBackUTF8(const char *start, const char **pstr)
{
    if (!pstr || *pstr <= start) {
        return 0;
    }
    const char *str = *pstr;
    do {
        if (str == start) {
            break;
        }
        --str;
    } while ((*str & 0xC0) == 0x80);
    size_t length = (size_t)(*pstr - str);
    *pstr = str;
    return StepUTF8(&str, length);
}

size_t SDL_utf8strlen(const char *str)
{
    size_t result = 0;
    while (SDL_StepUTF8(&str, NULL)) {
        result++;
    }
    return result;
}

size_t SDL_utf8strnlen(const char *str, size_t bytes)
{
    size_t result = 0;
    while (SDL_StepUTF8(&str, &bytes)) {
        result++;
    }
    return result;
}

/* ------------------------------------------------------------------ */
/* printf / scanf                                                      */
/* ------------------------------------------------------------------ */

int SDL_sscanf(const char *text, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int r = vsscanf(text, fmt, ap);
    va_end(ap);
    return r;
}

int SDL_vsnprintf(char *text, size_t maxlen, const char *fmt, va_list ap)
{
    if (!fmt) {
        fmt = "";
    }
    return vsnprintf(text, maxlen, fmt, ap);
}

int SDL_snprintf(char *text, size_t maxlen, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int r = SDL_vsnprintf(text, maxlen, fmt, ap);
    va_end(ap);
    return r;
}

int SDL_vswprintf(wchar_t *text, size_t maxlen, const wchar_t *fmt, va_list ap)
{
    if (!fmt) {
        fmt = L"";
    }
    return vswprintf(text, maxlen, fmt, ap);
}

int SDL_swprintf(wchar_t *text, size_t maxlen, const wchar_t *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int r = SDL_vswprintf(text, maxlen, fmt, ap);
    va_end(ap);
    return r;
}

int SDL_vasprintf(char **strp, const char *fmt, va_list ap)
{
    if (!strp) {
        return SDL_InvalidParamError("strp"), -1;
    }
    *strp = NULL;
    va_list aq;
    va_copy(aq, ap);
    int len = SDL_vsnprintf(NULL, 0, fmt, aq);
    va_end(aq);
    if (len < 0) {
        return -1;
    }
    char *s = (char *)SDL_malloc((size_t)len + 1);
    if (!s) {
        return -1;
    }
    SDL_vsnprintf(s, (size_t)len + 1, fmt, ap);
    *strp = s;
    return len;
}

int SDL_asprintf(char **strp, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int r = SDL_vasprintf(strp, fmt, ap);
    va_end(ap);
    return r;
}
