# Android backend status: what still has to be built

2026-11-03. Scope: everything needed to call the x86_64 Android port of
SDLop "done", beyond the point reached in this session (`libsdlop.a` builds,
the shared library links clean, zero undefined `SDL_`/`SDLOP_` symbols).
A clean link is not feature parity. This document lists every subsystem that
is currently a stub, a dummy backend, an unwired hook, or an unverified
fallback, so none of them get mistaken for finished work later.

**Ground rule carried over from how this backend was built so far: when an
item below gets implemented, it must be a real Android-backed implementation
with the same functional depth as the matching Linux backend (full device
enumeration, live event delivery, correct hot-plug/lifecycle handling) — not
a placeholder that compiles and links but reports zero devices or silently
no-ops.** Sensors and joysticks were originally in that "report nothing on
purpose" state; both have since been switched to the **real** Linux evdev
backend (see below) rather than a separate stub, which is a stronger fix
than a placeholder, not a weaker one.

## Sensors and joysticks: now wired to the real evdev backend, not a stub

**Correction from earlier in this session:** this doc previously stated
evdev device nodes are "not reachable from an app sandbox" on Android. That
is not a hard rule — it is a DAC/SELinux permission question, not a kernel
interface difference. Android's `/dev/input/event*` nodes are the exact same
evdev character devices as desktop Linux (same kernel subsystem), and
whether a given process can open them depends on:

- the process's UID/group (root, or membership in the `input` group), and
- the device's SELinux policy (permissive, or an explicit allow rule for the
  app's domain).

Both are routinely true on an **eng/userdebug emulator image used for
development** (`adb root`, `adb shell setenforce 0` on non-production
builds), and both are false on an unrooted, Play Store-distributed
production device/APK. `sdlop_evdev.c`'s device scanner already treated "no
readable `/dev/input` devices" as a normal, handled outcome before Android
support existed (see its `"No readable /dev/input devices (need root or the
'input' group); falling back to window-system input"` message) — it was
built for exactly this permission-gated situation on desktop Linux too.

Given that, sensors and joysticks on Android now reuse `src/internal/
sdlop_evdev.c` and `src/SDL_joystick_evdev.c` verbatim — the same real
evdev-backed implementation Linux gets, not a port or a reimplementation:

- `src/internal/sdlop_internal.h`'s sensor guard changed from
  `#if defined(__linux__) && !defined(__ANDROID__)` to plain
  `#if defined(__linux__)`, so Android gets the real `SDLOP_AddSensor`/
  `SDLOP_EvdevSensor*` declarations instead of the inline no-op stubs.
- `src/sensor/SDL_sensor.c`'s matching seven guard sites were reverted from
  the `__ANDROID__`-excluding form back to plain `__linux__`, so the real
  function bodies (not the "not supported on this platform" stub) compile
  for Android too.
- `CMakeLists.txt`'s Android source list now includes
  `src/internal/sdlop_evdev.c` and uses `src/SDL_joystick_evdev.c` in place
  of `src/SDL_joystick_dummy_backend.c`.
- `src/internal/sdlop_rawinput_stub_android.c` (the thin pass-through added
  earlier this session) was deleted: `sdlop_evdev.c` now provides the real
  `SDLOP_RawInputInit/Quit/Pump/KeyboardAllowed/ResetPointerFrame`
  definitions, and keeping both would have been a duplicate-symbol link
  error.
- Verified: `src/SDL_joystick_evdev.c`'s header comment confirms "plain
  evdev ioctls (no libudev...)" — no extra runtime dependency beyond what's
  already linked (`android` for `AInotify`-equivalent calls isn't even
  needed; it's all POSIX `open`/`ioctl`/`inotify`/`epoll`, which bionic
  provides). No `SDLOP_THREADS_BACKEND` macro is defined for the Android
  target, so the default epoll-based worker is used, not the alternate
  per-device `pthread_cancel`-based design (good — bionic has no
  `pthread_cancel`/`pthread_setcancelstate` support at all, so that
  alternate backend would not have compiled on Android regardless).
- Rebuilt clean: `ninja` in `build-android-x86_64` succeeds end to end,
  the shared library still links with zero undefined `SDL_`/`SDLOP_`
  symbols (only legitimate `ANativeWindow_*`/`__android_log_print`/libc
  externs remain).

**What this does and doesn't get you:**

- On a rooted device, or an eng/userdebug emulator with `adb root` (+
  `setenforce 0` or a `chmod`/udev rule making the nodes world-readable),
  SDLop on Android now enumerates and reads real sensors and joysticks
  exactly like desktop Linux — full hot-plug, no missed events, the same
  code path, not a reduced reimplementation.
- On a normal production device or a Play Store-distributed APK (no root,
  enforcing SELinux, `untrusted_app` domain), `/dev/input` will not be
  openable and the evdev scanner falls back to "zero devices" exactly as
  designed — so shipping to real users without root still needs the NDK
  `ASensorManager` (sensors) / `InputDevice` + `InputManager
  .InputDeviceListener` via JNI (joysticks) backends as the real
  production-path answer. Since the immediate goal is **emulator-based
  testing**, that production-path work is deferred, not required right now.
- **Update, later session — tested on a running emulator, and the
  accelerometer half of this was wrong:** `adb shell getevent -il` on the
  `sdlop_fresh` AVD lists exactly four input devices: `Power Button`,
  `AT Translated Set 2 keyboard`, and multiple `virtio_input_multi_touch_*`
  touchscreens — **no accelerometer/sensor evdev node exists at all**, with
  or without root. This isn't a permission gap `adb root`/`setenforce 0`
  would fix (those were confirmed to not matter here): Android's
  accelerometer, on every emulator and real device, is delivered to the
  kernel/HAL through the Sensors HAL (`android.hardware.sensors`,
  `sensors.goldfish` for this emulator) and exposed to apps only via
  `android.hardware.SensorManager` — it is architecturally never an
  evdev `/dev/input` character device the way a touchscreen, physical
  keyboard, or USB/Bluetooth gamepad is. So `sdlop_evdev.c`'s sensor
  scanner reusing the real Linux evdev backend was correct and necessary
  for USB/Bluetooth IMU dongles that genuinely do show up as evdev, but it
  can never be *sufficient* for the common case of a phone's own
  accelerometer, on real hardware or an emulator. **A real
  `SensorManager`-backed JNI path is the only way to get accelerometer
  data on Android, full stop** — see "Tilt-to-joystick on Android:
  implemented and verified end-to-end" further down for that
  implementation. Joysticks are unaffected by this correction: USB/BT
  gamepads genuinely do enumerate as evdev devices on Android, so that
  part of this section stands as originally written.
- **Update, later session — root-preferred evdev accelerometer, implemented
  with the above correction in mind:** `SDL_ANDROID_SensorGetCount()`
  (`src/sensor/SDL_sensor.c`) now calls a new `SDLOP_EvdevHasAccelerometer()`
  (`src/internal/sdlop_evdev.c`) and suppresses the JNI-bridge accelerometer
  whenever evdev already reports one, so a real evdev accelerometer is
  always preferred over the `SensorManager` bridge when both are visible.
  Two supporting changes make evdev sensor discovery actually reachable on
  Android at all (previously it was not: Android always sets
  `window_system_input = true`, and the shared raw-input policy defaults
  `SDLOP_RAW_INPUT` to off whenever a window system owns input, so
  `SDLOP_EvdevSensorsInit()`'s `/dev/input` scan silently never ran): (1)
  `raw_input_wanted()` carves out a sensors-only exception to that
  winsys-default-off policy (sensors never compete with window-system
  keyboard/mouse the way a full evdev takeover would, so the same gate never
  made sense for them), and (2) `open_input_devices()` and the "never mix
  keyboard+pointer" safety check are both taught to ignore non-sensor
  devices during an Android-triggered scan, so a rooted device's USB/OTG
  keyboard or mouse (if any) can never leak into event dispatch through this
  path and double-deliver alongside Android's own native keyboard/mouse
  input — only real sensor devices come out of it. **Given the correction
  directly above, this does not and cannot make a phone's own built-in
  accelerometer use evdev-via-root instead of the JNI bridge** — that
  accelerometer is never an evdev node on any Android device, rooted or
  not, so `SDLOP_EvdevHasAccelerometer()` stays false and the JNI bridge
  keeps serving it exactly as before, unregressed. What this *does* cover:
  a USB/Bluetooth IMU/accelerometer dongle that genuinely enumerates as an
  evdev `/dev/input` node (the same case joysticks already handle) and
  happens to be root-readable now gets picked up and preferred over the
  phone's own built-in sensor for that SDL_Sensor slot, instead of being
  invisible to SDLop entirely. Verified: a full from-scratch NDK rebuild
  (`cmake --build`, x86_64/API 28) compiles clean with zero warnings, and
  the full desktop Linux `ctest` suite (78 tests, including
  `test_sensor_evdev`) stays green — the Android-specific branches are all
  `#ifdef __ANDROID__`-gated and were separately checked by force-compiling
  `sdlop_evdev.c` with `-D__ANDROID__` on top of the normal desktop build.
  Not independently verified against a real rooted device or a real/virtual
  USB IMU dongle (no such hardware is available in this sandbox); the logic
  was validated by code review plus the two compiles above, not an
  end-to-end hardware test.

| Subsystem | Current Android behavior |
| --- | --- |
| **Haptics / vibration** | `src/SDL_haptic_dummy.c` is still linked for Android — zero haptic devices, always. SDLop has no Linux evdev/`uinput`-based haptic backend to mirror either (only the joystick side uses `uinput`), so there is no existing backend to reuse here the way sensors/joysticks just reused evdev. A real implementation would need `android.os.Vibrator`/`VibratorManager` + `VibrationEffect` over JNI — lower priority, not blocking the keyboard app. |

## Hooks left unwired on `SDLop_android_device`

`src/video/android/sdlop_android.c`'s device struct leaves several function
pointers `NULL`, each silently disabling that feature rather than failing
loudly:

- `SetClipboardData` / `GetClipboardData` / `HasClipboardData` — unset, so
  `SDL_SetClipboardText`/`SDL_GetClipboardText` only round-trip through
  SDLop's in-process clipboard cache and never touch Android's system
  `ClipboardManager`. Needs a JNI bridge (`ClipboardManager.setPrimaryClip`/
  `getPrimaryClip`).
- ~~`StartTextInput` / `StopTextInput` / `UpdateTextInputArea` — unset~~ —
  **fixed**: all three are implemented in `sdlop_android.c` and wired into the
  device struct (`android_StartTextInput`, `android_StopTextInput`,
  `android_UpdateTextInputArea`, lines around 624/709/725 and 787-790). They
  cross into Java as `showTextInput`/`hideTextInput` on the Activity, which
  drives `InputMethodManager`. Text input works; this entry described the state
  before that landed.
- The seven `GL_*` hooks (`GL_CreateContext`, `GL_MakeCurrent`,
  `GL_SwapWindow`, `GL_GetDrawableSize`, `GL_GetProcAddress`,
  `GL_CreateSurface`, `GL_DestroySurface`) are all `NULL`, commented `/*
  ANGLE/EGL can be added the same way as Vulkan later */`. `SDL_gl.c`,
  `sdlop_gl_offload.c`, and `sdlop_egl_dyn.c` now compile and link for
  Android (fixed this session), but nothing wires them to
  `ANativeWindow`/`EGLSurface` yet — GL windows are unusable on Android
  until these are written, Vulkan is the only working path right now (which
  matches the example app and the keyboard plan, so this is fine to defer).
- `SetWindowRelativeMouseMode` — unset, no mouse-capture support. Likely
  irrelevant for a touch-first keyboard, flagging for completeness only.

## Platform-integration paths that silently fall back to the wrong thing

- **`SDL_GetBasePath` / `SDL_GetPrefPath`** (`src/SDL_filesystem.c`) have no
  `__ANDROID__` branch; they fall through to the generic POSIX path which
  reads `getenv("HOME")`/`XDG_DATA_HOME`. Inside an Android app sandbox
  those are typically unset or meaningless, so these calls will likely
  return wrong or empty paths. Upstream SDL's real Android backend resolves
  this via JNI (`Context.getFilesDir()` / `getExternalFilesDir()`) cached at
  app start; SDLop needs the same, not the generic fallback it inherits
  today.
- **`SDL_OpenURL`** (`src/SDL_misc.c`) has no `__ANDROID__` branch either; it
  falls into the generic non-Windows/non-Emscripten path that shells out to
  `xdg-open`, which does not exist on Android and will always fail with
  "xdg-open is not installed". Needs a JNI `Intent(ACTION_VIEW, uri)` launch.
- **`SDL_GetPowerInfo`** (`src/SDL_misc.c`) *might* incidentally work: the
  generic non-Windows/non-Emscripten branch reads `/sys/class/power_supply`
  (`power_sys_class`), and that sysfs path exists on many real Android
  devices and some emulator images. This has not been tested on an Android
  target yet, so treat it as unverified rather than working — it was never
  written with Android in mind and could read misleading data (multiple
  `power_supply` nodes, non-standard units) on devices that differ from
  typical desktop Linux layouts.
- **File/open/save dialogs** (`src/SDL_dialog.c`) have no `__ANDROID__`
  branch and no portal on Android, so they fall through whatever the
  portal-less generic path does (effectively unavailable). A real
  implementation needs the Storage Access Framework
  (`Intent.ACTION_OPEN_DOCUMENT` / `ACTION_CREATE_DOCUMENT`) via JNI,
  which is asynchronous (`onActivityResult`/`ActivityResultLauncher`) and
  will need its own callback-plumbing design, not a direct port of the
  desktop dialog code.

## Intentional stubs — not gaps, listed so they aren't "rediscovered" as bugs

- `src/internal/sdlop_dbus_stub_android.c`, the `SDL_ime_dbus.c`
  `#if defined(_WIN32) || defined(__ANDROID__)` early-out, `SDL_desktop.c`,
  and `SDL_dialog.c`'s D-Bus-portal paths: Android genuinely has no D-Bus
  session bus, no Fcitx/IBus, no xdg-desktop-portal. These no-ops are the
  correct permanent answer, matching how `sdlop_dbus_stub_win32.c` already
  treats Windows. No further work needed here.
- `SDLOP_RawInputInit/Quit/Pump/KeyboardAllowed/ResetPointerFrame` are no
  longer a separate Android stub file — they're now the real definitions
  from `src/internal/sdlop_evdev.c` (see "Sensors and joysticks" above).
  The JNI-fed touch/key path (`sdlop_android_jni.c` ->
  `SDLOP_SendKeyboardKey`/`SDLOP_SendTouch`) remains the primary input path
  regardless of whether evdev raw-input has root access; the two coexist
  without conflict since the raw-input ring is only drained by apps that
  opt into `SDLop_SetSensorCallback`/`SDLOP_PollRawEvents` explicitly.
- `android_WindowNoop` wired to `MinimizeWindow`/`MaximizeWindow`/
  `RestoreWindow`/`RaiseWindow`, and `supports_popups = false`: correct for
  Android's single-activity, single-window model. Not a defect.

## Lower-priority / likely out of scope for the keyboard app

- **Pen/stylus input**: `SDL_pen.c` is portable, but nothing on the Android
  side feeds it stylus `MotionEvent`s yet. Only matters if a drawing/stylus
  use case shows up later.
- **Drag-and-drop**: `SDL_dropevents.c` compiles for Android, but there is
  no Android-side DnD source — expected, since Android's single-activity
  model has no equivalent to a desktop drag source into the app window.

## Emulator runtime verification: done, and a real bug found + fixed

**Update, later session:** the x86_64 `.so` was packaged into an installable
APK (manual `aapt2`/`javac`/`d8`/`apksigner` toolchain, no Gradle — see the
"Build/integration items" list below for what's still missing to make this
repeatable) and run to completion on an in-sandbox Android 11 x86_64
emulator (software/TCG mode, no KVM). Outcome:

- The APK installs, `SDLOPActivity` launches, the native `.so` loads, and
  the `SurfaceView` lifecycle callbacks (`surfaceCreated`/`surfaceChanged`)
  fire and reach the native side correctly.
- **Found and fixed a real race condition**, not an emulator artifact:
  `examples/android_vulkan_window/android_vulkan_window.c`'s `main()` called
  `SDL_Vulkan_CreateSurface()` immediately after `SDL_CreateWindow()` without
  ever calling `SDL_PumpEvents()`/`SDL_PollEvent()` in between. On Android,
  `SDLOP_Android_CreateWindow()` only captures whatever `ANativeWindow` is
  available *at that instant* (`src/video/android/sdlop_android_window.c`);
  the real surface arrives asynchronously from the Java UI thread's
  `surfaceCreated` callback, and the window's cached pointer is only
  refreshed by `SDLOP_Android_RefreshWindowSurface()`, which is only called
  from inside `android_PumpEvents()` (`src/video/android/sdlop_android.c`).
  Since the native main thread can start and reach `SDL_CreateWindow()`
  before the Java surface callback has fired, the cached native-window
  pointer was reliably still `NULL` by the time `SDL_Vulkan_CreateSurface()`
  ran, which always failed with "Android native window is not available for
  surface creation, usually because of backgrounding" — 100% reproducible
  on this emulator, and a latent bug on real devices too (just a narrower
  window to lose the race on fast hardware).
  **Fix applied:** wrapped the `SDL_Vulkan_CreateSurface()` call in a short
  retry loop that calls `SDL_PumpEvents()` before each attempt (with a
  `SDL_Delay(50)` between tries, up to 100 attempts), so the window's native
  pointer gets refreshed from the real surface before Vulkan tries to wrap
  it. This is an example-code fix, not a library-API change — library users
  must pump events at least once after `SDL_CreateWindow()` before relying
  on the window for Vulkan/GL surface creation on Android, which should be
  called out in SDLop's Android porting notes/docs for future consumers of
  the library (not yet written up outside this status doc).
- **After the fix**: confirmed live, sustained Vulkan rendering —
  `vkCreateSwapchainKHR` succeeds (240x320, 3 images to match the test AVD's
  screen), the app enters its main loop, and frames render and present
  continuously (`vkQueuePresentKHR` succeeding every frame observed, logged
  every 60 frames) for 14,000+ consecutive frames without a crash or stall
  on the SDLop side. `screencap` confirms the Vulkan clear color is visibly
  on-screen (dark teal-blue, cycling per the test's per-frame color
  animation).
- **Not verified this session**: touch/joystick/sensor input delivery into
  the running app. A separate, unrelated `system_server`/System UI ANR
  (purely a symptom of this sandbox's extreme resource starvation — software
  CPU emulation plus a guest RAM budget larger than the host's physical RAM,
  requiring heavy host-swap reliance) left a modal "System UI isn't
  responding" dialog stuck on top of the app's window for the rest of the
  session, consuming all touch input system-wide and not clearing even
  after `force-stop com.android.systemui` (confirming it's the system
  server's own ANR handling, not the SystemUI app process, so it couldn't be
  dismissed without a full emulator restart cycle, which was not attempted
  given the already-confirmed-fragile boot path in this sandbox). This
  blocked exercising the `nativeTouch`/evdev joystick/sensor paths at
  runtime; the rendering verification above was unaffected by it.

## Re-verification on a brand-new emulator/AVD (independent confirmation)

To rule out "it only worked because of leftover state in the old emulator",
the fix was re-verified end-to-end against a completely fresh AVD
(`sdlop_fresh`, API 30 x86_64, newly downloaded system image, newly created
AVD, freshly installed APK — no reuse of any prior emulator state):

- Boot, install (`adb install -r`), and launch (`adb shell am start`) all
  succeeded cleanly on the fresh device.
- `vkCreateSwapchainKHR` succeeded immediately on first launch (240x320, 3
  images), the main loop was entered, and frames rendered continuously:
  logcat confirmed frame counts climbing past 7,260 with the process
  (the test app) still alive and un-crashed throughout, including
  through a period of heavy, unrelated `system_server`/SystemUI jank
  (`Skipped 828 frames!`, multi-hundred-ms "Davey!" GPU stalls, lock
  contention in `WindowManagerService`) caused by this sandbox's RAM
  exhaustion — the SDLop rendering loop was unaffected by that system-wide
  pressure. A `screencap` mid-run captured a clean, full-screen solid-blue
  Vulkan clear-color frame with no corruption or stall artifacts.
- The same System UI ANR dialog reappeared on the fresh device too (it is
  reproducible independent of emulator history — purely a function of this
  sandbox's RAM budget vs. the emulator's software-rendered CPU/GPU
  emulation), confirming it is an environment limitation, not anything
  specific to one emulator instance or leftover state.
- Conclusion: the `SDL_PumpEvents`-before-`SDL_Vulkan_CreateSurface` fix is
  confirmed robust on a from-scratch install, not an artifact of the
  previous emulator's warm state.

## Tilt-to-joystick on Android: implemented and verified end-to-end

Later session, following the user's request to add a tilt-to-joystick
feature to the keyboard (desktop-first, but written so the Android backend
reuses the same logic — see `examples/keyboard_core.h`, which has zero
SDL/Vulkan dependency and is shared verbatim by `examples/keyboard_demo.c`
on desktop and `examples/android_vulkan_window/android_vulkan_window.c` on
Android). Getting this working end-to-end on the Android emulator surfaced
two real bugs, both now fixed and verified:

### Bug 1 (found and fixed): SIGSEGV from a host-visible mapped Vulkan buffer under memory pressure

The Android demo's original keyboard renderer (mirroring the desktop demo's
design) used a persistently-`vkMapMemory`-mapped, host-visible/host-coherent
instance vertex buffer, `memcpy`'d into every frame. On this sandbox's
emulator (TCG/software mode, severe host RAM pressure — `free -h` showed
~70Mi free RAM against 5Gi swap in active use), this crashed reliably:
`Fatal signal 11 (SIGSEGV), code 1 (SEGV_MAPERR) ... tid NNNN (SDLOPMain)`,
immediately after the first `window resized` event (i.e. right after the
first `vkMapMemory` call's result was first written to). Immediately
preceding the crash in logcat: `goldfish-address-space: mmap: host memory
map failed with size 0x1002000 off 0x3fafff000 errno 1` — the guest's
Vulkan ICD (goldfish/SwiftShader passthrough) asked the host to map device
memory into the guest's address space, the host `mmap` failed (`errno 1`,
`EPERM`, consistent with the host being memory-starved), and critically
**`vkMapMemory` still returned `VK_SUCCESS` with a bad pointer** — the
failure was swallowed below the Vulkan API boundary, so there was no way
for the app to detect and recover from it through normal Vulkan error
checking.

**Fix applied:** `examples/android_vulkan_window/android_vulkan_window.c`'s
keyboard-quad renderer was rewritten to use push constants
(`examples/shaders/keyboard_quad_push.vert/.frag`, new) instead of a mapped
instance buffer — one `vkCmdPushConstants` + one 6-vertex `vkCmdDraw` per
`KBCQuad`, zero `VkDeviceMemory` allocation or mapping of any kind. This is
an Android-specific renderer choice (push constants are plenty for the at
most few-hundred-quad keyboard UI); the desktop demo
(`examples/keyboard_demo.c`) is untouched and still uses the simpler
instanced-buffer `keyboard_quad.vert/.frag` design, since it never hit this
failure mode. `keyboard_core.h` itself (the actual tilt-to-joystick logic)
is identical either way — only how its `KBCQuad` output gets turned into
draw calls differs per platform. After the fix: confirmed stable,
continuous rendering (1900+ frames, ~90+ seconds, well past the prior crash
point) with no further SIGSEGV, screenshots confirming the keyboard grid
renders correctly.

### Bug 2 (found and fixed): no accelerometer backend existed for Android at all

As corrected above, evdev cannot see a phone accelerometer on Android.
Before this session, `android_vulkan_window.c`'s `SDL_GetSensors()` call
always returned zero sensors on Android (logged as `tilt source: none (no
accelerometer found)`), so tilt-to-joystick had no way to receive real tilt
input on this backend at all, independent of the SIGSEGV above.

**Fix applied — a real `SensorManager`-to-JNI-to-`SDL_Sensor` bridge,**
following this project's established "real backend, not a stub" ground
rule:

- `android-project/.../SDLOPActivity.java`: queries
  `SensorManager.getDefaultSensor(Sensor.TYPE_ACCELEROMETER)` in
  `onCreate`, passes presence synchronously into `nativeInit(boolean)`
  (before the native thread starts, so no race), and registers/unregisters
  a `SensorEventListener` in `onResume`/`onPause`
  (`SensorManager.SENSOR_DELAY_GAME`). `onSensorChanged` forwards
  `TYPE_ACCELEROMETER` samples to a new `nativeAccel(x, y, z)` JNI call.
- `src/core/android/sdlop_android_jni.c`: `nativeAccel` pushes a new
  `SDLOP_ANDROID_EVENT_ACCEL` event through the same lock-free event ring
  already used for touch/lifecycle events (reusing the event's `x`/`y`/
  `pressure` fields as accel x/y/z) — keeps the existing "only the native
  main thread touches shared Android state" invariant intact even though
  the Java sensor callback fires on a different thread than touch events.
- `src/video/android/sdlop_android.c`'s `android_PumpEvents` drains that
  event, latches the reading into `sdlop_android.accel[3]`, and — if an
  app has actually opened the Android accelerometer — calls the existing
  `SDLOP_SendSensorUpdate()` (already used by the evdev backend) to publish
  it into the open `SDL_Sensor` and fire `SDL_EVENT_SENSOR_UPDATE`.
- `src/sensor/SDL_sensor.c`: new `SDL_ANDROID_SensorDriver` (guarded
  `#ifdef __ANDROID__`, registered alongside the existing evdev driver, not
  instead of it — evdev stays for the real but separate case of a USB/BT
  IMU dongle) that reports exactly one accelerometer device, but **only**
  if `SDLOPActivity` actually found one via `SensorManager` — an
  accelerometer-less device/emulator still correctly reports zero sensors,
  not a fake always-present one.

**Verified end-to-end on the emulator:** after installing the updated APK,
logcat showed `tilt source: Android Accelerometer` (previously `none`).
Injecting synthetic tilt via `adb emu sensor set acceleration X:Y:Z` showed
up immediately in the app (confirmed via temporary diagnostic logging,
since removed): `raw=(8.00,0.00,3.00) tilt=(1.00,-0.00)`, and the on-screen
keyboard's selected-key cursor visibly moved across the key grid in
response (`selected=0` -> `6` -> `8` -> `9` over consecutive frames, and
confirmed visually via `screencap` showing the highlighted key moving).
This is real sensor data flowing from the Android `SensorManager` through
JNI into SDL's sensor API and driving the shared `keyboard_core.h` logic
exactly as the desktop backend does with its own accelerometer/synthetic
uinput source — the "mobile must reuse the desktop logic" requirement is
satisfied at the `keyboard_core.h` level, and now also verified working
with a real (emulated) Android sensor underneath it.

### Toolchain gotcha found this session: a second, JDK-version-independent `d8` workaround

The existing JDK-11-vs-JDK-21 `d8` NullPointerException note below remains
true, but this session found the bug is not strictly about the JDK version
— it reproduces with **any** class file (from any javac version) that has
a synthetic/"mandated" outer-instance constructor parameter, which javac
always emits a `MethodParameters` attribute for. Both anonymous inner
classes *and* ordinary (non-static) named inner classes get this
treatment; only **static** nested classes with an explicit, ordinary
back-reference field (not an implicit captured outer instance) avoid it.
`SDLOPActivity.java`'s `TouchSurfaceView` was changed from an anonymous
`new SurfaceView(this) { ... }` override to a static nested class taking
an explicit `SDLOPActivity owner` parameter, and its `Runnable` for the
native thread was eliminated entirely (`SDLOPActivity` now implements
`Runnable` itself). This compiled-and-dexed successfully under JDK 21
without needing to fall back to JDK 11 — useful if JDK 11 isn't available,
though using JDK 11 (this sandbox has both at `/usr/lib/jvm/jdk-11`) is
still the simpler fix if anonymous/non-static inner classes are preferred
for style reasons.

### Investigated and rejected: switching to API 28 to avoid the ANR

An earlier, separate Qt-based consumer app's Android testing used a lighter
Android 9 (API 28) x86_64 emulator and did not hit this ANR. An API 28
system image + AVD was downloaded and booted in this sandbox to see if
switching SDLop's test target would sidestep the same resource exhaustion.
It does not help, and is actually incompatible with this project for an
unrelated reason: the Android emulator only enables Vulkan passthrough on
API 29+ — its own log states outright `Host GPU selected, not enabling
Vulkan because API level is < 29`. On API 28 the emulator falls back to
pure software Vulkan/GL that SDLop's Vulkan path could not meaningfully
exercise the same way. That app could use API 28 because its Qt/QML
keyboard renders through Skia/ANGLE's GL path, not a raw Vulkan swapchain —
that option isn't available to SDLop's current Vulkan-clear-color example.
The API 28 image/AVD were removed again after this finding; API 30 remains
the correct and only viable test target for SDLop's Vulkan path in this
sandbox.

## Build/integration items (already tracked, repeated here for completeness)

These are not "missing features" in the library, but still block an actual
*repeatable* build and are **not** addressed by this document's fixes:

1. No Gradle/`build.gradle`/`local.properties` scaffolding under
   `android-project/` yet. A full manual toolchain (`aapt2 compile`/`link`,
   `javac` **with JDK 11, not JDK 21** — see below, `d8`, `zipalign`,
   `apksigner`) was used to produce a working signed debug APK this session,
   but it is not automated/repeatable as a build script yet.
2. Only the x86_64 ABI has been cross-compiled and link-verified;
   `arm64-v8a` has not been attempted this session.
3. **Toolchain gotcha discovered this session**: compiling
   `SDLOPActivity.java` with JDK 21's `javac` (even with `-source 8
   -target 8` or `--release 11`) produces class files that crash `d8`
   (build-tools 30.0.3 and 34.0.0 both affected) with a `NullPointerException`
   on nested classes that have a non-static enclosing instance context and a
   multi-statement method body (anonymous `SurfaceView`/listener subclasses
   qualify). Compiling the identical source with **JDK 11's `javac`**
   avoids the bug entirely. Always use JDK 11 for this project's Java
   compilation until/unless a newer build-tools release is confirmed fixed.
4. **Manifest gotcha discovered this session**: the hand-written
   `AndroidManifest.xml` had no `<uses-sdk>` element, so `aapt2 link`
   produced an APK with `minSdkVersion`/`targetSdkVersion` both `0`. The APK
   still installed, but `PackageManager` could not resolve the launcher
   `Activity` (`am start` failed with "Activity class ... does not exist")
   even though the component appeared correctly in the manifest and the
   `Activity Resolver Table`. Adding an explicit `<uses-sdk
   android:minSdkVersion="21" android:targetSdkVersion="30" />` fixed it.
   Separately, once `targetSdkVersion` is 30+, Android enforces that
   `resources.arsc` be stored **uncompressed** and 4-byte aligned in the
   APK zip (`zip -0` for that one entry, then `zipalign`), or install fails
   with "Targeting R+ ... requires the resources.arsc of installed APKs to
   be stored uncompressed and aligned on a 4-byte boundary".
