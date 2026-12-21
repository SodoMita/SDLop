/* SDLop - assertions (SDL_assert.h). Split from SDL_misc.c at its
   section banners (SDL3: src/SDL_assert.c). */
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
/* Assertions                                                           */
/* ------------------------------------------------------------------ */

#define SDLOP_ASSERT_STACK_MSG 256

static SDL_AssertState SDLCALL prompt_assertion(const SDL_AssertData *data, void *userdata);

static SDL_AssertData *triggered_assertions = NULL;
static SDL_Mutex *assertion_mutex = NULL;
static SDL_AssertionHandler assertion_handler = prompt_assertion;
static void *assertion_userdata = NULL;

static void assert_print(const char *fmt, ...) SDL_PRINTF_VARARG_FUNC(1);
static void assert_print(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    SDL_LogMessageV(SDL_LOG_CATEGORY_ASSERT, SDL_LOG_PRIORITY_WARN, fmt, ap);
    va_end(ap);
}

static int render_assert_message(char *buf, size_t len, const SDL_AssertData *data)
{
    return snprintf(buf, len, "Assertion failure at %s (%s:%d), triggered %u %s:\n  '%s'", data->function,
                    data->filename, data->linenum, data->trigger_count,
                    data->trigger_count == 1 ? "time" : "times", data->condition);
}

static void generate_assertion_report(void)
{
    const SDL_AssertData *item = triggered_assertions;
    /* stock prints this only when the app installed its own handler */
    if (item && assertion_handler != prompt_assertion) {
        assert_print("\n\nSDL assertion report.\n");
        assert_print("All SDL assertions between last init/quit:\n\n");
        while (item) {
            assert_print("'%s'\n"
                         "    * %s (%s:%d)\n"
                         "    * triggered %u time%s.\n"
                         "    * always ignore: %s.\n",
                         item->condition, item->function, item->filename, item->linenum, item->trigger_count,
                         item->trigger_count == 1 ? "" : "s", item->always_ignore ? "yes" : "no");
            item = item->next;
        }
        assert_print("\n");
        SDL_ResetAssertionReport();
    }
}

static SDL_NORETURN void abort_assertion(void)
{
    SDL_Quit();
    abort();
}

static SDL_AssertState SDLCALL prompt_assertion(const SDL_AssertData *data, void *userdata)
{
    (void)userdata;
    SDL_AssertState state = SDL_ASSERTION_ABORT;
    char stack_buf[SDLOP_ASSERT_STACK_MSG];
    char *message = stack_buf;
    int len = render_assert_message(message, sizeof(stack_buf), data);
    if (len >= (int)sizeof(stack_buf)) {
        char *big = (char *)malloc((size_t)len + 1);
        if (big) {
            message = big;
            len = render_assert_message(message, (size_t)len + 1, data);
        }
    }
    if (len < 0) {
        if (message != stack_buf) {
            free(message);
        }
        return SDL_ASSERTION_ABORT;
    }
    assert_print("\n\n%s\n\n", message);

    /* the env/hint override keeps unit tests from blocking in a GUI */
    const char *hint = SDL_GetHint(SDL_HINT_ASSERT);
    if (hint) {
        if (message != stack_buf) {
            free(message);
        }
        if (strcmp(hint, "abort") == 0) {
            return SDL_ASSERTION_ABORT;
        } else if (strcmp(hint, "break") == 0) {
            return SDL_ASSERTION_BREAK;
        } else if (strcmp(hint, "retry") == 0) {
            return SDL_ASSERTION_RETRY;
        } else if (strcmp(hint, "ignore") == 0) {
            return SDL_ASSERTION_IGNORE;
        } else if (strcmp(hint, "always_ignore") == 0) {
            return SDL_ASSERTION_ALWAYS_IGNORE;
        }
        return SDL_ASSERTION_ABORT;
    }

    /* leave exclusive fullscreen so the prompt is visible */
    SDL_Window *window = SDL_GetKeyboardFocus();
    if (window && !(window->has_fullscreen_mode && (window->flags & SDL_WINDOW_FULLSCREEN))) {
        window = NULL;
    }
    if (window) {
        SDL_MinimizeWindow(window);
    }

    const SDL_MessageBoxButtonData buttons[] = {
        { 0, SDL_ASSERTION_RETRY, "Retry" },
        { 0, SDL_ASSERTION_BREAK, "Break" },
        { 0, SDL_ASSERTION_ABORT, "Abort" },
        { SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT, SDL_ASSERTION_IGNORE, "Ignore" },
        { SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT, SDL_ASSERTION_ALWAYS_IGNORE, "Always Ignore" },
    };
    SDL_MessageBoxData mb;
    SDL_zero(mb);
    mb.flags = SDL_MESSAGEBOX_WARNING;
    mb.window = window;
    mb.title = "Assertion Failed";
    mb.message = message;
    mb.numbuttons = (int)SDL_arraysize(buttons);
    mb.buttons = buttons;
    int selected = -1;
    if (SDL_ShowMessageBox(&mb, &selected)) {
        state = selected == -1 ? SDL_ASSERTION_IGNORE : (SDL_AssertState)selected;
    } else {
        for (;;) {
            char buf[32];
            fprintf(stderr, "Abort/Break/Retry/Ignore/AlwaysIgnore? [abriA] : ");
            fflush(stderr);
            if (!fgets(buf, sizeof(buf), stdin)) {
                break; /* no terminal: abort */
            }
            if (buf[0] == 'a') {
                state = SDL_ASSERTION_ABORT;
                break;
            } else if (buf[0] == 'b') {
                state = SDL_ASSERTION_BREAK;
                break;
            } else if (buf[0] == 'r') {
                state = SDL_ASSERTION_RETRY;
                break;
            } else if (buf[0] == 'i') {
                state = SDL_ASSERTION_IGNORE;
                break;
            } else if (buf[0] == 'A') {
                state = SDL_ASSERTION_ALWAYS_IGNORE;
                break;
            }
        }
    }
    if (window) {
        SDL_RestoreWindow(window);
    }
    if (message != stack_buf) {
        free(message);
    }
    return state;
}

SDL_AssertState SDL_ReportAssertion(SDL_AssertData *data, const char *func, const char *file, int line)
{
    SDL_AssertState state = SDL_ASSERTION_IGNORE;
    static int assertion_running = 0;
    static SDL_SpinLock spinlock = 0;

    SDL_LockSpinlock(&spinlock);
    if (!assertion_mutex) {
        assertion_mutex = SDL_CreateMutex();
        if (!assertion_mutex) {
            SDL_UnlockSpinlock(&spinlock);
            return SDL_ASSERTION_IGNORE;
        }
    }
    SDL_UnlockSpinlock(&spinlock);
    SDL_LockMutex(assertion_mutex);

    if (data->trigger_count == 0) {
        data->function = func;
        data->filename = file;
        data->linenum = line;
    }
    data->trigger_count++;
    if (data->trigger_count == 1) {
        data->next = triggered_assertions;
        triggered_assertions = data;
    }

    assertion_running++;
    if (assertion_running > 1) { /* assert during assert */
        if (assertion_running == 2) {
            abort_assertion();
        } else if (assertion_running == 3) {
            abort();
        } else {
            for (;;) {
            }
        }
    }
    if (!data->always_ignore) {
        state = assertion_handler(data, assertion_userdata);
    }
    switch (state) {
    case SDL_ASSERTION_ALWAYS_IGNORE:
        state = SDL_ASSERTION_IGNORE;
        data->always_ignore = true;
        break;
    case SDL_ASSERTION_IGNORE:
    case SDL_ASSERTION_RETRY:
    case SDL_ASSERTION_BREAK:
        break; /* the macro handles these */
    case SDL_ASSERTION_ABORT:
        abort_assertion();
    }
    assertion_running--;
    SDL_UnlockMutex(assertion_mutex);
    return state;
}

void SDLOP_AssertionsQuit(void)
{
    generate_assertion_report();
    if (assertion_mutex) {
        SDL_DestroyMutex(assertion_mutex);
        assertion_mutex = NULL;
    }
}

void SDL_SetAssertionHandler(SDL_AssertionHandler handler, void *userdata)
{
    if (handler) {
        assertion_handler = handler;
        assertion_userdata = userdata;
    } else {
        assertion_handler = prompt_assertion;
        assertion_userdata = NULL;
    }
}

const SDL_AssertData *SDL_GetAssertionReport(void)
{
    return triggered_assertions;
}

void SDL_ResetAssertionReport(void)
{
    SDL_AssertData *next;
    for (SDL_AssertData *item = triggered_assertions; item; item = next) {
        next = (SDL_AssertData *)item->next;
        item->always_ignore = false;
        item->trigger_count = 0;
        item->next = NULL;
    }
    triggered_assertions = NULL;
}

SDL_AssertionHandler SDL_GetDefaultAssertionHandler(void)
{
    return prompt_assertion;
}

SDL_AssertionHandler SDL_GetAssertionHandler(void **puserdata)
{
    if (puserdata) {
        *puserdata = assertion_userdata;
    }
    return assertion_handler;
}
