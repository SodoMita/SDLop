# HarmonyOS / OpenHarmony support: what it would take

> **Status update:** implementation has started. The first pass (video driver,
> NAPI/ArkUI input, Vulkan/EGL, clipboard, platform defines, `if(OHOS)` CMake
> branch, evdev removal) is in `src/video/ohos/`, `src/core/ohos/` and
> `src/internal/sdlop_rawinput_stub_ohos.c`; what it covers and what it does not -
> including the fact that none of it has run on a device - is
> [harmonyos-status.md](harmonyos-status.md). This document remains the research
> record: toolchain, upstream comparison, packaging and the effort estimates.


**Status:** research record; first implementation pass landed 2026-12-23 (see the note above).
**Scope:** everything needed to add an `ohos` (HarmonyOS NEXT / OpenHarmony) platform
backend to SDLop, mapped against what this tree already does and against the
reference implementation that landed upstream.

---

## 0. TL;DR

1. **The reference port already exists upstream.** SDL3 gained a full
   HarmonyOS/OpenHarmony backend when `libsdl-org/SDL#16281` merged on
   **2026-09-15** (milestone **3.6.0**, +7518/−91 over 115 files, written by
   Ryan "icculus" Gordon, sponsored by Outfit7, tested on a Huawei Mate 80).
   That is exactly the source SDLop ports its other drivers from, so this is a
   **port job, not a from-scratch platform discovery job**. It is *not* in a
   released SDL yet — the newest tag is `release-3.4.22`, the same series
   SDLop's headers are generated from.
2. **Effort: roughly 2–3 weeks of focused work for a device-verified
   Vulkan+EGL+touch+keyboard build**, with a second tranche for clipboard,
   text input, power, gamepad and sensors. Upstream needed 77 commits for a
   library that also carries audio, camera, renderer and GPU APIs; SDLop's
   surface is much smaller (windowing + input) and the Android backend
   (`src/video/android/`, 2.2k lines) is a near-ideal template.
3. **The one genuinely hard part is not rendering, it is SDLop's headline
   feature.** Everything SDLop sells — the lock-free evdev worker, kernel
   timestamps, `SDLop_PollRawEvents`, `SDLOP_RAW_INPUT=1`, pointer lock —
   is built on `/dev/input/event*`. HarmonyOS apps run in a sandbox with no
   evdev access, on a kernel that is not Linux at all on Huawei devices
   (HongMeng). The input path has to be re-rooted in ArkUI's XComponent
   callbacks (absolute, UI-thread, not cross-thread-safe) plus
   GameControllerKit for peripherals. That is a design decision, not a
   coding task — see §4 and §14.
4. **Blocking prerequisites before any code:** an OpenHarmony SDK (free,
   ~2.3 GB, scriptable download — §10), a real Huawei device or a
   China-region emulator (`hdc` + a signing cert — §10/§11). There is no way
   to run the backend headlessly, so "green build" ≠ "works", which is the
   same trap the Android port documents in
   [android-status.md](android-status.md).

---

## 1. What the platform actually is

| Aspect | HarmonyOS NEXT / OpenHarmony | Contrast: Android |
|---|---|---|
| Kernel | HongMeng microkernel on Huawei phones; Linux on some OpenHarmony reference devices | Linux |
| libc | **musl** (NDK exposes ~1500 C symbols) | bionic |
| C++ runtime | LLVM libc++ (`libc++_shared.so` / `libc++_static.a`) | libc++ (NDK) |
| Compiler | Clang (Huawei "BiSheng" fork), target `aarch64-linux-ohos` (canonical `aarch64-unknown-linux-ohos`) | clang, `aarch64-linux-android` |
| Compiler predefines | `__OHOS__`, `__OHOS_FAMILY__` — **and, because the triple is `*-linux-ohos`, also `__linux__` and `__unix__`** | `__ANDROID__`, `__linux__` |
| App model | ArkTS (TypeScript variant) UIAbility + Node-API ("NAPI") bridge; native code is a `.so` loaded by the runtime | Java/Kotlin Activity + JNI |
| Native window | `XComponent` surface → `OHNativeWindow` (from a `surfaceId` or `OnSurfaceCreated`) | `ANativeWindow` from the SurfaceHolder |
| Vulkan WSI | `VK_OHOS_surface` / `vkCreateSurfaceOHOS` (extension 588, **not Khronos-ratified**) | `VK_KHR_android_surface` |
| GL | OpenGL ES 2/3 via EGL; desktop GL exists on the platform but upstream SDL disables it | GLES via EGL |
| ABIs | `arm64-v8a` (default), `armeabi-v7a`, `x86_64` | 4 ABIs incl. x86 |
| Toolchain entry | `$SDK/native/build/cmake/ohos.toolchain.cmake` → sets `CMAKE_SYSTEM_NAME=OHOS`, `OHOS=OHOS` | `android.toolchain.cmake` |
| Device tool | `hdc` (`hdc list targets`, `hdc install`, `hdc hilog`, `hdc shell`) | `adb` |
| Build/pack | `hvigorw assembleHap` → signed `.hap` | gradle → `.apk`/`.aab` |

Versions that matter right now (Dec 2026): HarmonyOS 5.0.4 = **API 16** (the
floor upstream SDL chose); OpenHarmony 6.0 Release = **API 20**
(SDK `6.0.0.47`); OpenHarmony 7.0-Release ships **API 26** components;
HarmonyOS 6.1.1 = API 24. SDL's CI pins command-line-tools **6.1.1.280**.

---

## 2. The upstream reference implementation (port inventory)

Files in `libsdl-org/SDL@main` (measured today), zlib-licensed, same
attribution style SDLop already uses for `src/video/android/*`:

| Upstream file | LOC | What it is | SDLop counterpart |
|---|---|---|---|
| `src/core/openharmony/SDL_openharmony.c` | 1222 | NAPI module registration, EntryAbility monkey-patching, window/system-bar calls, IME/text input, clipboard observer wiring, hilog | `src/core/android/sdlop_android_jni.c` (695) |
| `src/video/openharmony/SDL_openharmonyevents.c` | 574 | touch / mouse / UIInputEvent(axis) / key callbacks + `MapOHKeycodeToSDLScancode()` | `src/video/android/sdlop_android.c` + `sdlop_android_keymap.h` |
| `src/video/openharmony/SDL_openharmonyvideo.c` | 280 | device bootstrap + function table | `SDLop_android_device` table (`sdlop_android.c:756`) |
| `src/video/openharmony/SDL_openharmonyvulkan.c` | 174 | `libvulkan.so` load, `VK_OHOS_surface` probe, `vkCreateSurfaceOHOS` | `sdlop_android_vulkan.c` (76) |
| `src/video/openharmony/SDL_openharmonywindow.c` | 187 | single-window create/destroy, surface refresh | `sdlop_android_window.c` (86) |
| `src/video/openharmony/SDL_openharmonyclipboard.c` | 220 | `OH_Pasteboard_*` + UDMF plain-text records, observer for `SDL_EVENT_CLIPBOARD_UPDATE` | none on Android (stub) |
| `src/video/openharmony/SDL_openharmonykeyboard.c` | 93 | screen-keyboard show/hide, `SDL_TEXTINPUT_TYPE_*` → OHOS input-type map | `android_StartTextInput` et al. |
| `src/video/openharmony/SDL_openharmonymouse.c` | 76 | **all FIXME'd out**: no cursor, no relative mode | `android_SetWindowRelativeMouseMode` |
| `src/video/openharmony/SDL_openharmonyopengl.c` | 79 | EGL context create/swap | `src/video/sdlop_egl_dyn.c` (needs a lib-name fix, §6) |
| `src/main/openharmony/SDL_sysmain_{callbacks,runapp}.c` | 67+102 | dlopen `libmain.so`, `SDL_main` vs main-callbacks, `OnFrame` pump | `src/SDL_main.c` already has main callbacks |
| `src/filesystem/openharmony/SDL_sysfilesystem.c` | 91 | `OH_AbilityRuntime_ApplicationContextGetFilesDir()`, `assets://` | `src/SDL_userfolders.c` |
| `src/power/openharmony/SDL_syspower.c` | 46 | `ohbattery_info` | `src/SDL_power.c` |
| `src/locale/openharmony/SDL_syslocale.c` | 36 | locale from system prefs | — |
| `src/misc/openharmony/SDL_sysurl.c` | 34 | `SDL_OpenURL` via ability launch | — |
| `openharmony-project/**` | 35 files | ready-made ArkTS app template (EntryAbility.ets, Index.ets with `XComponent`, module.json5, build-profile.json5, hvigor config) | `android-project/` |
| `build-scripts/harmonyos-tool.sh` | — | build/install/launch/debug/log driver around `hvigorw`+`hdc` | — |
| `.github/actions/setup-harmonyos-toolchain/action.yml` | — | CI SDK download + cache recipe | — |

NDK libraries upstream links (from `SDL/CMakeLists.txt:1732-1862`):

```
core      libace_napi.z.so libace_ndk.z.so deviceinfo_ndk.z rawfile.z hilog_ndk.z ohcommonevent
filesystem ability_runtime
power     ohbattery_info
video     native_display_manager pasteboard udmf
camera    ohcamera ohimage image_receiver native_image native_buffer   (SDLop: no camera)
```

Headers it includes:
`<ace/xcomponent/native_interface_xcomponent.h>`,
`<native_window/external_window.h>`,
`<window_manager/oh_display_manager.h>`,
`<database/pasteboard/oh_pasteboard.h>`, `<database/udmf/udmf.h>`, `<database/udmf/uds.h>`,
`<rawfile/raw_file_manager.h>`, `<AbilityKit/ability_runtime/application_context.h>`,
`<BasicServicesKit/oh_commonevent.h>`, `<deviceinfo.h>`, `<hilog/log.h>`,
`<napi/native_api.h>`, `<js_native_api.h>`.

**Upstream's own "STILL TODO" list** (docs/README-harmonyos.md): message
boxes, assert, dialogs, **haptic**, HIDAPI, **joystick**, process, **sensor**,
storage, pen, `SDL_EVENT_DISPLAY_ORIENTATION`, orientation hint. Their
`CMakeLists.txt` literally wraps haptic/joystick/sensor in `if (False)`. So
the subsystems SDLop cares most about beyond windowing are precisely the ones
the reference port did **not** do — that is where SDLop's real work is.

---

## 3. Subsystem-by-subsystem gap analysis

| SDLop subsystem | OHOS mechanism | Reference status | SDLop work needed |
|---|---|---|---|
| Video driver skeleton (`SDLop_VideoDevice`) | one window == the XComponent surface | upstream has it | Port `android_*` device table; ~15 of the ~28 positional slots stay NULL |
| Surfaces / `SDL_GetWindowSurface` | `OH_NativeWindow` buffer queue (RequestBuffer/FlushBuffer) | **not done upstream** | Optional; Android branch also leaves it NULL. Real work if wanted |
| Vulkan WSI | `VK_OHOS_surface` + `vkCreateSurfaceOHOS` | upstream done | Port into `sdlop_ohos_vulkan.c`; SDLop resolves via its own `SDL_Vulkan_GetVkGetInstanceProcAddr()` path like Android (76-line file) |
| EGL / GLES | `eglCreateWindowSurface((EGLNativeWindowType)OHNativeWindow*)` | upstream done | Point `sdlop_egl_dyn.c` at `libEGL.so` on OHOS (§6); expose `EGL_GetDisplay/Config/WindowSurface` |
| Touch | `OH_NativeXComponent_Callback.DispatchTouchEvent`, `OH_MAX_TOUCH_POINTS_NUMBER`, tool type | upstream done | Port; feed SDLop's SPSC ring + eventfd instead of direct `SDL_Send*` |
| Keyboard | `OH_NativeXComponent_RegisterKeyEventCallback` + `OH_NativeXComponent_GetKeyEvent{Code,Action,Timestamp,DeviceId,SourceType}` | upstream done (modifier/lock state only since **API 20**) | Port + new `sdlop_ohos_keymap.h` (OH `KeyCode` → `SDL_Scancode`), mirroring the 303-line Android table |
| Mouse | `OH_NativeXComponent_RegisterMouseEventCallback` (abs x/y + buttons + hover) and `RegisterUIInputEventCallback` for wheel/axis | upstream done for basics | Port; SDLop must synthesize relative motion from absolute deltas |
| Raw input worker (`sdlop_evdev_*`) | **none** — no `/dev/input` in the app sandbox | n/a | §4 — this is the design decision |
| Pointer lock / relative mode | no NDK API upstream used; `multimodalinput` has pointer style / `OH_Input_GetPointerLocation` (API 20+), ArkTS `pointer.setPointerVisibleSync` | upstream left it FIXME | Either implement "software" relative mode (warp-less delta accumulation, like SDLop's console drivers) or report unsupported |
| Text input / IME | ArkTS `inputMethod` controller driven over NAPI (upstream's approach), or the native IME C API (`inputmethod/include/inputmethod_*_capi.h`) | upstream done via NAPI | Port; map `SDL_TEXTINPUT_TYPE_*`/`SDL_CAPITALIZE_*` like `SDL_openharmonykeyboard.c` |
| Clipboard | `OH_Pasteboard_*` + UDMF; **reading needs `ohos.permission.READ_PASTEBOARD`, a *restricted* permission requiring an AppGallery Connect application** | upstream done | Port; document the permission asymmetry (write works, read may not) |
| Joystick / gamepad | `GameControllerKit` C API: `OH_GameDevice_GetAllDeviceInfos`, `OH_GameDevice_RegisterDeviceMonitor`, and **per-button / per-axis callbacks** (`OH_GamePad_ButtonA_RegisterButtonInputMonitor`, …) in `libohgame_controller.z.so` | **not done by anyone** | New backend: maintain per-device shadow state from callbacks, feed SDLop's `SDL_joystick.c`/`SDL_gamepad.c` layer. Biggest novel chunk |
| Sensors | sensors kit C API `<sensors/sensor/oh_sensor.h>` (`OH_SensorManager_*`), available since API 11 | upstream disabled | New backend replacing the JNI `SensorManager` bridge SDLop uses on Android — and it's a **C** API, so no bridge code |
| Haptics | vibrator C API in `multimodalinput` (`OH_Input_StartVibration`), since API 11 | upstream disabled | Optional; SDLop currently ships a dummy haptic backend |
| Power | `ohbattery_info` | upstream done | Port (small) |
| Filesystem / paths | `OH_AbilityRuntime_ApplicationContextGetFilesDir()` → `/data/storage/el2/base/files`; assets via `OH_ResourceManager_*` (`rawfile.z`) | upstream done | Port into `SDL_userfolders.c`/`SDL_filesystem.c`; SDLop has no iostream, so RawFile only matters for `SDL_GetBasePath()` |
| Display / HiDPI | `OH_NativeDisplayManager_*` (`native_display_manager`) | upstream reports 1 display | Port; density + `GetWindowSizeInPixels` |
| Fullscreen | `window.setSystemBarEnable([...])` over NAPI | upstream done | Port |
| Screen saver suspend | upstream has `SuspendScreenSaver` | done | Port or NULL |
| Locale | `oh_commonevent` + locale API | upstream done | Nice-to-have |
| `SDL_OpenURL` | ability start over NAPI | upstream done | Small |
| DBus bits | no DBus | — | Reuse the Android stub (`src/internal/sdlop_dbus_stub_android.c` → an `..._ohos.c` twin) |
| Dialogs / message box | none | not done | SDL_Unsupported(), same as Android |
| Logging | `OH_LOG_Print` (`hilog_ndk.z`), tag = bundle name | upstream done | Hook `src/SDL_log.c` |
| `SDL_GetPlatform()` | must return upstream's string, `"OpenHarmony"` | upstream done | **Also fixes a live bug**: today SDLop returns `"Linux"` on Android (§6) |

---

## 4. The design decision: what happens to SDLop's low-latency input claim

SDLop's README opens with a dedicated `/dev/input` worker thread, `epoll`,
kernel timestamps, callbacks on the worker thread, SPSC rings,
"~5–9 µs kernel-timestamp → your code". None of that survives the move to
HarmonyOS:

* Huawei phones run the **HongMeng** kernel — there is no evdev subsystem at
  all in the app's world.
* On OpenHarmony-on-Linux reference devices the evdev nodes do exist, but the
  **multimodal-input service** is the only reader (`MMI opens /dev/input
  through libinput`), and the app sandbox does not grant access.
* Input therefore arrives as **ArkUI XComponent callbacks**, which the docs
  state are **not cross-thread callable** ("上述接口不支持跨线程访问"), i.e.
  they fire on the ArkUI main thread, with already-composited, already
  accelerated, **absolute** coordinates and framework timestamps.

Realistic options, in the order I'd recommend deciding:

1. **Honest degradation (recommended for v1).** Ship window-system input only.
   `SDLOP_RAW_INPUT=1` returns a warning, `SDLop_RawInputAvailable()` → false,
   `SDLop_PollRawEvents()` → 0, and the README status row says
   "input via ArkUI callbacks; the evdev worker is not available on this
   platform". This is exactly how the Android row is worded for GL/clipboard
   today and keeps the "never mix input sources" invariant intact.
2. **Peripheral path via GameControllerKit (v2).** `OH_GamePad_*`/`OH_GameDevice_*`
   callbacks give device-level input that *bypasses* the window server, with a
   device id and per-button events. It is not raw (still service-routed, still
   callback-on-main-thread-ish) but it is the only way to get a gamepad, and it
   doubles as SDLop's joystick backend.
3. **Anything lower-level** (an MMI "input injection"/tap-at-source hook, an
   input HDI VDI) needs system permissions an app cannot have. Not viable.

Worth stating in the README: the *latency* claim can still be partly salvaged —
XComponent key events carry a timestamp (`OH_NativeXComponent_GetKeyEventTimestamp`)
and the SDLop ring/eventfd plumbing from the Android backend keeps the delivery
cost identical after the OS hands the event over.

---

## 5. Concrete traps in *this* tree (file:line, verified today)

The single biggest class of OHOS bugs will be **`__linux__` is defined**.
Everything that was correct for the Android port (bionic does *not* set
`SDL_PLATFORM_LINUX`, and SDLop guards much on `__linux__`) needs a second
look, because on OHOS `__linux__`, `__unix__` **and** musl semantics are all
true at once while the OS is not Linux.

1. `include/SDL3/SDL_platform_defines.h` — vendored from SDL 3.4.20, no
   `__OHOS__` handling at all. Upstream main does:
   `#if defined(__OHOS__) → #define SDL_PLATFORM_OPENHARMONY 1; #undef SDL_PLATFORM_LINUX`.
   Either hand-patch the generated file (it says "Do not edit by hand") or
   re-run `tools/gen_headers.py` against an SDL `main` checkout — the script
   takes a reference include dir as its argument, and
   `SDL_platform_defines.h` is already in its `HEADERS` list.
2. `src/internal/sdlop_portable.h:26` — `#if defined(SDL_PLATFORM_LINUX) ||
   defined(__linux__) || defined(__linux)` sets `SDLOP_PLATFORM_LINUX`, which
   then drives `SDLOP_HAVE_ICONV`, `SDLOP_HAVE_SHM_OPEN`, `SDLOP_HAVE_MEMFD_CREATE`
   fallbacks (the file already has an Android-specific comment at line 161 about
   exactly this class of bug). musl has `memfd_create`/`shm_open`, but verify
   with a real sysroot rather than assuming.
3. `src/internal/sdlop_internal.h:837` and the seven `__linux__` sites in
   `src/sensor/SDL_sensor.c` (76, 217, 235, 276, 395, 403, 726) — the Android
   port deliberately relaxed these to plain `__linux__` so evdev sensors
   compile. On OHOS that re-enables a sensor scanner that can never find a
   device. Need `#if defined(__linux__) && !defined(__OHOS__)` (plus a real
   sensors-kit backend, or explicit `SDL_Unsupported()`).
4. `src/SDL_thread.c` (32, 47, 214, 576, 690) and `src/SDL_atomic.c`
   (16, 31) — Linux-specific thread naming/priority paths. Check
   `pthread_setname_np` signature and `SDL_SetLinuxThreadPriority*` behaviour
   on musl; `tools/sdlop_api.txt:762-763` already exports those two.
5. `src/video/sdlop_egl_dyn.c:32` — `libname = "libEGL.so.1"`. OHOS ships
   `libEGL.so`. Fix by per-platform default (keep the `SDLOP_LIB_EGL` hint).
6. `src/SDLop_core.c:72` — `SDL_GetPlatform()` returns "Windows" / "Web" /
   **"Linux" for everything else**, i.e. Android apps that branch on the
   platform string already get the wrong answer today. Add `"Android"` and
   `"OpenHarmony"`; `tests/run_abi_check.sh` / the behaviour probes that assert
   on the string need updating.
7. `CMakeLists.txt:804` (`if(ANDROID)`) — the Android branch builds a closed
   source list, sets `SDLop_VIDEO_ANDROID=1`, links `m log android`, and
   `return()`s early (line ~927) so the huge desktop Linux section never runs.
   An `if(OHOS)` branch must be placed the same way, *before* the generic
   `find_package`/dlopen probing. Note `CMAKE_SYSTEM_NAME` is `OHOS`, so the
   existing `STREQUAL "Linux"` gates (1361 hidraw, 1657, 1845, 2179) correctly
   self-exclude — a nice property the Android branch does not have.
8. `CMakeLists.txt:120` — `SDLop_INPUT_BACKEND` (`epoll` default / `threads`).
   The `threads` variant uses `pthread_cancel` (`src/internal/sdlop_evdev.c:493,508`,
   `sdlop_evdev_worker.c:352`) which musl does not implement. Force/keep epoll
   and make the `threads` option a hard error on OHOS, as the Android comment
   at `src/SDL_thread.c:280` already explains for bionic.
9. `src/SDL_video.c:17-40` — `video_drivers[]` is a positional list
   gated by `#if SDLop_VIDEO_*`; add the `ohos` entry ahead of `dummy`, and
   consider whether `offscreen`/`dummy` should remain reachable (yes — they
   are SDLop's only headless test hooks).
10. Symbol discipline — `docs/naming-conventions.md` requires every
    cross-TU symbol to be prefixed. New files should be
    `src/video/ohos/sdlop_ohos*.c` with the singleton `sdlop_ohos`, functions
    `SDLOP_OHOS_*`, and an internal header `sdlop_ohos_internal.h`. The static
    archive shares a namespace with the host app; a bare `ohos_*` global is a
    link error waiting to happen.
11. `qsort_r` shim (`src/video/android/sdlop_android_compat.c`, prototyped
    under `__ANDROID__` in `sdlop_internal.h`) — musl has no `qsort_r` either.
    Expect to extend that guard to `__OHOS__`.
12. Header/API bookkeeping — if SDLop exposes any
    `SDL_GetOpenHarmony*` / `SDL_RequestOpenHarmonyPermission` /
    `SDL_PROP_TEXTINPUT_OPENHARMONY_INPUTTYPE_NUMBER` API, it must be added to
    `tools/sdlop_api.txt`, `tools/sdlop.sym`, and the API-subset check, or the
    ABI job fails. Precedent: the Android-specific functions were *stripped*
    from `include/SDL3/SDL_system.h` because SDLop does not implement them.

---

## 6. Build recipe (verified against upstream's docs and CI)

```bash
# SDK: OpenHarmony public SDK (no login, scriptable, ~2.3 GB)
#   https://repo.huaweicloud.com/openharmony/os/6.0-Release/ohos-sdk-windows_linux-public.tar.gz
#   sha256 a315834ac133625efc912bd078f3e2b2550868d04aef1b5aa4f9679c8b3c9d8e
#   extract ohos-sdk/linux/native-<ver>-linux-x64-<ver>-release.zip -> $OHOS_SDK_NATIVE
tar -zxf ohos-sdk-windows_linux-public.tar.gz
unzip -q ohos-sdk/linux/native-linux-x64-6.0.0.47-release.zip -d ohos-sdk/linux

cmake -S . -B build-ohos -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE=$OHOS_SDK_NATIVE/build/cmake/ohos.toolchain.cmake \
  -DOHOS_ARCH=arm64-v8a \
  -DOHOS_PLATFORM=OHOS \
  -DOHOS_STL=c++_shared \
  -DCMAKE_BUILD_TYPE=Release \
  -DSDLop_BUILD_TESTS=OFF -DSDLop_BUILD_EXAMPLES=ON
ninja -C build-ohos
```

Non-negotiable details, all of which have bitten someone:

* **Use the SDK's CMake.** The NDK ships CMake 3.16.5 with an `OHOS` platform
  module; a modern system CMake "does not recognize this platform at all"
  unless `Platform/OHOS.cmake` is copied in. SDLop's `cmake_minimum_required(VERSION 3.13)`
  is compatible.
* **`OHOS_ARCH` values are `arm64-v8a` / `armeabi-v7a` / `x86_64`** — same
  strings as Android, different toolchain file.
* **No versioned SONAME.** An OHOS `.so` inside a HAP must be exactly the name
  ArkTS loads; upstream hit a split-brain where two copies of libSDL3 loaded,
  and is fixing it by disabling the versioned-SONAME branch (upstream PR
  #17012, still open as of this writing) / setting
  `CMAKE_PLATFORM_NO_VERSIONED_SONAME=1`. SDLop builds a static archive plus
  one shared lib, so bake this into the `if(OHOS)` branch from day one.
* **`libGLESv3.so`, not `libGLESv2.so`**, even when the app asks for GLES 2.0
  (observed on a real phone).
* **EGL config must request 8/8/8/8 explicitly**; inheriting SDL2-style 3/3/2/0
  defaults gives `EGL_BAD_MATCH` on an RGBA8888 XComponent.
* **GLES shaders need `precision lowp float;`** — the emulator's desktop-GL
  path hides this, real devices do not.
* Autoconf-based dependencies need `ohos` added to `config.sub`/`config.guess`
  (upstream GNU config accepts `*-linux-ohos` since 2024); CMake projects need
  `if(OHOS)` handling. SDLop is pure CMake — fine.
* Rust-style extra: `--target=aarch64-linux-ohos` and the multiarch/normalized
  triple spellings differ (`clang -dumpmachine` says
  `aarch64-unknown-linux-ohos`); never hardcode one in a path glob.

---

## 7. App shell, entry point and threading model

An SDLop-based HarmonyOS app is **not an executable**. Upstream's flow:

1. ArkTS `EntryAbility.ets` (in a template project) is the entry point; it
   imports `libSDL3.so`.
2. A shared-library constructor registers a NAPI module; the runtime calls its
   `Init`, which hands ArkTS objects (ability, context, window stage) to C.
3. C "monkey-patches" `EntryAbility` with native-backed methods so no ArkTS
   logic is needed beyond the template.
4. `windowStage.loadContent('pages/Index')` loads `Index.ets`, which is one
   `XComponent` filling the window.
5. `OH_NativeXComponent_Callback.OnSurfaceCreated` → C now has an
   `OHNativeWindow`, and loads the app library (upstream: `libmain.so`), looking
   for `SDL_main` (thread + `exit()` on return) or the **main callbacks**
   (`SDL_AppInit`/`SDL_AppIterate`/`SDL_AppEvent`/`SDL_AppQuit`), driven from
   `OH_NativeXComponent_RegisterOnFrameCallback`.
6. Back/foreground, window focus and system bars are all NAPI/ArkTS windows
   calls marshalled onto the app thread through a **napi threadsafe function**.

For SDLop this means: `src/core/ohos/sdlop_ohos_napi.c` (the module +
threadsafefn plumbing), a `harmonyos-project/` template mirroring
`android-project/` 1:1, and — because SDLop already ported
`SDL_main_callbacks.c` into `src/SDL_main.c` — both entry styles are
available. Recommend promoting main callbacks as the documented path (upstream
strongly prefers it; the `SDL_main`-on-a-thread path is explicitly "at your own
risk").

**Thread rules to write into the backend's header comment:**

* XComponent NDK calls (get size, get touch/key/mouse event) must run on the
  thread that registered them.
* After `OnSurfaceDestroyed`, the `OH_NativeXComponent` and window pointers are
  dead — anything still using them is a wild pointer. Upstream needed a mutex
  around EGL surface teardown/recreation in a downstream port for exactly this.
* Event *posting* into SDLop's SPSC ring + `eventfd` wake (the Android pattern)
  is the safe way to cross from the ArkUI thread to the app thread; do **not**
  call `SDL_Send*` directly from a NAPI callback the way upstream does.

---

## 8. Rendering notes

* **Vulkan**: SDLop already dlopens `libvulkan.so` and only needs the platform
  surface call. `vkCreateSurfaceOHOS` + `VkSurfaceCreateInfoOHOS{sType, window}`
  and instance extensions `VK_KHR_surface` + `VK_OHOS_surface`. Two caveats:
  (a) `VK_OHOS_surface` is **not ratified** (extension 588) — the declarations
  live in `vulkan_ohos.h` behind `VK_USE_PLATFORM_OHOS`, and SDLop vendors no
  Vulkan headers today (it declares structs by hand, as
  `sdlop_android_vulkan.c` does — keep that style, no new dependency);
  (b) on Mesa-based OpenHarmony graphics stacks the swapchain layer requires
  the driver to advertise `VK_OHOS_native_buffer`, and the 0 A.D. HarmonyOS
  port reports "dark output and occasional GPU sync crashes on Maleoon GPU"
  with Vulkan — **GLES is the safer default for SDLop's first OHOS milestone.**
* **EGL/GLES**: SDLop's `sdlop_egl_dyn.c` covers it once the soname is right;
  the Android branch currently leaves `GL_*` NULL, so GL support on OHOS is a
  deliberate new feature (and the doc that lists Android's gaps says GL/clipboard/
  filesystem are still stubbed — don't repeat that here).
* **GL/VK offload threads** (`sdlop_gl_offload.c`, `sdlop_vk_offload.c`): these
  create their own context and make it current on a worker thread. With an EGL
  surface owned by the UI thread's XComponent that is a context-vs-surface
  affinity question; test `SDL_GL_MakeCurrent` from the offload thread against
  an `OHNativeWindow` early, it is the kind of thing that "works on the
  emulator, crashes on the phone".

---

## 9. Input API surface, in detail (for the joystick/sensor plan)

* `sensors/sensor/oh_sensor.h` + `oh_sensor_type.h` (`libnative_sensor` /
  `libohsensor`) — `OH_SensorManager_*`, subscribe + callback, since API 11.
  Direct C replacement for Android's `SensorManager` JNI bridge; SDLop's
  `SDL_sensor.c` expects `SDLOP_AddSensor`/`SDLOP_UpdateSensor`-style hooks, so
  the shape is familiar (and it removes the "root needed for evdev accel"
  caveat that the Android doc records).
* `multimodalinput/kits/c/input/oh_input_manager.h` (+ `oh_key_code.h`,
  `oh_axis_type.h`, `oh_pointer_style.h`) — device enumeration, key-state
  query (API 12), global hotkeys (API 14), pointer location (API 20), window
  pointer styles / custom cursors (API 22), and the vibrator C API (since API
  11) for `SDL_Haptic` rumble.
* `GameControllerKit/{game_device.h,game_pad.h,game_pad_event.h,game_controller_type.h}`
  (`libohgame_controller.z.so`) — `OH_GameDevice_GetAllDeviceInfos`,
  `OH_GameDevice_AllDeviceInfos_GetCount/GetDeviceInfo`,
  `OH_GameDevice_RegisterDeviceMonitor` for hot-plug, then **one registration
  call per control**: `OH_GamePad_LeftShoulder_RegisterButtonInputMonitor`,
  `OH_GamePad_LeftTrigger_RegisterAxisInputMonitor`, `OH_GamePad_ButtonA/...`,
  plus `OH_GamePad_*_RegisterHatButtonInputMonitor`-style DPAD entries. This is
  a callback-per-button design, *not* a poll-the-device design, so the SDLop
  backend needs a per-device shadow state block updated by callbacks and read
  by `SDLOP_JoystickUpdate`. Note the constraint "OpenHarmony only, CAPI only" —
  it is not in Huawei's HarmonyOS-facing docs, which raises the question in §14
  about whether HarmonyOS NEXT devices actually ship the .so.

---

## 10. CI design

Feasible headlessly, build-only (mirroring the existing `android` job at
`.github/workflows/ci.yml:1148`):

```yaml
  harmonyos:
    name: harmonyos-${{ matrix.abi }}
    runs-on: ubuntu-24.04
    strategy:
      matrix: { abi: [arm64-v8a, x86_64] }
    steps:
      - uses: actions/checkout@v5
      - name: Restore cached OHOS SDK
        uses: actions/cache@v4   # repo convention (ci.yml already uses v4)
        with:
          path: ${{ runner.temp }}/ohos-native
          key: ohos-sdk-6.0.0.47-${{ runner.arch }}
      - run: wget -q <huaweicloud url> -O $RUNNER_TEMP/ohos-sdk.tar.gz && echo "<sha256>  $RUNNER_TEMP/ohos-sdk.tar.gz" | sha256sum -c
      - run: tar -zxf ... && unzip -q native-linux-x64-6.0.0.47-release.zip
      - run: cmake -S . -B build-ohos -G Ninja -DCMAKE_TOOLCHAIN_FILE=... -DOHOS_ARCH=${{ matrix.abi }} ...
      - run: cmake --build build-ohos -j$(nproc)
      # assert libsdlop.a exists, contains no undefined SDL_/SDLOP_ symbols, and
      # that only OHOS-legal externs (OH_*, napi_*, OH_LOG_Print, EGL/OpenGL, libc) remain
      # — same "green build that linked nothing" guard the android job uses
```

Notes:

* The 2.3 GB SDK is the pain point; the `linux/native` zip alone (~700 MB) is
  what's needed for C cross-compiles, so `tar` + single `unzip` and cache it.
* Upstream sidesteps Huawei's login wall by mirroring
  `commandline-tools-*-${version}.zip` on `libsdl.org`
  (`.github/actions/setup-harmonyos-toolchain/action.yml`, version 6.1.1.280).
  SDLop either points at the same mirror (with permission) or uses the
  OpenHarmony public SDK, which needs no account.
* A second job can build the ArkTS shell headlessly: `hvigorw assembleHap`
  with Node ≥18 + a JDK, hvigor from `@ohos:registry=https://repo.harmonyos.com/npm/`,
  and the SDK laid out as `$OHOS_BASE_SDK_HOME/<fullApiVersion>/` (e.g. `26.0.0`,
  *not* `26`). Signing keys must be generated in DevEco Studio at least once
  (or via an openssl CSR + AppGallery Connect debug cert), so keep the CI job
  to *unsigned* HAPs — precedent exists (an AliceHub OHOS job builds
  `*-unsigned.hap` on ubuntu-latest).
* **No emulator in CI.** DevEco's phone/tablet emulator images are only
  downloadable from inside mainland China; Linux x86_64 host support exists but
  the images do not. Alternatives actually used by other projects: a real
  device over `hdc` (USB or `hdc tconn ip:port`), or **Oniro's OpenHarmony
  emulator / a Raspberry Pi 4B image** for the open-source variant — good for
  booting the OS, less good for ArkUI app input. Since then, maintained global
  QEMU options have appeared: the community
  [`harmony-contrib/ohos-qemu`](https://github.com/harmony-contrib/ohos-qemu)
  standard-system images and Eclipse Oniro's OpenHarmony 7.0 emulator
  (accepts unsigned HAPs; needs KVM/HVF - TCG software emulation is reported
  too slow to boot reliably, per the
  [`cargo-ohos` docs](https://lib.rs/crates/cargo-ohos)). DevEco's phone/tablet
  images remain gated behind mainland-China account whitelisting. Plan CI as
  compile+link+symbol
  gates, with a documented "device bench" checklist for behaviour, exactly as
  `docs/android-status.md` had to.

---

## 11. Validation plan (what can actually be proven here)

1. **Compile/link gates** (CI): static archive + shared lib build,
   `nm -u` filtered to an allowlist of `OH_*`/`napi_*`/`EGL*`/`vk*`/libc,
   ELF `e_machine` check per ABI (the android job already does this with a
   12-line python snippet).
2. **ABI/API gates**: `tests/run_abi_check.sh`, `tools/api_subset_check.sh`,
   `tools/api_exports_check.sh` must pass with the OHOS branch enabled;
   `SDL_GetPlatform()` expectations updated.
3. **Headless behaviour**: `SDL_VIDEODRIVER=dummy` / `offscreen` on an OHOS
   build to prove the event queue, keyboard/mouse state and surface code are
   platform-independent — SDLop already ships both drivers and offscreen EGL
   via the EGL device extension; check whether OHOS exposes
   `EGL_EXT_platform_device` (unknown; §14).
4. **On-device** (`hdc`): `hdc install` + `hdc hilog | grep <bundle>` for the
   port's own test log lines; screenshot/pixel readback for the
   `vulkan_clear`/`gl_triangle` examples; `hdc shell uitest`/`uinput -K` to
   inject keys and validate the scancode table (a downstream project used
   `hdc shell uinput -K` exactly to prove the XComponent-must-be-focusable
   bug).
5. **Focus trap regression**: an `XComponent` that is not focusable receives
   **no key events at all**. The template must set `focusable(true)` and
   `focusOnTouch(true)`, and a test must assert keydown arrives.

---

## 12. Packaging / repo layout proposal

```
CMakeLists.txt                    # new if(OHOS) branch, early return like ANDROID
cmake/                            # optional: OHOS Platform file fallback for system cmake
docs/harmonyos-status.md          # the "what is still stubbed" ledger, android-status.md style
harmonyos-project/                # ArkTS template shell (mirrors android-project/)
  AppScope/app.json5
  entry/src/main/cpp/CMakeLists.txt     # builds the example as libmain.so
  entry/src/main/ets/{entryability,pages}/*.ets
  entry/src/main/module.json5           # permissions, orientation, deviceType: phone|tablet|2in1
  build-profile.json5                   # signingConfig placeholder, OHOS compileSdkVersion
examples/harmonyos_vulkan_window/       # port of examples/android_vulkan_window
src/core/ohos/sdlop_ohos_napi.c         # NAPI module, threadsafe fn, window/IME/permission calls
src/video/ohos/sdlop_ohos.c             # device table, PumpEvents, ring+eventfd
src/video/ohos/sdlop_ohos_internal.h
src/video/ohos/sdlop_ohos_window.c
src/video/ohos/sdlop_ohos_vulkan.c
src/video/ohos/sdlop_ohos_opengl.c
src/video/ohos/sdlop_ohos_keymap.h
src/video/ohos/sdlop_ohos_events.c
src/video/ohos/sdlop_ohos_clipboard.c
src/joystick/ohos/sdlop_gamecontroller.c   # GameControllerKit backend
src/sensor/sdlop_ohos_sensor.c             # sensors kit C API
src/internal/sdlop_dbus_stub_ohos.c        # twin of the android stub
tools/ohos-tool.sh                         # thin hdc/hvigorw driver (port upstream's script)
```

README status-table row to add once it works:

```
| HarmonyOS / OpenHarmony (arm64-v8a): XComponent single window, Vulkan `VK_OHOS_surface`,
  EGL/GLES, touch, key, screen keyboard, clipboard-write | 🚧 … |
```

---

## 13. Phased plan

The ground rule the Android port set — and which this plan follows — is *no
placeholders that compile and report nothing*. Each phase ends with something
observed on a device.

| Phase | Deliverable | New code | Exit criteria |
|---|---|---|---|
| **P0 toolchain** | SDK fetch + `if(OHOS)` skeleton branch with the existing `dummy`/`offscreen` drivers only | ~150 lines CMake + CI job | `libsdlop.a` cross-compiles for arm64-v8a; CI green; symbol allowlist clean |
| **P1 window + render** | `sdlop_ohos*`: NAPI init, XComponent surface, Vulkan `vkCreateSurfaceOHOS`, EGL/GLES contexts, lifecycle | ~1.1k | `vulkan_clear` and `gl_triangle` produce a correct pixel on a Mate-class phone; resize/backgrounding/restore without a wild-pointer crash |
| **P2 input** | touch, key (with `sdlop_ohos_keymap.h`), mouse, wheel/axis; screen keyboard + text input; `SDL_EVENT_*` semantics | ~800 | Dear ImGui/Nuklear-style text entry works; injected keys via `hdc shell uinput -K` produce scancodes; multitouch pointer ids stable; README's "never mixes input sources" statement re-verified |
| **P3 platform services** | clipboard (write path; read behind the restricted permission), power, filesystem/pref path, `SDL_OpenURL`, locale, hilog | ~500 | Cross-app paste round-trip; battery percent plausible; `SDL_GetPrefPath()` writable with `fopen` |
| **P4 SDLop-specific value** | GameControllerKit joystick/gamepad backend, sensors-kit accelerometer/gyro, vibrator haptics | ~700–1200 | A USB/BT gamepad enumerates with hot-plug; tilt event stream matches an Android run |
| **P5 polish** | display orientation events, form factor (`SDL_GetDeviceFormFactor`), 2-in-1 windowing quirks, pointer style/relative mode, docs + `harmonyos-project` template + example, status-table row | ~400 | Documented parity matrix in `docs/harmonyos-status.md` |

Rough total: **~3.5–4.5k lines** of new C plus ~600 lines of ArkTS/JSON5
template and CI wiring. Phases P0–P2 are the interesting half and are largely
mechanical ports of upstream files listed in §2.

---

## 14. Open questions / risks (answerable, but not from here)

1. **Do we target HarmonyOS NEXT only, or also plain OpenHarmony?** Upstream
   says "you are actually targeting OpenHarmony even if you only ship to
   HarmonyOS phones", but `GameControllerKit` looks OpenHarmony-side, and
   Huawei's public NDK docs are the HarmonyOS contract. Need to enumerate what
   is actually in a HarmonyOS 5.0.4 sysroot vs an OpenHarmony 6.0 sysroot.
2. **API floor.** Upstream picked 16 (5.0.4) for commercial reach. SDLop
   benefits from API 20 (key modifier/caps-lock/num-lock state, pointer
   location) and API 22 (window pointer styles → real cursor control).
   Recommendation: floor 16 for the core port, feature-gate the API 20/22
   bits with `__OHOS_API__`-style runtime probes (upstream uses
   `OH_GetDeviceType()` from `<deviceinfo.h>` similarly).
3. **Does SDLop's offscreen/GPU-select tooling (`SDL_VIDEODRIVER=offscreen`,
   EGL device platform, `VK_EXT_headless_surface`) work on OHOS?** Unknown,
   and it decides whether any CI device-simulation is possible.
4. **Vulkan maturity on Maleoon GPUs** — the 0 A.D. port's "dark output and
   occasional GPU sync crashes" is the only field report I found; needs a
   device test before SDLop advertises OHOS Vulkan.
5. **`VK_OHOS_surface` is not Khronos-ratified** (ext 588, "Not ratified"
   status as of 2025-05-16): header availability depends on the SDK's Vulkan
   headers; SDLop's hand-declared-struct approach avoids the dependency, but
   the extension could still change.
6. **Clipboard read is a restricted permission** requiring a Huawei approval
   process per app. SDLop's clipboard tests must not assume read works.
7. **Threading**: the "XComponent NDK APIs are not cross-thread callable" rule
   interacts badly with SDLop's design instinct (do everything on a worker
   thread). If an app calls `SDL_CreateWindow` off the ArkUI thread, we need a
   marshalling story; upstream's threadsafe-function + mutex-guarded EGL notes
   suggest they hit this.
8. **Where does the HAP template live** in this repo, and do we take the
   Apache-2.0-licensed OpenHarmony sample ArkTS shell as a base (license
   compatibility with the zlib tree needs a note, unlike the pure zlib SDL3
   ports).
9. **Upstream churn**: 3.6.0 is unreleased (latest tag 3.4.22) and at least two
   OHOS fixes are still in flight (#17012 SONAME, plus the focusable-XComponent
   and system-bar fixes). Pin the port to a specific upstream commit and record
   it here — the tree currently records its SDL baseline only in the generated
   header banner ("generated from SDL 3.4.20 by tools/gen_headers.py") and the
   README, so an OHOS port sourced from `main` needs its own anchor.

---

## 15. Sources

* SDL3 OHOS port PR (merged 2026-09-15, milestone 3.6.0, +7518/−91, 115 files):
  <https://github.com/libsdl-org/SDL/pull/16281>
* Upstream HarmonyOS guide (platform truths, subsystem notes, STILL TODO):
  <https://github.com/libsdl-org/SDL/blob/main/docs/README-harmonyos.md>
* Upstream CMake OHOS branch / linked NDK libraries:
  `libsdl-org/SDL@main CMakeLists.txt:1732-1875`
* Upstream CI toolchain action:
  `libsdl-org/SDL@main .github/actions/setup-harmonyos-toolchain/action.yml`
* OpenHarmony NDK overview and CMake usage (musl libc, `ohos.toolchain.cmake`,
  `OHOS_ARCH`/`OHOS_STL`, `--target={arch}-linux-ohos`):
  <https://github.com/openharmony/docs/blob/master/en/application-dev/napi/ndk-development-overview.md>
* XComponent / NativeWindow / surface lifecycle and the cross-thread rule:
  <https://gitee.com/openharmony/docs/blob/master/zh-cn/application-dev/ui/arkts-common-components-xcomponent.md>
  and <https://www.seaxiang.com/blog/L0YaQT>
* NativeWindow C API:
  <https://github.com/rvaim/openharmony-docs/blob/master/en/application-dev/reference/apis-arkgraphics2d/capi-external-window-h.md>
* `VK_OHOS_surface` (extension 588, not ratified) and `vkCreateSurfaceOHOS`:
  <https://docs.vulkan.org/refpages/latest/refpages/source/VK_OHOS_surface.html>,
  <https://docs.vulkan.org/spec/latest/chapters/VK_KHR_surface/wsi.html>
* `VK_OHOS_native_buffer` requirement in OpenHarmony's swapchain layer (Mesa
  RADV/ANV): <https://github.com/sargunv/innkeeper/pull/366>
* Clang predefines `__OHOS__` / `__OHOS_FAMILY__`:
  `llvm/llvm-project clang/test/Preprocessor/ohos.c`; OHOS driver:
  `clang/lib/Driver/ToolChains/OHOS.cpp`
* Rust/CPython/DotNet platform handling (triple spelling, `CMAKE_SYSTEM_NAME=OHOS`,
  musl treatment): <https://doc.rust-lang.org/rustc/platform-support/openharmony.html>,
  <https://github.com/python/cpython/pull/162322>,
  <https://github.com/dotnet/runtime/blob/main/eng/native/configureplatform.cmake>
* OpenHarmony 6.0 release notes (API 20, public SDK package) and mirror URL:
  <https://github.com/openharmony/docs/blob/master/en/release-notes/OpenHarmony-v6.0-release.md>
* OpenHarmony 4.1 release notes (sensor/vibrator C APIs added, API 11):
  <https://github.com/openharmony/docs/blob/master/en/release-notes/OpenHarmony-v4.1-release.md>
* GameControllerKit C API: <https://github.com/openharmony/interface_sdk_c/tree/master/GameControllerKit>,
  <https://github.com/openharmony/game_game_controller_framework>
* Multimodal input / MMI reads `/dev/input` (why apps cannot):
  <https://github.com/sargunv/innkeeper/issues/310>
* XComponent focusable → key events (real-world bug + API 24 emulator note):
  <https://github.com/harmony-contrib/openharmony-ability/pull/86>
* Field reports from downstream ports:
  <https://github.com/joinother/0ad-harmonyos>,
  <https://github.com/wszqkzqk/PvZ-Portable/pull/508>,
  <https://github.com/TomorrowX6/AliceHub/pull/337>
