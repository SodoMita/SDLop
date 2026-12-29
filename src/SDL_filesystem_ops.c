/* SDLop - filesystem operations (SDL_CreateDirectory,
   SDL_EnumerateDirectory, SDL_RemovePath, SDL_RenamePath,
   SDL_CopyFile, SDL_GetPathInfo, SDL_GetCurrentDirectory), split
   from SDL_filesystem.c (SDL3: src/filesystem/SDL_filesystem.c plus
   the posix SDL_sysfsops.c). Zlib license, see LICENSE. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#define SDL_MAIN_NOIMPL

#include "internal/sdlop_internal.h"
#include <errno.h>
#include "internal/sdlop_filesystem.h"

#include <SDL3/SDL_filesystem.h>

#ifndef _WIN32
#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <unistd.h>
#include <sys/stat.h>
#endif

#ifdef _WIN32
#include <shlobj.h> /* SHCreateDirectoryExW */

static Uint64 fs_filetime_to_ns(const FILETIME *ft)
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
static wchar_t *fs_utf8_dir_to_wide(const char *path)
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
    wchar_t *wide = SDLOP_FsUtf8ToWide(tmp);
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
#endif

/* ------------------------------------------------------------------ */
/* Filesystem operations                                               */
/* ------------------------------------------------------------------ */

bool SDL_CreateDirectory(const char *path)
{
    if (!path) {
        return SDL_InvalidParamError("path");
    }
#ifdef _WIN32
    /* SHCreateDirectoryExW creates every missing parent and, unlike
     * CreateDirectoryW, succeeds when the directory already exists. It is a
     * Shell API, though: it wants backslashes and a full path. SDL paths are
     * forward-slashed and may be relative ("a/b"), which used to fail with
     * ERROR_BAD_PATHNAME -- including every SDL_GetPrefPath() caller. */
    wchar_t *wide = SDLOP_FsUtf8ToWide(path);
    if (!wide) {
        return SDL_OutOfMemory();
    }
    for (wchar_t *w = wide; *w; w++) {
        if (*w == L'/') {
            *w = L'\\';
        }
    }
    /* SHCreateDirectoryExW on Win7 can return ERROR_INVALID_NAME (123) for a
     * path ending in a separator. SDL_GetPrefPath always appends one, so trim
     * it (but keep a drive root like "C:\\"). */
    for (size_t len = wcslen(wide); len > 3 && wide[len - 1] == L'\\'; len--) {
        wide[len - 1] = L'\0';
    }
    wchar_t full[32768]; /* Win32 long-path maximum */
    DWORD full_len = GetFullPathNameW(wide, (DWORD)SDL_arraysize(full), full, NULL);
    if (full_len > 0 && full_len < (DWORD)SDL_arraysize(full)) {
        SDL_free(wide);
        wide = (wchar_t *)SDL_malloc(((size_t)full_len + 1) * sizeof(wchar_t));
        if (!wide) {
            return SDL_OutOfMemory();
        }
        SDL_memcpy(wide, full, ((size_t)full_len + 1) * sizeof(wchar_t));
    }
    const int rc = SHCreateDirectoryExW(NULL, wide, NULL);
    SDL_free(wide);
    if (rc == ERROR_SUCCESS || rc == ERROR_ALREADY_EXISTS || rc == ERROR_FILE_EXISTS) {
        return true;
    }
    return SDL_SetError("Can't create directory '%s': error %d", path, rc);
#else
    /* stock SDL3 creates missing parents too */
    char *copy = SDL_strdup(path);
    if (!copy) {
        return false;
    }
    for (char *p = copy + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(copy, 0770) != 0 && errno != EEXIST) {
                const int err = errno;
                SDL_free(copy);
                return SDL_SetError("Can't create directory: %s", strerror(err));
            }
            *p = '/';
        }
    }
    SDL_free(copy);
    if (mkdir(path, 0770) < 0) {
        const int err = errno;
        struct stat st;
        if (err == EEXIST && stat(path, &st) == 0 && S_ISDIR(st.st_mode)) {
            return true; /* already a directory: success */
        }
        return SDL_SetError("Can't create directory: %s", strerror(err));
    }
    return true;
#endif /* _WIN32 */
}

bool SDL_EnumerateDirectory(const char *path, SDL_EnumerateDirectoryCallback callback, void *userdata)
{
    if (!path) {
        return SDL_InvalidParamError("path");
    }
    if (!callback) {
        return SDL_InvalidParamError("callback");
    }
    /* the callback's dirname always ends with exactly one '/' */
    size_t len = strlen(path);
#ifdef _WIN32
    {
        char *dirname = (char *)SDL_malloc(len + 2);
        if (!dirname) {
            return false;
        }
        memcpy(dirname, path, len + 1);
        while (len > 0 && dirname[len - 1] == '/') {
            dirname[--len] = '\0';
        }
        if (*path) {
            dirname[len] = '/';
            dirname[len + 1] = '\0';
        }
        wchar_t *glob = fs_utf8_dir_to_wide(path);
        if (!glob) {
            SDL_free(dirname);
            return SDL_OutOfMemory();
        }
        WIN32_FIND_DATAW data;
        HANDLE h = FindFirstFileW(glob, &data);
        SDL_free(glob);
        if (h == INVALID_HANDLE_VALUE) {
            const DWORD err = GetLastError();
            SDL_free(dirname);
            if (err == ERROR_FILE_NOT_FOUND) {
                return true; /* an empty directory: nothing to enumerate */
            }
            return SDL_SetError("Can't open directory: error %lu", (unsigned long)err);
        }
        SDL_EnumerationResult result = SDL_ENUM_CONTINUE;
        do {
            if (wcscmp(data.cFileName, L".") == 0 || wcscmp(data.cFileName, L"..") == 0) {
                continue;
            }
            char *name = SDLOP_FsWideToUtf8(data.cFileName);
            if (!name) {
                result = SDL_ENUM_FAILURE;
                break;
            }
            result = callback(userdata, dirname, name);
            SDL_free(name);
        } while (result == SDL_ENUM_CONTINUE && FindNextFileW(h, &data));
        FindClose(h);
        SDL_free(dirname);
        return result != SDL_ENUM_FAILURE;
    }
#endif
#ifndef _WIN32
    char *dirname = (char *)SDL_malloc(len + 2);
    if (!dirname) {
        return false;
    }
    memcpy(dirname, path, len + 1);
    while (len > 0 && dirname[len - 1] == '/') {
        dirname[--len] = '\0';
    }
    if (*path) {
        dirname[len] = '/';
        dirname[len + 1] = '\0';
    }

    DIR *dir = opendir(*dirname ? dirname : (*path ? "/" : "."));
    if (!dir) {
        const int err = errno;
        SDL_free(dirname);
        return SDL_SetError("Can't open directory: %s", strerror(err));
    }
    SDL_EnumerationResult result = SDL_ENUM_CONTINUE;
    struct dirent *ent;
    while (result == SDL_ENUM_CONTINUE && (ent = readdir(dir)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) {
            continue;
        }
        result = callback(userdata, dirname, ent->d_name);
    }
    closedir(dir);
    SDL_free(dirname);
    return result != SDL_ENUM_FAILURE;
#endif /* _WIN32 */
}

bool SDL_RemovePath(const char *path)
{
    if (!path) {
        return SDL_InvalidParamError("path");
    }
#ifdef _WIN32
    wchar_t *wide = SDLOP_FsUtf8ToWide(path);
    if (!wide) {
        return SDL_OutOfMemory();
    }
    /* Decide by attribute, not by trial and error: RemoveDirectoryW on a
     * regular file fails with ERROR_DIRECTORY (267), *not* ERROR_ACCESS_DENIED,
     * so the old fallback never ran and SDL_RemovePath could not delete a
     * file at all. Ask what the path is first, as stock SDL3's sysfsops does. */
    DWORD attrs = GetFileAttributesW(wide);
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        const DWORD aerr = GetLastError();
        SDL_free(wide);
        /* Only "already gone" counts as success; a missing parent directory is
         * a genuine failure (the path never existed) and must not be masked. */
        if (aerr == ERROR_FILE_NOT_FOUND) {
            return true;
        }
        return SDL_SetError("Couldn't delete %s: error %lu", path, (unsigned long)aerr);
    }
    BOOL ok = (attrs & FILE_ATTRIBUTE_DIRECTORY) ? RemoveDirectoryW(wide) : DeleteFileW(wide);
    DWORD err = ok ? ERROR_SUCCESS : GetLastError();
    SDL_free(wide);
    if (!ok && err == ERROR_FILE_NOT_FOUND) {
        return true; /* raced with someone else deleting it */
    }
    if (!ok) {
        /* a non-empty directory surfaces as ERROR_DIR_NOT_EMPTY; deleting it
         * recursively is what stock SDL3 does */
        if (err == ERROR_DIR_NOT_EMPTY) {
            return SDL_SetError("Can't remove path: directory not empty");
        }
        return SDL_SetError("Can't remove path: error %lu", (unsigned long)err);
    }
    return true;
#else
    if (remove(path) < 0) {
        if (errno == ENOENT) {
            return true; /* already gone: success, as stock */
        }
        return SDL_SetError("Can't remove path: %s", strerror(errno));
    }
    return true;
#endif /* _WIN32 */
}

bool SDL_RenamePath(const char *oldpath, const char *newpath)
{
    if (!oldpath) {
        return SDL_InvalidParamError("oldpath");
    }
    if (!newpath) {
        return SDL_InvalidParamError("newpath");
    }
#ifdef _WIN32
    wchar_t *wold = SDLOP_FsUtf8ToWide(oldpath);
    wchar_t *wnew = SDLOP_FsUtf8ToWide(newpath);
    if (!wold || !wnew) {
        SDL_free(wold);
        SDL_free(wnew);
        return SDL_OutOfMemory();
    }
    const BOOL ok = MoveFileExW(wold, wnew, MOVEFILE_REPLACE_EXISTING);
    const DWORD err = ok ? ERROR_SUCCESS : GetLastError();
    SDL_free(wold);
    SDL_free(wnew);
    if (!ok) {
        return SDL_SetError("Can't rename path: error %lu", (unsigned long)err);
    }
    return true;
#else
    if (rename(oldpath, newpath) < 0) {
        return SDL_SetError("Can't rename path: %s", strerror(errno));
    }
    return true;
#endif /* _WIN32 */
}

bool SDL_CopyFile(const char *oldpath, const char *newpath)
{
    if (!oldpath) {
        return SDL_InvalidParamError("oldpath");
    }
    if (!newpath) {
        return SDL_InvalidParamError("newpath");
    }
#ifdef _WIN32
    wchar_t *wold = SDLOP_FsUtf8ToWide(oldpath);
    wchar_t *wnew = SDLOP_FsUtf8ToWide(newpath);
    if (!wold || !wnew) {
        SDL_free(wold);
        SDL_free(wnew);
        return SDL_OutOfMemory();
    }
    const BOOL ok = CopyFileW(wold, wnew, FALSE /* overwrite, as stock SDL3 */);
    const DWORD err = ok ? ERROR_SUCCESS : GetLastError();
    SDL_free(wold);
    SDL_free(wnew);
    if (!ok) {
        return SDL_SetError("Can't copy file: error %lu", (unsigned long)err);
    }
    return true;
#else
int in = open(oldpath, O_RDONLY | SDLOP_O_CLOEXEC);
    if (in < 0) {
        return SDL_SetError("Couldn't open %s: %s", oldpath, strerror(errno));
    }
    SDLOP_EnsureCloexec(in);
    int out = open(newpath, O_WRONLY | O_CREAT | O_TRUNC | SDLOP_O_CLOEXEC, 0666);
    if (out < 0) {
        const int err = errno;
        close(in);
        return SDL_SetError("Couldn't open %s: %s", newpath, strerror(err));
    }
    SDLOP_EnsureCloexec(out);
    bool ok = true;
    char buf[16384];
    for (;;) {
        ssize_t n = read(in, buf, sizeof(buf));
        if (n == 0) {
            break;
        }
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            ok = SDL_SetError("Error reading from datastream: %s", strerror(errno));
            break;
        }
        for (ssize_t off = 0; off < n;) {
            ssize_t w = write(out, buf + off, (size_t)(n - off));
            if (w < 0) {
                if (errno == EINTR) {
                    continue;
                }
                ok = SDL_SetError("Error writing to datastream: %s", strerror(errno));
                break;
            }
            off += w;
        }
        if (!ok) {
            break;
        }
    }
    close(in);
    if (close(out) < 0 && ok) {
        ok = SDL_SetError("Error writing to datastream: %s", strerror(errno));
    }
    return ok;
#endif /* _WIN32 */
}

bool SDL_GetPathInfo(const char *path, SDL_PathInfo *info)
{
    SDL_PathInfo dummy;
    if (!info) {
        info = &dummy;
    }
    memset(info, 0, sizeof(*info));
    if (!path) {
        return SDL_InvalidParamError("path");
    }
#ifdef _WIN32
    wchar_t *wide = SDLOP_FsUtf8ToWide(path);
    if (!wide) {
        return SDL_OutOfMemory();
    }
    WIN32_FILE_ATTRIBUTE_DATA data;
    if (!GetFileAttributesExW(wide, GetFileExInfoStandard, &data)) {
        const DWORD err = GetLastError();
        SDL_free(wide);
        return SDL_SetError("Can't stat: error %lu", (unsigned long)err);
    }
    SDL_free(wide);
    if (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
        info->type = SDL_PATHTYPE_DIRECTORY;
        info->size = 0;
    } else if (data.dwFileAttributes & (FILE_ATTRIBUTE_DEVICE | FILE_ATTRIBUTE_REPARSE_POINT)) {
        info->type = SDL_PATHTYPE_OTHER;
        info->size = ((Uint64)data.nFileSizeHigh << 32) | data.nFileSizeLow;
    } else {
        info->type = SDL_PATHTYPE_FILE;
        info->size = ((Uint64)data.nFileSizeHigh << 32) | data.nFileSizeLow;
    }
    info->create_time = fs_filetime_to_ns(&data.ftCreationTime);
    info->modify_time = fs_filetime_to_ns(&data.ftLastWriteTime);
    info->access_time = fs_filetime_to_ns(&data.ftLastAccessTime);
    return true;
#else
    struct stat st;
    if (stat(path, &st) < 0) {
        return SDL_SetError("Can't stat: %s", strerror(errno));
    }
    if (S_ISREG(st.st_mode)) {
        info->type = SDL_PATHTYPE_FILE;
        info->size = (Uint64)st.st_size;
    } else if (S_ISDIR(st.st_mode)) {
        info->type = SDL_PATHTYPE_DIRECTORY;
        info->size = 0;
    } else {
        info->type = SDL_PATHTYPE_OTHER;
        info->size = (Uint64)st.st_size;
    }
#if defined(SDLOP_KOS)
    info->create_time = (SDL_Time)SDL_SECONDS_TO_NS(st.st_ctime);
    info->modify_time = (SDL_Time)SDL_SECONDS_TO_NS(st.st_mtime);
    info->access_time = (SDL_Time)SDL_SECONDS_TO_NS(st.st_atime);
#else
    info->create_time = (SDL_Time)SDL_SECONDS_TO_NS(st.st_ctim.tv_sec) + st.st_ctim.tv_nsec;
    info->modify_time = (SDL_Time)SDL_SECONDS_TO_NS(st.st_mtim.tv_sec) + st.st_mtim.tv_nsec;
    info->access_time = (SDL_Time)SDL_SECONDS_TO_NS(st.st_atim.tv_sec) + st.st_atim.tv_nsec;
#endif /* SDLOP_KOS */
    return true;
#endif /* _WIN32 */
}

char *SDL_GetCurrentDirectory(void)
{
#ifdef _WIN32
    DWORD len = 64;
    char *buf = NULL;
    for (;;) {
        wchar_t *wbuf = (wchar_t *)SDL_malloc((size_t)len * sizeof(wchar_t));
        if (!wbuf) {
            SDL_free(buf);
            return NULL;
        }
        const DWORD n = GetCurrentDirectoryW(len, wbuf);
        if (n > 0 && n < len - 1) {
            char *utf8 = SDLOP_FsWideToUtf8(wbuf);
            SDL_free(wbuf);
            SDL_free(buf);
            if (!utf8) {
                return NULL;
            }
            SDLOP_FsToForwardSlashes(utf8);
            /* stock SDL3 returns the directory with a trailing '/' */
            const size_t l = strlen(utf8);
            if (l == 0 || utf8[l - 1] != '/') {
                char *grown = (char *)SDL_realloc(utf8, l + 2);
                if (!grown) {
                    SDL_free(utf8);
                    return NULL;
                }
                utf8 = grown;
                utf8[l] = '/';
                utf8[l + 1] = '\0';
            }
            return utf8;
        }
        SDL_free(wbuf);
        SDL_free(buf);
        buf = NULL;
        if (n == 0) {
            SDL_SetError("getcwd failed: error %lu", (unsigned long)GetLastError());
            return NULL;
        }
        len = n + 1; /* GetCurrentDirectoryW reported the size it needs */
    }
#else
    size_t len = 64;
    char *buf = NULL;
    for (;;) {
        char *p = (char *)SDL_realloc(buf, len);
        if (!p) {
            SDL_free(buf);
            return NULL;
        }
        buf = p;
        if (getcwd(buf, len - 1) != NULL) {
            break;
        }
        if (errno != ERANGE) {
            SDL_SetError("getcwd failed: %s", strerror(errno));
            SDL_free(buf);
            return NULL;
        }
        len *= 2;
    }
    /* stock SDL3 returns the directory with a trailing '/' */
    size_t l = strlen(buf);
    if (l == 0 || buf[l - 1] != '/') {
        buf[l] = '/';
        buf[l + 1] = '\0';
    }
    return buf;
#endif /* _WIN32 */
}
