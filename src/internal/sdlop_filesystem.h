/*
  SDLop - filesystem helpers shared by SDL_filesystem.c (base/pref
  paths) and SDL_filesystem_ops.c (directory/file operations).

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/
#ifndef SDLOP_FILESYSTEM_H
#define SDLOP_FILESYSTEM_H

#ifdef _WIN32
#include <wchar.h>

/* UTF-8 -> wide path for the Win32 file APIs (SDL_malloc'd) */
wchar_t *SDLOP_FsUtf8ToWide(const char *utf8);
/* wide path -> UTF-8 (SDL_malloc'd) */
char *SDLOP_FsWideToUtf8(const wchar_t *wide);
/* stock SDL3 returns paths with '/' separators on every platform */
void SDLOP_FsToForwardSlashes(char *path);
#endif

#endif
