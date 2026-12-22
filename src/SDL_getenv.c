/*
  SDLop - environment variables (SDL_getenv family), split from
  SDL_stdlib.c (SDL3 layout).

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/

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
