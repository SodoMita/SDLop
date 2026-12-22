/*
  SDLop - miscellaneous SDL3 API: child-process spawning for message
  boxes, SDL_OpenURL and the file dialogs, plus the platform stubs a
  Linux build of stock SDL3 exports (SDL_RegisterApp,
  SDL_GDKSuspendComplete, ...). Assertions live in SDL_assert.c, GUID
  strings in SDL_guid.c, power info in SDL_power.c and message boxes
  in SDL_messagebox.c.

  Ported from SDL 3.4.20 (src/misc/unix/SDL_sysurl.c), (C) Sam Lantinga,
  zlib license. Process spawning uses posix_spawn directly (SDLop has
  no SDL_Process).

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#define SDL_MAIN_NOIMPL

#include "internal/sdlop_internal.h"
/* SDL_RegisterApp / SDL_UnregisterApp / SDL_GDKSuspendComplete are declared
 * under #if defined(SDL_PLATFORM_WINDOWS) in SDL_main.h, and without this
 * include their definitions here compile without a dllexport prototype, so
 * they drop out of the DLL's export list as soon as the build stops relying
 * on auto-export. SDL_MAIN_NOIMPL above keeps the header from emitting main. */
#include <SDL3/SDL_main.h>

#ifdef _WIN32
/* Win32 has no posix_spawn/dirent/unistd; the few places that need them
 * (SDL_OpenURL, the file dialogs) use ShellExecuteExW instead. */
#include <shellapi.h>
#else
#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>
#endif

#if defined(SDLOP_WEB)
#include "video/web/sdlop_web_host.h"
#elif defined(__ANDROID__)
/* bionic has no <spawn.h> and no posix_spawn: Android apps do not fork and
 * exec helper programs, they send Intents. Everything below that shells out
 * (zenity message boxes, xdg-open, portal dialogs) is excluded on Android
 * instead of failing to compile - see the stubs further down. */
#elif !defined(_WIN32)
#include <spawn.h>
#include <sys/wait.h>
#ifdef __HAIKU__
#include <drivers/Drivers.h>
#include <sys/ioctl.h>
#endif
#ifdef __APPLE__
#include <crt_externs.h>
#define environ (*_NSGetEnviron())
#else
extern char **environ;
#endif
#endif

/* ------------------------------------------------------------------ */
/* Child processes (message boxes, URLs)                               */
/* ------------------------------------------------------------------ */

#if !defined(SDLOP_WEB) && !defined(_WIN32) && !defined(__ANDROID__)
/* is `prog` an executable in $PATH? (posix_spawnp would tell us too,
 * but glibc reports a missing program only through the exit status) */
bool SDLOP_ProgramInPath(const char *prog)
{
    const char *path = getenv("PATH");
    if (!path || !*path) {
        path = "/usr/local/bin:/usr/bin:/bin";
    }
    char buf[4096];
    while (*path) {
        const char *end = strchr(path, ':');
        size_t n = end ? (size_t)(end - path) : strlen(path);
        if (n > 0 && n + strlen(prog) + 2 < sizeof(buf)) {
            memcpy(buf, path, n);
            buf[n] = '/';
            strcpy(buf + n + 1, prog);
            if (access(buf, X_OK) == 0) {
                return true;
            }
        }
        if (!end) {
            break;
        }
        path = end + 1;
    }
    return false;
}

/* environment without LD_PRELOAD (stock: Steam's overlay breaks browsers) */
 char **SDLOP_child_environment(const char *const *extra)
{
    size_t n = 0, nextra = 0;
    while (environ && environ[n]) {
        n++;
    }
    while (extra && extra[nextra]) {
        nextra++;
    }
    char **env = (char **)calloc(n + nextra + 1, sizeof(char *));
    if (!env) {
        return NULL;
    }
    size_t k = 0;
    for (size_t i = 0; i < n; i++) {
        if (strncmp(environ[i], "LD_PRELOAD=", 11) == 0) {
            continue;
        }
        bool overridden = false; /* extra "NAME=value" replaces NAME */
        for (size_t j = 0; j < nextra && !overridden; j++) {
            const char *eq = strchr(extra[j], '=');
            const size_t len = eq ? (size_t)(eq - extra[j]) + 1 : 0;
            overridden = len && strncmp(environ[i], extra[j], len) == 0;
        }
        if (!overridden) {
            env[k++] = environ[i];
        }
    }
    for (size_t j = 0; j < nextra; j++) {
        env[k++] = (char *)extra[j];
    }
    return env;
}

/* run argv; with `output`, capture stdout (malloc'ed, NUL-terminated).
 * Returns the exit status (0-255), or -1 when it could not be run. */
int SDLOP_RunProcess(const char *const *argv, const char *const *extra_env, char **output, bool wait_for_exit)
{
    int pipefd[2] = { -1, -1 };
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    if (output) {
        *output = NULL;
        if (SDLOP_PipeCreate(pipefd, true, false) != 0) {
            posix_spawn_file_actions_destroy(&fa);
            SDL_SetError("pipe() failed: %s", strerror(errno));
            return -1;
        }
        posix_spawn_file_actions_adddup2(&fa, pipefd[1], STDOUT_FILENO);
    } else {
        posix_spawn_file_actions_addopen(&fa, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
    }
    posix_spawn_file_actions_addopen(&fa, STDIN_FILENO, "/dev/null", O_RDONLY, 0);

    char **env = SDLOP_child_environment(extra_env);
    pid_t pid = -1;
    int rc = posix_spawnp(&pid, argv[0], &fa, NULL, (char *const *)argv, env ? env : environ);
    free(env);
    posix_spawn_file_actions_destroy(&fa);
    if (output) {
        close(pipefd[1]);
    }
    if (rc != 0) {
        if (output) {
            close(pipefd[0]);
        }
        SDL_SetError("Couldn't run %s: %s", argv[0], strerror(rc));
        return -1;
    }

    if (output) {
        size_t cap = 256, len = 0;
        char *buf = (char *)malloc(cap);
        for (;;) {
            if (buf && len + 1 >= cap) {
                char *nb = (char *)realloc(buf, cap * 2);
                if (!nb) {
                    free(buf);
                    buf = NULL;
                } else {
                    buf = nb;
                    cap *= 2;
                }
            }
            char tmp[256];
            ssize_t r = read(pipefd[0], buf ? buf + len : tmp, buf ? cap - len - 1 : sizeof(tmp));
            if (r < 0 && errno == EINTR) {
                continue;
            }
            if (r <= 0) {
                break;
            }
            if (buf) {
                len += (size_t)r;
            }
        }
        close(pipefd[0]);
        if (buf) {
            buf[len] = '\0';
        }
        *output = buf;
    }
    if (!wait_for_exit) {
        return 0;
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) {
            return -1;
        }
    }
    if (WIFEXITED(status)) {
        return WEXITSTATUS(status);
    }
    return -1;
}
#endif /* !SDLOP_WEB && !_WIN32 && !__ANDROID__ */

/* Android has no child processes: keep the symbols the rest of the tree
 * references, but every one of them reports "not available" instead of
 * pretending. Same shape as the web stubs, different reason. */
#if defined(__ANDROID__)
bool SDLOP_ProgramInPath(const char *prog)
{
    (void)prog;
    return false;
}

int SDLOP_RunProcess(const char *const *argv, const char *const *extra_env, char **output, bool wait_for_exit)
{
    (void)argv;
    (void)extra_env;
    (void)wait_for_exit;
    if (output) {
        *output = NULL;
    }
    return SDL_SetError("Android apps cannot run child processes; use an Intent");
}

bool SDLOP_ZenityVersion(int *major, int *minor)
{
    (void)major;
    (void)minor;
    return false;
}
#endif /* __ANDROID__ */

/* ------------------------------------------------------------------ */
/* Platform stubs (what a Linux build of stock SDL3 exports)           */
/* ------------------------------------------------------------------ */

bool SDL_RegisterApp(const char *name, Uint32 style, void *hInst)
{
    (void)name;
    (void)style;
    (void)hInst;
    return SDL_Unsupported(); /* Windows only */
}

void SDL_UnregisterApp(void)
{
    SDL_Unsupported();
}

void SDL_GDKSuspendComplete(void)
{
    SDL_Unsupported(); /* GDK only */
}
