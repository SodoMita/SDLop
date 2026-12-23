/*
  SDLop - the threading and clock primitives the core needs, in one place.

  SDLop is a POSIX program: mutexes are recursive, condition variables and
  semaphores wait on CLOCK_MONOTONIC deadlines, timestamps are monotonic
  nanoseconds. Windows supplies none of that, but it does supply close
  equivalents:

      recursive mutex      -> CRITICAL_SECTION   (always recursive)
      read/write lock      -> SRWLOCK
      condition variable   -> CONDITION_VARIABLE (+ SleepConditionVariableCS)
      counting semaphore   -> Win32 semaphore used inverted (see below)
      once                 -> INIT_ONCE
      thread-local with
      destructors          -> Fiber Local Storage
      monotonic clock      -> QueryPerformanceCounter

  Everything below is a macro or a small function so the call sites read the
  same on both platforms and there is exactly one place where the semantics
  are pinned down.

  Semaphores: SDL3's SDL_Semaphore counts *up* (SDL_SignalSemaphore increments
  SDL_GetSemaphoreValue). A Win32 semaphore counts *down* from its maximum, so
  SDLOP_SEM_T stores both: the Win32 handle it waits on and the count it
  reports. Keeping the count here rather than reading it from the handle
  avoids racing the waiters.

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/

#ifndef sdlop_platform_h_
#define sdlop_platform_h_

#include <SDL3/SDL.h>
#include "internal/sdlop_portable.h"
#include <stdbool.h>
#include <stdint.h>
#include <time.h>

#ifndef _WIN32

#if !defined(SDLOP_WEB) && !defined(SDLOP_KOS)

#include <errno.h>
#include <pthread.h>
#include <sched.h>
#ifndef __APPLE__
#include <semaphore.h>
#endif
#if !defined(PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP) && !defined(PTHREAD_RECURSIVE_MUTEX_INITIALIZER)
#include <stdatomic.h>
#endif

#endif /* !web && !KOS */

/* CLOCK_MONOTONIC is POSIX.1-2008 and present on every target SDLop
 * supports now; fall back to CLOCK_REALTIME where a libc is too old
 * to define it (the deadline arithmetic still works, it just moves
 * with the wall clock). */
#ifndef CLOCK_MONOTONIC
#define CLOCK_MONOTONIC CLOCK_REALTIME
#endif
#ifndef TIMER_ABSTIME
#define TIMER_ABSTIME 1
#endif

/* The sleep path owns a kernel timer on Windows and nothing here; SDL_Quit
 * calls this unconditionally. */
static inline void SDLOP_ReleaseTimerHandles(void) { }

/* --- single thread (web) ----------------------------------------- */

#if defined(SDLOP_WEB)
/* A wasm module built for wasi runs one thread (SDL_CreateThread() fails), so
 * none of these can ever wait for another thread:
 *
 *   * a mutex is a no-op - the one thread is always the owner, so a recursive
 *     mutex is recursive by definition and a trylock always succeeds;
 *   * once runs its function the first time it is called;
 *   * an rw lock is a no-op for the same reason;
 *   * a condition wait reports the timeout, because nothing can signal while
 *     the caller is inside it (the same answer the web semaphore gives).
 *
 * Defining them here also keeps wasi-libc's pthread shims out of the link:
 * the build then uses nothing from the C library beyond the plain wasi surface
 * instead of asking it for pthread_mutex_init(), pthread_once(),
 * pthread_key_create() and friends. Those are optional single-threaded stubs in
 * wasi-libc; a toolchain whose libc lacks them fails to link an app that calls
 * these primitives (reported against this PR as "undefined symbol:
 * pthread_mutex_init" on a zig 0.13 build). */
typedef struct SDLOP_MUTEX_T
{
    int unused; /* only there so SDLOP_SM(&mutex) has an address */
} SDLOP_MUTEX_T;

#define SDLOP_MUTEX_INIT_ONCE(m)      ((void)(m))
#define SDLOP_MUTEX_INIT_PLAIN(m)     ((void)(m))
#define SDLOP_MUTEX_INIT_RECURSIVE(m) ((void)(m))
#define SDLOP_MUTEX_DESTROY(m)        ((void)(m))
#define SDLOP_MUTEX_LOCK(m)           ((void)(m))
#define SDLOP_MUTEX_UNLOCK(m)         ((void)(m))
/* there is no other thread to lose the race to */
#define SDLOP_MUTEX_TRYLOCK(m)        (((void)(m)), true)

typedef struct SDLOP_StaticMutex
{
    SDLOP_MUTEX_T id;
} SDLOP_StaticMutex;
#define SDLOP_STATIC_MUTEX(name) SDLOP_StaticMutex name = { { 0 } }
#define SDLOP_SM(m)              (&(m)->id)

typedef struct SDLOP_ONCE_T
{
    bool done;
} SDLOP_ONCE_T;
#define SDLOP_ONCE_INIT { false }
static inline void SDLOP_OnceRun(SDLOP_ONCE_T *once, void (*fn)(void))
{
    if (!once->done) {
        once->done = true;
        fn();
    }
}
#define SDLOP_ONCE(once, fn) SDLOP_OnceRun((once), (fn))

typedef struct SDLOP_RWLOCK_T
{
    int unused;
} SDLOP_RWLOCK_T;
#define SDLOP_RWLOCK_INIT_ONCE(r)   ((void)(r))
#define SDLOP_RWLOCK_DESTROY(r)     ((void)(r))
#define SDLOP_RWLOCK_RDLOCK(r)      ((void)(r))
#define SDLOP_RWLOCK_WRLOCK(r)      ((void)(r))
#define SDLOP_RWLOCK_RDLOCK_TRY(r)  (((void)(r)), true)
#define SDLOP_RWLOCK_WRLOCK_TRY(r)  (((void)(r)), true)
#define SDLOP_RWLOCK_UNLOCK(r)      ((void)(r))

typedef struct SDLOP_COND_T
{
    int unused;
} SDLOP_COND_T;
#define SDLOP_COND_CLOCK                CLOCK_MONOTONIC
#define SDLOP_COND_INIT(c)              ((void)(c))
#define SDLOP_COND_DESTROY(c)           ((void)(c))
#define SDLOP_COND_SIGNAL(c)            ((void)(c))
#define SDLOP_COND_BROADCAST(c)         ((void)(c))
#define SDLOP_COND_WAIT(c, m)           (((void)(c)), ((void)(m)), ETIMEDOUT)
#define SDLOP_COND_WAIT_UNTIL(c, m, ts) (((void)(c)), ((void)(m)), ((void)(ts)), ETIMEDOUT)
#define SDLOP_COND_TIMEDOUT             ETIMEDOUT

#define SDLOP_YIELD() ((void)0)

#elif defined(SDLOP_KOS)
/* KolibriOS builds are single-threaded for the same reason the web build is:
 * the kernel's SysFn51.1 threads have no SDLop-side synchronization story and
 * the event/timer model runs everything on the main thread (the same
 * SDLOP_WebPumpTimers pattern), so every primitive below is a no-op or a
 * counter. Defining them here keeps pthread symbols out of the link, which a
 * kolibri-libc based toolchain cannot provide. */

typedef struct SDLOP_MUTEX_T
{
    int unused; /* only there so SDLOP_SM(&mutex) has an address */
} SDLOP_MUTEX_T;

#define SDLOP_MUTEX_INIT_ONCE(m)      ((void)(m))
#define SDLOP_MUTEX_INIT_PLAIN(m)     ((void)(m))
#define SDLOP_MUTEX_INIT_RECURSIVE(m) ((void)(m))
#define SDLOP_MUTEX_DESTROY(m)        ((void)(m))
#define SDLOP_MUTEX_LOCK(m)           ((void)(m))
#define SDLOP_MUTEX_UNLOCK(m)         ((void)(m))
/* there is no other thread to lose the race to */
#define SDLOP_MUTEX_TRYLOCK(m)        (((void)(m)), true)

typedef struct SDLOP_StaticMutex
{
    SDLOP_MUTEX_T id;
} SDLOP_StaticMutex;
#define SDLOP_STATIC_MUTEX(name) SDLOP_StaticMutex name = { { 0 } }
#define SDLOP_SM(m)              (&(m)->id)

typedef struct SDLOP_ONCE_T
{
    bool done;
} SDLOP_ONCE_T;
#define SDLOP_ONCE_INIT { false }
static inline void SDLOP_OnceRun(SDLOP_ONCE_T *once, void (*fn)(void))
{
    if (!once->done) {
        once->done = true;
        fn();
    }
}
#define SDLOP_ONCE(once, fn) SDLOP_OnceRun((once), (fn))

typedef struct SDLOP_RWLOCK_T
{
    int unused;
} SDLOP_RWLOCK_T;
#define SDLOP_RWLOCK_INIT_ONCE(r)   ((void)(r))
#define SDLOP_RWLOCK_DESTROY(r)     ((void)(r))
#define SDLOP_RWLOCK_RDLOCK(r)      ((void)(r))
#define SDLOP_RWLOCK_WRLOCK(r)      ((void)(r))
#define SDLOP_RWLOCK_RDLOCK_TRY(r)  (((void)(r)), true)
#define SDLOP_RWLOCK_WRLOCK_TRY(r)  (((void)(r)), true)
#define SDLOP_RWLOCK_UNLOCK(r)      ((void)(r))

typedef struct SDLOP_COND_T
{
    int unused;
} SDLOP_COND_T;
#define SDLOP_COND_CLOCK 0 /* waits never block; no clock id */
#define SDLOP_COND_INIT(c)    ((void)(c))
#define SDLOP_COND_DESTROY(c) ((void)(c))
#define SDLOP_COND_SIGNAL(c)    ((void)(c))
#define SDLOP_COND_BROADCAST(c) ((void)(c))
/* 1, not ETIMEDOUT: kolibri-libc's errno set is minimal and nobody can
 * signal a single-threaded wait anyway */
#define SDLOP_COND_TIMEDOUT 1

/* Small functions rather than comma expressions: the waits are used both as
 * statements and as the value of `rc ==`, and a constant comma expression as
 * a statement trips -Wunused-value. */
static inline int SDLOP_CondWaitNoop(SDLOP_COND_T *c, SDLOP_MUTEX_T *m)
{
    (void)c;
    (void)m;
    return SDLOP_COND_TIMEDOUT;
}

static inline int SDLOP_CondWaitUntilNoop(SDLOP_COND_T *c, SDLOP_MUTEX_T *m,
                                          const struct timespec *ts)
{
    (void)c;
    (void)m;
    (void)ts;
    return SDLOP_COND_TIMEDOUT;
}

#define SDLOP_COND_WAIT(c, m)           SDLOP_CondWaitNoop((c), (m))
#define SDLOP_COND_WAIT_UNTIL(c, m, ts) SDLOP_CondWaitUntilNoop((c), (m), (ts))

#define SDLOP_YIELD() ((void)0)

#else /* POSIX primitives, below */

/* --- mutex ------------------------------------------------------- */

typedef pthread_mutex_t SDLOP_MUTEX_T;

#define SDLOP_MUTEX_INIT_ONCE(m) do {                                    \
        pthread_mutexattr_t _a;                                          \
        pthread_mutexattr_init(&_a);                                     \
        pthread_mutexattr_settype(&_a, PTHREAD_MUTEX_RECURSIVE);         \
        pthread_mutex_init((m), &_a);                                    \
        pthread_mutexattr_destroy(&_a);                                  \
    } while (0)
#define SDLOP_MUTEX_DESTROY(m) pthread_mutex_destroy(m)
#define SDLOP_MUTEX_LOCK(m)    pthread_mutex_lock(m)
#define SDLOP_MUTEX_UNLOCK(m)  pthread_mutex_unlock(m)
#define SDLOP_MUTEX_TRYLOCK(m) (pthread_mutex_trylock(m) == 0)

/* Non-recursive is available too, for the few locks that never nest. */
#define SDLOP_MUTEX_INIT_PLAIN(m) pthread_mutex_init((m), NULL)
#define SDLOP_MUTEX_INIT_RECURSIVE(m) SDLOP_MUTEX_INIT_ONCE(m)

/* A mutex with static storage duration. Both platforms spell this the same
 * way at the call site; only the expansion differs.
 *
 * PTHREAD_RECURSIVE_MUTEX_INITIALIZER(_NP) is non-standard, and the plain
 * PTHREAD_MUTEX_INITIALIZER it would replace is NOT recursive. When the
 * platform header exposes a static recursive initializer, expand directly to
 * it with zero runtime cost; otherwise (BSDs/Solaris/Haiku/QNX/musl/strict
 * POSIX) an atomic once-state initializes PTHREAD_MUTEX_RECURSIVE on first
 * lock/unlock. */
#if defined(PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP)
typedef struct SDLOP_StaticMutex
{
    pthread_mutex_t id;
} SDLOP_StaticMutex;
#define SDLOP_STATIC_MUTEX(name) SDLOP_StaticMutex name = { PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP }
#define SDLOP_SM(m)              (&(m)->id)
#elif defined(PTHREAD_RECURSIVE_MUTEX_INITIALIZER)
typedef struct SDLOP_StaticMutex
{
    pthread_mutex_t id;
} SDLOP_StaticMutex;
#define SDLOP_STATIC_MUTEX(name) SDLOP_StaticMutex name = { PTHREAD_RECURSIVE_MUTEX_INITIALIZER }
#define SDLOP_SM(m)              (&(m)->id)
#else
typedef struct SDLOP_StaticMutex
{
    pthread_mutex_t id;
    /* 0 = uninitialised, 1 = initialising, 2 = ready. */
    _Atomic int state;
} SDLOP_StaticMutex;
#define SDLOP_STATIC_MUTEX(name) SDLOP_StaticMutex name = { PTHREAD_MUTEX_INITIALIZER, 0 }

static inline SDLOP_MUTEX_T *SDLOP_StaticMutexGet(SDLOP_StaticMutex *m)
{
    int state = atomic_load_explicit(&m->state, memory_order_acquire);
    if (state != 2) {
        if (atomic_compare_exchange_strong_explicit(&m->state, &(int){ 0 }, 1,
                                                    memory_order_acq_rel,
                                                    memory_order_acquire)) {
            SDLOP_MUTEX_INIT_RECURSIVE(&m->id);
            atomic_store_explicit(&m->state, 2, memory_order_release);
        } else {
            /* another thread is building it; it is ready when state hits 2 */
            while (atomic_load_explicit(&m->state, memory_order_acquire) != 2) {
                sched_yield();
            }
        }
    }
    return &m->id;
}
#define SDLOP_SM(m) SDLOP_StaticMutexGet(m)
#endif

/* --- once -------------------------------------------------------- */

typedef pthread_once_t SDLOP_ONCE_T;
#define SDLOP_ONCE_INIT        PTHREAD_ONCE_INIT
#define SDLOP_ONCE(once, fn)   pthread_once((once), (fn))

/* --- read/write lock --------------------------------------------- */

typedef pthread_rwlock_t SDLOP_RWLOCK_T;
#define SDLOP_RWLOCK_INIT_ONCE(r) pthread_rwlock_init((r), NULL)
#define SDLOP_RWLOCK_DESTROY(r)   pthread_rwlock_destroy(r)
#define SDLOP_RWLOCK_RDLOCK(r)    pthread_rwlock_rdlock(r)
#define SDLOP_RWLOCK_WRLOCK(r)    pthread_rwlock_wrlock(r)
#define SDLOP_RWLOCK_RDLOCK_TRY(r) (pthread_rwlock_tryrdlock(r) == 0)
#define SDLOP_RWLOCK_WRLOCK_TRY(r) (pthread_rwlock_trywrlock(r) == 0)
#define SDLOP_RWLOCK_UNLOCK(r)    pthread_rwlock_unlock(r)

/* --- condition variable ------------------------------------------ */

typedef pthread_cond_t SDLOP_COND_T;

/* Match SDL3 (SDL_syscond.c): use CLOCK_MONOTONIC when
 * pthread_condattr_setclock() is available, else CLOCK_REALTIME. */
#if defined(SDLOP_HAVE_PTHREAD_CONDATTR_SETCLOCK) && SDLOP_HAVE_PTHREAD_CONDATTR_SETCLOCK
#define SDLOP_COND_CLOCK CLOCK_MONOTONIC
#define SDLOP_COND_INIT(c) do {                                          \
        pthread_condattr_t _a;                                           \
        pthread_condattr_init(&_a);                                      \
        pthread_condattr_setclock(&_a, CLOCK_MONOTONIC);                 \
        pthread_cond_init((c), &_a);                                     \
        pthread_condattr_destroy(&_a);                                   \
    } while (0)
#else
#define SDLOP_COND_CLOCK CLOCK_REALTIME
#define SDLOP_COND_INIT(c) pthread_cond_init((c), NULL)
#endif
#define SDLOP_COND_DESTROY(c)          pthread_cond_destroy(c)
#define SDLOP_COND_SIGNAL(c)           pthread_cond_signal(c)
#define SDLOP_COND_BROADCAST(c)        pthread_cond_broadcast(c)
#define SDLOP_COND_WAIT(c, m)          pthread_cond_wait((c), (m))
#define SDLOP_COND_WAIT_UNTIL(c, m, ts) pthread_cond_timedwait((c), (m), (ts))
#define SDLOP_COND_TIMEDOUT            ETIMEDOUT

#define SDLOP_YIELD() sched_yield()

#endif /* !SDLOP_WEB */

/* --- semaphore --------------------------------------------------- */

#if defined(SDLOP_WEB)
/* A wasm module runs one thread, so a semaphore is a counter: SDL_SignalSemaphore
 * always succeeds, and a wait that would have to block runs off the end of the
 * world (nothing else can post while the caller is inside) - it reports the
 * timeout instead of spinning. Code that waits on another thread's semaphore
 * does not port to the web build; SDL's own event/timer paths never do. */
typedef struct SDLOP_SEM_T
{
    Uint32 count;
} SDLOP_SEM_T;

#define SDLOP_SEM_CLOCK CLOCK_MONOTONIC

static inline bool SDLOP_SemInit(SDLOP_SEM_T *sem, Uint32 initial_value)
{
    sem->count = initial_value;
    return true;
}

static inline void SDLOP_SemDestroy(SDLOP_SEM_T *sem)
{
    sem->count = 0;
}

static inline void SDLOP_SemPost(SDLOP_SEM_T *sem)
{
    if (sem->count != 0xFFFFFFFFu) {
        ++sem->count;
    }
}

static inline bool SDLOP_SemTryWait(SDLOP_SEM_T *sem)
{
    if (sem->count == 0) {
        return false;
    }
    --sem->count;
    return true;
}

static inline bool SDLOP_SemWait(SDLOP_SEM_T *sem)
{
    if (sem->count == 0) {
        SDL_SetError("Cannot wait on a semaphore in a single-threaded web build");
        return false;
    }
    --sem->count;
    return true;
}

static inline bool SDLOP_SemWaitUntil(SDLOP_SEM_T *sem, const struct timespec *deadline)
{
    (void)deadline;
    return SDLOP_SemWait(sem);
}

static inline Uint32 SDLOP_SemValue(SDLOP_SEM_T *sem)
{
    return sem->count;
}

#define SDLOP_SEM_INIT(s, v)  SDLOP_SemInit((s), (Uint32)(v))
#define SDLOP_SEM_DESTROY(s)  SDLOP_SemDestroy(s)
#define SDLOP_SEM_POST(s)     SDLOP_SemPost(s)
#define SDLOP_SEM_TRYWAIT(s)  SDLOP_SemTryWait(s)
#define SDLOP_SEM_WAIT(s)     SDLOP_SemWait(s)

#elif defined(SDLOP_KOS)
/* Same single-threaded counter semantics as the web build: posts always
 * succeed, a wait that would have to block reports the timeout. */
typedef struct SDLOP_SEM_T
{
    Uint32 count;
} SDLOP_SEM_T;

#define SDLOP_SEM_CLOCK 0 /* waits never block; no clock id */

static inline bool SDLOP_SemInit(SDLOP_SEM_T *sem, Uint32 initial_value)
{
    sem->count = initial_value;
    return true;
}

static inline void SDLOP_SemDestroy(SDLOP_SEM_T *sem)
{
    sem->count = 0;
}

static inline void SDLOP_SemPost(SDLOP_SEM_T *sem)
{
    if (sem->count != 0xFFFFFFFFu) {
        ++sem->count;
    }
}

static inline bool SDLOP_SemTryWait(SDLOP_SEM_T *sem)
{
    if (sem->count == 0) {
        return false;
    }
    --sem->count;
    return true;
}

static inline bool SDLOP_SemWait(SDLOP_SEM_T *sem)
{
    if (sem->count == 0) {
        SDL_SetError("Cannot wait on a semaphore in a single-threaded KolibriOS build");
        return false;
    }
    --sem->count;
    return true;
}

static inline bool SDLOP_SemWaitUntil(SDLOP_SEM_T *sem, const struct timespec *deadline)
{
    (void)deadline;
    return SDLOP_SemWait(sem);
}

static inline Uint32 SDLOP_SemValue(SDLOP_SEM_T *sem)
{
    return sem->count;
}

#define SDLOP_SEM_INIT(s, v)  SDLOP_SemInit((s), (Uint32)(v))
#define SDLOP_SEM_DESTROY(s)  SDLOP_SemDestroy(s)
#define SDLOP_SEM_POST(s)     SDLOP_SemPost(s)
#define SDLOP_SEM_TRYWAIT(s)  SDLOP_SemTryWait(s)
#define SDLOP_SEM_WAIT(s)     SDLOP_SemWait(s)

#elif defined(__APPLE__)
/* macOS deprecates sem_init()/sem_destroy() and returns ENOSYS for
 * sem_getvalue(). Match SDL3 (src/thread/pthread/SDL_syssem.c ->
 * generic/SDL_syssem.c) with a mutex + condvar semaphore. */
typedef struct SDLOP_SEM_T
{
    pthread_mutex_t count_lock;
    pthread_cond_t count_nonzero;
    Uint32 count;
    Uint32 waiters_count;
} SDLOP_SEM_T;

#define SDLOP_SEM_CLOCK SDLOP_COND_CLOCK

static inline bool SDLOP_SemInit(SDLOP_SEM_T *sem, Uint32 initial_value)
{
    if (pthread_mutex_init(&sem->count_lock, NULL) != 0) {
        return false;
    }
    SDLOP_COND_INIT(&sem->count_nonzero);
    sem->count = initial_value;
    sem->waiters_count = 0;
    return true;
}

static inline void SDLOP_SemDestroy(SDLOP_SEM_T *sem)
{
    sem->count = 0xFFFFFFFFu;
    while (sem->waiters_count > 0) {
        pthread_cond_signal(&sem->count_nonzero);
        sched_yield();
    }
    pthread_cond_destroy(&sem->count_nonzero);
    pthread_mutex_destroy(&sem->count_lock);
}

static inline void SDLOP_SemPost(SDLOP_SEM_T *sem)
{
    pthread_mutex_lock(&sem->count_lock);
    if (sem->waiters_count > 0) {
        pthread_cond_signal(&sem->count_nonzero);
    }
    ++sem->count;
    pthread_mutex_unlock(&sem->count_lock);
}

static inline bool SDLOP_SemTryWait(SDLOP_SEM_T *sem)
{
    bool ok = false;
    pthread_mutex_lock(&sem->count_lock);
    if (sem->count > 0) {
        --sem->count;
        ok = true;
    }
    pthread_mutex_unlock(&sem->count_lock);
    return ok;
}

static inline bool SDLOP_SemWait(SDLOP_SEM_T *sem)
{
    pthread_mutex_lock(&sem->count_lock);
    ++sem->waiters_count;
    while (sem->count == 0) {
        pthread_cond_wait(&sem->count_nonzero, &sem->count_lock);
    }
    --sem->waiters_count;
    --sem->count;
    pthread_mutex_unlock(&sem->count_lock);
    return true;
}

static inline bool SDLOP_SemWaitUntil(SDLOP_SEM_T *sem, const struct timespec *deadline)
{
    bool ok = false;
    pthread_mutex_lock(&sem->count_lock);
    ++sem->waiters_count;
    while (sem->count == 0) {
        int rc = pthread_cond_timedwait(&sem->count_nonzero, &sem->count_lock, deadline);
        if (rc == EINTR) {
            continue;
        }
        if (rc != 0) {
            break;
        }
    }
    --sem->waiters_count;
    if (sem->count > 0) {
        --sem->count;
        ok = true;
    }
    pthread_mutex_unlock(&sem->count_lock);
    return ok;
}

static inline Uint32 SDLOP_SemValue(SDLOP_SEM_T *sem)
{
    pthread_mutex_lock(&sem->count_lock);
    const Uint32 v = sem->count;
    pthread_mutex_unlock(&sem->count_lock);
    return v;
}

#define SDLOP_SEM_INIT(s, v)  SDLOP_SemInit((s), (Uint32)(v))
#define SDLOP_SEM_DESTROY(s)  SDLOP_SemDestroy(s)
#define SDLOP_SEM_POST(s)     SDLOP_SemPost(s)
#define SDLOP_SEM_TRYWAIT(s)  SDLOP_SemTryWait(s)
#define SDLOP_SEM_WAIT(s)     SDLOP_SemWait(s)

#else /* !__APPLE__ */

typedef sem_t SDLOP_SEM_T;
#define SDLOP_SEM_INIT(s, v)  (sem_init((s), 0, (unsigned)(v)) == 0)
#define SDLOP_SEM_DESTROY(s)  sem_destroy(s)
#define SDLOP_SEM_POST(s)     sem_post(s)
#define SDLOP_SEM_TRYWAIT(s)  (sem_trywait(s) == 0)

static inline bool SDLOP_SemWait(sem_t *sem)
{
    int rc;
    do {
        rc = sem_wait(sem);
    } while (rc != 0 && errno == EINTR);
    return rc == 0;
}
#define SDLOP_SEM_WAIT(s) SDLOP_SemWait(s)

/* Match SDL3 (SDL_syssem.c): CLOCK_MONOTONIC with sem_clockwait /
 * sem_clockwait_np, else CLOCK_REALTIME with sem_timedwait. */
#if defined(SDLOP_HAVE_SEM_CLOCKWAIT) && SDLOP_HAVE_SEM_CLOCKWAIT
#define SDLOP_SEM_CLOCK CLOCK_MONOTONIC
static inline bool SDLOP_SemWaitUntil(sem_t *sem, const struct timespec *deadline)
{
    int rc;
    do {
        rc = sem_clockwait(sem, CLOCK_MONOTONIC, deadline);
    } while (rc != 0 && errno == EINTR);
    return rc == 0;
}
#elif defined(SDLOP_HAVE_SEM_CLOCKWAIT_NP) && SDLOP_HAVE_SEM_CLOCKWAIT_NP
#define SDLOP_SEM_CLOCK CLOCK_MONOTONIC
static inline bool SDLOP_SemWaitUntil(sem_t *sem, const struct timespec *deadline)
{
    int rc;
    do {
        rc = sem_clockwait_np(sem, CLOCK_MONOTONIC, TIMER_ABSTIME, deadline, NULL);
    } while (rc != 0 && errno == EINTR);
    return rc == 0;
}
#elif defined(SDLOP_HAVE_SEM_TIMEDWAIT) && SDLOP_HAVE_SEM_TIMEDWAIT
#define SDLOP_SEM_CLOCK CLOCK_REALTIME
static inline bool SDLOP_SemWaitUntil(sem_t *sem, const struct timespec *deadline)
{
    int rc;
    do {
        rc = sem_timedwait(sem, deadline);
    } while (rc != 0 && errno == EINTR);
    return rc == 0;
}
#else
#define SDLOP_SEM_CLOCK CLOCK_MONOTONIC
static inline bool SDLOP_SemWaitUntil(sem_t *sem, const struct timespec *deadline)
{
    const Sint64 stop_ns = (Sint64)deadline->tv_sec * 1000000000ll + (Sint64)deadline->tv_nsec;
    struct timespec now;
    while (sem_trywait(sem) != 0) {
        clock_gettime(CLOCK_MONOTONIC, &now);
        if ((Sint64)now.tv_sec * 1000000000ll + (Sint64)now.tv_nsec >= stop_ns) {
            return false;
        }
        struct timespec req = { 0, 100000 };
        nanosleep(&req, NULL);
    }
    return true;
}
#endif

static inline Uint32 SDLOP_SemValue(sem_t *sem)
{
    int v = 0;
    sem_getvalue(sem, &v);
    return v < 0 ? 0u : (Uint32)v;
}

#endif /* __APPLE__ */

/* --- sleep / yield ----------------------------------------------- */

#if !defined(SDLOP_KOS)

/* Relative sleep, restarted after a signal. */
#define SDLOP_SLEEP_NS(ns) do {                                          \
        struct timespec _r, _rem;                                        \
        _r.tv_sec = (time_t)((ns) / 1000000000ull);                      \
        _r.tv_nsec = (long)((ns) % 1000000000ull);                       \
        while (nanosleep(&_r, &_rem) != 0 && errno == EINTR) {           \
            _r = _rem;                                                   \
        }                                                                \
    } while (0)

/* Sleep until an absolute CLOCK_MONOTONIC deadline. */
#if defined(SDLOP_HAVE_CLOCK_NANOSLEEP) && SDLOP_HAVE_CLOCK_NANOSLEEP
#define SDLOP_SLEEP_UNTIL_NS(abs_ns) do {                                \
        struct timespec _ts;                                             \
        _ts.tv_sec = (time_t)((abs_ns) / 1000000000ull);                 \
        _ts.tv_nsec = (long)((abs_ns) % 1000000000ull);                  \
        while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &_ts,     \
                               NULL) == EINTR) {                         \
        }                                                                \
    } while (0)
#else
#define SDLOP_SLEEP_UNTIL_NS(abs_ns) do {                                \
        struct timespec _now_ts;                                         \
        clock_gettime(CLOCK_MONOTONIC, &_now_ts);                        \
        const Uint64 _now_ns = (Uint64)_now_ts.tv_sec * 1000000000ull +  \
                               (Uint64)_now_ts.tv_nsec;                  \
        if ((Uint64)(abs_ns) > _now_ns) {                                \
            const Uint64 _delta = (Uint64)(abs_ns) - _now_ns;            \
            SDLOP_SLEEP_NS(_delta);                                      \
        }                                                                \
    } while (0)
#endif

#else /* KolibriOS */

/* SysFn5 sleeps in 1/100 s ticks; the implementation in sdlop_platform.c
 * rounds to whole ticks and keeps the "at least ns" contract. */
void SDLOP_SleepKOSNS(Sint64 ns);

#define SDLOP_SLEEP_NS(ns) SDLOP_SleepKOSNS((Sint64)(ns))

#define SDLOP_SLEEP_UNTIL_NS(abs_ns)                                     \
    do {                                                                 \
        const Sint64 _delta = (Sint64)(abs_ns) - SDLOP_MonotonicNowNS(); \
        if (_delta > 0) {                                                \
            SDLOP_SleepKOSNS(_delta);                                    \
        }                                                                \
    } while (0)

#endif /* !KOS */

/* --- thread id from a handle ------------------------------------- */

/* Only used to notice "the caller IS the timer thread" before joining it, and
 * pthread_t compares equal to itself, so this identity mapping is enough. */
#define SDLOP_ThreadIDOfHandle(h) ((SDL_ThreadID)(h))

#else /* _WIN32 */

/* ------------------------------------------------------------------ */
/* Windows                                                             */
/* ------------------------------------------------------------------ */

#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601 /* Windows 7: SRW locks, condition variables */
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>

/* --- mutex ------------------------------------------------------- */

typedef CRITICAL_SECTION SDLOP_MUTEX_T;

/* CRITICAL_SECTION is recursive, which is what SDL_LockMutex needs. */
#define SDLOP_MUTEX_INIT_ONCE(m) do { (void)0; InitializeCriticalSection(m); } while (0)
#define SDLOP_MUTEX_DESTROY(m)   ((void)0, DeleteCriticalSection(m))
#define SDLOP_MUTEX_LOCK(m)      EnterCriticalSection(m)
#define SDLOP_MUTEX_UNLOCK(m)    LeaveCriticalSection(m)

#define SDLOP_MUTEX_INIT_PLAIN(m)     SDLOP_MUTEX_INIT_ONCE(m)
#define SDLOP_MUTEX_INIT_RECURSIVE(m) SDLOP_MUTEX_INIT_ONCE(m)

BOOL CALLBACK SDLOP_OnceTrampoline(PINIT_ONCE once, PVOID param, PVOID *ctx);

typedef struct SDLOP_StaticMutex
{
    CRITICAL_SECTION id;
    INIT_ONCE once;
} SDLOP_StaticMutex;

BOOL CALLBACK SDLOP_StaticMutexInitTrampoline(PINIT_ONCE once, PVOID param, PVOID *ctx);

#define SDLOP_STATIC_MUTEX(name) SDLOP_StaticMutex name = { { 0 }, INIT_ONCE_STATIC_INIT }

/* Releases the one waitable timer the sleep path allocates, from SDL_Quit. */
void SDLOP_ReleaseTimerHandles(void);

static inline SDLOP_MUTEX_T *SDLOP_StaticMutexGet(SDLOP_StaticMutex *m)
{
    InitOnceExecuteOnce(&m->once, SDLOP_StaticMutexInitTrampoline, m, NULL);
    return &m->id;
}
#define SDLOP_SM(m) SDLOP_StaticMutexGet(m)

/* --- once -------------------------------------------------------- */

typedef INIT_ONCE SDLOP_ONCE_T;
#define SDLOP_ONCE_INIT        INIT_ONCE_STATIC_INIT
#define SDLOP_ONCE(once, fn)   do {                                      \
        InitOnceExecuteOnce((once), SDLOP_OnceTrampoline, (PVOID)(fn), NULL); \
    } while (0)

/* --- read/write lock --------------------------------------------- */

/* SRWLOCK releases shared and exclusive locks through different calls, while
 * SDL exposes one SDL_UnlockRWLock(); SDL_RWLock remembers which it took. */
typedef SRWLOCK SDLOP_RWLOCK_T;
#define SDLOP_RWLOCK_INIT_ONCE(r)  ((void)InitializeSRWLock(r))
#define SDLOP_RWLOCK_DESTROY(r)    ((void)(r))
#define SDLOP_RWLOCK_RDLOCK(r)     AcquireSRWLockShared(r)
#define SDLOP_RWLOCK_WRLOCK(r)     AcquireSRWLockExclusive(r)
#define SDLOP_RWLOCK_RDLOCK_TRY(r) (TryAcquireSRWLockShared(r) != 0)
#define SDLOP_RWLOCK_WRLOCK_TRY(r) (TryAcquireSRWLockExclusive(r) != 0)
#define SDLOP_RWLOCK_RUNLOCK(r)    ReleaseSRWLockShared(r)
#define SDLOP_RWLOCK_WUNLOCK(r)    ReleaseSRWLockExclusive(r)

/* --- condition variable ------------------------------------------ */

typedef CONDITION_VARIABLE SDLOP_COND_T;

#define SDLOP_COND_INIT(c)      ((void)InitializeConditionVariable(c))
#define SDLOP_COND_DESTROY(c)   ((void)(c))
#define SDLOP_COND_SIGNAL(c)    WakeConditionVariable(c)
#define SDLOP_COND_BROADCAST(c) WakeAllConditionVariable(c)
#define SDLOP_COND_WAIT(c, m)   (SleepConditionVariableCS((c), (m), INFINITE) ? 0 : (int)GetLastError())

/* Absolute CLOCK_MONOTONIC deadline, converted to a relative wait; see
 * SDLOP_CondWaitUntilImpl. */
int SDLOP_CondWaitUntilImpl(CONDITION_VARIABLE *cond, CRITICAL_SECTION *mutex,
                            const struct timespec *deadline);
#define SDLOP_COND_WAIT_UNTIL(c, m, ts) SDLOP_CondWaitUntilImpl((c), (m), (ts))
#define SDLOP_COND_TIMEDOUT    ((int)ERROR_TIMEOUT)

/* --- semaphore --------------------------------------------------- */

/* The Win32 handle's count is the SDL-side count (see SDLOP_SemInit);
 * `count` mirrors it for SDL_GetSemaphoreValue() so polling never has to
 * disturb a waiter. */
typedef struct SDLOP_SEM_T
{
    HANDLE handle;
    volatile LONG count;
} SDLOP_SEM_T;

#define SDLOP_SEM_MAX 0x7fffffff

bool SDLOP_SemInit(SDLOP_SEM_T *sem, Uint32 initial_value);
void SDLOP_SemDestroy(SDLOP_SEM_T *sem);
void SDLOP_SemPost(SDLOP_SEM_T *sem);
bool SDLOP_SemTryWait(SDLOP_SEM_T *sem);
bool SDLOP_SemWait(SDLOP_SEM_T *sem);
Uint32 SDLOP_SemValue(SDLOP_SEM_T *sem);
bool SDLOP_SemWaitUntil(SDLOP_SEM_T *sem, const struct timespec *deadline);

#define SDLOP_SEM_INIT(s, v)     SDLOP_SemInit((s), (Uint32)(v))
#define SDLOP_SEM_DESTROY(s)     SDLOP_SemDestroy(s)
#define SDLOP_SEM_POST(s)        SDLOP_SemPost(s)
#define SDLOP_SEM_TRYWAIT(s)     SDLOP_SemTryWait(s)
#define SDLOP_SEM_WAIT(s)        SDLOP_SemWait(s)
#define SDLOP_SEM_CLOCK          0
#define SDLOP_COND_CLOCK         0

/* --- sleep / yield ----------------------------------------------- */

/* Sleep() is millisecond-granular and, at the default timer resolution,
 * rounds up to the 15.6 ms tick: SDL_Delay(1) sleeps 15.6 ms and any frame
 * limiter built on it runs at ~64 Hz. Stock SDL3 sleeps on a high-resolution
 * waitable timer, so do the same, with Sleep() as the fallback for systems
 * without CREATE_WAITABLE_TIMER_HIGH_RESOLUTION (Windows 10 1803+ has it).
 * SDLOP_SleepNS() owns the timer; see sdlop_platform.c. */
#define SDLOP_SLEEP_NS(ns) SDLOP_SleepNS((Sint64)(ns))

/* Absolute CLOCK_MONOTONIC deadline: sleep the difference, leave the last
 * 200 us to the caller's spin loop. */
#define SDLOP_SLEEP_UNTIL_NS(abs_ns) SDLOP_SleepUntilNS((Sint64)(abs_ns))

void SDLOP_SleepUntilNS(Sint64 abs_ns);
void SDLOP_SleepNS(Sint64 ns);

#define SDLOP_YIELD() SwitchToThread()

/* --- thread id from a handle ------------------------------------- */

Uint32 SDLOP_ThreadIDOfHandle(HANDLE h);

#endif /* _WIN32 */

/* ------------------------------------------------------------------ */
/* Shared                                                              */
/* ------------------------------------------------------------------ */

/* Monotonic nanoseconds; the same clock SDL_GetPerformanceCounter() reports.
 * Implemented in sdlop_platform.c on both platforms. */
Sint64 SDLOP_MonotonicNowNS(void);

/* Fix the SDL tick origin on the main thread before timers/input workers can
 * push timestamped events from their own threads. */
void SDLOP_InitTicks(void);

/* Split a monotonic deadline into a struct timespec (the absolute-deadline
 * form the condition/semaphore waits take). */
void SDLOP_DeadlineFromNS(struct timespec *ts, Sint64 deadline_ns);

#if defined(SDLOP_WEB)
/* Sleeping in a wasm module is the host's business, and it has two shapes:
 *
 *   * suspending: with JSPI (WebAssembly.Suspending/promising, Chromium today)
 *     the runtime wraps sdlop_host_sleep_ns(), so the sleep suspends the wasm
 *     stack and the page keeps running - timers fire, input lands in the queue,
 *     the tab stays alive. That is the desktop behaviour, and what makes a
 *     classic `while (!done) { SDL_PollEvent(&e); SDL_Delay(16); }` loop work.
 *   * spinning: sdlop_host_sleep_spin_ns() blocks for the duration, exactly as
 *     this driver used to do in C. It is what a browser without JSPI gets, and
 *     what a sleep on a DOM callback path gets.
 *
 * Which one is allowed is not a guess: sdlop_host_can_suspend() answers whether
 * the stack we are running on is inside one of the runtime's
 * WebAssembly.promising calls (the entry point, a frame, _initialize). It is
 * false inside a DOM handler, and there the sleep *must* spin, because
 * SDL_PushEvent() runs the app's event watchers: if an event whose watcher
 * sleeps could be left half-way, the next event - whose watcher does not sleep -
 * would be queued in front of it, and an app that debounces a keypress would
 * see the release before the press. The desktop blocks the pushing thread in
 * that situation too.
 *
 * Both shapes last at least ns, so SDLOP_SLEEP_UNTIL_NS keeps its "on or after
 * the deadline" contract. Declared here rather than in sdlop_web_host.h because
 * the sleep macros live in this header, which that one includes (via
 * sdlop_internal.h). */
extern int sdlop_host_can_suspend(void)
    __attribute__((import_module("sdlop_web"), import_name("sdlop_host_can_suspend")));
extern void sdlop_host_sleep_ns(double ns)
    __attribute__((import_module("sdlop_web"), import_name("sdlop_host_sleep_ns")));
extern void sdlop_host_sleep_spin_ns(double ns)
    __attribute__((import_module("sdlop_web"), import_name("sdlop_host_sleep_spin_ns")));

#undef SDLOP_SLEEP_NS
#undef SDLOP_SLEEP_UNTIL_NS

static inline void SDLOP_SleepWebNS(Sint64 ns)
{
    if (ns <= 0) {
        return;
    }
    if (sdlop_host_can_suspend()) {
        sdlop_host_sleep_ns((double)ns);
    } else {
        sdlop_host_sleep_spin_ns((double)ns);
    }
}

#define SDLOP_SLEEP_NS(ns) SDLOP_SleepWebNS((Sint64)(ns))
#define SDLOP_SLEEP_UNTIL_NS(abs_ns)     SDLOP_SleepWebNS((Sint64)(abs_ns) - SDLOP_MonotonicNowNS())
#endif /* SDLOP_WEB */

#endif /* sdlop_platform_h_ */
