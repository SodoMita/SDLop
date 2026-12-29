/*
  SDLop - filesystem helpers (SDL_filesystem.h).

  Not windowing, but applications built against stock SDL3 commonly locate
  their data and save files with SDL_GetBasePath() / SDL_GetPrefPath(), so
  a drop-in replacement has to export them. Implemented for POSIX exactly
  like stock SDL3's unix backend; SDL_GlobDirectory is not provided.

  Ported from SDL 3.4.20 (src/filesystem/SDL_filesystem.c,
  src/filesystem/unix/SDL_sysfilesystem.c, src/filesystem/posix/
  SDL_sysfsops.c), (C) Sam Lantinga, zlib license. The XDG user-dirs
  lookup follows xdg-user-dir-lookup.c, (C) 2007 Red Hat, Inc., MIT license.

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#define SDL_MAIN_NOIMPL

#include "internal/sdlop_internal.h"
#include <errno.h>

#include <SDL3/SDL_filesystem.h>

#if defined(SDLOP_KOS)
#include "internal/sdlop_kolibri_syscalls.h"
#endif

#ifndef _WIN32
#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <unistd.h>
#include <sys/stat.h>
#if defined(SDLOP_PLATFORM_FREEBSD) || defined(SDLOP_PLATFORM_OPENBSD) || defined(SDLOP_PLATFORM_NETBSD)
#include <sys/types.h>
#include <sys/sysctl.h>
#endif
#if defined(SDLOP_PLATFORM_HAIKU)
#include <FindDirectory.h>
#include <image.h>
#endif
#if defined(SDLOP_PLATFORM_APPLE)
#include <mach-o/dyld.h>
#endif
#endif

#ifdef _WIN32
#include <shlobj.h> /* SHGetKnownFolderPath, SHCreateDirectoryExW */

/* UTF-8 <-> UTF-16 for the Win32 wide-character file APIs */
wchar_t *SDLOP_FsUtf8ToWide(const char *utf8)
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
static char *fs_acp_to_utf8(const char *ansi)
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

char *SDLOP_FsWideToUtf8(const wchar_t *wide)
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
void SDLOP_FsToForwardSlashes(char *path)
{
    for (; path && *path; path++) {
        if (*path == '\\') {
            *path = '/';
        }
    }
}

#endif

SDLOP_STATIC_MUTEX(SDLOP_fs_lock);
 char *SDLOP_cached_base_path;
char *SDLOP_cached_user_folders[SDL_FOLDER_COUNT];

/* ------------------------------------------------------------------ */
/* Base / pref path                                                    */
/* ------------------------------------------------------------------ */

#if !defined(_WIN32) && !defined(SDLOP_WEB) && !defined(SDLOP_KOS)
static char *fs_read_symlink(const char *path)
{
    size_t len = 256;
    for (;;) {
        char *buf = (char *)SDL_malloc(len);
        if (!buf) {
            return NULL;
        }
        ssize_t n = readlink(path, buf, len);
        if (n < 0) {
            SDL_free(buf);
            return NULL;
        }
        if ((size_t)n < len) {
            buf[n] = '\0';
            return buf;
        }
        SDL_free(buf);
        len *= 2;
        if (len > 65536) {
            SDL_SetError("Executable path too long");
            return NULL;
        }
    }
}

#if defined(SDLOP_PLATFORM_OPENBSD)
static char *fs_search_path_for_binary(const char *bin)
{
    const char *envr = getenv("PATH");
    if (!envr || !*envr) {
        return NULL;
    }
    const size_t bin_len = strlen(bin);
    while (*envr) {
        const char *sep = strchr(envr, ':');
        const size_t dir_len = sep ? (size_t)(sep - envr) : strlen(envr);
        if (dir_len > 0) {
            char *candidate = (char *)SDL_malloc(dir_len + 1 + bin_len + 1);
            if (!candidate) {
                return NULL;
            }
            memcpy(candidate, envr, dir_len);
            candidate[dir_len] = '/';
            memcpy(candidate + dir_len + 1, bin, bin_len + 1);
            if (access(candidate, X_OK) == 0) {
                return candidate;
            }
            SDL_free(candidate);
        }
        if (!sep) {
            break;
        }
        envr = sep + 1;
    }
    return NULL;
}
#endif
#endif /* !_WIN32 && !SDLOP_WEB */

char *SDLOP_ReadExePath(void)
{
#ifdef _WIN32
    DWORD len = 256;
    for (;;) {
        wchar_t *wbuf = (wchar_t *)SDL_malloc((size_t)len * sizeof(wchar_t));
        if (!wbuf) {
            return NULL;
        }
        const DWORD n = GetModuleFileNameW(NULL, wbuf, len);
        if (n == 0) {
            SDL_free(wbuf);
            SDL_SetError("Couldn't get the executable path: %lu", (unsigned long)GetLastError());
            return NULL;
        }
        if (n < len - 1) {
            char *utf8 = SDLOP_FsWideToUtf8(wbuf);
            SDL_free(wbuf);
            SDLOP_FsToForwardSlashes(utf8);
            return utf8;
        }
        /* truncated: the buffer is too small */
        SDL_free(wbuf);
        len *= 2;
        if (len > 65536) {
            SDL_SetError("Executable path too long");
            return NULL;
        }
    }
#elif defined(SDLOP_WEB)
    SDL_SetError("Executable path unavailable in the web build");
    return NULL;
#elif defined(SDLOP_KOS)
    /* KolibriOS exposes no executable-path query through int 0x40 (there is
     * no /proc); SDL_GetBasePath() falls back to the process cwd there. */
    SDL_SetError("Executable path unavailable in the KolibriOS build");
    return NULL;
#else
    char *result = NULL;

#if defined(SDLOP_PLATFORM_FREEBSD)
    {
#ifdef KERN_PROC_PATHNAME
        char fullpath[PATH_MAX];
        size_t buflen = sizeof(fullpath);
        const int mib[] = { CTL_KERN, KERN_PROC, KERN_PROC_PATHNAME, -1 };
        if (sysctl(mib, (u_int)SDL_arraysize(mib), fullpath, &buflen, NULL, 0) != -1 && buflen > 0) {
            result = SDL_strdup(fullpath);
        }
#endif
    }
#elif defined(SDLOP_PLATFORM_NETBSD) && defined(KERN_PROC_PATHNAME)
    {
        char fullpath[PATH_MAX];
        size_t buflen = sizeof(fullpath);
        const int mib[] = { CTL_KERN, KERN_PROC_ARGS, -1, KERN_PROC_PATHNAME };
        if (sysctl(mib, (u_int)SDL_arraysize(mib), fullpath, &buflen, NULL, 0) != -1 && buflen > 0) {
            result = SDL_strdup(fullpath);
        }
    }
#elif defined(SDLOP_PLATFORM_OPENBSD)
    {
        size_t len = 0;
        const int mib[] = { CTL_KERN, KERN_PROC_ARGS, getpid(), KERN_PROC_ARGV };
        if (sysctl(mib, 4, NULL, &len, NULL, 0) != -1 && len >= sizeof(char *)) {
            char **cmdline = (char **)SDL_malloc(len);
            if (cmdline) {
                if (sysctl(mib, 4, cmdline, &len, NULL, 0) != -1 && len >= sizeof(char *) && cmdline[0]) {
                    char *exe = cmdline[0];
                    char *pwddst = NULL;
                    if (strchr(exe, '/') == NULL) {
                        exe = fs_search_path_for_binary(cmdline[0]);
                    } else if (exe[0] == '.') {
                        const char *pwd = getenv("PWD");
                        if (pwd && *pwd) {
                            const size_t plen = strlen(pwd) + 1 + strlen(exe) + 1;
                            pwddst = (char *)SDL_malloc(plen);
                            if (pwddst) {
                                snprintf(pwddst, plen, "%s/%s", pwd, exe);
                            }
                        }
                    }
                    if (exe) {
                        char *rp = (char *)SDL_malloc(PATH_MAX + 1);
                        if (rp) {
                            if (realpath(pwddst ? pwddst : exe, rp) != NULL) {
                                result = rp;
                            } else {
                                SDL_free(rp);
                            }
                        }
                        if (exe != cmdline[0]) {
                            SDL_free(exe);
                        }
                    }
                    SDL_free(pwddst);
                }
                SDL_free(cmdline);
            }
        }
    }
#elif defined(SDLOP_PLATFORM_HAIKU)
    {
        char name[PATH_MAX];
        if (find_path(B_APP_IMAGE_SYMBOL, B_FIND_PATH_IMAGE_PATH, NULL, name, sizeof(name)) == B_OK) {
            result = SDL_strdup(name);
        }
    }
#elif defined(SDLOP_PLATFORM_APPLE)
    {
        uint32_t sz = 0;
        _NSGetExecutablePath(NULL, &sz);
        if (sz > 0) {
            char *raw = (char *)SDL_malloc(sz);
            if (raw) {
                if (_NSGetExecutablePath(raw, &sz) == 0) {
                    char resolved[PATH_MAX];
                    if (realpath(raw, resolved) != NULL) {
                        result = SDL_strdup(resolved);
                    } else {
                        result = raw;
                        raw = NULL;
                    }
                }
                SDL_free(raw);
            }
        }
    }
#elif defined(SDLOP_PLATFORM_QNX)
    {
        int fd = open("/proc/self/exefile", O_RDONLY | SDLOP_O_CLOEXEC);
        if (fd >= 0) {
            char buf[PATH_MAX];
            ssize_t n = read(fd, buf, sizeof(buf) - 1);
            close(fd);
            if (n > 0) {
                while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\0')) {
                    n--;
                }
                buf[n] = '\0';
                result = SDL_strdup(buf);
            }
        }
    }
#endif

    if (!result) {
#if defined(SDLOP_PLATFORM_FREEBSD)
        result = fs_read_symlink("/proc/curproc/file");
#elif defined(SDLOP_PLATFORM_NETBSD)
        result = fs_read_symlink("/proc/curproc/exe");
#elif defined(SDLOP_PLATFORM_SOLARIS)
        result = fs_read_symlink("/proc/self/path/a.out");
#else
        result = fs_read_symlink("/proc/self/exe");
        if (!result) {
            char path[64];
            snprintf(path, sizeof(path), "/proc/%llu/exe", (unsigned long long)getpid());
            result = fs_read_symlink(path);
        }
#endif
    }

#if defined(SDLOP_PLATFORM_SOLARIS)
    if (!result) {
        const char *execname = getexecname();
        if (execname && execname[0] == '/') {
            result = SDL_strdup(execname);
        }
    }
#endif

    if (!result) {
        SDL_SetError("Couldn't determine executable path");
    }
    return result;
#endif /* _WIN32 */
}

const char *SDL_GetBasePath(void)
{
    SDLOP_MUTEX_LOCK(SDLOP_SM(&SDLOP_fs_lock));
    if (!SDLOP_cached_base_path) {
#if defined(SDLOP_KOS)
        /* KolibriOS has no /proc and no executable-path query; the loader
         * starts apps with the cwd set to the app's directory (SysFn30.2),
         * so that is the base path the same way the SDL2 port uses it. */
        char cwd[1024];
        SDLOP_KOS_GetCWD(cwd, sizeof(cwd));
        if (cwd[0]) {
            if (cwd[0] != '/') {
                char *abs = NULL;
                if (SDL_asprintf(&abs, "/%s", cwd) > 0 && abs) {
                    SDLOP_cached_base_path = abs;
                }
            } else {
                SDLOP_cached_base_path = SDL_strdup(cwd);
            }
            /* keep the trailing '/', as stock SDL */
            const size_t len = strlen(SDLOP_cached_base_path);
            if (len > 0 && SDLOP_cached_base_path[len - 1] != '/') {
                char *tmp = NULL;
                if (SDL_asprintf(&tmp, "%s/", SDLOP_cached_base_path) > 0 && tmp) {
                    SDL_free(SDLOP_cached_base_path);
                    SDLOP_cached_base_path = tmp;
                }
            }
        }
        if (!SDLOP_cached_base_path) {
            SDL_SetError("Couldn't determine the KolibriOS working directory");
        }
#else
        char *path = SDLOP_ReadExePath();
        if (path) {
            char *slash = strrchr(path, '/');
            if (slash) {
                slash[1] = '\0'; /* keep the trailing '/', as stock SDL */
                SDLOP_cached_base_path = path;
            } else {
                SDL_free(path);
                SDL_SetError("Executable path is not absolute");
            }
        }
#endif
    }
    const char *result = SDLOP_cached_base_path;
    SDLOP_MUTEX_UNLOCK(SDLOP_SM(&SDLOP_fs_lock));
    return result;
}

char *SDL_GetPrefPath(const char *org, const char *app)
{
    if (!app) {
        SDL_InvalidParamError("app");
        return NULL;
    }
    if (!org) {
        org = "";
    }

#if defined(SDLOP_KOS)
    /* KolibriOS has no $HOME/$XDG_DATA_HOME; the SDL2 port puts prefs next
     * to the app (the cwd). The trailing '/' stays, as stock SDL. */
    const char *base = SDL_GetBasePath();
    if (!base) {
        return NULL;
    }
    const size_t len = strlen(base) + strlen(org) + strlen(app) + 4;
    char *result = (char *)SDL_malloc(len);
    if (!result) {
        return NULL;
    }
    if (*org) {
        (void)SDL_snprintf(result, len, "%s%s/%s/", base, org, app);
    } else {
        (void)SDL_snprintf(result, len, "%s%s/", base, app);
    }
    if (!SDL_CreateDirectory(result)) {
        SDL_free(result);
        return NULL;
    }
    return result;
#elif defined(_WIN32)
    /* SDL3 on Windows: %APPDATA%\org\app\ (FOLDERID_RoamingAppData) */
    PWSTR roaming = NULL;
    char *envr;
    /* DONT_VERIFY avoids an intermittent Win7 Shell existence check failure
     * for the localized profile path. A failed call here used to fall back to
     * the ANSI-encoded %APPDATA%, which was then misread as UTF-8 and made
     * SDL_CreateDirectory fail with ERROR_INVALID_NAME (123). */
    if (SUCCEEDED(SHGetKnownFolderPath(&FOLDERID_RoamingAppData, KF_FLAG_CREATE | KF_FLAG_DONT_VERIFY, NULL, &roaming))) {
        envr = SDLOP_FsWideToUtf8(roaming);
        CoTaskMemFree(roaming);
        if (!envr) {
            SDL_OutOfMemory();
            return NULL;
        }
    } else {
        const char *appdata = SDL_getenv("APPDATA");
        envr = fs_acp_to_utf8(appdata);
        if (!envr) {
            SDL_SetError("Couldn't find the Roaming AppData folder");
            return NULL;
        }
    }
    SDLOP_FsToForwardSlashes(envr);
    const size_t elen = strlen(envr);
    const bool needs_slash = elen > 0 && envr[elen - 1] != '/';
    const size_t len = elen + strlen(org) + strlen(app) + 8;
    char *result = (char *)SDL_malloc(len);
    if (result) {
        if (*org) {
            (void)SDL_snprintf(result, len, "%s%s%s/%s/", envr, needs_slash ? "/" : "", org, app);
        } else {
            (void)SDL_snprintf(result, len, "%s%s%s/", envr, needs_slash ? "/" : "", app);
        }
        if (!SDL_CreateDirectory(result)) {
            SDL_free(result);
            result = NULL;
        }
    }
    SDL_free(envr);
    return result;
#else
    /* XDG base directory spec: $XDG_DATA_HOME/org/app/ or
     * $HOME/.local/share/org/app/ */
    const char *envr = SDL_getenv("XDG_DATA_HOME");
    const char *append;
    if (!envr) {
        envr = SDL_getenv("HOME");
        if (!envr) {
            SDL_SetError("neither XDG_DATA_HOME nor HOME environment is set");
            return NULL;
        }
        append = "/.local/share/";
    } else {
        append = "/";
    }
    size_t len = strlen(envr);
    if (len > 0 && envr[len - 1] == '/') {
        append += 1;
    }
    len += strlen(append) + strlen(org) + strlen(app) + 3;
    char *result = (char *)SDL_malloc(len);
    if (!result) {
        return NULL;
    }
    if (*org) {
        (void)SDL_snprintf(result, len, "%s%s%s/%s/", envr, append, org, app);
    } else {
        (void)SDL_snprintf(result, len, "%s%s%s/", envr, append, app);
    }

    for (char *ptr = result + 1; *ptr; ptr++) {
        if (*ptr == '/') {
            *ptr = '\0';
            if (mkdir(result, 0700) != 0 && errno != EEXIST) {
                SDL_SetError("Couldn't create directory '%s': '%s'", result, strerror(errno));
                SDL_free(result);
                return NULL;
            }
            *ptr = '/';
        }
    }
    if (mkdir(result, 0700) != 0 && errno != EEXIST) {
        SDL_SetError("Couldn't create directory '%s': '%s'", result, strerror(errno));
        SDL_free(result);
        return NULL;
    }
    return result;
#endif /* _WIN32 */
}
