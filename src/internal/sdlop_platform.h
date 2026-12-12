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

/* ------------------------------------------------------------------ */
/* POSIX                                                               */
/* ------------------------------------------------------------------ */

#include <errno.h>
#include <pthread.h>
#include <sched.h>
#ifndef __APPLE__
#include <semaphore.h>
#endif
#if !defined(PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP) && !defined(PTHREAD_RECURSIVE_MUTEX_INITIALIZER)
#include <stdatomic.h>
#endif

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

#if defined(SDLOP_WEB) && !defined(SDLOP_WEB_THREADS)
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

#elif defined(SDLOP_WEB_THREADS)
/* A threaded web build: SDLop's own primitives on top of wasm shared memory
 * and atomics, with the host providing a futex. No toolchain in this sandbox
 * ships wasi threads (see docs/web-threads-feasibility.md), so pthread_* is
 * not an option, and wasi-libc's single-threaded stubs would be wrong anyway.
 *
 * Blocking is environment-dependent, and measured, not assumed:
 *   * a worker (browser or Node) may block in Atomics.wait directly;
 *   * the Node main thread may block in Atomics.wait directly;
 *   * the browser main thread may block only through the JSPI-wrapped
 *     sdlop_host_futex_wait, and only on a stack that can suspend; anywhere
 *     else the host import returns -1.
 * Every primitive below maps -1 to a failure (false / SDL_SetError /
 * ETIMEDOUT) rather than spinning or deadlocking; the exact per-API rows are
 * in docs/web-threads-design.md.
 */
#include <stdatomic.h>

/* declared here as well as in the shared section at the bottom of this file:
 * the condvar deadline arithmetic above needs it before that section */
Sint64 SDLOP_MonotonicNowNS(void);

extern int sdlop_host_futex_wait(int addr, int expected, double timeout_ns)
    __attribute__((import_module("sdlop_web"), import_name("sdlop_host_futex_wait")));
extern int sdlop_host_futex_wake(int addr, int n)
    __attribute__((import_module("sdlop_web"), import_name("sdlop_host_futex_wake")));

/* Creates a worker running the module against the shared memory and returns
 * its host-assigned thread id (> 0) or a negative code. Never blocks, so it
 * works on the browser main thread without JSPI. Called only from
 * SDL_CreateThread, which rejects worker threads first. */
extern int sdlop_host_thread_spawn(int start_arg)
    __attribute__((import_module("sdlop_web"), import_name("sdlop_host_thread_spawn")));

/* 0 = woken, or the value already changed (the caller rechecks its condition);
 * 1 = timed out; -1 = blocking is not possible on this stack. timeout_ns < 0
 * waits forever. The address is a byte offset in linear memory: wasm pointers
 * are i32, so this is exact on wasm32. */
static inline int SDLOP_FutexWait(const volatile int *addr, int expected, Sint64 timeout_ns)
{
    return sdlop_host_futex_wait((int)(intptr_t)(const int *)addr, expected, (double)timeout_ns);
}

static inline int SDLOP_FutexWake(volatile int *addr, int n)
{
    return sdlop_host_futex_wake((int)(intptr_t)addr, n);
}

/* --- mutex ------------------------------------------------------- */
/* owner is 0 when free, otherwise the owning thread id; count is the recursion
 * depth, touched only by the owner. A static zero initialiser is a valid free
 * mutex, which is what SDLOP_STATIC_MUTEX needs. */
typedef struct SDLOP_MUTEX_T
{
    _Atomic int owner;
    unsigned int count;
} SDLOP_MUTEX_T;

static inline bool SDLOP_MutexInit(SDLOP_MUTEX_T *mutex)
{
    atomic_store(&mutex->owner, 0);
    mutex->count = 0;
    return true;
}

#define SDLOP_MUTEX_INIT_ONCE(m)      SDLOP_MutexInit((m))
#define SDLOP_MUTEX_INIT_PLAIN(m)     SDLOP_MutexInit((m))
#define SDLOP_MUTEX_INIT_RECURSIVE(m) SDLOP_MutexInit((m))
#define SDLOP_MUTEX_DESTROY(m)        SDLOP_MutexInit((m))

static inline bool SDLOP_MutexLock(SDLOP_MUTEX_T *mutex)
{
    const int self = (int)SDL_GetCurrentThreadID();
    for (;;) {
        const int owner = atomic_load(&mutex->owner);
        if (owner == 0) {
            int expect = 0;
            if (atomic_compare_exchange_weak(&mutex->owner, &expect, self)) {
                mutex->count = 1;
                return true;
            }
        } else if (owner == self) {
            ++mutex->count;
            return true;
        } else {
            const int r = SDLOP_FutexWait((const volatile int *)&mutex->owner, owner, -1);
            if (r < 0) {
                SDL_SetError("SDL_LockMutex would block on a stack that cannot wait");
                return false;
            }
        }
    }
}

static inline bool SDLOP_MutexUnlock(SDLOP_MUTEX_T *mutex)
{
    const int self = (int)SDL_GetCurrentThreadID();
    if (atomic_load(&mutex->owner) != self) {
        return false; /* not the owner: same answer as pthread_mutex_unlock */
    }
    if (--mutex->count == 0) {
        atomic_store(&mutex->owner, 0);
        SDLOP_FutexWake((volatile int *)&mutex->owner, -1);
    }
    return true;
}

static inline bool SDLOP_MutexTryLock(SDLOP_MUTEX_T *mutex)
{
    const int self = (int)SDL_GetCurrentThreadID();
    const int owner = atomic_load(&mutex->owner);
    if (owner == self) {
        ++mutex->count;
        return true;
    }
    if (owner != 0) {
        return false;
    }
    int expect = 0;
    if (atomic_compare_exchange_strong(&mutex->owner, &expect, self)) {
        mutex->count = 1;
        return true;
    }
    return false;
}

#define SDLOP_MUTEX_LOCK(m)    SDLOP_MutexLock((m))
#define SDLOP_MUTEX_UNLOCK(m)  SDLOP_MutexUnlock((m))
#define SDLOP_MUTEX_TRYLOCK(m) SDLOP_MutexTryLock((m))

typedef struct SDLOP_StaticMutex
{
    SDLOP_MUTEX_T id;
} SDLOP_StaticMutex;
#define SDLOP_STATIC_MUTEX(name) SDLOP_StaticMutex name = { { 0, 0 } }
#define SDLOP_SM(m)              (&(m)->id)

/* --- once -------------------------------------------------------- */
/* 0 = not started, 1 = running, 2 = done. A caller that cannot block waits in
 * 1 ms SDL_Delay slices: bounded, and it never double-runs the function. */
typedef _Atomic int SDLOP_ONCE_T;
#define SDLOP_ONCE_INIT 0
static inline void SDLOP_OnceRun(SDLOP_ONCE_T *once, void (*fn)(void))
{
    int expect = 0;
    if (atomic_compare_exchange_strong(once, &expect, 1)) {
        fn();
        atomic_store(once, 2);
        SDLOP_FutexWake((volatile int *)once, -1);
        return;
    }
    for (;;) {
        const int state = atomic_load(once);
        if (state == 2) {
            return;
        }
        if (state == 0) {
            /* another caller gave up or failed between our CAS and now */
            expect = 0;
            if (atomic_compare_exchange_strong(once, &expect, 1)) {
                fn();
                atomic_store(once, 2);
                SDLOP_FutexWake((volatile int *)once, -1);
                return;
            }
            continue;
        }
        const int r = SDLOP_FutexWait((const volatile int *)once, 1, -1);
        if (r < 0) {
            SDL_Delay(1);
        }
    }
}
#define SDLOP_ONCE(once, fn) SDLOP_OnceRun((once), (fn))

/* --- rw lock ----------------------------------------------------- */
/* state: > 0 = that many readers, -1 = one writer, 0 = free. */
typedef struct SDLOP_RWLOCK_T
{
    _Atomic int state;
} SDLOP_RWLOCK_T;

#define SDLOP_RWLOCK_INIT_ONCE(r)   SDLOP_RWlockInit((r))
#define SDLOP_RWLOCK_DESTROY(r)     SDLOP_RWlockInit((r))

static inline bool SDLOP_RWlockInit(SDLOP_RWLOCK_T *rw)
{
    atomic_store(&rw->state, 0);
    return true;
}

static inline bool SDLOP_RWlockRead(SDLOP_RWLOCK_T *rw)
{
    for (;;) {
        const int state = atomic_load(&rw->state);
        if (state >= 0) {
            int expect = state;
            if (atomic_compare_exchange_weak(&rw->state, &expect, state + 1)) {
                return true;
            }
        } else {
            const int r = SDLOP_FutexWait((const volatile int *)&rw->state, state, -1);
            if (r < 0) {
                SDL_SetError("SDL_LockRWLock would block on a stack that cannot wait");
                return false;
            }
        }
    }
}

static inline bool SDLOP_RWlockWrite(SDLOP_RWLOCK_T *rw)
{
    for (;;) {
        const int state = atomic_load(&rw->state);
        if (state == 0) {
            int expect = 0;
            if (atomic_compare_exchange_weak(&rw->state, &expect, -1)) {
                return true;
            }
        } else {
            const int r = SDLOP_FutexWait((const volatile int *)&rw->state, state, -1);
            if (r < 0) {
                SDL_SetError("SDL_LockRWLock would block on a stack that cannot wait");
                return false;
            }
        }
    }
}

static inline bool SDLOP_RWlockReadTry(SDLOP_RWLOCK_T *rw)
{
    const int state = atomic_load(&rw->state);
    if (state < 0) {
        return false;
    }
    int expect = state;
    return atomic_compare_exchange_strong(&rw->state, &expect, state + 1);
}

static inline bool SDLOP_RWlockWriteTry(SDLOP_RWLOCK_T *rw)
{
    int expect = 0;
    return atomic_compare_exchange_strong(&rw->state, &expect, -1);
}

static inline void SDLOP_RWlockReadUnlock(SDLOP_RWLOCK_T *rw)
{
    if (atomic_fetch_sub(&rw->state, 1) == 1) {
        SDLOP_FutexWake((volatile int *)&rw->state, -1);
    }
}

static inline void SDLOP_RWlockWriteUnlock(SDLOP_RWLOCK_T *rw)
{
    atomic_store(&rw->state, 0);
    SDLOP_FutexWake((volatile int *)&rw->state, -1);
}

/* The generic unlock: whichever side the caller holds. A reader's own count
 * keeps state > 0 until it unlocks, and a writer is the only one who can see
 * -1, so the classification cannot be stolen. */
static inline void SDLOP_RWlockUnlockAny(SDLOP_RWLOCK_T *rw)
{
    const int state = atomic_load(&rw->state);
    if (state == -1) {
        SDLOP_RWlockWriteUnlock(rw);
    } else if (state > 0) {
        SDLOP_RWlockReadUnlock(rw);
    }
}

#define SDLOP_RWLOCK_RDLOCK(r)      SDLOP_RWlockRead((r))
#define SDLOP_RWLOCK_WRLOCK(r)      SDLOP_RWlockWrite((r))
#define SDLOP_RWLOCK_RDLOCK_TRY(r)  SDLOP_RWlockReadTry((r))
#define SDLOP_RWLOCK_WRLOCK_TRY(r)  SDLOP_RWlockWriteTry((r))
#define SDLOP_RWLOCK_RUNLOCK(r)     SDLOP_RWlockReadUnlock((r))
#define SDLOP_RWLOCK_WUNLOCK(r)     SDLOP_RWlockWriteUnlock((r))
#define SDLOP_RWLOCK_UNLOCK(r)      SDLOP_RWlockUnlockAny((r))

/* --- condition variable ------------------------------------------ */
/* Sequence-numbered: waiters snapshot seq, drop the mutex, and wait for seq to
 * change. A signal that lands before the wait starts changes seq, so the wait
 * returns immediately (the value differs from the expected one). */
typedef struct SDLOP_COND_T
{
    _Atomic int seq;
} SDLOP_COND_T;

#define SDLOP_COND_CLOCK CLOCK_MONOTONIC
#define SDLOP_COND_TIMEDOUT ETIMEDOUT

static inline void SDLOP_CondInit(SDLOP_COND_T *cond)
{
    atomic_store(&cond->seq, 0);
}
#define SDLOP_COND_INIT(c)  SDLOP_CondInit((c))
#define SDLOP_COND_DESTROY(c) SDLOP_CondInit((c))

static inline void SDLOP_CondSignal(SDLOP_COND_T *cond)
{
    atomic_fetch_add(&cond->seq, 1);
    SDLOP_FutexWake((volatile int *)&cond->seq, 1);
}
#define SDLOP_COND_SIGNAL(c) SDLOP_CondSignal((c))

static inline void SDLOP_CondBroadcast(SDLOP_COND_T *cond)
{
    atomic_fetch_add(&cond->seq, 1);
    SDLOP_FutexWake((volatile int *)&cond->seq, -1);
}
#define SDLOP_COND_BROADCAST(c) SDLOP_CondBroadcast((c))

/* Returns 0 when woken, ETIMEDOUT on timeout. The relock after the wait
 * always happens, so the mutex is held on every return path - including the
 * -1 "cannot block" path, which also sets the SDL error. */
#define SDLOP_COND_WAIT(c, m) SDLOP_CondWait((c), (m), -1)

static inline int SDLOP_CondWait(SDLOP_COND_T *cond, SDLOP_MUTEX_T *mutex, Sint64 timeout_ns)
{
    const int seq = atomic_load(&cond->seq);
    SDLOP_MutexUnlock(mutex);
    const int r = SDLOP_FutexWait((const volatile int *)&cond->seq, seq, timeout_ns);
    SDLOP_MutexLock(mutex);
    if (r < 0) {
        SDL_SetError("SDL_WaitCondition would block on a stack that cannot wait");
        return ETIMEDOUT;
    }
    if (r == 1) {
        return ETIMEDOUT;
    }
    return 0;
}

/* ts is an absolute deadline in SDLOP_COND_CLOCK (CLOCK_MONOTONIC), the same
 * clock abs_timeout_clock() produces on this platform. */
static inline int SDLOP_CondWaitUntil(SDLOP_COND_T *cond, SDLOP_MUTEX_T *mutex, const struct timespec *ts)
{
    Sint64 abs_ns = (Sint64)ts->tv_sec * 1000000000ll + (Sint64)ts->tv_nsec;
    Sint64 timeout_ns = abs_ns - SDLOP_MonotonicNowNS();
    return SDLOP_CondWait(cond, mutex, timeout_ns);
}
#define SDLOP_COND_WAIT_UNTIL(c, m, ts) SDLOP_CondWaitUntil((c), (m), (ts))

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

#if defined(SDLOP_WEB) && !defined(SDLOP_WEB_THREADS)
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

#elif defined(SDLOP_WEB_THREADS)
/* A counting semaphore over the threaded mutex + condvar above (the Apple
 * shape: mutex + cond + counter), because it uses only SDLop's own primitives
 * and needs no kernel object. A wait that cannot block on this stack reports
 * failure the way the threadless web semaphore reports its timeout - it never
 * spins and never claims to have waited. */
typedef struct SDLOP_SEM_T
{
    SDLOP_MUTEX_T mutex;
    SDLOP_COND_T cond;
    Uint32 value;
} SDLOP_SEM_T;

#define SDLOP_SEM_CLOCK CLOCK_MONOTONIC

static inline bool SDLOP_SemInit(SDLOP_SEM_T *sem, Uint32 initial_value)
{
    SDLOP_MutexInit(&sem->mutex);
    SDLOP_CondInit(&sem->cond);
    sem->value = initial_value;
    return true;
}

static inline void SDLOP_SemDestroy(SDLOP_SEM_T *sem)
{
    SDLOP_MutexInit(&sem->mutex);
    SDLOP_CondInit(&sem->cond);
    sem->value = 0;
}

static inline bool SDLOP_SemPost(SDLOP_SEM_T *sem)
{
    if (!SDLOP_MutexLock(&sem->mutex)) {
        return false;
    }
    if (sem->value != 0xFFFFFFFFu) {
        ++sem->value;
    }
    SDLOP_CondBroadcast(&sem->cond);
    SDLOP_MutexUnlock(&sem->mutex);
    return true;
}

static inline bool SDLOP_SemTryWait(SDLOP_SEM_T *sem)
{
    if (!SDLOP_MutexLock(&sem->mutex)) {
        return false;
    }
    bool got = false;
    if (sem->value > 0) {
        --sem->value;
        got = true;
    }
    SDLOP_MutexUnlock(&sem->mutex);
    return got;
}

static inline bool SDLOP_SemWait(SDLOP_SEM_T *sem)
{
    if (!SDLOP_MutexLock(&sem->mutex)) {
        return false;
    }
    while (sem->value == 0) {
        if (SDLOP_CondWait(&sem->cond, &sem->mutex, -1) != 0) {
            /* an infinite wait only fails when the stack cannot block */
            SDLOP_MutexUnlock(&sem->mutex);
            return false;
        }
    }
    --sem->value;
    SDLOP_MutexUnlock(&sem->mutex);
    return true;
}

static inline bool SDLOP_SemWaitUntil(SDLOP_SEM_T *sem, const struct timespec *deadline)
{
    if (!SDLOP_MutexLock(&sem->mutex)) {
        return false;
    }
    while (sem->value == 0) {
        if (SDLOP_CondWaitUntil(&sem->cond, &sem->mutex, deadline) != 0) {
            SDLOP_MutexUnlock(&sem->mutex);
            return false;
        }
    }
    --sem->value;
    SDLOP_MutexUnlock(&sem->mutex);
    return true;
}

static inline Uint32 SDLOP_SemValue(SDLOP_SEM_T *sem)
{
    Uint32 value;
    if (!SDLOP_MutexLock(&sem->mutex)) {
        return 0;
    }
    value = sem->value;
    SDLOP_MutexUnlock(&sem->mutex);
    return value;
}

#define SDLOP_SEM_INIT(s, v)   SDLOP_SemInit((s), (Uint32)(v))
#define SDLOP_SEM_DESTROY(s)   SDLOP_SemDestroy(s)
#define SDLOP_SEM_POST(s)      SDLOP_SemPost(s)
#define SDLOP_SEM_TRYWAIT(s)   SDLOP_SemTryWait(s)
#define SDLOP_SEM_WAIT(s)      SDLOP_SemWait(s)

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

#if defined(SDLOP_WEB_THREADS)
/* True only on the instance the host bootstrapped as the main one
 * (sdlop_web_thread_init sets it); false on every worker instance
 * (sdlop_web_thread_start sets it). Guards the DOM/GL host imports, which do
 * not exist in a worker. */
bool SDLOP_WebOnMainThread(void);
#endif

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
