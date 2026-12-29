/* SDLop - atomics, split from SDL_thread.c (SDL3 layout). Zlib license, see LICENSE. */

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
/* Atomics                                                             */
/* ------------------------------------------------------------------ */

/* SDL_AtomicInt/U32 are { int value; } / { Uint32 value; }. Operated on with
 * C11 <stdatomic.h> rather than the GCC/Clang __atomic builtins: the builtins
 * are GNU-only (MSVC has no __atomic_compare_exchange_n and no __ATOMIC_SEQ_CST,
 * so every one of these failed to compile there), while _Atomic is C11, which
 * this project already requires and already uses elsewhere (SDL_pixels.c,
 * SDL_events.c). MSVC needs /experimental:c11atomics for it - see CMakeLists.
 *
 * The cast is because the public structs hold a plain int/Uint32 (they must,
 * to match SDL3's layout); pointing an _Atomic type at that storage is the
 * standard way to say "this is accessed atomically" without changing the ABI.
 * It is what the atomic_load/atomic_store/... helpers exist for, and is
 * seq_cst by default, which is the memory order SDL3 documents. */

bool SDL_CompareAndSwapAtomicInt(SDL_AtomicInt *a, int oldval, int newval)
{
    int expected = oldval;
    return atomic_compare_exchange_strong((_Atomic int *)&a->value, &expected, newval);
}

int SDL_SetAtomicInt(SDL_AtomicInt *a, int v)
{
    return atomic_exchange((_Atomic int *)&a->value, v);
}

int SDL_GetAtomicInt(SDL_AtomicInt *a)
{
    return atomic_load((_Atomic int *)&a->value);
}

int SDL_AddAtomicInt(SDL_AtomicInt *a, int v)
{
    return atomic_fetch_add((_Atomic int *)&a->value, v);
}

bool SDL_CompareAndSwapAtomicU32(SDL_AtomicU32 *a, Uint32 oldval, Uint32 newval)
{
    Uint32 expected = oldval;
    return atomic_compare_exchange_strong((_Atomic Uint32 *)&a->value, &expected, newval);
}

Uint32 SDL_SetAtomicU32(SDL_AtomicU32 *a, Uint32 v)
{
    return atomic_exchange((_Atomic Uint32 *)&a->value, v);
}

Uint32 SDL_GetAtomicU32(SDL_AtomicU32 *a)
{
    return atomic_load((_Atomic Uint32 *)&a->value);
}

Uint32 SDL_AddAtomicU32(SDL_AtomicU32 *a, int v)
{
    return atomic_fetch_add((_Atomic Uint32 *)&a->value, (Uint32)v);
}

bool SDL_CompareAndSwapAtomicPointer(void **a, void *oldval, void *newval)
{
    void *expected = oldval;
    return atomic_compare_exchange_strong((_Atomic(void *) *)a, &expected, newval);
}

void *SDL_SetAtomicPointer(void **a, void *v)
{
    return atomic_exchange((_Atomic(void *) *)a, v);
}

void *SDL_GetAtomicPointer(void **a)
{
    return atomic_load((_Atomic(void *) *)a);
}

void SDL_MemoryBarrierReleaseFunction(void)
{
    atomic_thread_fence(memory_order_release);
}

void SDL_MemoryBarrierAcquireFunction(void)
{
    atomic_thread_fence(memory_order_acquire);
}

bool SDL_TryLockSpinlock(SDL_SpinLock *lock)
{
    return atomic_exchange_explicit((_Atomic int *)lock, 1, memory_order_acquire) == 0;
}

void SDL_LockSpinlock(SDL_SpinLock *lock)
{
    int iterations = 0;
    while (!SDL_TryLockSpinlock(lock)) {
        if (iterations < 32) {
            iterations++;
#if defined(_MSC_VER)
            YieldProcessor(); /* <intrin.h>, the Microsoft spelling */
#elif defined(__x86_64__) || defined(__i386__)
            __builtin_ia32_pause();
#endif
        } else {
            SDLOP_YIELD(); /* give the owner a chance to run */
        }
    }
}

void SDL_UnlockSpinlock(SDL_SpinLock *lock)
{
    atomic_store_explicit((_Atomic int *)lock, 0, memory_order_release);
}

