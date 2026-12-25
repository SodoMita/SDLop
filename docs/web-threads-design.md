# Phase 1: design — opt-in WebAssembly threads for SDLop's web backend

Companion to [web-threads-feasibility.md](web-threads-feasibility.md) (Phase 0).
Everything marked *verified* there was measured in this sandbox; everything
below that is a design decision says so. Unverified items are labelled.

## 1. Build option and artifacts

| item | decision |
|---|---|
| CMake option | `SDLOP_WEB_THREADS`, **default `OFF`**, only honoured inside the `SDLOP_WEB_BUILD` branch of `CMakeLists.txt` (ignored elsewhere) |
| default artifacts | untouched: `libsdlop.a`, `test_web.wasm`, … keep being built from the threadless sources exactly as today |
| threaded library | new target `sdlop_threads` -> **`libsdlop_threads.a`** (same source list, compiled with `SDLOP_WEB=1 SDLop_VIDEO_WEB=1 SDLOP_WEB_THREADS=1` plus `-matomics -mbulk-memory`) |
| threaded test module | **`test_threads_web.wasm`** (plus any threaded-only probes), linked with the threaded link flags below; name never collides with a default artifact |
| how the default is protected | different target names *and* different file names; the default targets' sources, defines and link flags are not edited |

Configure/build (verified working in this sandbox):

```sh
cmake -S . -B build-web-threads -G Ninja \
      -DCMAKE_TOOLCHAIN_FILE=cmake/wasm32-wasi.cmake \
      -DCMAKE_BUILD_TYPE=Release -DSDLOP_WEB_THREADS=ON
cmake --build build-web-threads -j2
ctest --test-dir build-web-threads -E _browser          # node
CHROME_PATH=... LD_LIBRARY_PATH=... \
ctest --test-dir build-web-threads -R _browser          # browser
```

The option can also be turned on in an existing build directory; both libraries
then coexist there.

### Flags that actually worked (from Phase 0 §2.3)

compile: `--target=wasm32-wasi -O1 -pthread -matomics -mbulk-memory`

link: `-mexec-model=reactor -Wl,-z,stack-size=1048576`
`-Wl,--shared-memory -Wl,--import-memory -Wl,--export-memory`
`-Wl,--max-memory=268435456` (256 MiB cap; **required**, else `max == min`)
`-Wl,--export=__stack_pointer -Wl,--export=__tls_base -Wl,--export=__tls_size`

`-pthread` is accepted but has no thread-creating effect (Phase 0 §2.2); it is
kept only for parity with the flags LLVM documents for shared memory.

## 2. How the loader chooses the artifact

The runtime (`web/sdlop.mjs`) **auto-detects**: after `WebAssembly.compile`,
`WebAssembly.Module.imports()` is scanned for an import named
`sdlop_web.thread_spawn` in module `sdlop_web`.

* present → threaded flow (isolation check, shared memory import, worker
  bootstrap);
* absent → today's flow, byte-for-byte unchanged.

A `loadSDLop({ threads: true })` option additionally *requires* the threaded
module (and vice versa: `threads: false` with a threaded module is an error),
so a mis-built test cannot silently run the wrong path. This is a design
decision; the auto-detect behaviour itself is what the tests exercise.

## 3. Scope: browser **and** Node, both proven

Phase 0 proved the mechanism on both (§4 of the feasibility report), so the
threaded build targets both:

* browser: `Worker` + `postMessage` bootstrap; **requires a cross-origin
  isolated page** (verified need, §7);
* Node: `worker_threads` + `workerData`; **no isolation requirements**
  (verified, §7).

Out of scope (decisions, not limitations): OffscreenCanvas / worker rendering,
nested `SDL_CreateThread` from inside a worker (rejected with an SDL error),
and non-Chromium browsers (unverified — see §10). WebGPU compute/device work is
supported in a worker-local bridge; presenting to a canvas remains main-thread-only.

## 4. Spawn / join model

### Imports added to module `sdlop_web` (threaded build only)

| import | signature | where it may run | implementation |
|---|---|---|---|
| `sdlop_host_thread_spawn` | `(i32 start_arg) -> i32` | main thread only (C guards it) | creates the worker, returns the host-assigned thread id (>0) or a negative errno-style code |
| `sdlop_host_futex_wait` | `(i32 addr, i32 expected, f64 timeout_ns) -> i32` | any thread; JSPI-dependent on the browser main thread | `0` woken, `1` timeout, `-1` would-block (no suspendable stack) |
| `sdlop_host_futex_wake` | `(i32 addr, i32 n) -> i32` | any thread | `Atomics.notify` on the shared `Int32Array` |

Return codes are a design decision; the *behaviours* they map to (Atomics.wait
works in Node/worker, throws on the browser main thread, JSPI import works on
the browser main thread) are all verified in Phase 0 §5.

`memory.atomic.notify` could have been an inline instruction; going through JS
keeps the policy in one place and costs nothing measurable — **no performance
claim is made either way**.

### Spawn

1. `SDL_CreateThread*` (main thread only) allocates the `SDL_Thread` record and
   the argument block on the shared heap (interposed allocator, §6), registers
   it, and calls `sdlop_host_thread_spawn((i32)(intptr_t)thread)`.
2. The host **assigns the thread id synchronously** (design decision — this is
   why `SDL_CreateThread` needs no blocking handshake on the main thread and
   works without JSPI). It creates the worker and returns the id; the creator
   stores it in `thread->threadid` before returning, exactly matching the
   existing "threadid valid from here on" contract in `SDL_CreateThreadWithPropertiesRuntime`.
3. The worker script (new file `web/sdlop_thread_worker.mjs`):
   * receives `{ bytes, memory, tid, startArg, stackTop, tlsBase, tlsImage }`;
   * instantiates the module against the **shared** memory with a **restricted**
     import object (§8);
   * sets `__stack_pointer = stackTop`, `__tls_base = tlsBase`, copies the TLS
     image (verified protocol, Phase 0 §4);
   * calls the new export `sdlop_web_thread_start(tid, startArg)`.
4. C side `sdlop_web_thread_start`: stores `tid` into `_Thread_local` state
   (marking the thread as non-main), then runs the existing `run_thread()`
   body (name, user function, status, TLS cleanup, ALIVE→COMPLETE / detach
   self-free — all already written against atomics in `SDL_thread.c`).
5. The worker script terminates the worker when the entry returns.

Stack and TLS regions come from a host-side bump allocator over the shared
memory above the heap (design decision; the addresses are above the C heap and
below `--max-memory`). The TLS image is snapshotted immediately after main's
instantiation and before `_initialize`/`sdlop_web_entry` run, so it still holds
the linked-in initial values (verified pattern, Phase 0 §4).

### Join / detach

The existing `SDL_Thread.state` atomic (`ALIVE / COMPLETE / DETACHED`) becomes
the futex word:

* `SDL_WaitThread`: wait until `state == COMPLETE` via
  `sdlop_host_futex_wait(&state, observed, -1)`, then read `status`,
  unregister, free — the same steps as today;
* `SDL_DetachThread`: unchanged CAS protocol; the child frees itself when it
  observes `DETACHED` (already written that way);
* double-wait/double-detach keep their current no-op semantics because the
  registry check happens first (file-verified behaviour, unchanged).

*Not yet verified at Phase 0 exit:* the complete SDL-level join under load —
Phase 2 tests cover it.

## 5. Main-thread wait behaviour (the exact error matrix)

On the **browser main thread**, `sdlop_host_futex_wait` behaves like this
(design; the JSPI and Atomics.wait facts are verified in Phase 0 §5):

| situation | behaviour |
|---|---|
| JSPI available and the wasm stack is inside a promising call | suspend via `Atomics.waitAsync` + promise; timers keep running (verified pattern) |
| JSPI unavailable, **or** the stack is a plain/DOM-handler stack (`sdlop_host_can_suspend() == 0`) | return `-1` ("would block") — no spin, no deadlock |
| Node main thread | synchronous `Atomics.wait` (verified) |

`-1` propagates through the SDL API as follows (design decision; chosen so
nothing ever reports success it did not achieve):

| API | no-suspendable-wait result |
|---|---|
| `SDL_LockMutex` | returns `false`, `SDL_SetError("...would block...")` |
| `SDL_WaitSemaphoreTimeout` / `SDL_TryWaitSemaphore` | returns `false` + error (`TryWait` is unaffected: it never blocks) |
| `SDL_WaitConditionTimeout` | returns `false` + error |
| `SDL_WaitEvent` / `SDL_WaitEventTimeout` | returns `false` + error (they already return `bool`) |
| `SDL_WaitThread` (void!) | sets `*status = -1`, calls `SDL_SetError`, and **leaves the thread registered** so a later `SDL_WaitThread` can still join it — it does not pretend the join happened |
| `SDL_Delay` / `SDLOP_SLEEP_*` | **unchanged** from today: spin when `sdlop_host_can_suspend()` is false (existing, README-documented behaviour; bounded by the requested duration) |

Worker threads and the Node main thread never hit the failure row: their waits
are real (verified).

`SDL_SetCurrentThreadPriority` keeps returning `true` on the web (the browser
schedules workers; there is nothing to ask) — same wording as the existing
threadless branch.

## 6. Per-worker state, allocator, TLS

| state | where it lives | why |
|---|---|---|
| C globals, heap, SDL event queue, atomics | shared linear memory | one `WebAssembly.Memory`, imported by every instance |
| stack | per-instance `__stack_pointer`, host-allocated region | verified: defaults would collide (Phase 0 §2.4) |
| TLS (`_Thread_local`), incl. thread id, SDL TLS table, `errno`-style slots | per-instance `__tls_base`, host-allocated region + restored image | verified |
| wasm globals generally | per-instance automatically | spec-level, observed in Phase 0 (loser `__tls_base` stayed 0) |
| JS-side: WASI args/env, restricted import object, instance handle | per worker | trivial; no DOM objects exist there |

`malloc/free/calloc/realloc` are interposed by a locked allocator in the
threaded build (design decision forced by Phase 0 §2.6: zig's `BrkAllocator`
is explicitly single-threaded and crashed under concurrent stress).
Interposition links cleanly (verified).

The `errno` question: wasi-libc's `__errno_location` is a plain global in this
toolchain (file: `libc-bottom-half/sources/errno.c` returns a static) — shared
across workers and therefore racy. SDLop's own error API goes through
`SDL_SetError`, which uses SDL's TLS (per-thread once the TLS protocol is in
place). *Design decision:* do not patch wasi-libc's errno; document that
direct `errno` reads inside libc calls are not thread-safe on this build.

## 7. Events and wakeup

* `SDL_PushEvent` from a worker goes through the existing `side_push()` +
  `side_lock` (file-verified, Phase 0 §9). The threaded build gives
  `SDLOP_STATIC_MUTEX` real lock semantics, so the side queue becomes actually
  thread-safe (it is a no-op today because there is one thread).
* Wakeup: the main loop already runs on `requestAnimationFrame` and merges the
  side queue every pump (file-verified in README + `SDL_events.c`); a worker
  never touches the DOM and does not need to schedule a frame. Worst-case
  latency is one animation frame — *not measured*, no claim.
* Filters/watchers still run on the pushing thread (existing design), so a
  worker's push runs watchers on the worker — same as desktop SDL3.

## 8. Main-thread-only host imports, and worker rejection

Worker import object (design, based on verified worker environment §8 of the
feasibility report — `document`/`window` are undefined there):

* **real**: WASI subset (`fd_write`, `clock_time_get`, `random_get`, …),
  `sdlop_host_futex_*`, `sdlop_host_sleep_*`, `sdlop_host_can_suspend`
  (returns 1 in a worker: a blocking `Atomics.wait` sleep is legal there),
  `sdlop_host_thread_spawn` (never reached — C rejects spawn-on-worker first),
  and `wgpu` imports backed by a worker-local `SDLopWebGPU` bridge when the
  worker exposes `navigator.gpu`. WebGPU compute/device work and async callbacks
  run on that worker; canvas surfaces are not available there; finite outstanding
  WebGPU callbacks are drained before the worker runtime exits; device-lost
  futures are excluded from that drain;
* **safe stubs that never throw** (an exception from an import aborts the
  module): `sdlop_host_available -> 0`, `sdlop_host_canvas_* -> 0`,
  `sdlop_host_win_* -> error codes / no-ops`, `sdlop_host_gl_* -> 0 / no-ops`,
  `sdlop_host_present_* -> no-op`, `sdlop_host_set_title/open_url/eval ->
  no-op / 0`, `sdlop_host_sensor_* -> 0`, `sdlop_host_battery_* -> -1 / 0`,
  `sdlop_host_request_frame/exit -> no-op`.

C-side guards (so the error names the SDL API, not a silent stub):

| call from a worker | result |
|---|---|
| `SDL_CreateWindow` / `SDL_CreateWindowWithProperties` (web driver) | `NULL` + `SDL_SetError("SDL_CreateWindow cannot be called from a worker thread")` |
| `SDL_GL_CreateContext` and friends that reach `sdlop_host_gl_*` | failure + same style of error |
| `SDL_PumpEvents` / `SDL_PollEvent` (anything that would drive the DOM pump) | no DOM call; `SDL_SetError` set, pump is a no-op from a worker (events pushed by the worker are still merged by the main thread's next pump) |
| `SDL_CreateThread` from a worker | `NULL` + error (scope decision §3) |

Exact wording is fixed by the tests that assert on `SDL_GetError()`.

## 9. Artifact detection of "uses the mechanism it claims"

`tests/web/check_threaded_module.mjs` (new):

1. the threaded module **imports** `env.memory` with the shared flag set;
2. it imports `sdlop_web.thread_spawn`;
3. its `target_features` custom section contains `atomics`;
4. the **default** module does none of (1)-(3) (shared flag / spawn import).

This is the test that stops a "threaded" artifact from silently being a
threadless one.

## 10. Test plan (what Phase 2 must actually run)

| test | environment | proves |
|---|---|---|
| `test_threads_web.wasm` via `tests/web/run_node_test.mjs` (run from the build directory — it resolves `web/sdlop.mjs` from the cwd) | Node | create/join with exit code, detach + self-free, thread ids, TLS get/set + destructors, mutex/semaphore/condition/once/rwlock, atomics hammer, `SDL_PushEvent` from a worker received by main's pump, `SDL_CreateWindow` from a worker fails with an error, `SDL_PumpEvents` from a worker fails with the named error, `SDL_WaitThread` from main |
| same module via `run_browser_test.mjs . --module test_threads_web.wasm --threads` (COOP+COEP) | Chromium | the same C assertions in a real page, plus main-thread joins through JSPI, worker WebGL context rejection, and actual worker WebGPU adapter/device/compute dispatch with mapped readback |
| `--no-isolation --expect-error "cross-origin isolated"` against a page **without** isolation headers | Chromium | readable refusal of the threaded artifact |
| `check_threaded_module.mjs` | node, no browser | mechanism check §9 (item 3 dropped — see §12) |
| existing `test_web_no_pthread` | node | default build still has zero pthread references (re-run, must pass) |
| new `test_web_no_threads.wasm` (default **and** threaded build) | node | default `SDL_CreateThread` still fails with the documented error |
| full default suite | node + Chromium | default build unchanged |

Browser JSPI caveat (design): the browser tests run on Chromium 158 where JSPI
is present (verified). On a browser without JSPI the joins exercised from the
main thread would take the error path — the tests are not claimed to run there
(*unverified* environments: Firefox, Safari, older Chromium).

## 11. Documentation plan

* this file + `docs/web-threads-feasibility.md`;
* README: a short "threads (opt-in)" paragraph under the Web section — option,
  artifacts, header requirement, main-thread wait limits, worker-rejected APIs;
* anything not measured stays marked unverified (§10, §6 errno note).

## 12. Phase 2 implementation notes (what actually shipped)

Deviations from this design, each with the measurement or run that forced it:

* **§9 item 3 dropped.** Release links with `--strip-debug`, and the linked
  `test_threads_web.wasm` contains **zero** custom sections (parsed: sections
  1,2,3,4,6,7,8,9,12,10,11 only) — there is no `target_features` to read.
  The checks that remain are the import-based ones (shared `env.memory`,
  `sdlop_web.thread_spawn` present in the threaded module, absent in the
  default one); the linker itself rejects shared memory without atomics
  ("shared memory requires atomics and bulk_memory CPU features"), which is
  the enforcement item 3 existed for.
* **§10 runner reuse.** No new `run_node_threads_test.mjs`: the existing
  `run_node_test.mjs` runs the threaded module unchanged (it resolves
  `web/sdlop.mjs` from the working directory, so it must be started in the
  build directory — the CTest rule does). The browser runner gained
  `--threads` (serves COOP+COEP), `--no-isolation`, and `--expect-error
  <substring>`; success of a normal run requires the log to contain "PASS"
  (the runner's `exitedCleanly` rule), which is why the test prints
  `test_threads_web: PASS`.
* **§6 allocator, exactly as measured.** wasi-libc's malloc is the
  growth-frontier sbrk (pre-growing the shared memory to its maximum — which
  the TLS/stack typed arrays require — makes it return NULL forever:
  `malloc64=0 calloc32=0`). The interposed allocator is
  `src/internal/sdlop_web_alloc.c`, built as an OBJECT library and linked
  into threaded executables — as an archive member it LOSES the `malloc`
  symbol to libc (measured: `sdlop_web_set_heap` export missing).
  `sdlop_web_set_heap(__heap_base, max - 68 MiB)` runs in `load()` before
  `_initialize`; the 68 MiB matches the stack/TLS bands in `spawnThread`
  (stacks `[max-64MiB, max)`, TLS `[max-68MiB, max-64MiB)`, 64 x 64 KiB).
  The loader therefore requires `max-memory >= 128 MiB`.
* **Worker payload race (measured).** A message dispatched while the
  worker's top-level `import()` is still pending finds no handler and is
  dropped — the main thread then hangs in `SDL_WaitThread` forever.
  `web/sdlop_thread_worker.mjs` registers its `message` listener
  synchronously at script top and queues until the async part is ready; the
  node path reads `workerData` (no race there).
* **Join completion on worker failure (the no-deadlock invariant).** Node's
  main thread waits in a **synchronous** `Atomics.wait` (no JSPI in Node 22),
  so it cannot run a message handler while a failed worker's message sits in
  the queue. The worker therefore completes the join itself: `load()` puts
  `sdlop_web_thread_join_state_offset()` and
  `sdlop_web_thread_join_complete_value()` into the payload, and every worker
  error path does the `Atomics.store` + `Atomics.notify` that `run_thread`'s
  completion would have done. The parent additionally calls the
  `sdlop_web_thread_spawn_failed` export from its error handlers (harmless
  double-completion: the store is guarded by the same state values, and the
  export CASes). Forced-failure runs: node completes with the test's own
  assertion failures (no timeout), Chromium completes in ~2.5 s.
* **`SDL_PumpEvents` guard placement.** The driver-level guard in
  `web_PumpEvents` is unreachable: `SDL_PumpEvents` in `src/SDL_events.c`
  returns early off the main thread before the driver runs. The named error
  ("SDL_PumpEvents cannot be called from a worker thread") is set there,
  under `#if defined(SDLOP_WEB_THREADS)`; desktop builds are untouched.
* **Shared-memory `TextDecoder`.** Chrome refuses
  `TextDecoder.decode(view)` for a view backed by a SharedArrayBuffer
  ("The provided ArrayBufferView value must not be shared"). All decode sites
  now go through `Memory.decode()`, which copies first (threadless builds
  never take the branch); the worker's `fd_write` copies likewise.
* **Memory pre-grow.** `load()` grows the shared memory to its maximum once
  (typed arrays cannot be built past the buffer's current length — the first
  spawn hit `RangeError` at `tlsBase`). Growing does not change the import's
  min/max, so the import check still sees the link-time values.
