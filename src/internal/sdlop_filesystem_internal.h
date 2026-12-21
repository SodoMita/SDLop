/* SDLop - shared filesystem state/helpers across the split TUs
 * (SDL_filesystem.c, SDL_filesystem_win32.c, SDL_filesystem_folders.c,
 * SDL_filesystem_ops.c). */
#ifndef sdlop_filesystem_internal_h_
#define sdlop_filesystem_internal_h_

#include "internal/sdlop_internal.h"

#include <SDL3/SDL_filesystem.h>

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
#include <string.h>

#ifdef _WIN32
#include <shlobj.h>

wchar_t *fs_utf8_to_wide(const char *utf8);
char *fs_acp_to_utf8(const char *ansi);
char *fs_wide_to_utf8(const wchar_t *wide);
void fs_to_forward_slashes(char *path);
Uint64 fs_filetime_to_ns(const FILETIME *ft);
wchar_t *fs_utf8_dir_to_wide(const char *path);
#endif /* _WIN32 */

extern SDLOP_StaticMutex fs_lock;
extern char *cached_base_path;
extern char *cached_user_folders[SDL_FOLDER_COUNT];

#endif /* sdlop_filesystem_internal_h_ */
