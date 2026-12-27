# HarmonyOS / OpenHarmony backend status

First implementation pass: `src/video/ohos/` + `src/core/ohos/`, the `if(OHOS)`
CMake branch, and the platform-definition changes that let the library build
without evdev. Design rationale, upstream comparison and the toolchain/CI plan
are in [harmonyos-research.md](harmonyos-research.md); this file is the list of
what exists, what does not, and what has **not** been run on a device.

> Ground rule, same as `docs/android-status.md`: nothing here is a placeholder.
> Every function either does the thing or refuses with an error that says why.
> The gap between "compiles" and "works" is stated explicitly in
> **Verification state** below, because it is the whole gap.

---

## Verification state: read this before trusting any of it

| Layer | Status |
|---|---|
| All 6 OHOS sources + the raw-input stub (30 files with the affected core) type-check against the platform's own headers | ✅ `tests/run_ohos_compile_check.sh` (host `gcc -c` to objects, `-Wall -Wextra`; OHOS-owned files `-Werror`-clean) |
| Host (non-OHOS) build unaffected by the `SDLOP_HAVE_EVDEV` split | ✅ same file list compiled without `__OHOS__` |
| The gate is CI-usable without the 2 GB SDK, and deterministic | ✅ `tools/fetch_ohos_headers.sh` pulls ~3.7 MB of headers at pinned revisions instead (and prefers an installed NDK when one exists); its probe must compile cleanly, so a wrong same-named header fails loudly instead of passing |
| Every symbol the OHOS branch references is defined within the branch | ✅ `tests/run_ohos_symbol_check.sh`: all 91 branch files host-compiled to objects, `nm` undefined-minus-defined empty for `SDLOP_*`/`SDL_*` (internal completeness only - the `OH_*` platform and libc symbols are what a real link resolves next) |
| Cross-compiled `.so` | ⚠️ auditor-reported only: a first real cross-build against the official OHOS 6.0.0.47 native SDK (`x86_64-linux-ohos`) compiled the tree after the B5–B8 fixes below; not reproduced here (no NDK in this environment, SDK hosts unreachable from the gate) |
| Linked `.so` (soname names, symbol availability) | ⚠️ same report: strict-linked (whole-archive, `--no-undefined`) against standard OHOS 6.0 libs into a 2.1 MB `.so`; the soname guesses in `target_link_libraries` still need an in-house reproduction |
| Anything on a device or emulator | ❌ **nothing** — no surface, no input, no frame, no pasteboard call has ever executed |

What makes the first two rows possible is `tools/fetch_ohos_headers.sh`: it finds
the platform headers rather than carrying them in this repository. Priority order
is an explicit `SDLOP_OHOS_HEADERS`, then an installed SDK/NDK sysroot
(`$OHOS_SDK_NATIVE/usr/include` and friends - i.e. a cross-build machine uses the
real thing), then a download of the public header repositories at pinned revisions
(`openharmony/interface_sdk_c`, ISC/BSD-3-clause, plus `KhronosGroup/EGL-Registry`
only if the host has no EGL) into `external/ohos-headers/`, which is gitignored
because it is a build cache. The SDK's repository layout differs from the include
paths its own headers use, so the tool resolves the include closure by compiling a
probe and copying what the compiler asked for, chosen by include path and the
including header's kit - never by basename alone, after `find | head -1` installed
filemanagement's `error_code.h` for arkui's and a probe that only checked for
missing files reported success over ~1,500 errors. The probe must now compile
cleanly and a stale cache that fails it is discarded and rebuilt: self-healing
instead of a manifest that goes stale, without the nondeterminism.

None of this substitutes for a link: the checks that catch a wrong `.so` name are
`nm -u` on a cross-built library, which needs the real NDK. The
symbol check additionally partial-links all 91 objects (`ld -r`), which
catches duplicate external definitions such as a platform header's
file-scope consts (finding B7 below) - a class `nm` diffing cannot see.
Neither host check substitutes for a real-sysroot compile+link (findings
B5/B6/B8), which is still missing from CI and is the first step to add
once a runner can cache the SDK.

---

## Real-SDK findings (audit addendum: B5–B8)

The first cross-build against the real OHOS 6.0.0.47 SDK found four blockers
that neither host gate can see; all four are fixed:

* **B5** — `SDL_timer.c` assigned musl's pointer-typed `pthread_t` to
  `SDL_ThreadID` uncast: a hard compile error. Fixed with an explicit
  `(SDL_ThreadID)(uintptr_t)` cast (the same shape `SDL_thread.c` already
  used); `SDL_timer.c` and `SDL_qsort.c` joined the compile gate's file list.
* **B6** — `sdlop_ohos_napi.c` included `<arkui/native/ui_input_event.h>`, a
  path that exists only in the header fetcher's private tree; real sysroots
  ship `<arkui/ui_input_event.h>`. The include is fixed, and the fetcher's
  probe was changed to the sysroot path so the gate stops masking this class.
* **B7** — `native_interface_xcomponent.h` defines file-scope `const`s with
  external linkage; every including TU emitted its own copy and the link
  failed with duplicates. `sdlop_ohos_internal.h` now forward-declares
  `OH_NativeXComponent` and only the napi TU includes the full header; the
  symbol check partial-links (`ld -r`) all branch objects to catch this class.
* **B8** — OHOS musl has neither `qsort_r` nor `pthread_setcanceltype`. The
  qsort fallback `SDL_qsort.c` already carried for wasi-libc now also serves
  `__OHOS__`, and the `pthread_setcanceltype` call is guarded out on
  `__OHOS__` alongside `__ANDROID__`.

## Input: the premise conflict, and how this backend handles it

SDLop's headline guarantee is raw input — an evdev worker that reads
`/dev/input` and delivers keys/mice/sensors with no window-system in the way.
**That is not possible on HarmonyOS, and this backend does not pretend
otherwise.** The multimodal-input service owns the device nodes
([innkeeper #310](https://gitee.com/openharmony-sig/innkeeper)), reading them
requires `ohos.permission.INJECT_INPUT_EVENT` or system-level grants, and on
Huawei devices the kernel is not Linux at all.

What was done instead:

* `src/internal/sdlop_rawinput_stub_ohos.c` implements the whole raw-input
  surface as honest refusals: `SDLop_RawInputAvailable()` → `false`,
  `SDLop_PollRawEvents()` → 0, `SDLop_RegisterRawEventCallback()` → an error
  naming the reason. `SDLop_GetRawInputStats()` still succeeds with zeroes, so
  an app that queries capability gets a truthful answer rather than a failure.
* `sdlop_portable.h` gained **`SDLOP_HAVE_EVDEV`** (`__linux__ && !__OHOS__`)
  rather than a new platform macro, because `__linux__` *is* defined on OHOS and
  the POSIX facilities gated on `SDLOP_PLATFORM_LINUX` (eventfd, pipe2,
  `pthread_setname_np`, `clock_nanosleep`) genuinely exist there. Only the
  kernel-ABI assumption is wrong, so only that is switched off. Sites converted:
  `sdlop_internal.h` (the `SDLOP_AddSensor`/`SDLOP_Evdev*` block — whose comment
  explicitly argues that Android should use real evdev, an argument that does not
  extend to OHOS), `src/sensor/SDL_sensor.c` (6 guards, including the
  `#ifndef __linux__` fallback that supplies the sensor-callback stubs).
* The evdev sources (`sdlop_evdev*.c`, `SDL_joystick_evdev.c`) are simply not in
  the OHOS source list, and `SDL_joystick_dummy_backend.c` is used instead — with
  the same note the Android branch carries about `SDLOP_JoystickPump()` having to
  exist or every consumer fails at link.
* `SDLop_INPUT_BACKEND=threads` is a `FATAL_ERROR` on this branch, not an ignored
  option: it selects between two evdev worker designs and neither exists.

Input therefore comes from ArkUI's XComponent callbacks only, moved across
threads through the same SPSC ring + eventfd used by the Android backend
(`SDLOP_OHOS_PushEvent` on the ArkUI thread, `ohos_PumpEvents` on the
application thread, wake counter drained *before* the ring for the ordering
reason documented in `android_PumpEvents`). No SDL call happens on the ArkUI
thread.

---

## What each file does

| File | Contents |
|---|---|
| `src/video/ohos/sdlop_ohos_internal.h` | ring element + state (refcounted `OHNativeWindow`, atomics, `event_fd`), module boundary |
| `src/video/ohos/sdlop_ohos.c` | device table, `ohos_PumpEvents`, all input translation, display from the display-manager C API |
| `src/video/ohos/sdlop_ohos_window.c` | one window, surface attach/detach/refresh, `OH_WindowManager_*` calls |
| `src/video/ohos/sdlop_ohos_vulkan.c` | `VK_OHOS_surface` → `vkCreateSurfaceOHOS` |
| `src/video/ohos/sdlop_ohos_opengl.c` | EGL window surface from the `OHNativeWindow` |
| `src/video/ohos/sdlop_ohos_clipboard.c` | pasteboard + UDMF read/write |
| `src/video/ohos/sdlop_ohos_keymap.h` | OH `KEY_*` → `SDL_Scancode` |
| `src/core/ohos/sdlop_ohos_napi.c` | NAPI module, XComponent callback wiring, soft keyboard, lifecycle |
| `src/internal/sdlop_rawinput_stub_ohos.c` | raw input: not available |

---

## Deliberate departures from upstream SDL3's OpenHarmony backend

Upstream (libsdl-org/SDL#16281, merged for 3.6.0) is the reference
implementation; SDLop's version is not a copy. Where they differ, the reason is
in the code, and these are the four that matter:

1. **Window-manager behaviour is C, not ArkTS.** Upstream round-trips system
   bars, screen-saver suspension and mouse-pointer changes through
   `CallJSChangeSysBars`-style threadsafe functions because its `oh_window.h`
   knowledge predates the C API. `OH_WindowManager_SetWindowStatusBarEnabled`,
   `...NavigationBarEnabled` and `...SetWindowKeepScreenOn` are `@since 15`, i.e.
   at the platform floor this backend targets, so
   `sdlop_ohos_window.c` calls them directly and the ArkTS side keeps only what
   genuinely has no C surface (soft keyboard, IME, lifecycle).
2. **No UIAbility prototype hijacking.** Upstream's `TakeOverUIAbility()`
   replaces the app's own `onForeground`/`onBackground`/`onDestroy` with native
   functions. Here the ArkTS side calls explicit exports (`onLifecycle`,
   `onWindowId`, `provideArkTSObjects`), so an app that already uses those hooks
   keeps working. The ArkTS contract still matches upstream's argument order for
   `provideArkTSObjects(ability, abilityManager, i18n, pointer, imeController)`,
   so one `EntryAbility.ets` can drive either library.
3. **Wheel/trackpad exists; upstream's mouse file is `#if 0`.** Upstream ships no
   mouse and no wheel. `OH_NativeXComponent_RegisterMouseEventCallback` +
   `RegisterUIInputEventCallback(ARKUI_UIINPUTEVENT_TYPE_AXIS)` are used here,
   with button-mask diffing in `ohos_HandleMouse` (ArkUI reports one button per
   event, SDL wants transitions) and the hover callback carrying no coordinates
   (documented, handled by `SDLOP_NO_POS`).
4. **Display metrics from C, before the first surface callback.** Upstream takes
   size/density from ArkTS. `OH_NativeDisplayManager_GetDefaultDisplay*` gives
   them at `ohos_Init`, so the display list is right immediately, and
   `SDLOP_AddDisplay` is called with a real orientation, density and refresh
   rate.

---

## Hooks left unwired on `SDLop_ohos_device`

Deliberately NULL, with the reason at each site in the code:

* `CreateWindowFramebuffer` / `UpdateWindowFramebuffer` /
  `DestroyWindowFramebuffer` / `SetWindowClearColor` — no software surface. That
  needs `OH_NativeBuffer` + `NativeWindowHandleOpt(SET_BUFFER_GEOMETRY)` and a
  `NativeWindowRequestBuffer`/`FlushBuffer` loop; `SDL_GetWindowSurface` will
  report that the driver cannot do software rendering. Vulkan and GLES are the
  render paths here.
* `GL_GetAttribute` — NULL, so `SDL_GL_GetAttribute` answers from what the app
  requested. This backend *forces* ES (`eglBindAPI(EGL_OPENGL_ES_API)`,
  `EGL_CONTEXT_CLIENT_VERSION` 3 falling back to 2), so a desktop-GL request is
  silently satisfied with ES; returning the truth here is a small follow-up that
  needs a device to check what Maleoon/Mali report.
* `GL_GetProcAddress` — NULL: the shared loader path (`sdlop_gl_offload.c`)
  resolves GL symbols, and its candidate list now tries `libGLESv3.so` first on
  OHOS because the NDK ships no `libGLESv2.so`.
* `Vulkan_GetPresentationSupport` — NULL = always supported (as on Android).
  Correct in form, *unproven in fact*: the 0 A.D. port reports Vulkan on Maleoon
  presenting black or losing GPU sync, which is why the GL path is the first
  milestone to verify.
* `SetWindowMouseGrab`/`SetWindowKeyboardGrab`, `SetWindowOpacity`,
  `SetWindowParent`, popups, `FlashWindow`, `HitTest`, `GetWindowBordersSize`,
  min/max/aspect — the single XComponent has no equivalent; left NULL so the core
  answers `SDL_Unsupported()`, which is the honest answer.
* `GetClipboardData` covers plain text only. HTML/URI records are read as nothing
  rather than half-parsed.
* Cursors entirely: `CreateCursor`, `ShowCursor`, `WarpMouse`, `CaptureMouse`,
  `GetGlobalMouseState` are all NULL. Pointer visibility and shape are properties
  of the ArkUI *node* (`OH_NativeXComponent_SetCursorPointerStyle`, plus the
  pointer-style APIs at API 20/22), and every one of them needs the component
  handle on the ArkUI thread — so it has to be a queued request, not a driver
  call. The visible consequence: `SDL_ShowCursor(false)` succeeds and the pointer
  stays where it is. Upstream's mouse file is `#if 0` and its `ShowCursor` returns
  false, so this is not a regression against the reference, just an honest gap.
* `AcceptDragAndDrop` — no drop target exists without an ArkTS node.
* Joystick/haptic/sensor/power — dummy backends. The real routes
  (GameControllerKit C API, `sensor/oh_sensor.h`, the vibrator C API, battery
  info) all exist as public C APIs in the SDK and are the phase-4 work in
  harmonyos-research.md §8; none of them is stubbed here.

---

## Things that would be easy to get wrong, and how they are handled

* **`timeStamp` units.** The OH touch/mouse/key timestamps have no documented
  unit or epoch (the SDK headers and Huawei's API docs are both silent), so
  none of them are used: the ring field stays 0 and `ohos_Handle*` stamps
  with `SDLOP_MonotonicNS()`. A device check has to compare raw values
  against a monotonic clock before they can be trusted - not something to
  guess at.
* **Logical units vs pixels.** XComponent coordinates are `vp`, the surface is
  `px`. `ohos_HandleResize` divides by `pixel_density` and reports both
  `SDL_EVENT_WINDOW_RESIZED` (logical) and
  `SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED` (surface), with
  `GetWindowSizeInPixels` returning the surface size. `SDL_GL_GetDrawableSize`
  and the web backend's behaviour both depend on this split being real.
* **Recreating after `SDL_Quit`.** The ring/eventfd/mutex are never destroyed
  (`ohos_Quit`'s comment says why: the ArkUI thread may still push), and
  `shutting_down` stops pushes so a late `SURFACE_*` cannot touch a deleted
  display.
* **Key repeat does not exist in this NDK.** `OH_NativeXComponent_KeyAction` has
  only `DOWN`/`UP`/`UNKNOWN` — no long-press/repeat enumerator (verified against
  `native_xcomponent_key_event.h`), so `repeat` is always false with the reason in
  the code. Whether a held key delivers repeated DOWN/UP pairs at all is a device
  question.
* **`OH_NativeXComponent_Callback` must be `static`** — the SDK stores the
  pointer and does not copy it. Both callback structs in `sdlop_ohos_napi.c` are
  function-scope statics with a comment, because getting this wrong looks like a
  surface that never arrives.
* **EGL config floor is 8/8/8/8.** `sdlop_ohos_opengl.c` forces alpha ≥ 8 after
  the PvZ-Portable report of `EGL_BAD_MATCH` on an 8/8/8/0 config, and calls
  `NativeWindowHandleOpt(SET_BUFFER_GEOMETRY)` before creating the surface since
  a size mismatch shows up as a black screen rather than an error.
* **A dead surface is retired before the window reference drops**
  (`SDLOP_OHOS_RefreshWindowSurface`), which is the ordering that avoids
  `EGL_BAD_NATIVE_WINDOW` (0x300B).
* **The module name.** `nm_modname` is `"SDL3"` by default (overridable with
  `SDLOP_OHOS_NAPI_MODULE_NAME`) because the drop-in promise means the shipped
  library *is* `libSDL3.so`, and the ArkTS import string must match it.
* **`return` from `SDL_main`.** The app thread parks forever instead of returning
  into ArkTS, per the crash report in PvZ-Portable PR #509.

---

## Known missing, in order of consequence

1. **A reproduced cross-build.** An external audit cross-built against the
   real 6.0.0.47 SDK and found B5–B8 (above); nothing in this environment has
   reproduced it. The first in-house signal is `cmake --toolchain` + `nm -u`,
   which will settle the `.so` name
   guesses in the OHOS `target_link_libraries` list (`libnative_window_manager.so`,
   `libpasteboard.so`, `libudmf.so`, `libnative_display_manager.so` are the
   plausible names; the SDK's `sysroot/usr/lib/<abi>/` is the authority).
2. **`src/main/ohos/`** — no `SDL_main` module. `SDLOP_OHOS_SetAppEntry()` and
   `SDLOP_OHOS_LaunchApp()` are the seam: the video driver starts the app thread
   on the first surface, but nothing registers the entry point yet, so an app must
   start its own thread today. Note the lifecycle bound this creates: the app
   thread parks forever after `SDL_main` returns (see the gotchas above) and
   `main_started` is once-per-process, so a destroy-to-recreate page cycle can
   never relaunch the app - any emulator lifecycle test has to live within one
   app-thread lifetime.
3. **The ArkTS template.** No `android-project/` equivalent (`ohos-project/`) with
   `EntryAbility.ets`, `module.json5`, `build-profile.json5` and the XComponent
   page. The exact calls the native side expects are enumerated in
   `sdlop_ohos_napi.c`'s exports.
4. **Clipboard update notification.** `OH_Pasteboard_Subscribe` needs a
   long-lived pasteboard object (this file creates one per call); without it a
   foreign clipboard change never produces `SDL_EVENT_CLIPBOARD_UPDATE`.
5. **Relative mouse mode.** Implemented against `OH_WindowManager_LockCursor`
   (`@since 22`, needs `ohos.permission.LOCK_WINDOW_CURSOR`) but compiled only
   when CMake's probe finds it — hence `SDLOP_OHOS_HAVE_LOCK_CURSOR`, and the
   compile check exercises that branch so it cannot rot.
6. **Orientation events.** `ohos_CurrentOrientation` is read at init; the display
   change listener (`OH_NativeDisplayManager_RegisterDisplayChangeListener`) that
   would fire `SDL_EVENT_DISPLAY_ORIENTATION` at runtime is not registered —
   upstream does register one, in its core module.
7. **Filesystem, power, locale, URL, dialogs.** Upstream has
   `src/filesystem/openharmony` (2903 lines), `src/power` (1592), `src/locale`
   (1332), `src/url` (1176). SDLop's OHOS branch uses the generic POSIX
   `SDL_filesystem.c`/`SDL_userfolders.c` for now, which will resolve to the wrong
   base path: `SDL_GetBasePath()` should be the resource dir via
   `OH_GetResourceFile`/`OH_AbilityRuntime_ApplicationContextGetFilesDir`, and the
   Android-style `assets://` question from harmonyos-research.md §5.6 is still
   open there too (`SDL_GetPlatform()` says `"OpenHarmony"` now; that was the
   cheap half of the same bug).
8. **CI job.** No `.github/workflows` entry yet. The object-level half exists
   (`tests/run_ohos_compile_check.sh`, `tests/run_ohos_symbol_check.sh` - no NDK
   needed); what remains is the plan in harmonyos-research.md §11 (SDK
   cross-compile + link + `nm -u` allowlist + ELF `e_machine`, unsigned HAP via
   `hvigorw assembleHap`, no emulator outside mainland China), which needs a
   cached SDK download before it is worth adding, and the runner cannot test
   behaviour.
9. **Tray, message boxes, `SDL_OpenURL`, permissions.** Tray is a dummy upstream
   too. `SDL_RequestOpenHarmonyPermission()` does not exist yet, which matters
   specifically for the restricted `READ_PASTEBOARD` grant: clipboard *reads* will
   fail with a permission error on any AppGallery build until both the API and the
   request path exist.

---

## How to check this work without an OHOS device

```sh
tests/run_ohos_compile_check.sh                 # type-checks every OHOS source
cc -fsyntax-only -std=gnu17 -D_GNU_SOURCE -Iinclude -Isrc \
   -Iexternal/ohos-headers src/video/ohos/sdlop_ohos.c
```

Everything else needs hardware. The cheapest useful device session, in order:
`hdc install` the example HAP, then confirm (a) a surface arrives and the window
gets a non-zero pixel size, (b) `SDL_EVENT_FINGER_*` coordinates land inside the
window, (c) a rotation produces RESIZED + PIXEL_SIZE_CHANGED +
DESKTOP_MODE_CHANGED with the density applied, (d) `SDL_GL_SwapWindow` returns
true and the frame is not black, (e) `hdc shell uinput -K` produces
`SDL_EVENT_KEY` with a scancode that matches the physical key. Each of those five
has a plausible way to fail that no amount of syntax checking reveals.
