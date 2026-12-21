/*
  SDLop - miscellaneous SDL3 API: assertions, GUID strings, message boxes,
  SDL_OpenURL, power info, and the platform stubs a Linux build of stock
  SDL3 exports (SDL_RegisterApp, SDL_GDKSuspendComplete, ...).

  Ported from SDL 3.4.20 (src/SDL_assert.c, src/SDL_guid.c,
  src/dialog/unix/SDL_zenitymessagebox.c, src/misc/unix/SDL_sysurl.c,
  src/power/linux/SDL_syspower.c), (C) Sam Lantinga, zlib license.
  Process spawning uses posix_spawn directly (SDLop has no SDL_Process).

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

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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
/* GUID                                                                */
/* ------------------------------------------------------------------ */

void SDL_GUIDToString(SDL_GUID guid, char *pszGUID, int cbGUID)
{
    static const char k_rgchHexToASCII[] = "0123456789abcdef";
    if (!pszGUID || cbGUID <= 0) {
        return;
    }
    for (int i = 0; i < (int)sizeof(guid.data) && i < (cbGUID - 1) / 2; i++) {
        const unsigned char c = guid.data[i];
        *pszGUID++ = k_rgchHexToASCII[c >> 4];
        *pszGUID++ = k_rgchHexToASCII[c & 0x0F];
    }
    *pszGUID = '\0';
}

static unsigned char guid_nibble(unsigned char c)
{
    if (c >= '0' && c <= '9') {
        return (unsigned char)(c - '0');
    }
    if (c >= 'A' && c <= 'F') {
        return (unsigned char)(c - 'A' + 0x0a);
    }
    if (c >= 'a' && c <= 'f') {
        return (unsigned char)(c - 'a' + 0x0a);
    }
    return 0; /* invalid characters read as 0, like stock */
}

SDL_GUID SDL_StringToGUID(const char *pchGUID)
{
    SDL_GUID guid;
    SDL_zero(guid);
    if (!pchGUID) {
        return guid;
    }
    size_t len = strlen(pchGUID) & ~(size_t)1; /* even */
    Uint8 *p = guid.data;
    for (size_t i = 0; i < len && p < guid.data + sizeof(guid.data); i += 2, p++) {
        *p = (Uint8)((guid_nibble((unsigned char)pchGUID[i]) << 4) | guid_nibble((unsigned char)pchGUID[i + 1]));
    }
    return guid;
}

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
static char **child_environment(const char *const *extra)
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

    char **env = child_environment(extra_env);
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
/* Message boxes (zenity, as stock SDL3 does on Wayland)               */
/* ------------------------------------------------------------------ */

#define SDLOP_MAX_MSGBOX_BUTTONS 8

static SDL_AtomicInt sdlop_messagebox_count; /* stock tracks open boxes too */

#if !defined(SDLOP_WEB) && !defined(_WIN32) && !defined(__ANDROID__)
bool SDLOP_ZenityVersion(int *major, int *minor)
{
    const char *argv[] = { "zenity", "--version", NULL };
    char *out = NULL;
    if (SDLOP_RunProcess(argv, NULL, &out, true) < 0 || !out) {
        free(out);
        return false;
    }
    char *end = NULL;
    long v = strtol(out, &end, 10);
    if (v == 0 && end == out) {
        free(out);
        return SDL_SetError("failed to get zenity major version number");
    }
    *major = (int)v;
    *minor = 0;
    if (*end == '.') {
        *minor = (int)strtol(end + 1, NULL, 10);
    }
    free(out);
    return true;
}

static bool zenity_show(const SDL_MessageBoxData *data, int *buttonID)
{
    if (data->numbuttons > SDLOP_MAX_MSGBOX_BUTTONS) {
        return SDL_SetError("Too many buttons (%d max allowed)", SDLOP_MAX_MSGBOX_BUTTONS);
    }
    if (!SDLOP_ProgramInPath("zenity")) {
        return SDL_SetError("zenity is not installed");
    }
    int major = 0, minor = 0;
    if (!SDLOP_ZenityVersion(&major, &minor)) {
        return false;
    }
    const char *argv[5 + 2 + 2 + 2 + 2 * SDLOP_MAX_MSGBOX_BUTTONS + 1] = {
        "zenity", "--question", "--switch", "--no-wrap", "--no-markup"
    };
    int argc = 5;
    /* zenity 3.90 renamed --icon-name to --icon without a deprecation */
    argv[argc++] = (major > 3 || (major == 3 && minor >= 90)) ? "--icon" : "--icon-name";
    switch (data->flags & (SDL_MESSAGEBOX_ERROR | SDL_MESSAGEBOX_WARNING | SDL_MESSAGEBOX_INFORMATION)) {
    case SDL_MESSAGEBOX_ERROR:
        argv[argc++] = "dialog-error";
        break;
    case SDL_MESSAGEBOX_WARNING:
        argv[argc++] = "dialog-warning";
        break;
    default:
        argv[argc++] = "dialog-information";
        break;
    }
    if (data->title && data->title[0]) {
        argv[argc++] = "--title";
        argv[argc++] = data->title;
    } else {
        argv[argc++] = "--title=";
    }
    if (data->message && data->message[0]) {
        argv[argc++] = "--text";
        argv[argc++] = data->message;
    } else {
        argv[argc++] = "--text=";
    }
    for (int i = 0; i < data->numbuttons; ++i) {
        if (data->buttons[i].text && data->buttons[i].text[0]) {
            argv[argc++] = "--extra-button";
            argv[argc++] = data->buttons[i].text;
        } else {
            argv[argc++] = "--extra-button=";
        }
    }
    if (data->numbuttons == 0) {
        argv[argc++] = "--extra-button=OK";
    }
    argv[argc] = NULL;

    char *out = NULL;
    int code = SDLOP_RunProcess(argv, NULL, &out, true);
    if (code >= 0 && code != 255 && out) {
        char *nl = strrchr(out, '\n'); /* it likes to add a newline */
        if (nl) {
            *nl = '\0';
        }
        for (int i = 0; i < data->numbuttons; ++i) {
            if (data->buttons[i].text && strcmp(out, data->buttons[i].text) == 0) {
                *buttonID = data->buttons[i].buttonID;
                break;
            }
        }
    }
    free(out);
    return !(code < 0 || code == 255);
}
#endif /* !SDLOP_WEB && !_WIN32 */

#ifdef _WIN32
static wchar_t *utf8_to_wide(const char *text)
{
    if (!text) {
        text = "";
    }
    const int len = MultiByteToWideChar(CP_UTF8, 0, text, -1, NULL, 0);
    if (len <= 0) {
        return NULL;
    }
    wchar_t *wide = (wchar_t *)SDL_malloc((size_t)len * sizeof(wchar_t));
    if (wide) {
        MultiByteToWideChar(CP_UTF8, 0, text, -1, wide, len);
    }
    return wide;
}

/* SDL_ShowMessageBox on Win32: MessageBoxW for the simple cases, and for
 * multiple custom buttons a task dialog is the only way to label them, so
 * the buttons are mapped onto the standard set when that is enough. */
static bool win32_show_messagebox(const SDL_MessageBoxData *data, int *buttonID)
{
    UINT type = MB_OK;
    if (data->flags & SDL_MESSAGEBOX_ERROR) {
        type = MB_ICONERROR;
    } else if (data->flags & SDL_MESSAGEBOX_WARNING) {
        type = MB_ICONWARNING;
    } else if (data->flags & SDL_MESSAGEBOX_INFORMATION) {
        type = MB_ICONINFORMATION;
    }
    /* Win32 offers no way to lay out custom buttons, so the two- and
     * three-button cases map onto the closest stock box. Both branches of the
     * old left-to-right test were identical. */
    if (data->numbuttons == 3) {
        type |= MB_YESNOCANCEL;
    } else if (data->numbuttons >= 2) {
        type |= MB_OKCANCEL;
    }

    wchar_t *wtitle = utf8_to_wide(data->title);
    wchar_t *wmessage = utf8_to_wide(data->message);
    if (!wtitle || !wmessage) {
        SDL_free(wtitle);
        SDL_free(wmessage);
        return SDL_OutOfMemory();
    }
    HWND parent = NULL;
    if (data->window) {
        SDL_PropertiesID props = SDL_GetWindowProperties(data->window);
        /* It is a *pointer* property; SDL_GetNumberProperty returns 0 for it. */
        parent = (HWND)SDL_GetPointerProperty(props, SDL_PROP_WINDOW_WIN32_HWND_POINTER, NULL);
    }
    const int rc = MessageBoxW(parent, wmessage, wtitle, type);
    SDL_free(wtitle);
    SDL_free(wmessage);
    if (rc == 0) {
        return SDL_SetError("MessageBox() failed: %lu", (unsigned long)GetLastError());
    }
    /* Map the Win32 answer back onto the caller's button list. */
    int index = 0;
    switch (rc) {
    case IDOK:
        index = 0;
        break;
    case IDCANCEL:
        /* A three-button box is MB_YESNOCANCEL, where Cancel is the *third*
         * button. Mapping it to index 1 made it indistinguishable from No and
         * left buttons[2] unreachable. */
        index = (data->numbuttons >= 3) ? 2 : ((data->numbuttons > 1) ? 1 : 0);
        break;
    case IDYES:
        index = 0;
        break;
    case IDNO:
        index = 1;
        break;
    default:
        index = 0;
        break;
    }
    if (index >= data->numbuttons) {
        index = data->numbuttons - 1;
    }
    if (buttonID) {
        *buttonID = data->buttons ? data->buttons[index].buttonID : index;
    }
    return true;
}
#endif /* _WIN32 */

bool SDL_ShowMessageBox(const SDL_MessageBoxData *messageboxdata, int *buttonID)
{
    if (!messageboxdata) {
        return SDL_SetError("Parameter '%s' is invalid", "messageboxdata");
    }
    if (messageboxdata->numbuttons < 0) {
        return SDL_SetError("Invalid number of buttons");
    }
    int dummybutton;
    if (!buttonID) {
        buttonID = &dummybutton;
    }
    *buttonID = -1; /* closed without choosing (stock reports -1 then) */

    /* title/message may point into SDL_GetError() storage: copy first */
    char *title = SDL_strdup(messageboxdata->title ? messageboxdata->title : "");
    char *message = SDL_strdup(messageboxdata->message ? messageboxdata->message : "");
    if (!title || !message) {
        SDL_free(title);
        SDL_free(message);
        return false;
    }
    SDL_MessageBoxData mb = *messageboxdata;
    mb.title = title;
    mb.message = message;

    SDL_AddAtomicInt(&sdlop_messagebox_count, 1);
    SDL_Window *focus = SDL_GetKeyboardFocus();
    const bool cursor_was_visible = SDL_CursorVisible();
    SDL_ShowCursor();
    SDL_ResetKeyboard();
    SDL_ClearError();

#if defined(SDLOP_WEB)
    /* a browser modal cannot block the page, so there is no message box */
    bool result = SDL_Unsupported();
#elif defined(_WIN32)
    bool result = win32_show_messagebox(&mb, buttonID);
#elif defined(__ANDROID__)
    /* No zenity and no child process to run it: a real implementation needs
     * an AlertDialog over JNI, which does not exist yet (docs/android-status.md). */
    bool result = SDL_SetError("SDL_ShowMessageBox needs the AlertDialog JNI bridge, which is not written yet");
#else
    bool result = zenity_show(&mb, buttonID);
#endif
    if (!result) {
        if (!*SDL_GetError()) {
            SDL_SetError("No message system available");
        }
    } else {
        SDL_ClearError();
    }

    SDL_AddAtomicInt(&sdlop_messagebox_count, -1);
    if (focus && SDLOP_WindowValid(focus)) {
        SDL_RaiseWindow(focus);
    }
    if (!cursor_was_visible) {
        SDL_HideCursor();
    }
    SDL_free(title);
    SDL_free(message);
    return result;
}

bool SDL_ShowSimpleMessageBox(SDL_MessageBoxFlags flags, const char *title, const char *message, SDL_Window *window)
{
    SDL_MessageBoxData data;
    SDL_MessageBoxButtonData button;
    SDL_zero(data);
    data.flags = flags;
    data.title = title;
    data.message = message;
    data.numbuttons = 1;
    data.buttons = &button;
    data.window = window;
    SDL_zero(button);
    button.flags = SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT | SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT;
    button.text = "OK";
    return SDL_ShowMessageBox(&data, NULL);
}

/* ------------------------------------------------------------------ */
/* SDL_OpenURL                                                          */
/* ------------------------------------------------------------------ */

bool SDL_OpenURL(const char *url)
{
    if (!url) {
        return SDL_SetError("Parameter '%s' is invalid", "url");
    }
#if defined(SDLOP_WEB)
    /* an over-long URL is truncated rather than allowed to run off the end
     * of the shared scratch arena. The runtime only opens http(s) URLs: a page
     * that embeds the module must not be talked into javascript: or data: */
    if (!sdlop_host_open_url(SDLOP_WebCopyString(url))) {
        return SDL_SetError("Unsupported URL scheme (only http: and https: are opened)");
    }
    return true;
#elif defined(__ANDROID__)
    /* An Android app opens a URL with startActivity(ACTION_VIEW), which needs a
     * JNI call; nothing here forks xdg-open (there is no xdg-open, no fork).
     * docs/android-status.md tracks this as a known gap, and saying so beats
     * compiling a call to a function bionic does not have. */
    return SDL_SetError("SDL_OpenURL needs the ACTION_VIEW Intent bridge, which is not written yet");
#elif defined(_WIN32)
    wchar_t wurl[2048];
    if (MultiByteToWideChar(CP_UTF8, 0, url, -1, wurl, (int)SDL_arraysize(wurl)) <= 0) {
        return SDL_SetError("Couldn't convert the URL to UTF-16");
    }
    const HINSTANCE rc = ShellExecuteW(NULL, L"open", wurl, NULL, NULL, SW_SHOWNORMAL);
    if ((INT_PTR)rc <= 32) {
        return SDL_SetError("ShellExecute() failed: %ld", (long)(INT_PTR)rc);
    }
    return true;
#else
#ifdef __APPLE__
    const char *opener = "open";
#else
    const char *opener = "xdg-open";
#endif
    if (!SDLOP_ProgramInPath(opener)) {
        return SDL_SetError("%s is not installed", opener);
    }
    /* background process (stock: SDL_PROP_PROCESS_CREATE_BACKGROUND):
     * double fork so the browser is not our child and leaves no zombie */
    pid_t pid = fork();
    if (pid < 0) {
        return SDL_SetError("fork() failed: %s", strerror(errno));
    }
    if (pid == 0) {
        setsid();
        if (fork() == 0) {
            int devnull = open("/dev/null", O_RDWR);
            if (devnull >= 0) {
                dup2(devnull, STDIN_FILENO);
                close(devnull);
            }
            char **env = child_environment(NULL);
            const char *argv[] = { opener, url, NULL };
            if (env) {
                environ = env;
            }
            execvp(argv[0], (char *const *)argv);
            _exit(127);
        }
        _exit(0);
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    return true;
#endif
}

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
