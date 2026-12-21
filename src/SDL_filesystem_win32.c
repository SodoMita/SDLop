/* SDLop - Win32 filesystem wide-char helpers. Split from
   SDL_filesystem.c; empty on other platforms. */
#include "internal/sdlop_filesystem_internal.h"

#ifdef _WIN32

/* UTF-8 <-> UTF-16 for the Win32 wide-character file APIs */
wchar_t *fs_utf8_to_wide(const char *utf8)
{
    if (!utf8) {
        return NULL;
    }
    const int n = MultiByteToWideChar(CP_UTF8, 0, utf8, -1, NULL, 0);
    if (n <= 0) {
        return NULL;
    }
    wchar_t *wide = (wchar_t *)SDL_malloc((size_t)n * sizeof(wchar_t));
    if (wide && MultiByteToWideChar(CP_UTF8, 0, utf8, -1, wide, n) <= 0) {
        SDL_free(wide);
        return NULL;
    }
    return wide;
}

/* Windows environment variables are ANSI (the process ACP), not UTF-8. On a
 * localized profile ("john.123-\u041f\u041a") copying %APPDATA% verbatim made
 * the later CP_UTF8 conversion fail with ERROR_INVALID_NAME. */
char *fs_acp_to_utf8(const char *ansi)
{
    if (!ansi) {
        return NULL;
    }
    const int wlen = MultiByteToWideChar(CP_ACP, 0, ansi, -1, NULL, 0);
    if (wlen <= 0) {
        return NULL;
    }
    wchar_t *wide = (wchar_t *)SDL_malloc((size_t)wlen * sizeof(wchar_t));
    if (!wide || MultiByteToWideChar(CP_ACP, 0, ansi, -1, wide, wlen) <= 0) {
        SDL_free(wide);
        return NULL;
    }
    const int ulen = WideCharToMultiByte(CP_UTF8, 0, wide, -1, NULL, 0, NULL, NULL);
    char *utf8 = ulen > 0 ? (char *)SDL_malloc((size_t)ulen) : NULL;
    if (utf8 && WideCharToMultiByte(CP_UTF8, 0, wide, -1, utf8, ulen, NULL, NULL) <= 0) {
        SDL_free(utf8);
        utf8 = NULL;
    }
    SDL_free(wide);
    return utf8;
}

char *fs_wide_to_utf8(const wchar_t *wide)
{
    if (!wide) {
        return NULL;
    }
    const int n = WideCharToMultiByte(CP_UTF8, 0, wide, -1, NULL, 0, NULL, NULL);
    if (n <= 0) {
        return NULL;
    }
    char *utf8 = (char *)SDL_malloc((size_t)n);
    if (utf8 && WideCharToMultiByte(CP_UTF8, 0, wide, -1, utf8, n, NULL, NULL) <= 0) {
        SDL_free(utf8);
        return NULL;
    }
    return utf8;
}

/* stock SDL3 returns paths with '/' separators on every platform */
void fs_to_forward_slashes(char *path)
{
    for (; path && *path; path++) {
        if (*path == '\\') {
            *path = '/';
        }
    }
}

Uint64 fs_filetime_to_ns(const FILETIME *ft)
{
    ULARGE_INTEGER u;
    u.LowPart = ft->dwLowDateTime;
    u.HighPart = ft->dwHighDateTime;
    /* 100 ns ticks since 1601: SDL_Time counts from the Unix epoch */
    const Uint64 ticks = (Uint64)u.QuadPart;
    const Uint64 unix_ticks = ticks > 116444736000000000ULL ? ticks - 116444736000000000ULL : 0;
    return unix_ticks * 100ULL;
}

/* an SDL directory path ("a/b/") as a Win32 glob ("a\b\*"): CREATE takes a
 * directory, ENUMERATE takes everything inside it */
wchar_t *fs_utf8_dir_to_wide(const char *path)
{
    size_t len = strlen(path);
    char *tmp = (char *)SDL_malloc(len + 3);
    if (!tmp) {
        return NULL;
    }
    memcpy(tmp, path, len + 1);
    while (len > 0 && tmp[len - 1] == '/') {
        tmp[--len] = '\0';
    }
    tmp[len] = '/';
    tmp[len + 1] = '*';
    tmp[len + 2] = '\0';
    wchar_t *wide = fs_utf8_to_wide(tmp);
    SDL_free(tmp);
    if (wide) {
        for (wchar_t *p = wide; *p; p++) {
            if (*p == L'/') {
                *p = L'\\';
            }
        }
    }
    return wide;
}

#endif /* _WIN32 */
