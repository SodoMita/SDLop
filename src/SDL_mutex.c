/* SDLop - mutex / RW lock / semaphore / condition variables, split from SDL_thread.c (SDL3 layout). Zlib license, see LICENSE. */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "internal/sdlop_internal.h"
#include <errno.h>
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
#include <semaphore.h>
#if !defined(SDLOP_WEB)
#include <signal.h>
#include <sys/resource.h>
#endif
#ifdef __linux__
#include <sys/syscall.h>
#endif
#include <unistd.h>
#endif

/* ------------------------------------------------------------------ */
/* Mutex / RW lock / semaphore / condition                             */
/* ------------------------------------------------------------------ */

struct SDL_Mutex
{
    SDLOP_MUTEX_T id;
    bool initialized;
};

struct SDL_RWLock
{
    SDLOP_RWLOCK_T id;
    bool initialized;
#ifdef _WIN32
    /* SDL_UnlockRWLock() has no mode argument and SRW locks do: only the
     * owner can unlock, so the owner's mode is tracked here. Recursive
     * read-locking from one thread is not supported by SRWLOCK anyway
     * (same restriction as pthread_rwlock under POSIX). */
    volatile LONG rwmode; /* 0 = free, 1 = shared, 2 = exclusive */
#endif
};

struct SDL_Semaphore
{
    SDLOP_SEM_T sem;
};

struct SDL_Condition
{
    SDLOP_COND_T cond;
};

SDL_Mutex *SDL_CreateMutex(void)
{
    SDL_Mutex *mutex = (SDL_Mutex *)SDL_calloc(1, sizeof(*mutex));
    if (!mutex) {
        return NULL;
    }
    SDLOP_MUTEX_INIT_ONCE(&mutex->id);
    mutex->initialized = true;
    return mutex;
}

void SDL_DestroyMutex(SDL_Mutex *mutex)
{
    if (mutex) {
        if (mutex->initialized) {
            SDLOP_MUTEX_DESTROY(&mutex->id);
        }
        SDL_free(mutex);
    }
}

void SDL_LockMutex(SDL_Mutex *mutex)
{
    if (mutex) {
        SDLOP_MUTEX_LOCK(&mutex->id);
    }
}

bool SDL_TryLockMutex(SDL_Mutex *mutex)
{
    if (!mutex) {
        return true;
    }
#ifdef _WIN32
    return TryEnterCriticalSection(&mutex->id) != 0;
#else
    return SDLOP_MUTEX_TRYLOCK(&mutex->id);
#endif
}

void SDL_UnlockMutex(SDL_Mutex *mutex)
{
    if (mutex) {
        SDLOP_MUTEX_UNLOCK(&mutex->id);
    }
}

SDL_RWLock *SDL_CreateRWLock(void)
{
    SDL_RWLock *rw = (SDL_RWLock *)SDL_calloc(1, sizeof(*rw));
    if (!rw) {
        return NULL;
    }
    SDLOP_RWLOCK_INIT_ONCE(&rw->id);
    rw->initialized = true;
    return rw;
}

void SDL_DestroyRWLock(SDL_RWLock *rwlock)
{
    if (rwlock) {
        if (rwlock->initialized) {
            SDLOP_RWLOCK_DESTROY(&rwlock->id);
        }
        SDL_free(rwlock);
    }
}

void SDL_LockRWLockForReading(SDL_RWLock *rwlock)
{
    if (rwlock) {
        SDLOP_RWLOCK_RDLOCK(&rwlock->id);
#ifdef _WIN32
        rwlock->rwmode = 1;
#endif
    }
}

void SDL_LockRWLockForWriting(SDL_RWLock *rwlock)
{
    if (rwlock) {
        SDLOP_RWLOCK_WRLOCK(&rwlock->id);
#ifdef _WIN32
        rwlock->rwmode = 2;
#endif
    }
}

bool SDL_TryLockRWLockForReading(SDL_RWLock *rwlock)
{
    if (!rwlock) {
        return true;
    }
    if (!SDLOP_RWLOCK_RDLOCK_TRY(&rwlock->id)) {
        return false;
    }
#ifdef _WIN32
    rwlock->rwmode = 1;
#endif
    return true;
}

bool SDL_TryLockRWLockForWriting(SDL_RWLock *rwlock)
{
    if (!rwlock) {
        return true;
    }
    if (!SDLOP_RWLOCK_WRLOCK_TRY(&rwlock->id)) {
        return false;
    }
#ifdef _WIN32
    rwlock->rwmode = 2;
#endif
    return true;
}

void SDL_UnlockRWLock(SDL_RWLock *rwlock)
{
    if (rwlock) {
#ifdef _WIN32
        if (rwlock->rwmode == 2) {
            SDLOP_RWLOCK_WUNLOCK(&rwlock->id);
        } else {
            SDLOP_RWLOCK_RUNLOCK(&rwlock->id);
        }
        rwlock->rwmode = 0;
#else
        SDLOP_RWLOCK_UNLOCK(&rwlock->id);
#endif
    }
}

SDL_Semaphore *SDL_CreateSemaphore(Uint32 initial_value)
{
    SDL_Semaphore *sem = (SDL_Semaphore *)SDL_malloc(sizeof(*sem));
    if (!sem) {
        return NULL;
    }
    if (!SDLOP_SEM_INIT(&sem->sem, initial_value)) {
        SDL_SetError("semaphore creation failed");
        SDL_free(sem);
        return NULL;
    }
    return sem;
}

void SDL_DestroySemaphore(SDL_Semaphore *sem)
{
    if (sem) {
        SDLOP_SEM_DESTROY(&sem->sem);
        SDL_free(sem);
    }
}

/* Absolute deadline `timeout_ns` from now, expressed on the platform's
 * monotonic clock (clock_gettime on POSIX, QueryPerformanceCounter on
 * Windows, which is why it goes through SDLOP_MonotonicNowNS()). */
#ifdef _WIN32
typedef int SDLop_ClockID;
#else
typedef clockid_t SDLop_ClockID;
#endif

static void abs_timeout_clock(Sint64 timeout_ns, struct timespec *ts, SDLop_ClockID clk)
{
#if defined(_WIN32) || defined(SDLOP_WEB) || defined(SDLOP_KOS)
    /* wasi has only CLOCK_MONOTONIC/CLOCK_REALTIME and no process clocks;
     * KolibriOS has no process clocks either (and the wait never blocks) */
    (void)clk;
    SDLOP_DeadlineFromNS(ts, SDLOP_MonotonicNowNS() + timeout_ns);
#else
    if (clk == CLOCK_MONOTONIC) {
        SDLOP_DeadlineFromNS(ts, SDLOP_MonotonicNowNS() + timeout_ns);
        return;
    }
    struct timespec now;
    clock_gettime(clk, &now);
    Sint64 nsec = (Sint64)now.tv_nsec + (timeout_ns % 1000000000ll);
    ts->tv_sec = now.tv_sec + (time_t)(timeout_ns / 1000000000ll) + (time_t)(nsec / 1000000000ll);
    ts->tv_nsec = (long)(nsec % 1000000000ll);
#endif
}

bool SDL_WaitSemaphoreTimeout(SDL_Semaphore *sem, Sint32 timeoutMS)
{
    if (!sem) {
        return true;
    }
    if (timeoutMS == 0) {
        return SDLOP_SEM_TRYWAIT(&sem->sem);
    }
    if (timeoutMS < 0) {
        return SDLOP_SEM_WAIT(&sem->sem);
    }
    struct timespec ts;
    abs_timeout_clock((Sint64)timeoutMS * 1000000ll, &ts, SDLOP_SEM_CLOCK);
    return SDLOP_SemWaitUntil(&sem->sem, &ts);
}

void SDL_WaitSemaphore(SDL_Semaphore *sem)
{
    SDL_WaitSemaphoreTimeout(sem, -1);
}

bool SDL_TryWaitSemaphore(SDL_Semaphore *sem)
{
    return SDL_WaitSemaphoreTimeout(sem, 0);
}

void SDL_SignalSemaphore(SDL_Semaphore *sem)
{
    if (sem) {
        SDLOP_SEM_POST(&sem->sem);
    }
}

Uint32 SDL_GetSemaphoreValue(SDL_Semaphore *sem)
{
    return sem ? SDLOP_SemValue(&sem->sem) : 0u;
}

SDL_Condition *SDL_CreateCondition(void)
{
    SDL_Condition *cond = (SDL_Condition *)SDL_calloc(1, sizeof(*cond));
    if (!cond) {
        return NULL;
    }
    SDLOP_COND_INIT(&cond->cond);
    return cond;
}

void SDL_DestroyCondition(SDL_Condition *cond)
{
    if (cond) {
        SDLOP_COND_DESTROY(&cond->cond);
        SDL_free(cond);
    }
}

void SDL_SignalCondition(SDL_Condition *cond)
{
    if (cond) {
        SDLOP_COND_SIGNAL(&cond->cond);
    }
}

void SDL_BroadcastCondition(SDL_Condition *cond)
{
    if (cond) {
        SDLOP_COND_BROADCAST(&cond->cond);
    }
}

bool SDL_WaitConditionTimeout(SDL_Condition *cond, SDL_Mutex *mutex, Sint32 timeoutMS)
{
    if (!cond || !mutex) {
        return true;
    }
    if (timeoutMS < 0) {
        return SDLOP_COND_WAIT(&cond->cond, &mutex->id) == 0;
    }
    struct timespec ts;
    abs_timeout_clock((Sint64)timeoutMS * 1000000ll, &ts, SDLOP_COND_CLOCK);
    int rc;
    do {
        rc = SDLOP_COND_WAIT_UNTIL(&cond->cond, &mutex->id, &ts);
    } while (rc == EINTR);
    return rc != SDLOP_COND_TIMEDOUT;
}

void SDL_WaitCondition(SDL_Condition *cond, SDL_Mutex *mutex)
{
    SDL_WaitConditionTimeout(cond, mutex, -1);
}

