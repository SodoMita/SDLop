/*
  SDLop test: threads on the web build (SDLOP_WEB_THREADS only).

  Runs against libsdlop_threads (workers on wasm shared memory). It is the
  subset of tests/test_threads.c that Phase 0 actually proved on wasm, plus
  the web-specific contract: worker -> main event delivery through the side
  queue, and the main-thread-only APIs (window creation, the DOM pump,
  nested SDL_CreateThread) failing with a named error when called from a
  worker. Assertions the worker cannot hand back as a status code are return
  codes, so a failure surfaces as a failed join, not a trapped worker.

  SDL_CreateWindow is only exercised when the web driver is active (a real
  browser): under node the dummy driver serves window creation for every
  thread, and there is nothing web-specific to reject.

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/

#include <SDL3/SDL.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <stdint.h>

static SDL_AtomicInt counter;
static SDL_AtomicInt detached_finished;
static SDL_Semaphore *worker_started;
static SDL_Mutex *shared_mutex;
static SDL_Condition *shared_cond;
static int cond_flag;

static int SDLCALL simple_thread(void *data)
{
    int *out = (int *)data;
    *out = 42;
    return 7;
}

static int SDLCALL counting_thread(void *data)
{
    int n = *(int *)data;
    for (int i = 0; i < n; i++) {
        SDL_AtomicIncRef(&counter);
    }
    return 0;
}

static int SDLCALL detached_thread(void *data)
{
    (void)data;
    SDL_Delay(10);
    SDL_AtomicIncRef(&detached_finished);
    return 123; /* discarded: nobody waits */
}

static SDL_TLSID tls_id;
static int destructor_calls;

static void SDLCALL tls_destructor(void *value)
{
    (void)value;
    destructor_calls++;
}

static int SDLCALL tls_thread(void *data)
{
    (void)data;
    /* TLS storage is per-thread: main's value must not be visible here */
    if (SDL_GetTLS(&tls_id) != NULL) {
        return 1;
    }
    if (!SDL_SetTLS(&tls_id, (void *)"thread-value", tls_destructor)) {
        return 2;
    }
    if (strcmp((const char *)SDL_GetTLS(&tls_id), "thread-value") != 0) {
        return 3;
    }
    return 0;
}

static int SDLCALL props_worker(void *data)
{
    SDL_PropertiesID shared = (SDL_PropertiesID)(uintptr_t)data;
    int id = (int)(uintptr_t)SDL_GetCurrentThreadID();
    for (int i = 0; i < 3000; i++) {
        char key[40], val[32];
        SDL_snprintf(key, sizeof key, "t%x-k%d", id, i & 31); /* per-thread key: race-free */
        SDL_snprintf(val, sizeof val, "v%d", i);
        if (!SDL_SetStringProperty(shared, key, val)) {
            return 1;
        }
        const char *got = SDL_GetStringProperty(shared, key, NULL);
        if (!got || SDL_strcmp(got, val) != 0) {
            return 2;
        }
        SDL_PropertiesID own = SDL_CreateProperties();
        if (!own) {
            return 3;
        }
        SDL_SetNumberProperty(own, "n", i);
        SDL_DestroyProperties(own);
    }
    return 0;
}

/* What a worker must be able to do (and what it must be refused). Reports
 * failures as return codes; the main thread asserts on the status. */
typedef struct WorkerProbe
{
    int web_driver;      /* main: the web driver is active (browser) */
    SDL_ThreadID main_id;
    SDL_ThreadID my_id;
    int event_pushed;
    int create_window_ok;    /* expected 1 in a browser (refused -> 0) */
    int window_error_ok;     /* error text names the worker restriction */
    int pump_error_ok;
    int nested_create_ok;    /* expected 0: refused with an error */
    int nested_error_ok;
} WorkerProbe;

static int SDLCALL probe_thread(void *data)
{
    WorkerProbe *probe = (WorkerProbe *)data;

    probe->my_id = SDL_GetCurrentThreadID();
    if (probe->my_id == 0 || probe->my_id == probe->main_id) {
        return 1;
    }

    /* events: a worker pushes into the side queue; main's next pump merges it */
    {
        SDL_Event ev;
        SDL_zero(ev);
        ev.type = SDL_EVENT_USER + 7;
        if (!SDL_PushEvent(&ev)) {
            return 2;
        }
        probe->event_pushed = 1;
    }

    /* nested SDL_CreateThread is out of scope: refused with a named error */
    SDL_Thread *nested = SDL_CreateThread(simple_thread, "nested", NULL);
    if (nested != NULL) {
        probe->nested_create_ok = 1;
        SDL_WaitThread(nested, NULL);
    } else if (SDL_GetError() && strstr(SDL_GetError(), "worker thread") != NULL) {
        probe->nested_error_ok = 1;
    }

    if (probe->web_driver) {
        /* the DOM pump belongs to the main instance */
        SDL_ClearError();
        SDL_PumpEvents();
        if (SDL_GetError() && strstr(SDL_GetError(), "worker thread") != NULL) {
            probe->pump_error_ok = 1;
        }

        /* window creation reaches the web driver's guard */
        SDL_ClearError();
        SDL_Window *window = SDL_CreateWindow("worker", 64, 64, 0);
        if (window) {
            probe->create_window_ok = 1;
            SDL_DestroyWindow(window);
        } else if (SDL_GetError() && strstr(SDL_GetError(), "worker thread") != NULL) {
            probe->window_error_ok = 1;
        }
    }
    return 0;
}

/* handshake + condvar across threads: the worker takes and drops the mutex,
 * posts the semaphore, then waits on the condition until main flips the flag.
 * Every wait here blocks for real (worker: Atomics.wait; main: Node
 * Atomics.wait or browser JSPI), which is the Phase 0 matrix. */
static int SDLCALL sync_thread(void *data)
{
    (void)data;
    /* this SDL3 spelling: SDL_LockMutex/Unlock/Signal/Broadcast/WaitCondition
     * are void; the bool forms are TryLock, TryWaitSemaphore,
     * WaitSemaphoreTimeout and WaitConditionTimeout */
    SDL_LockMutex(shared_mutex);
    SDL_UnlockMutex(shared_mutex);
    SDL_SignalSemaphore(worker_started);
    SDL_LockMutex(shared_mutex);
    while (!cond_flag) {
        if (!SDL_WaitConditionTimeout(shared_cond, shared_mutex, -1)) {
            SDL_UnlockMutex(shared_mutex);
            return 5;
        }
    }
    SDL_UnlockMutex(shared_mutex);
    return 0;
}

int main(void)
{
    /* --- atomics (same contract as test_threads.c) --- */
    SDL_AtomicInt a = { 0 };
    assert(SDL_GetAtomicInt(&a) == 0);
    assert(SDL_SetAtomicInt(&a, 5) == 0);       /* returns previous */
    assert(SDL_GetAtomicInt(&a) == 5);
    assert(SDL_AddAtomicInt(&a, 3) == 5);       /* returns previous */
    assert(SDL_GetAtomicInt(&a) == 8);
    assert(!SDL_CompareAndSwapAtomicInt(&a, 1, 9));  /* expected mismatch */
    assert(SDL_GetAtomicInt(&a) == 8);
    assert(SDL_CompareAndSwapAtomicInt(&a, 8, 9));
    assert(SDL_GetAtomicInt(&a) == 9);
    assert(SDL_AtomicIncRef(&a) == 9);
    assert(SDL_AtomicDecRef(&a) == false);      /* 10 -> 9, not reaching zero */
    SDL_SetAtomicInt(&a, 1);
    assert(SDL_AtomicDecRef(&a) == true);       /* reached zero */

    SDL_AtomicU32 u = { 0 };
    assert(SDL_SetAtomicU32(&u, 42) == 0);
    assert(SDL_GetAtomicU32(&u) == 42);
    assert(SDL_CompareAndSwapAtomicU32(&u, 42, 43));

    /* spinlocks */
    SDL_SpinLock lock = 0;
    assert(SDL_TryLockSpinlock(&lock));
    assert(!SDL_TryLockSpinlock(&lock));
    SDL_UnlockSpinlock(&lock);
    SDL_LockSpinlock(&lock);
    SDL_UnlockSpinlock(&lock);

    /* Init(0): no subsystems, but the event queue and the main-thread record
     * exist. The video subsystem is initialized further down, after the
     * driver name is known (the window-rejection probe is browser-only). */
    assert(SDL_Init(0));

    /* --- create + wait --- */
    int out = 0;
    SDL_Thread *t = SDL_CreateThread(simple_thread, "simple", &out);
    if (!t) {
        fprintf(stderr, "SDL_CreateThread failed: %s\n", SDL_GetError());
    }
    assert(t);
    assert(SDL_GetThreadState(t) == SDL_THREAD_ALIVE ||
           SDL_GetThreadState(t) == SDL_THREAD_COMPLETE);
    assert(SDL_GetThreadName(t) && strcmp(SDL_GetThreadName(t), "simple") == 0);
    int status = -1;
    SDL_WaitThread(t, &status);
    assert(status == 7);
    assert(out == 42);
    assert(SDL_GetThreadState(t) == SDL_THREAD_UNKNOWN);
    assert(SDL_GetThreadID(t) == 0);
    SDL_WaitThread(t, NULL); /* double-wait is a no-op */
    assert(SDL_GetThreadName(t) == NULL);

    /* NULL thread */
    SDL_WaitThread(NULL, &status);
    assert(status == -1);
    SDL_DetachThread(NULL);           /* no-op */
    assert(SDL_GetThreadState(NULL) == SDL_THREAD_UNKNOWN);
    assert(SDL_GetThreadID(NULL) == SDL_GetCurrentThreadID());

    /* unnamed thread */
    t = SDL_CreateThread(simple_thread, NULL, &out);
    assert(t);
    assert(SDL_GetThreadName(t) == NULL);
    SDL_WaitThread(t, &status);
    assert(status == 7);

    /* --- CreateThreadWithProperties --- */
    {
        SDL_PropertiesID props = SDL_CreateProperties();
        SDL_SetPointerProperty(props, SDL_PROP_THREAD_CREATE_ENTRY_FUNCTION_POINTER, (void *)simple_thread);
        SDL_SetStringProperty(props, SDL_PROP_THREAD_CREATE_NAME_STRING, "propped");
        SDL_SetPointerProperty(props, SDL_PROP_THREAD_CREATE_USERDATA_POINTER, &out);
        /* stack size: recorded, but the host allocates worker stacks itself
         * (web/sdlop_thread_worker.mjs), so the number is advisory here */
        SDL_SetNumberProperty(props, SDL_PROP_THREAD_CREATE_STACKSIZE_NUMBER, 64 * 1024);
        t = SDL_CreateThreadWithProperties(props);
        assert(t);
        SDL_WaitThread(t, &status);
        assert(status == 7);
        SDL_DestroyProperties(props);

        /* missing entry function -> error */
        props = SDL_CreateProperties();
        assert(SDL_CreateThreadWithProperties(props) == NULL);
        SDL_DestroyProperties(props);
    }

    /* --- detached threads clean themselves up --- */
    SDL_SetAtomicInt(&detached_finished, 0);
    for (int i = 0; i < 8; i++) {
        t = SDL_CreateThread(detached_thread, "detached", NULL);
        assert(t);
        SDL_DetachThread(t);
        assert(SDL_GetThreadState(t) == SDL_THREAD_UNKNOWN); /* invalid after detach */
    }
    {
        Uint64 deadline = SDL_GetTicks() + 5000;
        while (SDL_GetAtomicInt(&detached_finished) < 8 && SDL_GetTicks() < deadline) {
            SDL_Delay(1);
        }
        assert(SDL_GetAtomicInt(&detached_finished) == 8);
    }

    /* --- many threads hammering one atomic --- */
    SDL_SetAtomicInt(&counter, 0);
    {
        enum { N = 8, PER = 10000 };
        SDL_Thread *threads[N];
        int per = PER;
        for (int i = 0; i < N; i++) {
            threads[i] = SDL_CreateThread(counting_thread, "counter", &per);
            assert(threads[i]);
        }
        for (int i = 0; i < N; i++) {
            SDL_WaitThread(threads[i], NULL);
        }
        assert(SDL_GetAtomicInt(&counter) == N * PER);
    }

    /* --- TLS: per-instance storage, destructor at thread exit --- */
    destructor_calls = 0;
    assert(SDL_SetTLS(&tls_id, (void *)"main-value", tls_destructor));
    assert(strcmp((const char *)SDL_GetTLS(&tls_id), "main-value") == 0);
    t = SDL_CreateThread(tls_thread, "tls", NULL);
    assert(t);
    {
        int st = -1;
        SDL_WaitThread(t, &st);
        assert(st == 0);
    }
    assert(destructor_calls == 1); /* child's destructor fired */
    assert(strcmp((const char *)SDL_GetTLS(&tls_id), "main-value") == 0); /* ours intact */
    assert(SDL_GetTLS(NULL) == NULL);
    assert(!SDL_SetTLS(NULL, (void *)"x", NULL));
    SDL_CleanupTLS();
    assert(destructor_calls == 2);
    assert(SDL_GetTLS(&tls_id) == NULL);

    /* --- priorities: NORMAL must work everywhere --- */
    assert(SDL_SetCurrentThreadPriority(SDL_THREAD_PRIORITY_NORMAL));
    (void)SDL_SetCurrentThreadPriority(SDL_THREAD_PRIORITY_LOW);
    (void)SDL_SetCurrentThreadPriority(SDL_THREAD_PRIORITY_HIGH);
    (void)SDL_SetCurrentThreadPriority(SDL_THREAD_PRIORITY_TIME_CRITICAL);

    /* --- mutex + semaphore + condvar across threads (blocking waits) --- */
    shared_mutex = SDL_CreateMutex();
    shared_cond = SDL_CreateCondition();
    worker_started = SDL_CreateSemaphore(0);
    assert(shared_mutex && shared_cond && worker_started);
    assert(SDL_TryLockMutex(shared_mutex));
    SDL_UnlockMutex(shared_mutex);
    assert(!SDL_WaitSemaphoreTimeout(worker_started, 0));
    SDL_LockMutex(shared_mutex);
    assert(!SDL_WaitConditionTimeout(shared_cond, shared_mutex, 0));
    SDL_UnlockMutex(shared_mutex);
    cond_flag = 0;
    {
        t = SDL_CreateThread(sync_thread, "sync", NULL);
        assert(t);
        /* blocks until the worker has taken and dropped the mutex once: a
         * real cross-thread wait on the main instance (Node: Atomics.wait,
         * browser: JSPI) */
        assert(SDL_WaitSemaphoreTimeout(worker_started, 10000));
        SDL_LockMutex(shared_mutex);
        cond_flag = 1;
        SDL_BroadcastCondition(shared_cond);
        SDL_UnlockMutex(shared_mutex);
        int st = -1;
        SDL_WaitThread(t, &st);
        assert(st == 0);
        /* the semaphore is drained by the wait above */
        assert(!SDL_TryWaitSemaphore(worker_started));
    }
    SDL_DestroySemaphore(worker_started);
    SDL_DestroyCondition(shared_cond);
    SDL_DestroyMutex(shared_mutex);

    /* --- the web driver (browser only): window/pump rejection + events --- */
    /* Video may fail to start in a bare environment; the probe below reads
     * the driver name and only exercises the web guards when the web driver
     * is actually the one running (a real browser). Under node it is dummy. */
    (void)SDL_Init(SDL_INIT_VIDEO);
    {
        const char *driver = SDL_GetCurrentVideoDriver();
        WorkerProbe probe;
        SDL_zero(probe);
        probe.web_driver = (driver && strcmp(driver, "web") == 0) ? 1 : 0;
        probe.main_id = SDL_GetCurrentThreadID();
        t = SDL_CreateThread(probe_thread, "probe", &probe);
        assert(t);
        int st = -1;
        SDL_WaitThread(t, &st);
        assert(st == 0);

        assert(probe.event_pushed == 1);
        assert(probe.my_id != 0 && probe.my_id != probe.main_id);

        /* nested create: refused with the named error on every driver */
        assert(probe.nested_create_ok == 0);
        assert(probe.nested_error_ok == 1);

        if (probe.web_driver) {
            assert(probe.pump_error_ok == 1);
            assert(probe.create_window_ok == 0);
            assert(probe.window_error_ok == 1);
        }

        /* the worker's event arrives on main's next pump/poll */
        {
            SDL_Event ev;
            bool got = false;
            while (SDL_PollEvent(&ev)) {
                if (ev.type == SDL_EVENT_USER + 7) {
                    got = true;
                }
            }
            assert(got);
        }
    }

    /* --- properties are thread-safe (global table + per-set rwlock) --- */
    {
        SDL_PropertiesID shared = SDL_CreateProperties();
        assert(shared);
        SDL_Thread *pt[4];
        for (int i = 0; i < 4; i++) {
            pt[i] = SDL_CreateThread(props_worker, NULL, (void *)(uintptr_t)shared);
            assert(pt[i]);
        }
        for (int i = 0; i < 4; i++) {
            int st = -1;
            SDL_WaitThread(pt[i], &st);
            assert(st == 0);
        }
        assert(SDL_LockProperties(shared));
        SDL_UnlockProperties(shared);
        SDL_DestroyProperties(shared);
    }

    SDL_Quit();
    printf("test_threads_web: PASS\n");
    return 0;
}
