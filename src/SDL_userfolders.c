/*
  SDLop - XDG user folders (Documents/Downloads/... lookup), split
  from SDL_filesystem.c (SDL3 layout).

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/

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

#include <SDL3/SDL_filesystem.h>

#ifdef _WIN32
#include <shlobj.h> /* SHGetKnownFolderPath (FOLDERID_*) */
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
#include <errno.h>
#include <stdio.h>

/* ------------------------------------------------------------------ */
/* User folders (XDG user-dirs)                                        */
/* ------------------------------------------------------------------ */

#ifndef _WIN32
static char *xdg_user_dir_from_config(const char *type)
{
    const char *home = SDL_getenv("HOME");
    if (!home) {
        return NULL;
    }
    char config_file[4096];
    const char *config_home = SDL_getenv("XDG_CONFIG_HOME");
    if (config_home && *config_home) {
        (void)SDL_snprintf(config_file, sizeof(config_file), "%s/user-dirs.dirs", config_home);
    } else {
        (void)SDL_snprintf(config_file, sizeof(config_file), "%s/.config/user-dirs.dirs", home);
    }
    FILE *file = fopen(config_file, "r");
    if (!file) {
        return NULL;
    }

    char *user_dir = NULL;
    char buffer[512];
    const size_t type_len = strlen(type);
    while (fgets(buffer, sizeof(buffer), file)) {
        size_t len = strlen(buffer);
        if (len > 0 && buffer[len - 1] == '\n') {
            buffer[len - 1] = '\0';
        }
        char *p = buffer;
        while (*p == ' ' || *p == '\t') {
            p++;
        }
        if (strncmp(p, "XDG_", 4) != 0) {
            continue;
        }
        p += 4;
        if (strncmp(p, type, type_len) != 0) {
            continue;
        }
        p += type_len;
        if (strncmp(p, "_DIR", 4) != 0) {
            continue;
        }
        p += 4;
        while (*p == ' ' || *p == '\t') {
            p++;
        }
        if (*p != '=') {
            continue;
        }
        p++;
        while (*p == ' ' || *p == '\t') {
            p++;
        }
        if (*p != '"') {
            continue;
        }
        p++;
        bool relative = false;
        if (strncmp(p, "$HOME/", 6) == 0) {
            p += 6;
            relative = true;
        } else if (*p != '/') {
            continue;
        }

        SDL_free(user_dir);
        size_t l = (relative ? strlen(home) + 1 : 0) + strlen(p) + 1;
        user_dir = (char *)SDL_malloc(l);
        if (!user_dir) {
            break;
        }
        if (relative) {
            (void)SDL_snprintf(user_dir, l, "%s/", home);
        } else {
            *user_dir = '\0';
        }
        char *d = user_dir + strlen(user_dir);
        while (*p && *p != '"') {
            if (*p == '\\' && p[1] != '\0') {
                p++;
            }
            *d++ = *p++;
        }
        *d = '\0';
    }
    fclose(file);
    return user_dir;
}
#endif /* !_WIN32 */

#ifndef _WIN32
static char *xdg_user_dir_lookup(const char *type)
{
    char *dir = xdg_user_dir_from_config(type);
    if (dir) {
        return dir;
    }
    /* historical fallback: only the desktop folder has a default */
    const char *home = SDL_getenv("HOME");
    if (home && strcmp(type, "DESKTOP") == 0) {
        size_t l = strlen(home) + sizeof("/Desktop");
        dir = (char *)SDL_malloc(l);
        if (dir) {
            (void)SDL_snprintf(dir, l, "%s/Desktop", home);
        }
        return dir;
    }
    return NULL;
}
#endif /* !_WIN32 */

static char *lookup_user_folder(SDL_Folder folder)
{
    char *result = NULL;
#ifndef _WIN32
    const char *param = NULL;
#endif

#ifdef _WIN32
    /* Windows has no XDG: ask the Shell for the real folder. Before this the
     * Win32 build fell through to the XDG code below, so every folder came
     * from $HOME/.config/user-dirs.dirs (absent on Windows) and Saved
     * Games / Screenshots reported "unavailable on XDG". */
    {
        static const struct {
            SDL_Folder folder;
            const GUID *id;
        } known[] = {
            { SDL_FOLDER_HOME,        &FOLDERID_Profile },
            { SDL_FOLDER_DESKTOP,     &FOLDERID_Desktop },
            { SDL_FOLDER_DOCUMENTS,   &FOLDERID_Documents },
            { SDL_FOLDER_DOWNLOADS,   &FOLDERID_Downloads },
            { SDL_FOLDER_MUSIC,       &FOLDERID_Music },
            { SDL_FOLDER_PICTURES,    &FOLDERID_Pictures },
            { SDL_FOLDER_PUBLICSHARE, &FOLDERID_Public },
            { SDL_FOLDER_TEMPLATES,   &FOLDERID_Templates },
            { SDL_FOLDER_VIDEOS,      &FOLDERID_Videos },
            { SDL_FOLDER_SAVEDGAMES,  &FOLDERID_SavedGames },
            { SDL_FOLDER_SCREENSHOTS, &FOLDERID_Screenshots },
        };
        for (size_t i = 0; i < SDL_arraysize(known); i++) {
            if (known[i].folder != folder) {
                continue;
            }
            PWSTR wide = NULL;
            /* KF_FLAG_DONT_VERIFY: the Shell's existence check can fail with
             * ERROR_FILE_NOT_FOUND on Win7 for a localized profile path even
             * though the directory exists (measured under ctest). Returning
             * the configured path is the useful behaviour for an app. */
            const HRESULT hr = SHGetKnownFolderPath(known[i].id, KF_FLAG_DONT_VERIFY, NULL, &wide);
            if (FAILED(hr)) {
                SDL_SetError("Couldn't find folder %d (HRESULT 0x%08lx)", (int)folder, (unsigned long)hr);
                return NULL;
            }
            const int bytes = WideCharToMultiByte(CP_UTF8, 0, wide, -1, NULL, 0, NULL, NULL);
            if (bytes > 0) {
                result = (char *)SDL_malloc((size_t)bytes + 1);
                if (result) {
                    if (WideCharToMultiByte(CP_UTF8, 0, wide, -1, result, bytes, NULL, NULL) <= 0) {
                        SDL_free(result);
                        result = NULL;
                    }
                }
            }
            CoTaskMemFree(wide);
            if (!result) {
                return NULL;
            }
            /* SDL reports folders with a trailing separator */
            for (char *p = result; *p; p++) {
                if (*p == '\\') {
                    *p = '/';
                }
            }
            const size_t l = SDL_strlen(result);
            if (l == 0 || result[l - 1] != '/') {
                char *with_slash = (char *)SDL_realloc(result, l + 2);
                if (!with_slash) {
                    SDL_free(result);
                    return NULL;
                }
                with_slash[l] = '/';
                with_slash[l + 1] = '\0';
                result = with_slash;
            }
            return result;
        }
        SDL_SetError("Invalid SDL_Folder: %d", (int)folder);
        return NULL;
    }
#else
    switch (folder) {
    case SDL_FOLDER_HOME: {
        const char *home = SDL_getenv("HOME");
        if (!home) {
            SDL_SetError("No $HOME environment variable available");
            return NULL;
        }
        result = SDL_strdup(home);
        break;
    }
    case SDL_FOLDER_DESKTOP:     param = "DESKTOP"; break;
    case SDL_FOLDER_DOCUMENTS:   param = "DOCUMENTS"; break;
    case SDL_FOLDER_DOWNLOADS:   param = "DOWNLOAD"; break;
    case SDL_FOLDER_MUSIC:       param = "MUSIC"; break;
    case SDL_FOLDER_PICTURES:    param = "PICTURES"; break;
    case SDL_FOLDER_PUBLICSHARE: param = "PUBLICSHARE"; break;
    case SDL_FOLDER_TEMPLATES:   param = "TEMPLATES"; break;
    case SDL_FOLDER_VIDEOS:      param = "VIDEOS"; break;
    case SDL_FOLDER_SAVEDGAMES:
        SDL_SetError("Saved Games folder unavailable on XDG");
        return NULL;
    case SDL_FOLDER_SCREENSHOTS:
        SDL_SetError("Screenshots folder unavailable on XDG");
        return NULL;
    default:
        SDL_SetError("Invalid SDL_Folder: %d", (int)folder);
        return NULL;
    }

    if (param) {
        result = xdg_user_dir_lookup(param);
        if (!result) {
            SDL_SetError("XDG directory not available");
            return NULL;
        }
    }
    if (!result) {
        return NULL;
    }
    size_t l = strlen(result);
    char *with_slash = (char *)SDL_realloc(result, l + 2);
    if (!with_slash) {
        SDL_free(result);
        return NULL;
    }
    with_slash[l] = '/';
    with_slash[l + 1] = '\0';
    return with_slash;
#endif /* !_WIN32 */
}

const char *SDL_GetUserFolder(SDL_Folder folder)
{
    const int idx = (int)folder;
    if (idx < 0 || idx >= SDL_FOLDER_COUNT) {
        SDL_InvalidParamError("folder");
        return NULL;
    }
    SDLOP_MUTEX_LOCK(SDLOP_SM(&fs_lock));
    if (!cached_user_folders[idx]) {
        cached_user_folders[idx] = lookup_user_folder(folder);
    }
    const char *result = cached_user_folders[idx];
    SDLOP_MUTEX_UNLOCK(SDLOP_SM(&fs_lock));
    return result;
}

/* Called from SDL_Quit (stock frees its caches in SDL_QuitFilesystem). */
void SDLOP_QuitFilesystem(void)
{
    SDLOP_MUTEX_LOCK(SDLOP_SM(&fs_lock));
    SDL_free(cached_base_path);
    cached_base_path = NULL;
    for (int i = 0; i < SDL_FOLDER_COUNT; i++) {
        SDL_free(cached_user_folders[i]);
        cached_user_folders[i] = NULL;
    }
    SDLOP_MUTEX_UNLOCK(SDLOP_SM(&fs_lock));
}

