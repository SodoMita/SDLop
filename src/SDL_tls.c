/* SDLop - thread-local storage (SDL_GetTLS/SDL_SetTLS/SDL_CleanupTLS)
   and the per-thread persistent-string pool built on it, split from
   SDL_thread.c (SDL3 keeps TLS in src/thread/SDL_thread.c plus the
   per-platform SDL_systls.c; SDLop's backends - pthread key, Windows FLS,
   the single-slot web fallback and the _Thread_local threaded-web slot -
   stay together here).
   Zlib license, see LICENSE. */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "internal/sdlop_internal.h"
#if defined(SDLOP_KOS) && !defined(SDLOP_WEB)
/* KolibriOS: single-threaded, no session bus, no dialogs - everything below
 * that branches on SDLOP_WEB takes the busless/web path. */
#define SDLOP_WEB 1
#endif

#if !defined(_WIN32) && !defined(SDLOP_WEB)
#include <pthread.h>
#endif

/* ------------------------------------------------------------------ */
/* Thread-local storage                                                */
/* ------------------------------------------------------------------ */

typedef struct TLSEntry
{
    void *data;
    SDL_TLSDestructorCallback destructor;
} TLSEntry;

typedef struct TLSData
{
    int limit;
    TLSEntry array[];
} TLSData;

#define TLS_ALLOC_CHUNKSIZE 4

static SDL_AtomicInt tls_next_id;

/* Thread-local storage for SDL_SetTLS(). POSIX uses a pthread key with a
 * destructor; Windows uses Fiber Local Storage, whose callback has the same
 * shape (FlsAlloc with a destructor) — Get/SetTlsValue do not. */
#ifdef _WIN32
typedef DWORD sdlop_tls_key;
static sdlop_tls_key tls_key;
static INIT_ONCE tls_once = INIT_ONCE_STATIC_INIT;
static void tls_thread_exit(void *ptr);
static void tls_init(void)
{
    tls_key = FlsAlloc(tls_thread_exit);
}
#elif defined(SDLOP_WEB_THREADS)
/* Thread-local storage via _Thread_local: every wasm instance has its own
 * globals, and the bootstrap (sdlop_web_thread_init on the main instance,
 * sdlop_web_thread_start on a worker) points __tls_base at a host-allocated
 * region for that instance. The table lives in that region, so a worker and
 * the main thread never share it. Keys are ints shared by all instances
 * (SDL_TLSID is global by contract); the per-key data is per instance. */
typedef int sdlop_tls_key;
static _Thread_local void *tls_slot;
static void tls_ensure_init(void)
{
}
static void *tls_get(void)
{
    return tls_slot;
}
static int tls_set(void *value)
{
    tls_slot = value;
    return 0;
}
#elif defined(SDLOP_WEB)
/* One thread, so thread-local storage is a single slot. This also keeps
 * pthread_key_create()/pthread_once() out of the link, exactly like the
 * primitives in sdlop_platform.h. */
typedef int sdlop_tls_key;
static void *tls_slot;
static void tls_ensure_init(void)
{
}
static void *tls_get(void)
{
    return tls_slot;
}
static int tls_set(void *value)
{
    tls_slot = value;
    return 0;
}
#else
typedef pthread_key_t sdlop_tls_key;
static sdlop_tls_key tls_key;
static pthread_once_t tls_once = PTHREAD_ONCE_INIT;
static void tls_thread_exit(void *ptr);
static void tls_init(void)
{
    pthread_key_create(&tls_key, tls_thread_exit);
}
#endif

#if !defined(SDLOP_WEB)
static void tls_ensure_init(void)
{
#ifdef _WIN32
    InitOnceExecuteOnce(&tls_once, SDLOP_OnceTrampoline, (PVOID)tls_init, NULL);
#else
    pthread_once(&tls_once, tls_init);
#endif
}

static void *tls_get(void)
{
#ifdef _WIN32
    return FlsGetValue(tls_key);
#else
    return pthread_getspecific(tls_key);
#endif
}

static int tls_set(void *value)
{
#ifdef _WIN32
    return FlsSetValue(tls_key, value) ? 0 : (int)GetLastError();
#else
    return pthread_setspecific(tls_key, value);
#endif
}
#endif /* !SDLOP_WEB */

static void tls_run_destructors(TLSData *storage)
{
    /* destructors may set TLS again: loop like pthreads does */
    for (int round = 0; storage && round < 4; round++) {
        bool any = false;
        for (int i = 0; i < storage->limit; ++i) {
            TLSEntry *e = &storage->array[i];
            if (e->destructor && e->data) {
                void *data = e->data;
                SDL_TLSDestructorCallback dtor = e->destructor;
                e->data = NULL;
                e->destructor = NULL;
                dtor(data);
                any = true;
            }
        }
        if (!any) {
            break;
        }
        storage = (TLSData *)tls_get();
    }
}

#if !defined(SDLOP_WEB)
/* Only pthread_key_create() calls this: on the web the single slot lives until
 * SDLOP_ThreadsQuit() drops it. */
static void tls_thread_exit(void *ptr)
{
    TLSData *storage = (TLSData *)ptr;
    if (!storage) {
        return;
    }
    tls_set(storage); /* destructors may call SDL_GetTLS */
    tls_run_destructors(storage);
    storage = (TLSData *)tls_get();
    tls_set(NULL);
    SDL_free(storage);
}
#endif /* !SDLOP_WEB */

void *SDL_GetTLS(SDL_TLSID *id)
{
    if (!id) {
        SDL_InvalidParamError("id");
        return NULL;
    }
    tls_ensure_init();
    int index = SDL_GetAtomicInt(id) - 1;
    TLSData *storage = (TLSData *)tls_get();
    if (!storage || index < 0 || index >= storage->limit) {
        return NULL;
    }
    return storage->array[index].data;
}

bool SDL_SetTLS(SDL_TLSID *id, const void *value, SDL_TLSDestructorCallback destructor)
{
    if (!id) {
        return SDL_InvalidParamError("id");
    }
    tls_ensure_init();

    int index = SDL_GetAtomicInt(id) - 1;
    if (index < 0) {
        int new_id = SDL_AddAtomicInt(&tls_next_id, 1) + 1;
        SDL_CompareAndSwapAtomicInt(id, 0, new_id); /* a lost race wastes an ID */
        index = SDL_GetAtomicInt(id) - 1;
    } else {
        int next = SDL_GetAtomicInt(&tls_next_id);
        while (index >= next) {
            if (SDL_CompareAndSwapAtomicInt(&tls_next_id, next, index + 1)) {
                break;
            }
            next = SDL_GetAtomicInt(&tls_next_id);
        }
    }

    TLSData *storage = (TLSData *)tls_get();
    if (!storage || index >= storage->limit) {
        int oldlimit = storage ? storage->limit : 0;
        int newlimit = index + TLS_ALLOC_CHUNKSIZE;
        TLSData *grown = (TLSData *)SDL_realloc(storage, sizeof(*storage) + (size_t)newlimit * sizeof(TLSEntry));
        if (!grown) {
            return false;
        }
        storage = grown;
        storage->limit = newlimit;
        for (int i = oldlimit; i < newlimit; ++i) {
            storage->array[i].data = NULL;
            storage->array[i].destructor = NULL;
        }
        if (tls_set(storage) != 0) {
            SDL_free(storage);
            return SDL_SetError("thread-local storage allocation failed");
        }
    }
    storage->array[index].data = (void *)value;
    storage->array[index].destructor = destructor;
    return true;
}

void SDL_CleanupTLS(void)
{
    tls_ensure_init();
    TLSData *storage = (TLSData *)tls_get();
    if (storage) {
        tls_run_destructors(storage);
        storage = (TLSData *)tls_get();
        tls_set(NULL);
        SDL_free(storage);
    }
}

/* SDL3's SDL_GetPersistentString(): return a per-thread stable copy, so
 * strings like device names stay valid after the owning object is freed.
 * Uses the TLS machinery above; SDL_CleanupTLS() frees the pool. */
typedef struct PersistentStrings
{
    char **items;
    int count;
    int capacity;
} PersistentStrings;

static SDL_TLSID persistent_strings_id;

static void sdloP_free_persistent_strings(void *value)
{
    PersistentStrings *strings = (PersistentStrings *)value;
    if (strings) {
        for (int i = 0; i < strings->count; ++i) {
            SDL_free(strings->items[i]);
        }
        SDL_free(strings->items);
        SDL_free(strings);
    }
}

const char *SDLOP_GetPersistentString(const char *string)
{
    if (!string) {
        return NULL;
    }
    if (!*string) {
        return "";
    }

    PersistentStrings *strings = (PersistentStrings *)SDL_GetTLS(&persistent_strings_id);
    if (!strings) {
        strings = (PersistentStrings *)SDL_calloc(1, sizeof(*strings));
        if (!strings) {
            return NULL;
        }
        if (!SDL_SetTLS(&persistent_strings_id, strings, sdloP_free_persistent_strings)) {
            SDL_free(strings);
            return NULL;
        }
    }

    for (int i = 0; i < strings->count; ++i) {
        if (strcmp(strings->items[i], string) == 0) {
            return strings->items[i];
        }
    }
    if (strings->count == strings->capacity) {
        int capacity = strings->capacity ? strings->capacity * 2 : 8;
        char **items = (char **)SDL_realloc(strings->items, (size_t)capacity * sizeof(*items));
        if (!items) {
            return NULL;
        }
        strings->items = items;
        strings->capacity = capacity;
    }
    char *copy = SDL_strdup(string);
    if (!copy) {
        return NULL;
    }
    strings->items[strings->count++] = copy;
    return copy;
}

