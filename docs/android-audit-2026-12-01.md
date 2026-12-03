# Android branch audit — 2026-12-01

**Scope:** commit `127218c` ("Add Android x86_64 port of SDLop with tilt-to-joystick
keyboard demo") on top of `main` (`1861b32`). 47 files, +4180/−3 lines: the Android
video/input/sensor backend (`src/video/android/`, `src/core/android/`), the JNI/Java
shell (`android-project/`), the shared tilt-keyboard logic (`examples/keyboard_core.h`)
and its two demo frontends, build integration, generators, and `docs/android-status.md`.

**Method:** full read of every changed file; cross-checks against the unchanged core
(`SDL_events.c`, `SDL_video.c`, `SDL_sensor.c`, `sdlop_ring.h`, `SDL_main.h`, CI workflow);
host compile-check of the exact Android translation-unit set; headless unit + sanitizer
tests of the shared keyboard logic; SPIR-V decode of the checked-in shader blobs;
concrete reproduction of the one CI-breaking regression. A real NDK/emulator build was
not possible in this sandbox (no NDK, no desktop Linux display deps), so runtime claims
in the status doc were assessed by code review, not re-run.

## Verdict

The port is **substantially sound and unusually well documented**: clean architecture
(single-producer JNI ring → main-thread pump), correct Vulkan WSI, a real
SensorManager-backed accelerometer, honest gap tracking, and a genuinely portable
shared keyboard core that passes all logic/sanitizer checks. **One concrete regression
breaks default Linux CI** (exec bits stripped from test scripts), and the **surface/activity
lifecycle handling has real races and gaps** that the status doc's "verified end-to-end"
foreground-rendering test does not cover. Nothing here is a security vulnerability in the
app sandbox; the issues are correctness/robustness and one build regression.

## Verification performed (evidence)

| Check | Result |
|---|---|
| Compile all 50 `SDLop_ANDROID_SOURCES` TUs, host gcc 12, `-D__ANDROID__ -DSDLop_VIDEO_ANDROID=1 -DSDLOP_HAVE_MEMFD_CREATE=0 -DSDLOP_HAVE_SHM_OPEN=0`, stub NDK headers, `-Wall -Wextra` | **PASS — 0 errors, 0 warnings** |
| Compile `android_vulkan_window.c` (real Vulkan-Headers 1.3.290) and desktop `keyboard_demo.c`, `-Wall -Wextra` | **PASS — 0 warnings** |
| SPIR-V blobs: magic/version; push-constant `Quad` block member offsets 0/16, `gl_VertexIndex` builtin, `v_color` loc 0 | **PASS — layout matches `KBCQuad` (32 B ≤ 128 B guaranteed push-constant budget)** |
| `keyboard_core.h` headless harness: layout bounds, deadzone, initial-delay/repeat timing, confirm-edge (no auto-repeat), backspace underflow, text-buffer bound (`KBC_MAX_TEXT−1`+NUL), enter submit/clear, worst-case quad budget, BFS reachability of all keys | **PASS — 39/39 keys reachable, 901/8192 worst-case quads** |
| Same harness under ASan+UBSan | **PASS — clean** |
| `pthread_cancel` reachability on Android (doc claim) | **CONFIRMED** — all calls in `sdlop_evdev.c` sit under `#ifdef SDLOP_THREADS_BACKEND` (lines 1000–1106, 1273+), never defined by the Android CMake branch |
| SPSC ring contract | **HOLDS** — every JNI producer (touch, lifecycle, `nativeAccel` via `registerListener` without a Handler → main looper) runs on the Java UI thread; sole consumer is the native main thread |
| `has_accel` happens-before via `Thread.start()` (doc claim) | **CORRECT** as documented |
| Desktop regression surface | **MINIMAL** — 3-line driver-table insert (`SDL_video.c`), IME guard, `pthread_setcanceltype` guard; all `#ifdef`-isolated, desktop paths untouched |
| `surface_diff` ctest exec regression | **REPRODUCED** — `tests/run_surface_diff.sh` is mode `0644`; direct exec → `EACCES` (see P1) |

## Findings

### P1 — breaks default Linux CI (introduced by this commit)

**1. Executable bit stripped from 14 test/tool scripts.**
`git diff main..HEAD --summary` shows `mode change 100755 => 100644` for
`tests/run_{abi_check,behaviour_wayland,browser_test,fbdev_qemu,kmsdrm_qemu,surface_diff}.sh`,
`tools/{api_exports_check,api_subset_check,options_check}.sh`, and 5 `tools/qemu/*` scripts.
Most are invoked via `sh` in CMake and survive, but **`surface_diff` is exec'd directly**:

```cmake
# CMakeLists.txt:1417 / 1421
add_test(NAME surface_diff
         COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/tests/run_surface_diff.sh ...)
```

This test is registered on every Linux build with `SDLop_BUILD_TESTS=ON` (the default,
and what CI uses), with or without a reference SDL3. Reproduced: the script is `0644`
and direct execution fails with `Permission denied`. The repo even documents this exact
hazard at the `abi_check` site ("Invoked through `sh` so a lost exec bit cannot turn the
gate into a CTest failure") — `surface_diff` was not given that treatment.
**Fix:** `chmod +x` the 14 files (or `git update-index --chmod=+x`), and/or route
`surface_diff` through `sh` like the other gates. Almost certainly a sandbox filesystem
artifact, not intentional.

### P2 — lifecycle / concurrency robustness (library)

**2. Pre-`SDL_Init` JNI race: uninitialized ring + `event_fd == 0`.**
`sdlop_android` is zero-initialized, so before `android_Init` runs
(`sdlop_android.c:191–193`) the ring has `mask=0, elem_size=0, data=NULL` and
`event_fd == 0`. Java's `surfaceCreated`/`surfaceChanged`/touch can fire on the UI thread
before the native thread reaches `SDL_Init` (thread start in `onCreate` does not order
against surface callbacks). In that window `SDLOP_Android_PushEvent`
(`sdlop_android_jni.c:34–46`):
- `SDLOP_RingPush` does `memcpy(NULL, ev, 0)` (technically UB) and advances `head`,
  silently losing the event — no "ring full" log either;
- `write(0, …)` writes 8 binary bytes to **stdin** (fd 0; `/dev/null` in an app process,
  so harmless in practice, but wrong);
- `SDLOP_RingInit` then resets `head/tail` and writes `mask/elem_size/data`
  non-atomically, racing any concurrent push.
Consequence: early `SURFACE_CHANGED` (real surface size) can be dropped, leaving the
window at the requested 1080×2280 and mis-scaling touch normalization until the next
resize. The demo's `SDL_Vulkan_CreateSurface` retry loop masks the surface-availability
half of this, which is why the emulator test passed.
**Fix:** initialize ring + `event_fd` in `nativeInit` (JNI, before `Thread.start()`),
set `event_fd = -1` until then, and drop/log pushes before init.

**3. No render/UI synchronization on surface destruction; resume is broken.**
`nativeSurfaceDestroyed` (`sdlop_android_jni.c`) releases the `ANativeWindow` ref and
returns immediately while the render thread may be mid-`vkQueuePresentKHR`. The
`ANativeWindow` refcount keeps the native object alive, but the `SurfaceView` contract
requires the app to stop using the surface *before* `surfaceDestroyed` returns; upstream
SDL blocks there until the app acknowledges. Worse, the demo never recreates
`g_surface`: after background→foreground, `SURFACE_CREATED` refreshes the window's
cached `ANativeWindow`, but the `VkSurfaceKHR` is still bound to the dead one, so
swapchain recreation on `VK_ERROR_OUT_OF_DATE_KHR` cannot recover. The status doc only
verified continuous *foreground* rendering, so this is untested, not "working".
**Fix (library):** an ack handshake in `surfaceDestroyed` (or document the contract
loudly); **(demo):** handle `SDL_EVENT_WINDOW_HIDDEN`/`SHOWN`, tear down and recreate
the `VkSurfaceKHR` + swapchain across backgrounding.

**4. Activity recreation → permanent black screen.**
`nativeRunMain` latches `main_started` with `atomic_exchange`
(`sdlop_android_jni.c:85`), and the demo exits its loop on
`SDL_EVENT_WINDOW_CLOSE_REQUESTED` (sent by `nativeDestroy`). If the Activity is
destroyed and recreated while the process lives — config changes *not* in the manifest's
`configChanges` list (density, locale, fontScale, mcc/mnc), or back-button + relaunch —
the new Activity's `nativeRunMain` is a no-op and nothing pumps events again.
`nativeDestroy` also `DeleteGlobalRef`s the activity while the native thread may still
be running `main`. Fine for a smoke test; a blocker for the real DriftKeys keyboard.
**Fix:** keep the native thread alive across Activity instances (upstream SDL's model)
or restart it cleanly; don't treat `DESTROY` as process quit.

**5. Teardown race in `android_Quit`.**
`android_Quit` (`sdlop_android.c:205–212`) closes `event_fd` and
`pthread_mutex_destroy`s `window_mutex` while the UI thread can still call
`nativeSurfaceDestroyed`/`PushEvent` (locks the destroyed mutex; writes to a closed —
possibly recycled — fd). Normal Android callback ordering usually avoids this, but
nothing enforces it. **Fix:** a "shutting down" flag checked by JNI entry points, or
leak the mutex/fd intentionally at process teardown.

### P3 — latent Vulkan bugs (demo; desktop demo shares the first)

**6. Render-pass format hardcoded, comment is wrong.**
`android_vulkan_window.c:415`:
`attach.format = VK_FORMAT_B8G8R8A8_UNORM; /* refined per actual surface format below */`
— no refinement happens anywhere. `create_swapchain` may legally choose
`VK_FORMAT_R8G8B8A8_UNORM`, producing a framebuffer whose format differs from the
render-pass attachment (validation error / undefined rendering). It worked on the
emulator because its surface is B8G8R8A8. The desktop `keyboard_demo.c:549` has the same
hardcode (its swapchain prefers B8G8R8A8 but falls back to `fmts[0]`).
**Fix:** create the render pass *after* format selection, from `g_swap.format`.

**7. Command buffers sized once.** `g_cmd_bufs` is allocated for the initial
`g_swap.image_count` (`android_vulkan_window.c:447`); a recreated swapchain may return
more images, and `g_cmd_bufs[image_index]` would then be NULL. Reallocate on recreation
(or allocate the max, 8).

**8. Thin acquire/present error handling.** Only `VK_ERROR_OUT_OF_DATE_KHR` is handled
(`:538`); `VK_ERROR_SURFACE_LOST_KHR`/device-lost leave `image_index` stale and the
acquire semaphore unsignaled → hang or crash loop. Acceptable for a smoke test, worth
tightening before this renderer is reused.

### P4 — hygiene / low severity

9. **`-Wno-implicit-function-declaration` library-wide** (`CMakeLists.txt:191`) exists
   only because bionic lacks a `qsort_r` prototype; it masks real missing-prototype bugs
   everywhere else. Declare `qsort_r` locally (compat header) and drop the flag. Related:
   the shim relies on C11 `<threads.h>` `thread_local` (NDK-version-sensitive; prefer
   `_Thread_local`), and a future bionic `qsort_r` with a different signature would
   conflict with the strong symbol.
10. **`eventfd(0, EFD_NONBLOCK)` lacks `EFD_CLOEXEC`** (`sdlop_android.c:191`); the core
    wake fd uses it. Add it.
11. **eventfd drain ordering** (`sdlop_android.c:175`): the counter is drained *after*
    the ring is seen empty; a push in between is cleared from the fd while still queued
    in the ring. `SDL_WaitEventTimeout`'s 10 ms poll cap bounds the damage to ≤10 ms
    extra latency, but re-checking the ring after drain (or draining first) removes it.
12. **Focus events don't update state**: `WINDOW_FOCUS` sends SDL events but never
    touches `window->flags` / `sdlop.keyboard_focus` (`sdlop_android.c:118–123`), so
    `SDL_GetWindowFlags` reports stale focus after focus loss.
13. **README not updated**: the status table has no Android row; the port is invisible
    from the front door. The status doc itself notes porting notes are unwritten.
14. **Attribution**: new SDL3-derived files say "ported from SDL3 … (zlib licensed)" but
    carry no copyright notice; `SDL_main.c`/`SDL_surface.c` keep "Copyright (C) 1997-2026
    Sam Lantinga (SDL3 parts)". Convention is mixed in-repo, but retaining the upstream
    notice in derived files is the safe zlib practice.
15. **`minSdkVersion 21` vs Vulkan (API 24+)**: `uses-feature vulkan required=true`
    gates Play, but a sideload on API 21–23 installs and fails at `SDL_Vulkan_LoadLibrary`.
    `minSdk 24` is more honest; the CMake example suggests `android-28`.
16. **Minor**: `kbd_demo_screenshot.png` (4 KB) sits at repo root rather than `docs/`;
    `sdlop_android.jvm`/`main_thread` fields are stored but unused; display bounds never
    update on resize; `SDL_ANDROID_SensorOpen` seeds `accel[]` without the sensor lock
    (races a cross-thread `SDL_OpenSensor` — SDL3 sensor API is main-thread, so minor);
    `FindSensorByDeviceIndex` + `SendSensorUpdate` isn't atomic (a concurrent close could
    free between them — pre-existing pattern shared with the evdev path, not new here).

## Documentation accuracy

`docs/android-status.md` is **accurate and refreshingly candid**: it correctly documents
the evdev-can't-see-accelerometers correction, the two real bugs found/fixed
(`SDL_PumpEvents`-before-`CreateSurface` race; goldfish `vkMapMemory` SIGSEGV → push
constants), the d8/JDK and manifest/`resources.arsc` toolchain gotchas, and every stub
(clipboard, IME, GL hooks, filesystem paths, `SDL_OpenURL`, dialogs, power). Claims I
could verify statically (pthread_cancel exclusion, `has_accel` ordering, SPSC producers,
push-constant layout, shared `keyboard_core.h`) all check out. The one impression to
correct: "verified end-to-end" covers **foreground rendering + injected tilt only** —
backgrounding/resume, Activity recreation, and touch delivery were explicitly *not*
verified, and P2.3/P2.4 show they would currently fail.

## What's good (keep)

- Ring-based JNI→main-thread design reuses the proven evdev SPSC machinery; all
  producers provably on the UI thread; no locks on the hot path.
- `ANativeWindow` refcounting under `window_mutex` with a consistent acquire helper;
  correct `VK_KHR_android_surface` creation and `VK_ERROR_NATIVE_WINDOW_IN_USE_KHR`
  mapping.
- Sensor driver reports **real presence only**, reuses the locked `SDLOP_SendSensorUpdate`
  path, and picks instance/device IDs that can't collide with evdev.
- `keyboard_core.h` is genuinely dependency-free and identical across both demos; all
  logic, bounds, and reachability checks pass, ASan/UBSan clean.
- Manifest is minimal and safe: no permissions, `allowBackup=false`, correct exported
  launcher, rotation handled via `configChanges`, Vulkan feature gate.
- Desktop blast radius is three `#ifdef`-isolated lines; desktop behavior is unchanged.

## Recommended priority

1. **Restore exec bits** (P1) — one command, unblocks CI. Optionally also route
   `surface_diff` through `sh`.
2. **Init ring/eventfd in `nativeInit`; `event_fd = -1` sentinel** (P2.2).
3. **Surface lifecycle handshake + demo surface recreation on resume** (P2.3) — the
   largest functional gap before this backend can host a real keyboard app.
4. **Activity-recreation strategy** (P2.4) and **teardown guard** (P2.5).
5. Demo Vulkan fixes (P3.6–8), then the P4 hygiene list.

## Resolution — fixes applied (2026-12-01, follow-up commit)

All findings above were addressed. Verification: all 50 Android translation units
compile clean (`-Wall -Wextra -Werror=implicit-function-declaration`, **no** blanket
warning suppression) via host gcc + stub NDK headers; both demos compile clean; the
`keyboard_core.h` harness passes under ASan+UBSan (39/39 keys reachable, 901/8192
worst-case quads). A real NDK/emulator run was not possible in this sandbox.

| Finding | Fix |
|---|---|
| **P1** exec bits | Restored `0755` on all 14 scripts (mode regression fully reverted vs `main`); also routed `surface_diff` through `sh` in CMake like the other gates, so a future lost exec bit cannot break it. |
| **P2.2** pre-init race | New idempotent `SDLOP_Android_InitRuntime()` builds ring/eventfd/mutex/cond in `nativeInit` (UI thread, before `Thread.start()`); `event_fd` starts at `-1`; `runtime_ready` (release/acquire) gates `PushEvent`, which now drops events before init / after quit instead of touching an uninitialized ring or stdin. |
| **P2.3** surface lifecycle | `nativeSurfaceDestroyed` now invalidates the window and blocks (bounded 1 s) until the pump acks `SURFACE_DESTROYED` via a `window_mutex`-protected cond/seq handshake. Demo stops rendering + idles the device on `WINDOW_HIDDEN`, and rebuilds the `VkSurfaceKHR` **and** swapchain on `WINDOW_SHOWN`/surface-loss (`recreate_surface`). The app contract (stop GPU work on HIDDEN) is documented. |
| **P2.4** activity recreation | `DESTROY` now maps to `WINDOW_HIDDEN`, not `CLOSE_REQUESTED`; the native loop persists across Activity instances and quits only on `SDL_EVENT_QUIT`. Java runs the thread from a **static** `NativeMainRunner` (no Activity capture, avoids leaking the destroyed Activity and the d8 NPE); `nativeRunMain` is static. |
| **P2.5** teardown race | `android_Quit` sets `shutting_down` and intentionally keeps the ring/eventfd/mutex/cond for the process lifetime (no destroyed-mutex UB, no recycled-fd writes); `android_Init` clears the flag so re-init works. |
| **P3.6** render-pass format | Both demos derive the render pass from the **queried** surface format. Android rebuilds render pass + pipeline if the format changes on recreation; desktop queries once (`pick_surface_format`) and reuses it. Removed the wrong "refined below" comment. |
| **P3.7** command buffers | Android allocates the max (8) once, so any acquired image index is valid after swapchain recreation. |
| **P3.8** acquire/present errors | Android handles `SURFACE_LOST` (recreate surface), `OUT_OF_DATE`/`SUBOPTIMAL` (recreate swapchain), and other errors; the fence is reset only immediately before submit, fixing a latent hang on the acquire-failure `continue` path. |
| **P4.9** warning flag | Removed library-wide `-Wno-implicit-function-declaration`; added a GNU-signature (`void`) `qsort_r` prototype under `__ANDROID__` and changed the shim to `void`/`_Thread_local` (no `<threads.h>` dependency). Confirmed the only genuine bionic prototype gap was `qsort_r` (`pipe2`/`mkostemp` are bionic-declared; `sem_clockwait` is unused on bionic via the `__GLIBC__` guard). |
| **P4.10** `EFD_CLOEXEC` | Added to the Android eventfd. |
| **P4.11** eventfd drain | Pump now drains the wake counter **before** the ring pop loop, removing the lost-wakeup window. |
| **P4.12** focus state | `WINDOW_FOCUS` now updates `window->flags` and `sdlop.keyboard_focus`/`mouse_focus`. |
| **P4.13** README | Added an Android row to the status table linking `docs/android-status.md`. |
| **P4.14** attribution | Added the SDL3 copyright notice to the derived Android files. |
| **P4.15** minSdk | Manifest `minSdkVersion` 21 → 24 (Vulkan requires API 24+). |
| **P4.16** minor | Moved `kbd_demo_screenshot.png` to `docs/`; removed the unused `main_thread` field. (Sensor-lock seed / find+update atomicity left as documented main-thread assumptions, matching the existing evdev path.) |

**Still deferred (unchanged, tracked in `docs/android-status.md`):** GL/EGL hooks,
clipboard, IME/text input, filesystem paths, `SDL_OpenURL`, dialogs, power — these are
feature gaps, not regressions, and out of scope for this fix pass.

## PR #17 review follow-up (2026-12-01)

Three review findings on the first fix pass were addressed in a follow-up commit.
These tighten the surface/Activity lifecycle so the guarantees are real, not nominal.

| Finding | Fix |
|---|---|
| **[P1] Swapchain outlives a lost surface** | `recreate_surface()` now calls `destroy_swapchain()` (which `vkDeviceWaitIdle`s, then tears down framebuffers/views/swapchain and zeroes `g_swap`) **before** destroying the `VkSurfaceKHR`. Both `VK_ERROR_SURFACE_LOST_KHR` paths (acquire + present) route through `recreate_surface`, so a surface is never destroyed while a swapchain still references it, and the old swapchain handle/arrays are no longer leaked by a subsequent `create_swapchain`. The call is idempotent (a no-op when `WINDOW_HIDDEN` already tore the swapchain down). |
| **[P2] Surface-destroy ACK only covered event delivery** | The ACK now gates on **renderer quiescence**, not mere event delivery. New public API `SDLop_AndroidSetRenderingActive(bool)` (declared in `SDL3/SDLop.h`, real impl in `sdlop_android.c`, cross-platform no-op in `SDL_video.c` under `#ifndef SDLop_VIDEO_ANDROID`). The demo calls `(false)` on `WINDOW_HIDDEN` *after* idling the device + destroying the swapchain, and `(true)` once rendering resumes. The pump acks `SURFACE_DESTROYED` only if the renderer has already quiesced; otherwise the app's later `(false)` call acks and wakes the UI thread. `nativeSurfaceDestroyed` still waits on the same cond/seq, bounded to 1 s as an ANR backstop. Either ordering (HIDDEN processed before or after the pump sees `SURFACE_DESTROYED`) is race-free: the pump re-checks the quiesced flag and the direct call acks the current sequence. |
| **[P2] Final Activity destruction left the loop running** | Java `onDestroy` now passes `isFinishing()` to `nativeDestroy(boolean)`. The pump maps `DESTROY` to `WINDOW_HIDDEN` for a config-change recreation (loop persists) but additionally pushes `SDL_EVENT_QUIT` on a **final finish**, so the native loop exits instead of lingering in the background. `main_thread_entry` clears the `main_started` latch when `main()` returns, and `android_Init` clears `shutting_down` + `renderer_quiesced`, so a later fresh launch can restart the loop cleanly (recreation remains a no-op). |

**Verification (follow-up):** all 50 Android TUs recompile clean (0 errors, 0 warnings,
same flags as above); the Android demo compiles clean with the new `SDLop.h` include;
the desktop `keyboard_demo` and a standalone `SDLop.h` include compile clean; `nm`
confirms exactly one `SDLop_AndroidSetRenderingActive` definition per platform (no-op
stub on desktop, real symbol in `sdlop_android.o` on Android, absent from Android's
`SDL_video.o`). Java reviewed by hand (no JDK in this sandbox); the `nativeDestroy(Z)`
JNI signature matches the non-overloaded short name. No NDK/emulator runtime run was
possible. `keyboard_demo` is desktop-only (the Android build compiles
`android_vulkan_window`), so the handshake contract change does not affect it.

## Additional sweep (2026-12-01, second follow-up commit)

A fresh pass over the backend, JNI, Java, sensor path and demo after the review
fixes. Concrete issues fixed:

| Finding | Severity | Fix |
|---|---|---|
| **Window visibility flag never updated** | P3 | The pump drives `WINDOW_HIDDEN`/`SHOWN` from the Activity lifecycle (PAUSE/RESUME/DESTROY), not via `SDL_Show/HideWindow`, so it never touched `window->flags`. `SDL_GetWindowFlags()` therefore always reported "shown" even while backgrounded — wrong for any app that polls the flag instead of the event. The pump now sets/clears `SDL_WINDOW_HIDDEN` alongside the events (matching the win32 backend and SDL3's centralized behaviour). |
| **Dead state: `surface_ready`, `app_resumed`** | P4 | Both fields were written (surface/lifecycle handlers) but never read anywhere. Removed them and their write sites; surface availability is already tracked via `native_window != NULL` and the app's own state. |
| **`nativeDestroy` could drop a newer Activity's ref** | P4 | The global-ref release was unconditional. `nativeInit`'s own comment anticipates it running before the previous `nativeDestroy`; in that ordering the old `nativeDestroy` would delete the *new* Activity's ref. Now guarded with `IsSameObject(env, activity, thiz)` so the release is order-independent. (Android's usual old-`onDestroy`-before-new-`onCreate` ordering already avoided this; the guard makes it robust regardless.) |
| **Demo ignored `create_swapchain()` failure** | P4 | The RESIZED and acquire/present `OUT_OF_DATE`/`SUBOPTIMAL` paths called `create_swapchain()` without checking the result; a failure left a null swapchain handle for the next acquire. They now fall back to surface recreation (`surface_valid=false; need_surface_recreate=true`) on failure. |

Verified clean again: 50 Android TUs + JNI + Android demo (0 errors / 0 warnings),
desktop `keyboard_demo`, and the desktop no-op stub symbol still present.

**Found but deferred (minor / needs Java plumbing, not regressions):**
- **Display orientation & bounds are static.** `android_Init` adds the display as
  `SDL_ORIENTATION_PORTRAIT` and nothing updates `current_orientation` or the mode
  on rotation, so `SDL_GetDisplayOrientation()`/`SDL_GetDisplayBounds()` stay at the
  initial portrait values. A correct fix needs a Java→native orientation bridge
  (`Display.getRotation()` / `Configuration.orientation`); a width>height heuristic
  would misreport tablets whose natural orientation is landscape. Window size *is*
  updated on resize, which is what the demo and most apps use.
- **`SDLOP_ANDROID_EVENT_INSETS` has no producer.** Reserved for navigation-bar /
  cutout insets; `WindowInsets` is not bridged from Java, so an edge-to-edge overlay
  keyboard cannot yet stay clear of the gesture bar. Commented as deferred.

## Third pass (2026-12-01): rooted-evdev clarification + `configChanges`

**Correction to the previous summary.** The note that "the evdev subsystem fails
gracefully on Android (no readable `/dev/input` → no worker thread)" over-generalized.
That is only the *unrooted production* case. On a **rooted device / eng-userdebug
emulator** (`adb root`, permissive SELinux or readable nodes) `/dev/input` *is*
reachable and the real evdev backend runs exactly as on desktop Linux — this is an
intended, working path, already documented in `docs/android-status.md`. Re-checked
the reachable case for hazards and found none that need a code change:

- **No `EVIOCGRAB` anywhere** in `sdlop_evdev.c` / `SDL_joystick_evdev.c`, so the
  worker never steals events from Android's own `InputReader`.
- **No duplicate touch**: the classifier rejects direct/multitouch screens
  (`ABS_MT_POSITION_X` / `INPUT_PROP_DIRECT` → "needs a touch translator, not mouse
  emulation"), so the Java finger path stays the only touch source.
- **Raw keyboard/mouse input is opt-in and default-off** on Android
  (`window_system_input=true` → `SDLOP_RAW_INPUT` defaults to 0), and the "never mix"
  policy still requires a readable keyboard *and* pointer.
- **Joysticks** (USB/BT gamepads) enumerate through their own evdev scan independent
  of the raw-input worker, so they work on rooted devices regardless.
- **Sensor coexistence is safe**: evdev sensor slots are `0..SDLOP_MAX_DEVICES-1`
  (`SDLOP_MAX_DEVICES=32`), far below the Android accelerometer's `device_index`
  `10000`, so lookups cannot collide. The phone's *own* accelerometer is never an
  evdev node (Sensors HAL → `SensorManager`), so the Java bridge remains the only
  source for it — with or without root — while USB/BT IMU dongles that do appear as
  evdev are handled by the real evdev sensor path.

**Fixed (confident remaining part):**
- **`configChanges` now handles `density|fontScale|locale|layoutDirection|mcc|mnc`**
  in addition to the existing flags, so these soft config changes no longer force a
  full Activity teardown/recreation. A `density` change still relayouts the surface
  and arrives as `surfaceChanged` → resize → swapchain rebuild; the rest have no
  visual effect for a native-rendered app. Recreation remains correct for anything
  not listed.

**Still deferred (need Java plumbing or display-internal work I can't verify on a
device here):** display bounds/refresh-rate/density updates on resize and
`WindowInsets`. (Display *orientation* was deferred here too, but the fourth pass
below implemented it using SDL3's exact mapping.) Left as-is rather than guessed.

## Fourth pass (2026-12-01) — SDL3 Java-layer alignment

Compared SDLop's `SDLOPActivity.java` against SDL3's real Android Java layer on
`libsdl-org/SDL` `main` (`org.libsdl.app.SDLActivity` 2549 lines, `SDLSurface` 622,
`SDLSensorManager` 73, `SDL` 142, plus the native bridges `SDL_android.c` /
`SDL_androidvideo.c`). SDLop's shell already matched SDL3's core architecture —
Java-created thread runs native `main`, UI thread only forwards
surface/touch/lifecycle/sensor callbacks through JNI — so this pass ports the
proven *patterns* that were missing, not a rewrite.

**Ported (all high-confidence, SDL3 references cited):**

1. **Sensor register/unregister retry (P3, device-specific crash).** SDL3's
   `SDLSensorManager.java` serializes `registerListener`/`unregisterListener` and
   retries up to 3 times (1 ms sleep) on `java.util.ConcurrentModificationException`,
   which Android 16 / Samsung Tab S9 Ultra throw from inside `SensorManager`.
   SDLop called both raw from `onResume`/`onPause` — an uncaught CME there kills
   the app. Now `registerSensorListener`/`unregisterSensorListener` in
   `SDLOPActivity.java` are `private static synchronized` with the same ≤3-retry
   loop. Static methods (not a nested `SDLSensorManager` instance) keep the
   build-tools 30.0.3 `d8` `MethodParameters` workaround intact.

2. **DISPLAY thread priority (P3, latency).** SDL3's `SDLMain` runnable sets
   `Process.setThreadPriority(Process.THREAD_PRIORITY_DISPLAY)` before entering
   native main. `NativeMainRunner.run()` now does the same, best-effort in
   try/catch — lower input-to-render latency for a tilt-driven overlay.

3. **Display orientation bridge (P2 feature gap, previously deferred).** SDL3:
   `SDLActivity.getNaturalOrientation()` infers natural orientation from
   `Display.getRotation()` + `Configuration.orientation`; `surfaceChanged`/init
   report `(natural, rotation°)`; `SDL_android.c` `onNativeRotationChanged`
   (:1226–1256) maps natural-LANDSCAPE ⇒ `rotation += 90`, then `%360` →
   0/90/180/270 ⇒ PORTRAIT/LANDSCAPE/PORTRAIT_FLIPPED/LANDSCAPE_FLIPPED, else
   UNKNOWN, and fires `SDL_EVENT_DISPLAY_ORIENTATION`. Ported end-to-end:
   - Java `getNaturalOrientation()`/`getCurrentRotation()` (same inference),
     reported from `onCreate` (before `nativeThread.start()`, so the value is
     visible to `main` via the thread-start happens-before edge) and from
     `surfaceChanged` (fires on rotation because `orientation` is in
     `configChanges` → no recreation, but the surface relayouts).
   - New JNI `nativeSetDisplayOrientation(int,int)` stores both values in
     `_Atomic int` fields (release) and pushes `SDLOP_ANDROID_EVENT_ORIENTATION`.
   - `android_Init` acquire-loads them (UNKNOWN natural defaults to PORTRAIT),
     seeds `SDLOP_AddDisplay`, and applies the orientation; the event pump
     recomputes via `android_ComputeOrientation()` — byte-for-byte SDL3's
     mapping. SDLop's `SDL_DisplayOrientation` enum order matches SDL3's Java
     constants, so no translation table is needed.
   - New `SDLOP_SetDisplayOrientation()` in `src/SDL_video.c` fires
     `SDL_EVENT_DISPLAY_ORIENTATION` (new value in `data1`) only when the
     orientation actually changes. Only the main thread mutates
     `SDLop_Display`; the atomics make the init-time read race-free.

**Studied but deliberately not ported** (larger state machines whose failure
modes I can't exercise without a device/emulator; SDLop's simpler lifecycle is
currently correct for its single-window, process-persistent-main design):
- `handleNativeState()` dedup state machine (RESUMED requires surface-ready &&
  (focus || multi-window) && `onResume` called; first ready starts `SDLThread`,
  later ones call `nativeResume()`).
- Multi-window `onStart`/`onStop` split (SDK ≥ 24) and `onDestroy` →
  `nativeSendQuit()` + `SDLThread.join(1000)` + `nativeQuit()` (SDLop's native
  loop intentionally outlives the Activity).
- `mBrokenLibraries` load guard, `SDL.loadLibrary` ReLinker fallback, and the
  overridable `getLibraries`/`getMainFunction`/`getArguments` extension points.
- `SDLSurface.surfaceChanged` reporting display size + `densityDpi/160` +
  refresh rate (SDLop's display bounds/modes are still static — deferred above).
- `onApplyWindowInsets` (SDK ≥ 30) — `SDLOP_ANDROID_EVENT_INSETS` pump case
  remains a documented no-op with no Java producer.

**Verification:** all 50 Android TUs compile clean (`-Wall -Wextra
-Werror=implicit-function-declaration`, 0 errors / 0 warnings) against the NDK
header stubs; `android_vulkan_window.c` (Android) and `keyboard_demo.c` +
`src/SDL_video.c` (desktop) compile clean; `nm` confirms
`Java_io_driftkeys_sdlop_SDLOPActivity_nativeSetDisplayOrientation` and
`SDLOP_SetDisplayOrientation` are exported; the Java `native` declaration list
and the `JNI_FN(...)` implementation list match exactly (12 natives, `comm`
diff empty). **No JDK/NDK/emulator in this environment: the Java changes are
verified by full-file review + the native-symbol cross-check only.**

## Fifth pass (2026-12-01) — what else is safe to copy from SDL3

Follow-up to the fourth pass: a systematic sweep of the remaining SDL3 Android
surface for patterns that are *safe* to port (small, additive, no state-machine
risk) versus ones that are not. Reference files re-fetched from `main`;
`SDL_androidevents.c` now lives in `src/video/android/` (moved from
`src/core/android/`).

**Ported (all high-confidence):**

1. **Touch fidelity from `SDLSurface.onTouch` (:353–420) — P2 stuck-finger fix.**
   SDL3's loop reports only the `actionIndex` pointer for
   `ACTION_POINTER_DOWN/UP`, but **every** pointer for all other actions —
   including `ACTION_CANCEL`. SDLop's `handleTouch` sent CANCEL to one finger
   only, so when the system takes over a gesture (back swipe, notification
   shade) the remaining fingers stayed down in SDL's touch state — stuck keys
   for an on-screen keyboard. `handleTouch` now has SDL3's exact loop shape
   (behavior for DOWN/UP/MOVE/POINTER_* is unchanged; CANCEL/UP now reach all
   pointers). Also copied SDL3's pressure clamp (`getPressure()` may exceed
   1.0 on some devices). The native pump already mapped
   `ACTION_CANCEL → SDL_EVENT_FINGER_CANCELED` per finger, so no C change.

2. **Library-load guard from `SDLActivity.mBrokenLibraries` (:418–470) — P3
   crash-path UX.** A missing/ABI-mismatched `.so` previously died with
   `ExceptionInInitializerError` from the static `System.loadLibrary`. Now the
   static block catches `UnsatisfiedLinkError`, records the message, `onCreate`
   shows SDL3's "error occurred… reinstall" AlertDialog with an Exit button and
   returns before creating any view/listener/thread, and the four lifecycle
   callbacks that call native unconditionally (`onPause`, `onResume`,
   `onDestroy`, `onWindowFocusChanged`) skip native when broken — SDL3 guards
   the same callbacks. Surface/touch/sensor callbacks cannot fire (nothing was
   created/registered). Deliberate adaptations: no ReLinker fallback (external
   dependency; SDLop ships one small `.so`), no `nativeGetVersion` handshake
   (no version plumbing), and the dialog's `OnClickListener` is a **static
   nested class with an explicit Activity field** — SDL3's anonymous listener
   would trip the build-tools 30.0.3 d8 `MethodParameters` NPE.

3. **App lifecycle events from `SDL_androidevents.c` (:113–177) — P3 spec
   gap.** SDLop's enum and `SDL_main.c`'s immediate-dispatch watch
   (`should_dispatch_immediately`) already supported
   `SDL_EVENT_{WILL,DID}_ENTER_{BACKGROUND,FOREGROUND}`, `SDL_EVENT_LOW_MEMORY`
   and `SDL_EVENT_TERMINATING`, but the Android backend never emitted them.
   Copied SDL3's exact mapping into the existing pump cases:
   - PAUSE → `WILL_ENTER_BACKGROUND` + `DID_ENTER_BACKGROUND` (SDL3
     `Android_OnPause` fires both back-to-back; Android has no "will" hook).
   - RESUME → `WILL_ENTER_FOREGROUND` + `DID_ENTER_FOREGROUND`.
   - final DESTROY → quit, then `TERMINATING` (SDL3 `Android_OnDestroy` order).
     Deliberate divergence: no `SDL_FlushEvents` first — SDLop's poll-style
     apps still need the preceding `WINDOW_HIDDEN` to quiesce the renderer.
   - New `onTrimMemory` override → `nativeLowMemory` JNI →
     `SDLOP_ANDROID_EVENT_LOWMEMORY` → `SDL_EVENT_LOW_MEMORY` (SDL3 reports
     every trim level). New `android_SendAppEvent()` helper = SDL3's
     `SDL_SendAppEvent` (data-less event; `SDL_PushEvent` stamps the timestamp).

**Examined and deliberately NOT copied (unsafe or needs deferred groundwork):**
- `handleNativeState()` dedup state machine, multi-window `onStart`/`onStop`,
  `onDestroy` quit+join — SDLop's lifecycle is intentionally simpler
  (process-persistent main loop); porting SDL3's machine is a behavioral
  rewrite that needs a device to validate.
- ReLinker loader fallback (external dependency) and C/Java version handshake
  (needs version plumbing on both sides).
- Java-side touch normalization (`getNormalizedX` = x/view width) and
  per-device `touchDevId` — depends on correct window-pixel-size reporting,
  which is still deferred with the display-bounds work.
- Mouse/stylus/pen tool-type routing in `onTouch` — SDLop has no mouse/pen
  backend path; treating them as fingers is the current documented behavior.
- Historical motion samples — **not actually an SDL3 pattern** in
  `SDLSurface.onTouch` (verified: no `getHistorical*` there); nothing to copy.
- `onApplyWindowInsets` producer — the pump's INSETS case is still a
  documented no-op; a producer without a consumer adds nothing.
- Display size/density/refresh reporting in `surfaceChanged` — touches
  `desktop_mode`/`fullscreen_modes` internals (the deferred display work).
- Clipboard, IME/`SDLInputConnection`, GL/EGL, dialogs, power, haptics,
  filesystem paths — whole feature backends, out of scope for pattern copying
  (clipboard additionally needs UI-thread callable care).

**Verification:** all 50 Android TUs compile clean (0 errors / 0 warnings,
same flags as prior passes; NDK stubs recreated after the sandbox dropped
`build-audit/` again). Round-5 changes are Android-only files, so desktop
builds are unaffected. Java `native` declarations match the **compiled** JNI
symbols exactly (13 natives, `nm` cross-check); `sdlop_android.o` references
`SDL_PushEvent`. **No JDK/NDK/emulator: Java verified by full-file review +
symbol cross-check only.**

## Sixth pass (2026-12-01) — fill the input + display-data gaps (no root)

Follow-up to the capability assessment: mouse, physical keyboard and stylus now
work through the Java bridge **without root** (the evdev path remains the
root-only alternative), and display data is live instead of static. All four
subsystems reuse SDLop's existing shared send APIs and follow SDL3's Android
patterns. New JNI: `nativeMouse`, `nativeMouseWheel`, `nativePen`, `nativeKey`,
`nativeSetDisplayMetrics` (18 natives total). New ring events: `MOUSE`,
`MOUSE_WHEEL`, `PEN`, `DISPLAY_METRICS` (`KEY` repurposed from a no-op).

**1. Mouse (`SDLSurface.onTouch` tool routing + `SDL_androidmouse.c`).** Java
routes `TOOL_TYPE_MOUSE` events (touch path *and* `onGenericMotionEvent`:
hover move/enter/exit, `ACTION_BUTTON_PRESS/RELEASE`, `ACTION_SCROLL`) to
`nativeMouse`/`nativeMouseWheel`. The pump's `android_HandleMouse` is SDL3's
`Android_OnMouse`: it diffs the button state into press/release (works across
Android variants that report buttons as DOWN/UP, BUTTON_PRESS/RELEASE or
HOVER_ENTER/EXIT), maps PRIMARY→LEFT, SECONDARY→RIGHT, TERTIARY→MIDDLE,
FORWARD→X1, BACK→X2, and registers the global mouse (id 0) on first input.
Wheel via `AXIS_VSCROLL`/`AXIS_HSCROLL`. Surface pixels == window pixels on
Android, so coordinates pass straight to the window-relative mouse API. The
shared layer's touch→mouse synthesis still applies to fingers; a real mouse now
produces genuine `SDL_EVENT_MOUSE_*` with all buttons + wheel + hover.

**2. Physical keyboard (`SDL_androidkeyboard.c`).** Ported SDL3's full
Android-keycode→SDL-scancode table verbatim into
`src/video/android/sdlop_android_keymap.h` (281 entries; every scancode exists in
SDLop's `SDL_scancode.h`). `TouchSurfaceView.onKeyDown/onKeyUp` → `nativeKey` →
`android_HandleKey` → `SDLOP_SendKeyboardKey`, which also emits text through the
active keymap when text input is on (so no separate IME is needed for physical
keys). Registers the global keyboard (id 0) on first input. **Repeat handling:**
Wayland/X11 always pass `repeat=false` and rely on SDLop's internal repeat
(active on Android because raw input is off); Android *also* sends OS auto-repeat
(`repeatCount>0`), so `handleKey` consumes those and forwards only the initial
press/release — avoiding double repeats. **Back** keeps Android's default
(finish → native quit), matching SDL3 with `SDL_ANDROID_TRAP_BACK_BUTTON` unset.

**3. Stylus/pen (`SDLSurface.onTouch` pen branch + `SDL_androidpen.c`).** Java
routes `TOOL_TYPE_STYLUS`/`ERASER` (touch + hover) to `nativePen` with SDL3's
exact button-state encoding (`getButtonState()>>4` for barrel buttons, bit 0 =
stylus tip / bit 30 = eraser tip, middle → button 3) and `SDL_PEN_DEVICE_TYPE_DIRECT`.
The pump's `android_HandlePen` is SDL3's `Android_OnPen`: register the pen by
handle (`pointer_id+1`) on first sight, send motion + pressure axis, diff barrel
buttons against `SDLOP_GetPenStatus`, and map action to proximity (hover
enter/exit) and touch (down/up, eraser-aware). Now produces real
`SDL_EVENT_PEN_*`. Like SDL3's own Android port, only the pressure axis is
reported (tilt/rotation/distance are a TODO upstream too).

**4. Display data (`SDL_androidvideo.c` / `SDLSurface.surfaceChanged`).**
`surfaceChanged` now reports size + `densityDpi/160` + `Display.getRefreshRate()`
via `nativeSetDisplayMetrics`. New shared helper `SDLOP_SetDisplayDesktopMode()`
updates the desktop mode (size/refresh), bounds and content scale, keeps the
single fullscreen mode in sync, reflows bounds, and fires
`DESKTOP_MODE_CHANGED`/`CURRENT_MODE_CHANGED`/`CONTENT_SCALE_CHANGED` (SDLop has
no `DISPLAY_RESIZED` event — mode-changed is the signal, as in SDL3). The pump
also keeps the window's `display_scale` in sync and fires
`WINDOW_DISPLAY_SCALE_CHANGED`. So `SDL_GetDisplayBounds`,
`SDL_GetCurrentDisplayMode`, `SDL_GetDisplayContentScale` and
`SDL_GetWindowDisplayScale` are now truthful and stay correct across rotation
and density changes (previously static 1.0 scale / 60 Hz / stale bounds).

**Still deferred (documented, not guessed):**
- **Relative mouse mode** — needs API 26 `requestPointerCapture` +
  `AXIS_RELATIVE_X/Y` (SDL3's `SDLGenericMotionListener_API26/29`); absolute mouse
  is fully ported, relative is the one remaining mouse extra.
- **IME / on-screen keyboard / text composition** — `SDLInputConnection` /
  `SDLDummyEdit` is a whole feature backend; physical-key text works via the
  keymap, but soft-keyboard composition is not bridged.
- **Pen tilt/rotation/distance axes** — SDL3's Android port only sends pressure.
- **Multi-display / hotplug / HDR headroom / full mode list** — SDL3's Android
  Java also presents a single display; these need `DisplayManager` plumbing.
- Per-device mouse/keyboard IDs — SDL3 uses the single default device on Android
  too; matched (id 0), not a gap.

**Verification:** all 50 Android TUs compile clean (0 errors / 0 warnings, same
flags; NDK stubs + Vulkan headers recreated after the sandbox dropped
`build-audit/` again); desktop `src/SDL_video.c` and both demos
(`android_vulkan_window.c`, `keyboard_demo.c`) compile clean. Java `native`
declarations match the **compiled** JNI symbols exactly (18, `nm` cross-check);
the pump references every expected `SDLOP_Send*`/`SDLOP_Add*`/pen helper, and
`SDLOP_SetDisplayDesktopMode` is exported. **No JDK/NDK/emulator: Java verified by
full-file review + symbol cross-check only.**

## Seventh pass (2026-12-01) — copy the remaining parts (IME, relative mouse, HDR)

The three subsystems the sixth pass deferred are now ported from SDL3's Android
Java + native, adapted to SDLop's existing device-hook model. New JNI natives:
`nativeMouseRelative`, `nativeSetHDRHeadroom`, `onNativeScreenKeyboardShown`,
`onNativeSoftReturnKey`, `onNativeKeyboardFocusLost` (Activity, 23 total) and
`nativeCommitText`, `nativeGenerateScancodeForUnichar` (`SDLOPInputConnection`,
2). New native→Java upcalls: `showTextInput(IIIII)Z`, `hideTextInput()V`,
`setRelativeMouseEnabled(Z)Z`. New ring event: `MOUSE_RELATIVE`. Two new device
hooks added to the core: `HasScreenKeyboardSupport` / `ScreenKeyboardShown`
(`SDL_HasScreenKeyboardSupport` / `SDL_ScreenKeyboardShown` now dispatch to them
instead of returning a hardcoded `false`).

**1. IME / on-screen keyboard / text composition (`SDLInputConnection` +
`SDLActivity.showTextInput` + `SDL_androidkeyboard.c`).** New
`SDLOPInputConnection.java` is a faithful port of SDL3's `SDLInputConnection`
(`BaseInputConnection` + `EditText` editable): `commitText`/`setComposingText`
diff the editable against the last committed string and forward the change via
`nativeCommitText` (→ `SDL_SendKeyboardText` → `SDL_EVENT_TEXT_INPUT`) plus
simulated scancodes via `nativeGenerateScancodeForUnichar` so key-listening apps
also see input; `deleteSurroundingText` synthesizes backspaces (the libsdl
bug-2265 workaround); Return optionally hides the IME
(`SDL_HINT_RETURN_KEY_HIDES_IME`). Like SDL3's current implementation, composing
text is committed directly (no separate composition buffer), so
`ClearComposition` is a no-op. **Design difference from SDL3:** the
InputConnection is hosted **directly on the SurfaceView**
(`onCreateInputConnection` + `onCheckIsTextEditor`) rather than a separate
`SDLDummyEdit` view — no view-hierarchy restructuring, lower risk. The device
hooks `StartTextInput`/`StopTextInput` (which SDLop already had, previously
unwired) call the Activity via JNI upcalls; the Activity posts
`InputMethodManager.showSoftInput`/`hideSoftInputFromWindow` to a main-looper
`Handler` (the upcalls run on the JVM-attached native main thread).
`StartTextInput` builds the Android `InputType` from the text-input properties
exactly as SDL3's `Android_ShowScreenKeyboard` does (text/name/email/username/
password/number variants, capitalization, autocorrect, multiline), honoring the
explicit `SDL_PROP_TEXTINPUT_ANDROID_INPUTTYPE_NUMBER` override.
`onNativeScreenKeyboardShown` flips an atomic read by `ScreenKeyboardShown`.
`onKeyPreIme` BACK → `onNativeKeyboardFocusLost` → `SDL_StopTextInput`. The
x/y/w/h pan&scan region is passed but unused (no separate editor view to move);
`UpdateTextInputArea` is a documented no-op.

**2. Relative mouse mode (`SDLActivity.setRelativeMouseEnabled` +
`SDLSurface.onCapturedPointerEvent`).** The `SetWindowRelativeMouseMode` device
hook (previously a `NULL` slot) calls `setRelativeMouseEnabled`, which
requests/releases pointer capture on the SurfaceView (API 26+) on the UI thread
and returns `false` below API 26 (so `SDL_SetWindowRelativeMouseMode` reports
unsupported and rolls back). Captured events arrive in `onCapturedPointerEvent`
with relative deltas on `AXIS_RELATIVE_X/Y` → `nativeMouseRelative` →
`MOUSE_RELATIVE` → `SDLOP_SendMouseMotion(SDLOP_NO_POS, SDLOP_NO_POS, x, y)`.
While relative mode is on, the absolute mouse handler skips motion (buttons
still flow) so the cursor isn't jumped by absolute coordinates. (SDL3's
`SDLGenericMotionListener_API26/29` Java files 404 upstream; this is written from
the Android API with SDL3's architecture.)

**3. HDR headroom (`SDLSurface.getEstimatedHDRHeadroom` /
`updateHDRHeadroom`).** `surfaceChanged` reports an estimated headroom via
`nativeSetHDRHeadroom`: API 35+ queries `Display.isHdrSdrRatioAvailable()` /
`getHdrSdrRatio()` (via reflection, since the project's compile SDK may predate
API 34); below that, 1.0 (HDR disabled). The native side sets the stock
`SDL_PROP_WINDOW_HDR_ENABLED/SDR_WHITE_LEVEL/HDR_HEADROOM` window properties and
fires `SDL_EVENT_WINDOW_HDR_STATE_CHANGED` only when the enabled flag or headroom
actually changes.

**Still deferred (documented, not guessed):**
- **Pen tilt/rotation/distance axes** — SDL3's Android port only sends pressure
  (parity, not a gap).
- **Multi-display / hotplug / full mode list** — SDL3's Android Java presents a
  single display too; needs `DisplayManager` plumbing beyond SDL3 parity.
- **IME pan&scan region** — the SurfaceView-hosted InputConnection does not move
  a separate editor view; `UpdateTextInputArea` is a no-op (the rect is still
  passed at `StartTextInput`).
- Long-standing out-of-scope gaps unchanged: GL/EGL, clipboard, filesystem
  paths, `SDL_OpenURL`, dialogs, power, haptics, insets producer.

**Verification:** all 50 Android TUs compile clean (0 errors / 0 warnings, same
flags); desktop `src/SDL_keynames.c` (the new hook dispatch) and both demos
compile clean. Java `native` declarations match the **compiled** JNI symbols
exactly for both classes (`nm` cross-check: 23 Activity + 2 InputConnection);
the three upcalls are exported and referenced by the pump/device hooks, and
`SDL_GetNumberProperty`/`SDL_GetBooleanProperty` resolve. **No JDK/NDK/emulator:
Java verified by full-file review + symbol cross-check only** — the IME
show/hide timing, pointer-capture delivery and HDR reflection need an on-device
smoke test before merge.
