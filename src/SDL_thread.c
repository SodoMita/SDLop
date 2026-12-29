/*
  SDLop - threads and SDL_InitState (SDL_thread.h). Atomics live in
  SDL_atomic.c, mutexes in SDL_mutex.c and thread-local storage in
  SDL_tls.c.

  Thin POSIX/C11 implementations with SDL 3.4.20 semantics (ported from
  SDL3's src/thread/pthread):
    - SDL_SetCurrentThreadPriority() maps to nice values (19/0/-10/-20) or
      SCHED_RR when SDL_HINT_THREAD_FORCE_REALTIME_TIME_CRITICAL is set.
      There is no RealtimeKit fallback; the SDL_system.h Linux priority
      entry points use setpriority() / sched_setscheduler() directly.

  Copyright (C) 1997-2026 Sam Lantinga (SDL3 parts), zlib license.

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "internal/sdlop_internal.h"
#if defined(SDLOP_KOS) && !defined(SDLOP_WEB)
/* KolibriOS: single-threaded, no session bus, no dialogs - everything below
 * that branches on SDLOP_WEB takes the busless/web path. */
#define SDLOP_WEB 1
#endif
#if defined(_MSC_VER)
#include <intrin.h> /* YieldProcessor */
#endif

#if !defined(_WIN32) && !defined(SDLOP_WEB)
#include <pthread.h>
#if defined(SDLOP_HAVE_PTHREAD_NP_H) && SDLOP_HAVE_PTHREAD_NP_H
#include <pthread_np.h>
#endif
#if defined(__linux__) || defined(__ANDROID__) || defined(__APPLE__)
#include <dlfcn.h>
#ifndef RTLD_DEFAULT
#define RTLD_DEFAULT NULL
#endif
#endif
#ifdef __HAIKU__
#include <kernel/OS.h>
#endif
#include <sched.h>
#if !defined(SDLOP_KOS)
#include <semaphore.h>
#endif
#if !defined(SDLOP_WEB)
#include <signal.h>
#if !defined(SDLOP_KOS)
#include <sys/resource.h>
#endif
#endif
#ifdef __linux__
#include <sys/syscall.h>
#endif
#include <unistd.h>
#endif

/* ------------------------------------------------------------------ */
/* SDL_InitState                                                       */
/* ------------------------------------------------------------------ */

bool SDL_ShouldInit(SDL_InitState *state)
{
    while (SDL_GetAtomicInt(&state->status) != SDL_INIT_STATUS_INITIALIZED) {
        if (SDL_CompareAndSwapAtomicInt(&state->status, SDL_INIT_STATUS_UNINITIALIZED, SDL_INIT_STATUS_INITIALIZING)) {
            state->thread = SDL_GetCurrentThreadID();
            return true;
        }
        SDL_Delay(1); /* another thread is mid-transition */
    }
    return false;
}

bool SDL_ShouldQuit(SDL_InitState *state)
{
    while (SDL_GetAtomicInt(&state->status) != SDL_INIT_STATUS_UNINITIALIZED) {
        if (SDL_CompareAndSwapAtomicInt(&state->status, SDL_INIT_STATUS_INITIALIZED, SDL_INIT_STATUS_UNINITIALIZING)) {
            state->thread = SDL_GetCurrentThreadID();
            return true;
        }
        SDL_Delay(1);
    }
    return false;
}

void SDL_SetInitialized(SDL_InitState *state, bool initialized)
{
    SDL_SetAtomicInt(&state->status, initialized ? SDL_INIT_STATUS_INITIALIZED : SDL_INIT_STATUS_UNINITIALIZED);
}

/* ------------------------------------------------------------------ */
/* Threads                                                             */
/* ------------------------------------------------------------------ */

#define SDLOP_THREAD_MAGIC 0x54485244u /* 'THRD' */

/* Live-thread registry: `SDL_Thread *` handles are opaque to callers and a
 * joined/detached object is freed, so a magic field alone would be a
 * use-after-free read (the memory can be handed out again). Validity is
 * therefore "is this pointer still registered". (utils b0e7d28) */
static SDLOP_STATIC_MUTEX(thread_registry_lock);
static SDL_Thread *thread_registry;

struct SDL_Thread
{
    Uint32 magic;
    SDL_ThreadID threadid;
#ifdef _WIN32
    HANDLE handle;
    unsigned handle_id;
#elif defined(SDLOP_WEB)
    int handle; /* nothing is ever created, but the field stays for the
                   join/detach paths to have something to carry */
#else
    pthread_t handle;
#endif
    int status;
    SDL_AtomicInt state; /* SDL_ThreadState */
    char *name;
    size_t stacksize;
    SDL_ThreadFunction userfunc;
    void *userdata;
    SDL_Semaphore *started; /* creator waits until the name/id are set */
    SDL_FunctionPointer pfnEndThread; /* Windows: the CRT's _endthreadex */
    SDL_FunctionPointer pfnBeginThread; /* Windows: the app's _beginthreadex */
    struct SDL_Thread *registry_next;
};

static void thread_register(SDL_Thread *thread)
{
    SDLOP_MUTEX_LOCK(SDLOP_SM(&thread_registry_lock));
    thread->registry_next = thread_registry;
    thread_registry = thread;
    SDLOP_MUTEX_UNLOCK(SDLOP_SM(&thread_registry_lock));
}

static void thread_unregister(SDL_Thread *thread)
{
    SDLOP_MUTEX_LOCK(SDLOP_SM(&thread_registry_lock));
    SDL_Thread **link = &thread_registry;
    while (*link) {
        if (*link == thread) {
            *link = thread->registry_next;
            break;
        }
        link = &(*link)->registry_next;
    }
    SDLOP_MUTEX_UNLOCK(SDLOP_SM(&thread_registry_lock));
}

static bool thread_valid(SDL_Thread *thread)
{
    if (!thread) {
        SDL_InvalidParamError("thread");
        return false;
    }

    bool found = false;
    SDLOP_MUTEX_LOCK(SDLOP_SM(&thread_registry_lock));
    for (SDL_Thread *t = thread_registry; t; t = t->registry_next) {
        if (t == thread) {
            found = true;
            break;
        }
    }
    SDLOP_MUTEX_UNLOCK(SDLOP_SM(&thread_registry_lock));

    if (!found) {
        SDL_InvalidParamError("thread");
    }
    return found;
}

/* Queries report "unknown" without touching the error string, and treat NULL
 * as "the calling thread" where stock SDL3 does. */
static bool thread_queryable(SDL_Thread *thread)
{
    return !thread || thread_valid(thread);
}

/* SDL_Quit() hook: drop this thread's TLS storage so a later SDL_Init()
 * starts from a clean state (utils b0e7d28) */
void SDLOP_ThreadsQuit(void)
{
    SDL_CleanupTLS();
}

#if defined(SDLOP_WEB_THREADS)
/* Which instance is running: the host assigns the id (1 = main, assigned by
 * sdlop_web_thread_init at load time; >= 2 = workers, assigned by
 * sdlop_host_thread_spawn before the worker exists), and it is thread-local
 * because every wasm instance has its own globals. (TLS storage itself lives
 * in SDL_tls.c; this is the thread identity SDL_GetCurrentThreadID reports.) */
static _Thread_local int web_thread_id;
static _Thread_local int web_thread_is_main;

SDL_ThreadID SDLOP_WebCurrentThreadID(void)
{
    return web_thread_id ? (SDL_ThreadID)web_thread_id : (SDL_ThreadID)1;
}

bool SDLOP_WebOnMainThread(void)
{
    return web_thread_is_main != 0;
}
#endif /* SDLOP_WEB_THREADS */

SDL_ThreadID SDL_GetCurrentThreadID(void)
{
#ifdef _WIN32
    return (SDL_ThreadID)GetCurrentThreadId();
#elif defined(SDLOP_WEB_THREADS)
    /* the host-assigned id of this instance (1 = main, >= 2 = a worker) */
    return SDLOP_WebCurrentThreadID();
#elif defined(SDLOP_WEB)
    /* one thread, one id (SDL3 says the value is opaque, only != is defined) */
    return (SDL_ThreadID)1;
#else
    return (SDL_ThreadID)pthread_self();
#endif
}

static void free_thread(SDL_Thread *thread)
{
    thread->magic = 0;
    SDL_free(thread->name);
    SDL_free(thread);
}

#if !defined(_WIN32) && !defined(SDLOP_WEB)
static void set_current_thread_name(const char *name)
{
    if (!name) {
        return;
    }
#if defined(__APPLE__)
    typedef int (*pfn_setname_apple)(const char *);
    pfn_setname_apple fn = (pfn_setname_apple)dlsym(RTLD_DEFAULT, "pthread_setname_np");
    if (fn) {
        fn(name);
    }
#elif defined(__linux__) || defined(__ANDROID__)
    typedef int (*pfn_setname_linux)(pthread_t, const char *);
    pfn_setname_linux fn = (pfn_setname_linux)dlsym(RTLD_DEFAULT, "pthread_setname_np");
    if (fn) {
        if (fn(pthread_self(), name) == ERANGE) {
            char namebuf[16];
            SDL_strlcpy(namebuf, name, sizeof(namebuf));
            fn(pthread_self(), namebuf);
        }
    }
#elif defined(SDLOP_HAVE_PTHREAD_SETNAME_NP) && SDLOP_HAVE_PTHREAD_SETNAME_NP
#if defined(__NetBSD__)
    pthread_setname_np(pthread_self(), "%s", (void *)name);
#else
    if (pthread_setname_np(pthread_self(), name) == ERANGE) {
        char namebuf[16];
        SDL_strlcpy(namebuf, name, sizeof(namebuf));
        pthread_setname_np(pthread_self(), namebuf);
    }
#endif
#elif defined(SDLOP_HAVE_PTHREAD_SET_NAME_NP) && SDLOP_HAVE_PTHREAD_SET_NAME_NP
    pthread_set_name_np(pthread_self(), name);
#elif defined(__HAIKU__)
    char namebuf[B_OS_NAME_LENGTH];
    SDL_strlcpy(namebuf, name, sizeof(namebuf));
    rename_thread(find_thread(NULL), namebuf);
#else
    (void)name;
#endif
}
#elif defined(SDLOP_WEB_THREADS)
/* nothing to set: a worker has no debugger-facing thread name, and the
 * pthread_setname_np of the branch above does not exist here */
static void set_current_thread_name(const char *name)
{
    (void)name;
}
#elif defined(_WIN32)
/* The CRT's _beginthreadex, as passed in by <SDL3/SDL_thread.h>. SDL3 keeps
 * this typedef private to its Windows thread code; so does this file. */
typedef uintptr_t (__cdecl * SDLop_BeginThreadEx)(void *security, unsigned stacksize,
                                                  unsigned (__stdcall *startaddr)(void *),
                                                  void *arglist, unsigned initflag, unsigned *threadaddr);
#endif

#if !defined(SDLOP_WEB) || defined(SDLOP_WEB_THREADS)
/* pthread_create() starts it on POSIX, and so does sdlop_web_thread_start()
 * on a threaded web build (the same body, driven by the host's worker). */
static
#ifdef _WIN32
unsigned __stdcall
#else
void *
#endif
run_thread(void *arg)
{
    SDL_Thread *thread = (SDL_Thread *)arg;

#ifndef _WIN32
    set_current_thread_name(thread->name);
#if !defined(SDLOP_WEB)
    /* SDL3: SDL threads don't receive asynchronous signals. wasi has no
     * signals at all, so a web instance skips this whole block. */
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGHUP);
    sigaddset(&mask, SIGINT);
    sigaddset(&mask, SIGQUIT);
    sigaddset(&mask, SIGPIPE);
    sigaddset(&mask, SIGALRM);
    sigaddset(&mask, SIGTERM);
    sigaddset(&mask, SIGCHLD);
    sigaddset(&mask, SIGWINCH);
    sigaddset(&mask, SIGVTALRM);
    sigaddset(&mask, SIGPROF);
    pthread_sigmask(SIG_BLOCK, &mask, NULL);
#if !defined(__ANDROID__) && !defined(__OHOS__)
    /* bionic and OHOS musl have no pthread cancellation support at all (no
     * pthread_cancel, no PTHREAD_CANCEL_*); SDLop never calls
     * pthread_cancel() either way, this only ever affected a thread's own
     * response to being canceled. */
    pthread_setcanceltype(PTHREAD_CANCEL_ASYNCHRONOUS, NULL);
#endif
#endif /* !SDLOP_WEB */
#else
    /* Windows has no signal mask to inherit; SDL3 sets the thread
     * description so debuggers and the debugger's thread list show it. */
    if (thread->name) {
        wchar_t wname[64];
        if (MultiByteToWideChar(CP_UTF8, 0, thread->name, -1, wname, (int)SDL_arraysize(wname)) > 0) {
            SDLOP_SetThreadDescription(GetCurrentThread(), wname);
        }
    }
#endif

    thread->threadid = SDL_GetCurrentThreadID();
    if (thread->started) {
        /* NULL on a threaded web build: the host assigned the id before the
         * worker existed, so there is nothing to wait for (and signalling
         * NULL would only set a stray SDL error) */
        SDL_SignalSemaphore(thread->started);
    }

    int status = thread->userfunc(thread->userdata);
    thread->status = status;

    SDL_CleanupTLS();

#ifdef _WIN32
    /* Read this before the detach check below: a detached thread is freed
     * there, and touching `thread` afterwards reads freed memory. */
    SDL_FunctionPointer endfn = thread->pfnEndThread;
#endif
    if (!SDL_CompareAndSwapAtomicInt(&thread->state, SDL_THREAD_ALIVE, SDL_THREAD_COMPLETE)) {
        if (SDL_GetAtomicInt(&thread->state) == SDL_THREAD_DETACHED) {
            free_thread(thread);
            thread = NULL;
        }
    }
#if defined(SDLOP_WEB_THREADS)
    /* A joiner may be sleeping on the state word; an atomic store alone does
     * not wake anybody (Phase 0: memory.atomic.wait needs a notify). thread
     * is NULL only when the child just freed itself as detached, and then
     * nobody is joining it. */
    if (thread) {
        SDLOP_FutexWake(&thread->state.value, -1);
    }
#endif
#ifdef _WIN32
    /* _beginthreadex wants an unsigned return; _endthreadex finishes the CRT's
     * per-thread bookkeeping the same way a normal return does. It must be the
     * CRT that *created* the thread, which is why the app's pfnEndThread is
     * only ever paired with the app's pfnBeginThread (see the create path). */
    if (endfn) {
        ((void (__stdcall *)(unsigned))endfn)((unsigned)status);
    }
    return (unsigned)status;
#else
    return NULL;
#endif
}

#if defined(SDLOP_WEB_THREADS)
/* The bootstrap exports of a threaded build: the host calls
 * sdlop_web_thread_init(1) on the main instance right after instantiation
 * (before _initialize), and the worker script
 * (web/sdlop_thread_worker.mjs) calls sdlop_web_thread_start(tid, start_arg)
 * after setting that instance's __stack_pointer/__tls_base and TLS image.
 * start_arg is the SDL_Thread* record, handed over as an i32 because wasm
 * pointers are 32-bit. */
__attribute__((export_name("sdlop_web_thread_init")))
void sdlop_web_thread_init(int tid)
{
    web_thread_id = tid;
    web_thread_is_main = 1;
}

__attribute__((export_name("sdlop_web_thread_start")))
void sdlop_web_thread_start(int tid, int start_arg)
{
    SDL_Thread *thread = (SDL_Thread *)(intptr_t)start_arg;
    web_thread_id = tid;
    web_thread_is_main = 0;
    run_thread(thread);
}

/* A worker that dies before run_thread() reaches its completion CAS never
 * wakes SDL_WaitThread, and the main thread would wait forever (the original
 * browser hang: a worker startup error left the join futex blocked). The host
 * calls this from its worker error handlers.
 *
 * expected_tid is a guard against a LATE message: by the time it arrives the
 * join may already be complete, the record freed, and its address reused by
 * the next SDL_CreateThread - a bare CAS would then complete somebody else's
 * thread. A freed record has magic 0, a reused one has a different threadid,
 * so both cases stop here; the CAS covers the rest (idempotent for the
 * already-complete case, and it refuses a detached record). */
__attribute__((export_name("sdlop_web_thread_spawn_failed")))
void sdlop_web_thread_spawn_failed(int start_arg, int expected_tid)
{
    SDL_Thread *thread = (SDL_Thread *)(intptr_t)start_arg;
    if (thread && thread->magic == SDLOP_THREAD_MAGIC &&
        thread->threadid == (SDL_ThreadID)expected_tid &&
        SDL_CompareAndSwapAtomicInt(&thread->state, SDL_THREAD_ALIVE,
                                    SDL_THREAD_COMPLETE)) {
        SDLOP_FutexWake(&thread->state.value, -1);
    }
}

/* Node's main thread waits in a synchronous Atomics.wait (no JSPI there), so
 * it cannot run a message handler while a failed worker's message sits in the
 * queue - the worker itself has to complete the join. These numbers let
 * web/sdlop_thread_worker.mjs do the same atomic transition that
 * run_thread's completion does, without the worker instantiating the module
 * (instantiation may be exactly what failed): the state word's offset, and
 * the ALIVE/COMPLETE values for a compare-exchange (unconditional store
 * would clobber a record that was detached in the meantime). */
__attribute__((export_name("sdlop_web_thread_join_state_offset")))
int sdlop_web_thread_join_state_offset(void)
{
    return (int)offsetof(SDL_Thread, state);
}

__attribute__((export_name("sdlop_web_thread_join_alive_value")))
int sdlop_web_thread_join_alive_value(void)
{
    return (int)SDL_THREAD_ALIVE;
}

__attribute__((export_name("sdlop_web_thread_join_complete_value")))
int sdlop_web_thread_join_complete_value(void)
{
    return (int)SDL_THREAD_COMPLETE;
}
#endif /* SDLOP_WEB_THREADS */

#endif /* !SDLOP_WEB || SDLOP_WEB_THREADS */

SDL_Thread *SDL_CreateThreadWithPropertiesRuntime(SDL_PropertiesID props, SDL_FunctionPointer pfnBeginThread,
                                                  SDL_FunctionPointer pfnEndThread)
{
#if defined(SDLOP_WEB_THREADS)
    /* The host import spawns a worker on the page's main thread only; a worker
     * calling this would need to nest workers, which is not in scope (see
     * docs/web-threads-design.md). Reject it with a named error rather than
     * reaching the import. */
    if (!SDLOP_WebOnMainThread()) {
        SDL_SetError("SDL_CreateThread cannot be called from a worker thread");
        return NULL;
    }
#endif
#if defined(SDLOP_WEB) && !defined(SDLOP_WEB_THREADS)
    /* A wasm module runs on the host's single thread; there is no worker to run
     * this function on, so report it the way stock SDL does on a platform
     * without threads instead of pretending. A build with SDLOP_WEB_THREADS
     * falls through and creates a real worker below. */
    (void)pfnBeginThread;
    (void)pfnEndThread;
    SDL_SetError("SDL threads are not supported on the web");
    return NULL;
#elif !defined(_WIN32)
    /* The POSIX side creates threads with pthread_create, so the C runtime
     * hooks SDL3 passes on Windows have nothing to do. */
    if (pfnBeginThread || pfnEndThread) {
        SDL_SetError("_beginthreadex/_endthreadex not supported on this platform");
        return NULL;
    }
#endif
    SDL_ThreadFunction fn = (SDL_ThreadFunction)SDL_GetPointerProperty(props, SDL_PROP_THREAD_CREATE_ENTRY_FUNCTION_POINTER, NULL);
    const char *name = SDL_GetStringProperty(props, SDL_PROP_THREAD_CREATE_NAME_STRING, NULL);
    const size_t stacksize = (size_t)SDL_GetNumberProperty(props, SDL_PROP_THREAD_CREATE_STACKSIZE_NUMBER, 0);
    void *userdata = SDL_GetPointerProperty(props, SDL_PROP_THREAD_CREATE_USERDATA_POINTER, NULL);
    if (!fn) {
        SDL_SetError("Thread entry function is NULL");
        return NULL;
    }

    SDL_Thread *thread = (SDL_Thread *)SDL_calloc(1, sizeof(*thread));
    if (!thread) {
        return NULL;
    }
    thread->magic = SDLOP_THREAD_MAGIC;
    thread->status = -1;
    thread_register(thread);
    SDL_SetAtomicInt(&thread->state, SDL_THREAD_ALIVE);
    if (name) {
        thread->name = SDL_strdup(name);
        if (!thread->name) {
            SDL_free(thread);
            return NULL;
        }
    }
    thread->userfunc = fn;
    thread->userdata = userdata;
    thread->stacksize = stacksize;
#ifdef _WIN32
    /* The begin and end handlers must come from the same C runtime. SDL3 passes
     * the caller's _beginthreadex/_endthreadex so that CRT bookkeeping happens
     * in the CRT the application links; pairing SDLop's _beginthreadex with the
     * caller's _endthreadex (or the reverse) corrupts per-thread CRT state. So
     * only remember pfnEndThread when pfnBeginThread will do the creating;
     * with no pfnBeginThread the thread is made with CreateThread and there is
     * no per-thread CRT to wind down. */
    if (pfnBeginThread) {
        thread->pfnEndThread = pfnEndThread;
        thread->pfnBeginThread = pfnBeginThread;
    } else {
        thread->pfnEndThread = NULL;
        thread->pfnBeginThread = NULL;
    }
#else
    (void)pfnEndThread;
#endif
#if defined(SDLOP_WEB_THREADS)
    /* The host assigns the thread id synchronously (sdlop_host_thread_spawn
     * returns it), so the creator holds the id from here on without blocking:
     * no started-handshake semaphore exists, and run_thread skips its signal
     * (thread->started stays NULL). */
    thread->started = NULL;
#else
    thread->started = SDL_CreateSemaphore(0);
    if (!thread->started) {
        free_thread(thread);
        return NULL;
    }

    SDL_Semaphore *started = thread->started;
#endif
#ifdef _WIN32
    if (thread->pfnBeginThread) {
        /* Run in the caller's CRT, which also ends it (see run_thread). */
        unsigned threadid = 0;
        thread->handle = (HANDLE)((size_t)((SDLop_BeginThreadEx)thread->pfnBeginThread)(
            NULL, (unsigned int)stacksize, run_thread, thread, CREATE_SUSPENDED, &threadid));
        thread->handle_id = threadid;
    } else {
        thread->handle = (HANDLE)_beginthreadex(NULL, (unsigned)stacksize, run_thread, thread,
                                                CREATE_SUSPENDED, &thread->handle_id);
    }
    if (!thread->handle) {
        SDL_DestroySemaphore(started);
        free_thread(thread);
        SDL_SetError("Not enough resources to create thread");
        return NULL;
    }
    ResumeThread(thread->handle);
#elif defined(SDLOP_WEB_THREADS)
    {
        /* start_arg is the SDL_Thread* record (an i32 on wasm32). The host
         * creates the worker and returns its id (> 0) or a negative code; it
         * never blocks, so this works without JSPI on the main thread. */
        const int tid = sdlop_host_thread_spawn((int)(intptr_t)thread);
        if (tid <= 0) {
            free_thread(thread);
            SDL_SetError("SDL_CreateThread: the host could not start a worker (code %d)", tid);
            return NULL;
        }
        thread->threadid = (SDL_ThreadID)tid;
    }
#elif !defined(SDLOP_WEB)
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_JOINABLE);
    if (stacksize) {
        pthread_attr_setstacksize(&attr, stacksize);
    }
    if (pthread_create(&thread->handle, &attr, run_thread, thread) != 0) {
        pthread_attr_destroy(&attr);
        SDL_DestroySemaphore(started);
        free_thread(thread);
        SDL_SetError("Not enough resources to create thread");
        return NULL;
    }
    pthread_attr_destroy(&attr);
#endif
#if !defined(SDLOP_WEB_THREADS)
    SDL_WaitSemaphore(started); /* threadid valid from here on */
    thread->started = NULL;
    SDL_DestroySemaphore(started);
#endif
    return thread;
}

SDL_Thread *SDL_CreateThreadRuntime(SDL_ThreadFunction fn, const char *name, void *data,
                                    SDL_FunctionPointer pfnBeginThread, SDL_FunctionPointer pfnEndThread)
{
    const SDL_PropertiesID props = SDL_CreateProperties();
    SDL_SetPointerProperty(props, SDL_PROP_THREAD_CREATE_ENTRY_FUNCTION_POINTER, (void *)fn);
    SDL_SetStringProperty(props, SDL_PROP_THREAD_CREATE_NAME_STRING, name);
    SDL_SetPointerProperty(props, SDL_PROP_THREAD_CREATE_USERDATA_POINTER, data);
    SDL_Thread *thread = SDL_CreateThreadWithPropertiesRuntime(props, pfnBeginThread, pfnEndThread);
    SDL_DestroyProperties(props);
    return thread;
}

const char *SDL_GetThreadName(SDL_Thread *thread)
{
    return thread_queryable(thread) && thread ? thread->name : NULL;
}

SDL_ThreadID SDL_GetThreadID(SDL_Thread *thread)
{
    /* NULL means "the calling thread" (stock SDL3); a joined/detached thread
       object yields 0 instead of reading freed memory */
    if (!thread) {
        return SDL_GetCurrentThreadID();
    }
    return thread_queryable(thread) ? thread->threadid : 0;
}

SDL_ThreadState SDL_GetThreadState(SDL_Thread *thread)
{
    if (!thread || !thread_queryable(thread)) {
        return SDL_THREAD_UNKNOWN;
    }
    return (SDL_ThreadState)SDL_GetAtomicInt(&thread->state);
}

void SDL_WaitThread(SDL_Thread *thread, int *status)
{
    if (!thread || !thread_valid(thread)) {
        if (status) {
            *status = -1;
        }
        return;
    }
#ifdef _WIN32
    WaitForSingleObject(thread->handle, INFINITE);
    CloseHandle(thread->handle);
#elif defined(SDLOP_WEB_THREADS)
    /* Wait for the child to store COMPLETE. The child wakes this futex after
     * the store (an atomic store alone notifies nobody). If the stack we are
     * on cannot block - the browser main thread without JSPI - report the
     * failure instead of spinning, and leave the thread registered so a later
     * SDL_WaitThread on a suspendable stack can still collect it. */
    for (;;) {
        const int state = SDL_GetAtomicInt(&thread->state);
        if (state != SDL_THREAD_ALIVE) {
            break;
        }
        const int r = SDLOP_FutexWait((const volatile int *)&thread->state.value, state, -1);
        if (r < 0) {
            SDL_SetError("SDL_WaitThread would block on a stack that cannot wait");
            if (status) {
                *status = -1;
            }
            return;
        }
    }
#elif !defined(SDLOP_WEB)
    pthread_join(thread->handle, NULL);
#endif
    if (status) {
        *status = thread->status;
    }
    thread_unregister(thread); /* the handle stops being valid now */
    free_thread(thread);
}

void SDL_DetachThread(SDL_Thread *thread)
{
    if (!thread || !thread_valid(thread)) {
        return;
    }

    /* Capture the handle now: the object can only be freed by the thread
       itself once it observes DETACHED, and only we can set DETACHED here,
       so reading it before the CAS is race-free. (utils b0e7d28) */
#ifdef _WIN32
    const HANDLE handle = thread->handle;
#elif defined(SDLOP_WEB)
    const int handle = thread->handle;
    (void)handle; /* no thread to join or detach */
#else
    const pthread_t handle = thread->handle;
#endif

    /* The thread may vanish at any time once detached: the handle stops being
       valid for the caller from here on. */
    thread_unregister(thread);

    /* Ownership passes to the child in the ALIVE case: it frees the object
       once it observes DETACHED. */
    if (SDL_CompareAndSwapAtomicInt(&thread->state, SDL_THREAD_ALIVE, SDL_THREAD_DETACHED)) {
        /* After this point the thread may self-free; don't touch `thread`. */
#ifdef _WIN32
        CloseHandle(handle); /* Win32 has no detach: closing the handle is it */
#elif !defined(SDLOP_WEB)
        pthread_detach(handle);
#endif
    } else if (SDL_GetAtomicInt(&thread->state) == SDL_THREAD_DETACHED) {
        /* already detached (calling twice is a no-op) */
        return;
    } else if (SDL_GetAtomicInt(&thread->state) == SDL_THREAD_COMPLETE) {
        /* the child has already exited, so it is not going to free anything:
           reap the thread and drop the object here */
#ifdef _WIN32
        WaitForSingleObject(handle, INFINITE);
        CloseHandle(handle);
#elif !defined(SDLOP_WEB)
        pthread_join(handle, NULL);
#endif
        free_thread(thread);
    }
}

bool SDL_SetCurrentThreadPriority(SDL_ThreadPriority priority)
{
#ifdef SDLOP_WEB
    /* The browser schedules the one thread; there is nothing to ask for. The
     * other non-Linux POSIX branch below would call sched_get_priority_min()/
     * pthread_setschedparam(), neither of which wasi has. */
    (void)priority;
    return true;
#elif defined(_WIN32)
    /* SDL3's Windows mapping: the hint asks for REALTIME_PRIORITY_CLASS-like
     * behaviour, which needs a privilege SDL3 does not take either; it maps
     * the four levels onto the Win32 thread priorities directly. */
    int winprio;
    switch (priority) {
    case SDL_THREAD_PRIORITY_LOW:
        winprio = THREAD_PRIORITY_LOWEST;
        break;
    case SDL_THREAD_PRIORITY_HIGH:
        winprio = THREAD_PRIORITY_ABOVE_NORMAL;
        break;
    case SDL_THREAD_PRIORITY_TIME_CRITICAL:
        winprio = THREAD_PRIORITY_TIME_CRITICAL;
        break;
    default:
        winprio = THREAD_PRIORITY_NORMAL;
        break;
    }
    if (SetThreadPriority(GetCurrentThread(), winprio)) {
        return true;
    }
    return SDL_SetError("SetThreadPriority() failed: %lu", (unsigned long)GetLastError());
#elif defined(__linux__)
    const bool realtime = SDL_GetHintBoolean(SDL_HINT_THREAD_FORCE_REALTIME_TIME_CRITICAL, false);
    if (realtime && priority == SDL_THREAD_PRIORITY_TIME_CRITICAL) {
        struct sched_param sp;
        SDL_zero(sp);
        sp.sched_priority = sched_get_priority_max(SCHED_RR);
        if (pthread_setschedparam(pthread_self(), SCHED_RR, &sp) == 0) {
            return true;
        }
        return SDL_SetError("pthread_setschedparam() failed");
    }
    int nice_value;
    switch (priority) {
    case SDL_THREAD_PRIORITY_LOW:
        nice_value = 19;
        break;
    case SDL_THREAD_PRIORITY_HIGH:
        nice_value = -10;
        break;
    case SDL_THREAD_PRIORITY_TIME_CRITICAL:
        nice_value = -20;
        break;
    default:
        nice_value = 0;
        break;
    }
    pid_t tid = (pid_t)syscall(SYS_gettid);
    if (setpriority(PRIO_PROCESS, (id_t)tid, nice_value) == 0) {
        return true;
    }
    return SDL_SetError("setpriority() failed");
#else
    /* Non-Linux POSIX (BSDs / Solaris / Haiku / QNX / macOS): match SDL3's
     * SDL_systhread.c using pthread_setschedparam(). */
    int policy = SCHED_OTHER;
    int pri_policy;
    struct sched_param sched;
    SDL_zero(sched);
    if (pthread_getschedparam(pthread_self(), &policy, &sched) != 0) {
        return SDL_SetError("pthread_getschedparam() failed");
    }
    switch (priority) {
    case SDL_THREAD_PRIORITY_LOW:
    case SDL_THREAD_PRIORITY_NORMAL:
        pri_policy = SCHED_OTHER;
        break;
    case SDL_THREAD_PRIORITY_HIGH:
    case SDL_THREAD_PRIORITY_TIME_CRITICAL:
#if defined(SDL_PLATFORM_MACOS) || defined(SDL_PLATFORM_IOS) || defined(SDL_PLATFORM_TVOS)
        pri_policy = SCHED_RR;
        break;
#else
        pri_policy = SCHED_OTHER;
        break;
#endif
    default:
        pri_policy = policy;
        break;
    }
    const bool realtime = SDL_GetHintBoolean(SDL_HINT_THREAD_FORCE_REALTIME_TIME_CRITICAL, false);
    if (realtime && priority == SDL_THREAD_PRIORITY_TIME_CRITICAL) {
        pri_policy = SCHED_RR;
    }
    const char *policyhint = SDL_GetHint(SDL_HINT_THREAD_PRIORITY_POLICY);
    if (policyhint) {
        if (SDL_strcmp(policyhint, "current") == 0) {
            /* keep current policy */
        } else if (SDL_strcmp(policyhint, "other") == 0) {
            policy = SCHED_OTHER;
        } else if (SDL_strcmp(policyhint, "rr") == 0) {
            policy = SCHED_RR;
        } else if (SDL_strcmp(policyhint, "fifo") == 0) {
            policy = SCHED_FIFO;
        } else {
            policy = pri_policy;
        }
    } else {
        policy = pri_policy;
    }
    const int min_priority = sched_get_priority_min(policy);
    const int max_priority = sched_get_priority_max(policy);
    if (min_priority < 0 || max_priority < 0) {
        return (priority == SDL_THREAD_PRIORITY_NORMAL) ? true : SDL_SetError("sched_get_priority_min/max() failed");
    }
    if (priority == SDL_THREAD_PRIORITY_LOW) {
        sched.sched_priority = min_priority;
    } else if (priority == SDL_THREAD_PRIORITY_TIME_CRITICAL) {
        sched.sched_priority = max_priority;
#if defined(SDL_PLATFORM_MACOS) || defined(SDL_PLATFORM_IOS) || defined(SDL_PLATFORM_TVOS)
    } else if (min_priority == 15 && max_priority == 47) {
        sched.sched_priority = (priority == SDL_THREAD_PRIORITY_HIGH) ? 45 : 37;
#endif
    } else {
        sched.sched_priority = min_priority + (max_priority - min_priority) / 2;
        if (priority == SDL_THREAD_PRIORITY_HIGH) {
            sched.sched_priority += (max_priority - min_priority) / 4;
        }
    }
    if (pthread_setschedparam(pthread_self(), policy, &sched) == 0) {
        return true;
    }
    return SDL_SetError("pthread_setschedparam() failed");
#endif
}

/* ------------------------------------------------------------------ */
/* Platform-specific thread priority (SDL_system.h, Linux)             */
/* ------------------------------------------------------------------ */

/* SDL3 maps SDL priorities onto nice values for SCHED_OTHER and onto
 * 1 / 74 / 99 / 49 for SCHED_RR and SCHED_FIFO. Stock SDL escalates the
 * latter through RealtimeKit over D-Bus; SDLop has no D-Bus dependency,
 * so apply the policy directly with sched_setscheduler() (a Linux thread
 * ID is also a schedulable task ID). */
#ifndef __linux__
/* Stock SDL3 declares these only under SDL_PLATFORM_LINUX. SDLop's export
 * gate scans the headers textually and cannot see that #ifdef, so the symbols
 * must exist on non-Linux platforms as well - as the honest "not this
 * platform" answer rather than a setpriority() call that cannot work there. */
bool SDL_SetLinuxThreadPriority(Sint64 threadID, int priority)
{
    (void)threadID;
    (void)priority;
    return SDL_SetError("SDL_SetLinuxThreadPriority is only available on Linux");
}

bool SDL_SetLinuxThreadPriorityAndPolicy(Sint64 threadID, int sdlPriority, int schedPolicy)
{
    (void)threadID;
    (void)sdlPriority;
    (void)schedPolicy;
    return SDL_SetError("SDL_SetLinuxThreadPriorityAndPolicy is only available on Linux");
}
#else
bool SDL_SetLinuxThreadPriority(Sint64 threadID, int priority)
{
    if (setpriority(PRIO_PROCESS, (id_t)threadID, priority) == 0) {
        return true;
    }
    return SDL_SetError("setpriority() failed");
}

bool SDL_SetLinuxThreadPriorityAndPolicy(Sint64 threadID, int sdlPriority, int schedPolicy)
{
    int osPriority;

    if (schedPolicy == SCHED_RR || schedPolicy == SCHED_FIFO) {
        /* Same realtime range SDL3 uses for its RealtimeKit requests. */
        enum { SDL_MAX_REALTIME_PRIORITY = 99 };

        switch (sdlPriority) {
        case SDL_THREAD_PRIORITY_LOW:
            osPriority = 1;
            break;
        case SDL_THREAD_PRIORITY_HIGH:
            osPriority = SDL_MAX_REALTIME_PRIORITY * 3 / 4;
            break;
        case SDL_THREAD_PRIORITY_TIME_CRITICAL:
            osPriority = SDL_MAX_REALTIME_PRIORITY;
            break;
        default:
            osPriority = SDL_MAX_REALTIME_PRIORITY / 2;
            break;
        }

        struct sched_param param;
        SDL_zero(param);
        param.sched_priority = osPriority;
        if (sched_setscheduler((pid_t)threadID, schedPolicy, &param) == 0) {
            return true;
        }
        return SDL_SetError("sched_setscheduler() failed");
    }

    switch (sdlPriority) {
    case SDL_THREAD_PRIORITY_LOW:
        osPriority = 19;
        break;
    case SDL_THREAD_PRIORITY_HIGH:
        osPriority = -10;
        break;
    case SDL_THREAD_PRIORITY_TIME_CRITICAL:
        osPriority = -20;
        break;
    default:
        osPriority = 0;
        break;
    }
    if (setpriority(PRIO_PROCESS, (id_t)threadID, osPriority) == 0) {
        return true;
    }
    return SDL_SetError("setpriority() failed");
}
#endif /* __linux__ */
