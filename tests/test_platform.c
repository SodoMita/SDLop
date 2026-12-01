/*
  SDLop test: the platform shim on the host it is built for.

  The engine reaches the OS through src/internal/sdlop_platform.h: mutexes,
  rwlocks, semaphores, condition variables, a monotonic clock and sleep. On
  Linux and Windows those are thin wrappers that have been exercised for a long
  time. On Android they are not wrappers at all -- bionic differs from glibc in
  ways that turn into hangs rather than compile errors:

    - pthread_condattr_setclock / sem_clockwait are API 30+ on Android, so a
      CLOCK_MONOTONIC deadline silently becomes a CLOCK_REALTIME one below that.
      If a wait then computes its deadline from the wrong clock it either
      returns immediately or sleeps for hours.
    - bionic's sem_timedwait is CLOCK_REALTIME-only, with the same hazard.
    - pthread cancellation does not exist there at all.

  None of that shows up at compile time, so it is measured here: every timed
  wait is given a deadline 60 ms out and checked to actually take 60 ms. A
  clock mismatch fails that by orders of magnitude rather than by a little.

  This test is portable on purpose -- it runs on Linux, Windows and Android --
  because the same assertions are what keep a future platform honest.

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/
#include <SDL3/SDL.h>
#include "internal/sdlop_platform.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>

static int failures = 0;

#define CHECK(cond, ...)                                        \
    do {                                                        \
        if (!(cond)) {                                          \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
            fprintf(stderr, __VA_ARGS__);                       \
            fprintf(stderr, "\n");                              \
            failures++;                                         \
        }                                                       \
    } while (0)

static Sint64 now_ms(void)
{
    return SDLOP_MonotonicNowNS() / 1000000;
}

/* --- mutexes ---------------------------------------------------------- */

static void test_mutex(void)
{
    SDLOP_MUTEX_T mutex;
    SDLOP_RWLOCK_T rw;

    /* Everything here goes through the shim's own macros rather than raw
     * pthread calls: on Win32 those macros expand to CRITICAL_SECTION and
     * SRWLOCK, and there is no pthread_mutexattr_t to reach for. Using the
     * abstraction is also the point -- the abstraction is what ships. */

    /* The return values are deliberately NOT checked: on POSIX these macros
     * expand to pthread calls that return an error code, but on Win32 they
     * expand to EnterCriticalSection/AcquireSRWLock*, which return void and
     * report failure through a Windows exception. What is worth asserting is
     * the behaviour -- that the lock is usable and that a recursive lock does
     * not deadlock -- and that reads the same on both. */

    /* SDL3 uses recursive mutexes: a lock inside a lock must not deadlock. */
    SDLOP_MUTEX_INIT_RECURSIVE(&mutex);
    SDLOP_MUTEX_LOCK(&mutex);
    SDLOP_MUTEX_LOCK(&mutex);
    SDLOP_MUTEX_UNLOCK(&mutex);
    SDLOP_MUTEX_UNLOCK(&mutex);
    SDLOP_MUTEX_DESTROY(&mutex);

    /* rwlock: several readers, then one writer. Note the release macro names
     * differ by platform (RUNLOCK/WUNLOCK vs a single UNLOCK), so this uses
     * whichever the shim exposes for the lock it took. */
    SDLOP_RWLOCK_INIT_ONCE(&rw);
    SDLOP_RWLOCK_RDLOCK(&rw);
    SDLOP_RWLOCK_RDLOCK(&rw);
#if defined(SDLOP_RWLOCK_RUNLOCK)
    SDLOP_RWLOCK_RUNLOCK(&rw);
    SDLOP_RWLOCK_RUNLOCK(&rw);
#else
    SDLOP_RWLOCK_UNLOCK(&rw);
    SDLOP_RWLOCK_UNLOCK(&rw);
#endif
    SDLOP_RWLOCK_WRLOCK(&rw);
#if defined(SDLOP_RWLOCK_WUNLOCK)
    SDLOP_RWLOCK_WUNLOCK(&rw);
#else
    SDLOP_RWLOCK_UNLOCK(&rw);
#endif
    SDLOP_RWLOCK_DESTROY(&rw);
}

/* --- timed waits: the clock mismatch test ----------------------------- */

#define WAIT_MS 60
#define MIN_MS 40
#define MAX_MS 500

static void test_semaphore_timeout(void)
{
    SDLOP_SEM_T sem;
    struct timespec deadline;
    Sint64 start, elapsed;

    CHECK(SDLOP_SEM_INIT(&sem, 0), "sem init");

    /* The deadline is built the way the shim expects it on this platform, and
     * the two differ. POSIX sem_timedwait takes an absolute time on
     * SDLOP_SEM_CLOCK (REALTIME where sem_clockwait is missing -- that is the
     * whole hazard this test exists for). The Win32 shim reinterprets the same
     * timespec as CLOCK_MONOTONIC nanoseconds and compares it against
     * SDLOP_MonotonicNowNS(). Calling clock_gettime() directly, as an earlier
     * version of this test did, is also the one thing MinGW cannot link. */
/* Detect "the Win32 shim", not "a clock id that happens to be 0": on Linux and
 * Android CLOCK_REALTIME is 0 too, so testing SDLOP_SEM_CLOCK == 0 picks the
 * wrong branch there and the test fails on a correct implementation. It did
 * exactly that the first time this was written. */
#if defined(SDL_PLATFORM_WINDOWS)
    {
        const Sint64 want_ns = SDLOP_MonotonicNowNS() + WAIT_MS * 1000000LL;
        deadline.tv_sec = (time_t)(want_ns / 1000000000LL);
        deadline.tv_nsec = (long)(want_ns % 1000000000LL);
    }
#else
    {
        struct timespec now;
        clock_gettime(SDLOP_SEM_CLOCK, &now);
        deadline.tv_sec = now.tv_sec;
        deadline.tv_nsec = now.tv_nsec + WAIT_MS * 1000000L;
        if (deadline.tv_nsec >= 1000000000L) {
            deadline.tv_sec++;
            deadline.tv_nsec -= 1000000000L;
        }
    }
#endif
    start = now_ms();
    CHECK(!SDLOP_SemWaitUntil(&sem, &deadline), "an empty semaphore must time out");
    elapsed = now_ms() - start;
    CHECK(elapsed >= MIN_MS && elapsed < MAX_MS,
          "semaphore timeout took %lld ms, wanted ~%d (a CLOCK_REALTIME deadline "
          "against a MONOTONIC clock shows up here)",
          (long long)elapsed, WAIT_MS);

    /* and a post before the deadline must return promptly, not wait it out */
    SDLOP_SEM_POST(&sem);
    start = now_ms();
    CHECK(SDLOP_SEM_WAIT(&sem), "wait on a posted semaphore");
    elapsed = now_ms() - start;
    CHECK(elapsed < WAIT_MS, "posted semaphore waited %lld ms", (long long)elapsed);

    SDLOP_SEM_DESTROY(&sem);
}

static void test_condvar_timeout(void)
{
    SDLOP_MUTEX_T mutex;
    SDLOP_COND_T cond;
    struct timespec deadline;
    Sint64 start, elapsed;
    int rc;

    SDLOP_MUTEX_INIT_PLAIN(&mutex);
    SDLOP_COND_INIT(&cond);

    {
        /* condvars take a CLOCK_MONOTONIC deadline on every platform here */
        const Sint64 want_ns = SDLOP_MonotonicNowNS() + WAIT_MS * 1000000LL;
        deadline.tv_sec = (time_t)(want_ns / 1000000000LL);
        deadline.tv_nsec = (long)(want_ns % 1000000000LL);
    }

    SDLOP_MUTEX_LOCK(&mutex);
    start = now_ms();
    rc = SDLOP_COND_WAIT_UNTIL(&cond, &mutex, &deadline);
    elapsed = now_ms() - start;
    SDLOP_MUTEX_UNLOCK(&mutex);

    /* The shim reports a timeout with its own code: pthread_cond_timedwait
     * returns ETIMEDOUT on POSIX, SleepConditionVariableCS reports
     * ERROR_TIMEOUT on Win32. SDLOP_COND_TIMEDOUT is the portable name. */
    CHECK(rc == SDLOP_COND_TIMEDOUT, "cond wait returned %d, wanted SDLOP_COND_TIMEDOUT (%d)",
          rc, (int)SDLOP_COND_TIMEDOUT);
    CHECK(elapsed >= MIN_MS && elapsed < MAX_MS,
          "condvar timeout took %lld ms, wanted ~%d", (long long)elapsed, WAIT_MS);

    SDLOP_COND_DESTROY(&cond);
    SDLOP_MUTEX_DESTROY(&mutex);
}

/* --- semaphore counting ----------------------------------------------- */

static void test_semaphore_counting(void)
{
    SDLOP_SEM_T sem;

    CHECK(SDLOP_SEM_INIT(&sem, 2), "sem init to 2");
    CHECK(SDLOP_SEM_TRYWAIT(&sem), "first trywait");
    CHECK(SDLOP_SEM_TRYWAIT(&sem), "second trywait");
    CHECK(!SDLOP_SEM_TRYWAIT(&sem), "a third trywait on a semaphore of 2 must fail");
    SDLOP_SEM_POST(&sem);
    CHECK(SDLOP_SEM_TRYWAIT(&sem), "trywait after a post");
    SDLOP_SEM_DESTROY(&sem);
}

/* --- clock and sleep -------------------------------------------------- */

static void test_clock(void)
{
    Sint64 a, b;

    /* monotonic: must advance, must not jump, and must not be wall time */
    a = SDLOP_MonotonicNowNS();
    SDLOP_SLEEP_NS(20 * 1000000);
    b = SDLOP_MonotonicNowNS();
    CHECK(b > a, "the monotonic clock went backwards");
    CHECK(b - a >= 15 * 1000000LL, "slept %lld ms, wanted at least 15", (long long)((b - a) / 1000000));
    CHECK(b - a < 2000 * 1000000LL, "slept %lld ms, wanted well under 2 s", (long long)((b - a) / 1000000));

    /* a deadline in the past must return at once rather than sleep */
    {
        const Sint64 t0 = SDLOP_MonotonicNowNS();
        SDLOP_SLEEP_UNTIL_NS(t0 - 50 * 1000000);
        CHECK(SDLOP_MonotonicNowNS() - t0 < 100 * 1000000LL,
              "sleeping until a past deadline blocked instead of returning");
    }

    /* a short future deadline must be honoured, not skipped */
    {
        const Sint64 t0 = SDLOP_MonotonicNowNS();
        SDLOP_SLEEP_UNTIL_NS(t0 + 25 * 1000000);
        {
            const Sint64 dt = SDLOP_MonotonicNowNS() - t0;
            CHECK(dt >= 15 * 1000000LL && dt < 2000 * 1000000LL,
                  "sleep until +25 ms took %lld ms", (long long)(dt / 1000000));
        }
    }
}

/* --- thread identity -------------------------------------------------- */

static SDL_Thread *worker_thread;
static SDL_ThreadID worker_id;
static bool worker_ran;

static int SDLCALL worker(void *unused)
{
    (void)unused;
    worker_id = SDL_GetCurrentThreadID();
    worker_ran = true;
    return 0;
}

static void test_thread_identity(void)
{
    int result = 0;

    worker_thread = SDL_CreateThread(worker, "p1worker", NULL);
    CHECK(worker_thread != NULL, "SDL_CreateThread: %s", SDL_GetError());
    if (!worker_thread) {
        return;
    }
    SDL_WaitThread(worker_thread, &result);
    CHECK(worker_ran, "the worker thread never ran");
    CHECK(result == 0, "the worker returned %d", result);
    CHECK(worker_id != SDL_GetCurrentThreadID(),
          "a worker thread reported the main thread's ID");
}

int main(void)
{
    test_mutex();
    test_semaphore_counting();
    test_semaphore_timeout();
    test_condvar_timeout();
    test_clock();
    test_thread_identity();

    if (failures) {
        fprintf(stderr, "test_platform: %d failure(s)\n", failures);
        return 1;
    }
    printf("test_platform: PASS\n");
    return 0;
}
