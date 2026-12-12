# Phase 0: WebAssembly threads feasibility for SDLop's web backend

Status: **complete**. Verdict: **GO** for an opt-in threaded build, subject to the
constraints recorded in [docs/web-threads-design.md](web-threads-design.md).

Every claim below is one of: (a) verified by reading the named file, (b) verified
by a command whose output is included, or (c) explicitly marked *unverified*.
Nothing in this report is copied from a specification or from the task
description without a check.

## 0. Environment actually used

The sandbox had **no** CMake, Ninja, Clang, Zig, wasi-sdk, or Chromium on PATH
(`which cmake ninja clang zig chromium google-chrome` printed nothing; only
`node v22.22.3`, `npm 10.9.8`, `python3 3.11`, `make`, `gcc` were present).

Installed from allowed hosts for this investigation:

```
python3 -m venv /home/user/zigenv
/home/user/zigenv/bin/pip install ziglang cmake ninja     # zig 0.17.1, cmake 4.5.1, ninja 1.13.2
python3 -m venv /home/user/zig14
/home/user/zig14/bin/pip install ziglang==0.14.1          # older zig, checked for a threads target
cd tests/web && npm install --no-save puppeteer-core @sparticuz/chromium   # 26.1.0 / 158.0.1
# @sparticuz/chromium ships the browser inside the npm tarball; its al2023
# shared-library bundle must be extracted by hand off AWS Lambda:
node -e "import('@sparticuz/chromium').then(m => m.inflate('node_modules/@sparticuz/chromium/bin/al2023.tar.br'))"
# -> /tmp/al2023/lib (libnspr4, libnss3, ...); browser runs with
#    LD_LIBRARY_PATH=/tmp/al2023/lib CHROME_PATH=/tmp/chromium
```

Wasi-sdk releases redirect to `objects.githubusercontent.com`, which this
sandbox cannot reach (`curl -L ... wasi-sdk-25...tar.gz` -> `rc=35`, SSL connect
error), so wasi-sdk was **not** an available toolchain. No system Clang with a
wasi sysroot exists either.

## 1. Current state of the tree (checked, not assumed)

| claim | verdict | evidence |
|---|---|---|
| web build is a wasm32-wasi reactor | confirmed | `cmake/wasm32-wasi.cmake` comment + `CMakeLists.txt` `SDLOP_WEB_LINK_OPTIONS` contains `-mexec-model=reactor`; `node inspect build-web/test_web.wasm` -> exports `_initialize`, `sdlop_web_entry`, **no** `_start` |
| single-threaded today | confirmed | `web/sdlop.mjs` contains no `Worker`, `SharedArrayBuffer`, `Atomics`, or `crossOriginIsolated` reference (grep: no matches); `src/internal/sdlop_platform.h` SDLOP_WEB branch defines mutex/cond/rwlock as no-ops |
| no `pthread_*` references | confirmed | `ctest -R test_web_no_pthread` -> `Passed`; script reads compiler objects, not the final link |
| `test_web_no_pthread` enforces it | confirmed | `tests/web/check_no_pthread.mjs` + `CMakeLists.txt` `add_test(NAME test_web_no_pthread ...)` |
| `SDL_CreateThread` fails on web | confirmed **at runtime** | probe linked against `build-web/libsdlop.a`, run under `tests/web/run_node_test.mjs`: `SDL_CreateThread FAILED as expected: SDL threads are not supported on the web` (source: `src/SDL_thread.c` SDLOP_WEB branch sets exactly that error and returns NULL) |
| SDLOP_WEB branches are no-op/unsupported | confirmed by reading | `src/internal/sdlop_platform.h` (mutex/cond = no-ops, semaphore wait reports an error, cond wait returns `ETIMEDOUT`); `src/SDL_thread.c` (create fails, join/detach skip the handle, TLS = one static slot, `SDL_GetCurrentThreadID` = 1) |
| `web/sdlop.mjs` owns canvas/DOM/GL/WASI on the main JS thread | confirmed by reading | `web/sdlop.mjs` builds the whole `sdlop_web` import object (canvas/DOM/GL/sensors, lines ~1112-1541) and instantiates once at line 3621; no worker code anywhere in the file |

No correction to the task's "current state" list was needed.

Baseline: the default build configures, builds and passes **all** its tests with
the toolchain above:

```
cmake -S . -B build-web -G Ninja -DCMAKE_TOOLCHAIN_FILE=cmake/wasm32-wasi.cmake -DCMAKE_BUILD_TYPE=Release
cmake --build build-web -j2                    # [99/99] built
ctest --test-dir build-web -E _browser         # 100% tests passed, 19 of 19
CHROME_PATH=/tmp/chromium LD_LIBRARY_PATH=/tmp/al2023/lib \
  ctest --test-dir build-web -R _browser -j3   # 100% tests passed, 19 of 19
```

## 2. Toolchain: what can build shared-memory/atomics/threaded wasm

### 2.1 Available compilers

* **zig 0.17.1** (pip `ziglang`): `zig cc --target=wasm32-wasi` identifies as
  `Clang 22.1.8`; builds and links the whole default SDLop web build.
* **zig 0.14.1** (pip): compiles `wasm32-wasi` too, but its wasi-libc has **no**
  pthread stubs at all (`undefined symbol: pthread_create` at link).
* wasi-sdk: unreachable (see §0). No other Clang/wasi sysroot on the machine.

### 2.2 Does it have a threads target / usable pthreads? **No.**

```
zig 0.17.1: zig cc --target=wasm32-wasip1-threads   -> error: UnknownOperatingSystem
zig 0.17.1: zig cc --target=wasm32-wasi-threads     -> error: UnknownApplicationBinaryInterface
zig 0.14.1: zig cc --target=wasm32-wasip1-threads   -> error: UnknownOperatingSystem
```

`wasm32-wasi` **links** a `pthread_create` program, but running it under Node's
WASI prints `create failed`: zig bundles wasi-libc's `thread-stub/pthread_create.c`,
whose body is `return EAGAIN;` (read from
`ziglang/lib/libc/wasi/thread-stub/pthread_create.c`). The header
`wasi/api.h` declares `__wasi_thread_spawn` and `__wasilibc_real.c` defines an
import named `thread-spawn`, but nothing in a zig link ever references them, and
the module built from a `pthread_create` program imports **no** thread-spawn
function (verified with `WebAssembly.Module.imports`).

**Conclusion: no installed toolchain can produce wasi-libc pthread threads.** A
threaded SDLop build must implement spawn/join/sync itself, on top of wasm shared
memory + atomics + host imports. That is the design chosen in Phase 1.

### 2.3 Flags that actually work (verified by linking)

Compile:

```
zig cc --target=wasm32-wasi -O1 -pthread -matomics -mbulk-memory <src.c> -o out.wasm
```

* `-matomics -mbulk-memory` are **required** whenever `-Wl,--shared-memory` is
  used: without them the linker errors `shared memory requires atomics and
  bulk_memory CPU features`.
* `-pthread` is accepted (no error) but, with the stub libc, only affects codegen
  knobs; it does **not** enable thread creation (§2.2).

Link:

```
-Wl,--shared-memory -Wl,--import-memory -Wl,--export-memory
-Wl,--max-memory=<bytes>            # REQUIRED: without it a shared memory gets
                                    # max == min and can never grow
-Wl,--initial-memory=<bytes>        # sets the *minimum*; with no --max-memory it
                                    # also pins max to that value (observed:
                                    # initial=33554432 alone -> min=max=512 pages)
-Wl,-z,stack-size=1048576           # keeps the default stack out of the way
-Wl,--export=__stack_pointer -Wl,--export=__tls_base -Wl,--export=__tls_size
```

The three exported globals are the per-instance ABI the host must drive; see §4.
Host `WebAssembly.Memory` limits must satisfy the module (observed error when
host max > module max: `memory import has a larger maximum size ... than the
module's declared maximum`).

`__builtin_wasm_memory_atomic_wait32` and `__builtin_wasm_memory_atomic_notify`
compile to real `memory.atomic.wait32` / `memory.atomic.notify` instructions
(wasm-opt `-S` output shows both), so C code can block and wake without a host
import where the embedding allows it.

### 2.4 What the linked module does at instantiation (disassembly)

`wasm-opt -S` of a shared-memory module shows a start function
`__wasm_init_memory`:

* an `i32.atomic.rmw.cmpxchg` **guard in shared memory** decides the winner:
  only the first instantiation runs `memory.init` for the `.data` and `.tdata`
  segments (so a later instance does **not** clobber already-initialized shared
  state — verified at runtime: instance 1 writes `0xBEEF` into a static, instance
  2 against the same memory still reads `0xBEEF`, while a fresh memory reads the
  linked-in `0x1234`);
* an instantiation that races an in-progress init blocks in
  `memory.atomic.wait32` until the winner stores "done". A **main** thread that
  became the loser would trap (browser, §5.2) — so the loader must instantiate
  the main instance first (it always does: workers are only spawned later);
* `__tls_base` (a mutable wasm global, **per instance**) is set **only in the
  winner instance**. Every later instance keeps `__tls_base = 0` and
  `__stack_pointer` at the same default constant — i.e. two instances would run
  C on the **same stack addresses** and with a broken TLS base unless the host
  sets both globals per instance before running code in it.

### 2.5 TLS

`_Thread_local` compiles (local-exec model: `global.get $__tls_base` + offset).
It is **not** usable out of the box for secondary instances (§2.4), but the
host-set `__tls_base` protocol works: each instance gets its own TLS region in
shared memory, restored from a snapshot of the initial TLS image taken right
after main's instantiation. `__tls_size` (exported global) gives the size.

### 2.6 The allocator is not thread-safe; interposition works

`wasm-opt -S` shows `malloc` -> `heap.BrkAllocator.alloc`. zig's
`lib/std/heap/BrkAllocator.zig` states `comptime { if (!builtin.single_threaded)
@compileError("unsupported"); }` and keeps its free lists in plain globals with
no lock. A 4-thread concurrent malloc/free stress test against one shared memory
crashed nondeterministically once with `RuntimeError: memory access out of
bounds` and passed on a rerun — consistent with an unsynchronised allocator.

Defining `malloc/free/calloc/realloc` in SDLop C code links cleanly with
`zig cc` (no duplicate-symbol error) and **replaces** zig's implementation
(verified: the wat contains the interposed bodies, no `BrkAllocator` symbols).
A threaded build must therefore ship its own locked allocator.

## 3. Smallest successful shared-memory/atomics module

`.phase0/mini.c` (a `_Atomic int` counter, a non-zero initialised static, four
exports) linked with §2.3 flags:

```
zig cc --target=wasm32-wasi -O1 -matomics -mbulk-memory mini.c -o mini.wasm \
  -Wl,--shared-memory -Wl,--import-memory -Wl,--export-memory \
  -Wl,-z,stack-size=1048576 -Wl,--initial-memory=17825792 -Wl,--max-memory=67108864
```

imports: `env.memory` (+ plain WASI); exports: `memory`, `worker_entry`,
`get_counter`, `get_data_init`, `set_data_init`.

## 4. Can a C function run on a worker and sync with the main thread? **Yes (Node and browser)**

Probe `.phase0/threads_probe.c`: `_Thread_local int tls_slot`, shared counter,
`run(tid, depth)` doing 1500 frames of recursion plus a TLS read-back check.
Host protocol (both environments):

1. main instantiates first (wins the init guard), snapshots
   `[__tls_base, __tls_base+__tls_size)`;
2. each worker instantiates the same bytes against the **same** shared
   `WebAssembly.Memory`, then sets **its own** `__stack_pointer` to a
   host-allocated stack region and `__tls_base` to a host-allocated TLS region
   (restoring the snapshot);
3. worker calls the exported `run(tid, depth)`; join is an atomic slot.

Node (`worker_threads`, no isolation headers of any kind):

```json
{"mainStack":1048576,"mainTlsBase":1048576,"tlsSize":8,
 "workers":[{"tid":1,"before":{"stack":1048576,"tlsBase":0},"r1":42,...},
            {"tid":2,...,"r1":42,...},{"tid":3,...,"r1":42,...}],
 "mainRun":42,"counter":4,"finalMainStack":1048576}
```

All four instances ran concurrently: every `run()` returned 42 (TLS isolation
held — a shared TLS slot would have tripped the `-1` check), the atomic counter
is 4, and main's stack pointer is back to its default.

Browser (headless Chromium 158, page served with COOP/COEP, worker from a
same-origin `new Worker('/tp_worker.js')`): same protocol, two workers:

```json
{"crossOriginIsolated":true,"mainRun":42,
 "workers":[{"tid":1,"before":{"stack":1048576,"tlsBase":0},"r1":42,"counter":2},
            {"tid":2,...,"r1":42,"counter":3}],
 "counter":3,"finalMainStack":1048576}
```

So: **the spawn model is "host creates a worker, worker instantiates the module
against one shared memory, host sets the per-instance stack/TLS globals, worker
calls an exported entry"** — no libc involvement.

## 5. Main-thread blocking matrix (measured)

C-level probe `.phase0/waitbuiltin.c` (`__builtin_wasm_memory_atomic_wait32`
with a 50 ms timeout), plus JS-level `Atomics.wait` checks:

| where | `memory.atomic.wait32` (C) | `Atomics.wait` (JS) |
|---|---|---|
| Node main thread | works: `ret=2 after 51ms` (timeout) | works: `timed-out after 50ms` |
| Node worker thread | works: `ret=2 after 51ms` | works |
| Chromium 158 main thread | **throws** `RuntimeError: Atomics.wait cannot be called in this context` | **throws** `TypeError: Atomics.wait cannot be called in this context` |
| Chromium 158 worker | works: `ret=2 after 50ms` | works: `timed-out after 150ms` |

Also on Chromium 158 main thread:

* `Atomics.waitAsync` works and returns a promise;
* JSPI is present (`typeof WebAssembly.Suspending === "function"`,
  `typeof WebAssembly.promising === "function"` — note `promising` is a plain
  **function**, `Suspending` needs `new`);
* a `WebAssembly.Suspending` import that awaits an arbitrary promise —
  including one resolved by `Atomics.waitAsync` + `Atomics.notify` — suspends
  and resumes the wasm stack correctly (`dtMs: 100` for a 100 ms host wait), and
  **page timers keep firing during the suspension** (15 ticks in a 300 ms
  suspension). So JSPI supports an arbitrary host wait, not only the existing
  sleep import;
* JSPI APIs also exist **inside workers** (`typeof WebAssembly.Suspending` ->
  `"function"` in a dedicated worker).

Node 22.22.3 has **no** JSPI: `typeof WebAssembly.Suspending` is `undefined`
even with `--experimental-wasm-jspi`.

**Consequences (design inputs):**

* a blocking wait on the **browser** main thread must go through a JSPI-wrapped
  host import (waitAsync-based), or fail with an error when JSPI/the stack is
  not suspendable — it can never execute `memory.atomic.wait32` inline;
* a blocking wait on the **Node** main thread can be a plain synchronous
  `Atomics.wait`;
* a blocking wait on any **worker** can be `Atomics.wait` / `wait32` directly;
* SDL APIs whose C signature cannot report failure (`SDL_WaitThread`,
  `SDL_WaitSemaphore`, `SDL_WaitCondition`, `SDL_PumpEvents`) need an explicit
  failure path (status = -1 + `SDL_SetError`) for the no-JSPI main-thread case;
  they must not spin or deadlock. The exact matrix is in the design doc.

## 6. Runtime: spawn/join representation (as far as Phase 0 proved it)

* **Spawn**: there is no libc ABI to implement. The host import
  `thread_spawn(start_arg)` (the wasi-threads shape) *or* an SDLop-specific
  import can be used; Phase 0 proved the mechanics host-side (worker
  creation + instantiation + exported entry), not any particular import name.
* **Per-worker state**: confirmed required and sufficient —
  * shared: linear memory (heap, globals of the C program, atomics, SDL state),
    which is why the allocator must be locked (§2.6);
  * per-instance: wasm globals — `__stack_pointer` (stack region),
    `__tls_base` (TLS region), and everything the C code keeps in
    `_Thread_local` (thread id, `errno`-style slots, SDL TLS table);
  * per-worker in JS: the WASI context (args/env — trivial in this runtime),
    the import object (must be the *restricted* one, §8), and the worker's own
    instance. JS bindings for DOM objects never exist in a worker.
* **Join/detach**: Phase 0 proved the primitives (atomics + `wait32` +
  `notify`, JSPI wait on the browser main thread). The full SDL-level protocol
  (state machine in `SDL_Thread`, status word, self-free on detach) is
  implemented and tested in Phase 2 — it is **not** claimed verified here.
* **Node vs browser**: same module bytes, same shared-memory protocol; Node uses
  `worker_threads` + `workerData` (verified: a `WebAssembly.Memory` survives
  structured clone between Node threads), the browser uses `Worker` +
  `postMessage` (verified). Node needs no isolation headers; the browser does
  (§7).

## 7. Deployment: SharedArrayBuffer / cross-origin isolation (measured, Chromium 158)

Server loopback page, repo-like launch args (`--no-sandbox
--disable-setuid-sandbox --disable-dev-shm-usage --enable-unsafe-swiftshader
--use-gl=angle --use-angle=swiftshader`):

| headers | `crossOriginIsolated` | `SharedArrayBuffer` | shared `WebAssembly.Memory` | pass memory to a Worker |
|---|---|---|---|---|
| none | `false` | **`SharedArrayBuffer is not defined`** | constructor works, but `postMessage` fails: `SharedArrayBuffer transfer requires self.crossOriginIsolated` | **no** |
| `COOP: same-origin` + `COEP: require-corp` | `true` | `ok` | `ok` | yes (worker ran `Atomics.wait`/`add`/`notify` against it) |

Notes:

* an earlier probe that showed SAB without headers used
  `@sparticuz/chromium`'s default argument list, which contains
  `--enable-features=SharedArrayBuffer`; that result was discarded and
  re-measured with repo-like args (the table above is the valid one);
* **Node requires no COOP/COEP** — `new SharedArrayBuffer(...)` works, no
  isolation concept exists there (verified);
* a **same-origin iframe** inside an isolated page reports
  `crossOriginIsolated: true` even when the child response carries no
  COOP/COEP headers (verified both with and without child headers);
* *unverified*: cross-origin iframes (presumably need their own headers) and
  cross-origin subresources under `COEP: require-corp` (presumably need CORP or
  CORS) — not tested here; not needed for SDLop's same-origin loader, which must
  be documented as such.

A page without the headers can detect the situation itself:
`crossOriginIsolated === false` is readable before any wasm is instantiated, so
the loader can refuse a threaded module with a clear message (implemented and
tested in Phase 2).

## 8. Which host imports are main-thread-only (checked, not assumed)

In a dedicated worker under Chromium 158 (measured):
`typeof document === "undefined"`, `typeof window === "undefined"`,
`typeof importScripts === "function"`, `requestAnimationFrame` **is** a function
(observed — not relied on), JSPI constructors exist, `SharedArrayBuffer` exists
when the page is isolated.

Therefore every import in `web/sdlop.mjs` that touches the DOM/canvas/WebGL
(`sdlop_host_available`, `sdlop_host_win_*`, `sdlop_host_gl_*`,
`sdlop_host_present_*`, `sdlop_host_set_title`, `sdlop_host_open_url`,
`sdlop_host_eval`, `sdlop_host_sensor_*`, `sdlop_host_battery_*`,
`sdlop_host_request_frame`, `sdlop_host_exit`) cannot be served by the
main-thread implementation inside a worker — calling `document.*` there would
throw, and **an exception out of a wasm import aborts the module** (the design
rule already documented in the README). Phase 2 gives workers a restricted
import object that returns safe error values instead, and C-side thread guards
that fail the SDL APIs before they reach the imports.

Worker-safe imports (verified usable in a worker): the WASI subset actually
used (`fd_write` to the console works in workers; not separately probed but the
worker environment has no `document` dependency — the sleep/futex/atomics path
is what Phase 0 exercised), `Atomics.*`, and the JSPI constructors.

## 9. Events: can `SDL_PushEvent` be safe from a worker?

Yes, with the existing design — verified by reading `src/SDL_events.c`:

* the file header states `SDL_PushEvent() is thread-safe: other threads ...
  append to a small locked side queue and wake the main thread ...; the main
  thread merges it in on the next pump`;
* `push_any_thread()` routes non-main threads to `side_push()`, which takes the
  `static SDLOP_STATIC_MUTEX(side_lock)` (line 232);
* `SDLOP_IsMainThread()` (`src/SDLop_core.c`) compares
  `SDL_GetCurrentThreadID()` against the thread that ran first `SDL_Init` — it
  needs only per-thread IDs, which the threaded web build provides.

What Phase 0 did **not** test: an actual worker→main event round-trip in a
wasm module (that is a Phase 2 test). The worker never needs the DOM to wake the
main loop: the main loop already runs on `requestAnimationFrame` and merges the
side queue on every pump (README, "Events are pumped *and* dispatched on every
frame").

Worker rendering via OffscreenCanvas is **out of scope by decision**, not by
browser limitation: OffscreenCanvas exists, but the SDLop web driver, presenter
and GL bridge are written around the page's main-thread canvas and
`sdlop_host_*` imports. Not attempted.

## 10. Answers to the Phase 0 questions

**Toolchain**
1. zig 0.17.1 (pip) compiles and links shared-memory/atomics wasm for
   `wasm32-wasi`; no installed toolchain provides wasi threads/pthreads.
2. Exact flags: §2.3.
3. wasi-libc pthread support in that toolchain: single-threaded stubs only
   (`pthread_create` -> `EAGAIN` at runtime; cond-wait stubs `__builtin_trap()`).
4. Instantiation: Node — yes (verified §4/§6); target browser — yes for the
   tested Chromium 158 with COOP/COEP (verified §4/§7); other browsers
   *unverified*.
5. Default threadless build with the same toolchain: configures, builds, and
   passes all 38 tests (§1).

**Runtime**
1. Spawn model: host-created worker instantiating the module against one shared
   memory, calling an exported entry; host must set per-instance stack/TLS
   globals (§2.4, §4). No wasi-libc host import exists to implement because
   wasi threads are not in this toolchain; SDLop defines its own import.
2. Per-worker state: §6.
3. All workers share one memory: **yes** (proven in both environments).
4. Join/detach: atomic state + futex-style wait/wake; SDL-level protocol is
   Phase 2 work (not claimed here).
5. Node differs from browser only in worker creation API and isolation
   requirements (§6, §7) — proven for both.

**Main thread**
1. Browser main thread: `Atomics.wait` / `wait32` **throw** (exact messages §5).
2. Possible implementations of main-thread waits: JSPI-suspended host import
   (verified to work, incl. with `Atomics.waitAsync`), or an error return; no
   third option was found. Spinning is not needed and not acceptable for joins.
3. JSPI: suspends arbitrary host waits, verified with a custom import — not
   only the sleep import (§5).
4. APIs that must fail without a suspendable main stack: listed in the design
   doc with exact error paths.

**Events and ownership**: §9; worker-side DOM imports: §8; worker window/GL
creation and pumps are rejected with SDL errors in Phase 2.

**Deployment**: §7.

## 11. Go / no-go

**GO** — for an opt-in, separately-named threaded build. The core mechanism
(shared memory, atomics, per-instance stack/TLS, worker C execution, join
primitives, main-thread JSPI wait, isolation gating) was demonstrated end to
end on both Node and Chromium 158.

Blockers that shaped the design (all verified, none fatal):

1. no toolchain pthreads → SDLop implements spawn/join/futex itself;
2. allocator not thread-safe → interposed locked allocator;
3. browser main thread cannot block → JSPI import, else explicit errors;
4. browser workers need COOP/COEP → loader refuses with a readable error;
5. loser instances start with `__tls_base = 0` and a default
   `__stack_pointer` → mandatory host bootstrap protocol per worker;
6. Node has no JSPI but does not need it (main thread may block there).

Unknowns carried forward (documented, not guessed): non-Chromium browser
behaviour (JSPI, SAB policy), cross-origin iframe/subresource details under
COEP, long-run stability of the threaded build (only short probes ran in
Phase 0).
