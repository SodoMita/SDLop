# SDLop

**A lean, fast, SDL3-compatible windowing + input library.**
Think `WIN32_LEAN_AND_MEAN`, but for SDL3: the same API, the same ABI, none of
the modules you don't use — and an [asyncinput](https://github.com/CoCkMelon/asyncinput)-style
low-latency input path underneath.

```c
#include <SDL3/SDL.h>   /* yes, really — unmodified SDL3 code compiles */

int main(void) {
    SDL_Init(SDL_INIT_VIDEO);
    SDL_Window *w = SDL_CreateWindow("hello", 800, 600, 0);
    SDL_Event e;
    while (SDL_PollEvent(&e)) { /* ... */ }
}
```

- **Drop-in API**: names, signatures, struct layouts, enum values and event
  semantics match SDL3 3.4.20 (verified field-by-field against the real headers —
  `sizeof(SDL_Event) == 128`, identical member offsets, identical constants).
- **Fast** (measured on this repo's benchmarks, see below):
  - event queue: **~4.6× faster** push+poll than SDL3 (10.4 ns vs 48.6 ns)
  - empty `SDL_PumpEvents`: **~9× faster** (4.5 ns vs 41 ns)
  - raw input: **~5–9 µs** kernel-timestamp → your code, via a dedicated
    worker thread (asyncinput-style)
- **Lean**: windowing + input only. No audio, renderer, GPU, HID, camera,
  iostream, … (Linux evdev joysticks/gamepads are supported; with none attached
  the API behaves like stock SDL3, so unmodified apps still link and run;
  ~39k lines of C including the X11,
  Wayland, KMSDRM and web drivers; the SDL surface/blit code is ported).
- **Low-latency input like asyncinput**: a background thread reads
  `/dev/input/event*` directly with `epoll`, publishes into lock-free SPSC
  rings and fires your callback *on the worker thread*. Native evdev codes,
  zero translation cost, kernel timestamps. On the console drivers it is the
  input source; on X11/Wayland it is opt-in (`SDLOP_RAW_INPUT=1`) and then
  replaces the window system's keyboard and mouse entirely — sources are never
  mixed (see input routing below).

## Status

| Platform | State |
|---|---|
| Linux / Wayland (wl_compositor + xdg-shell, wl_seat fallback input) | ✅ done, tested against Weston 14 + sway 1.10 (pixman) |
| Linux / X11 (pure XCB; MIT-SHM, XKB, XInput2 raw motion, RandR 1.5 — all `dlopen`-ed) | ✅ done, tested on Xvfb with and without a WM (openbox) |
| Linux / evdev raw input worker (asyncinput-style) | ✅ done, tested via synthetic uinput devices |
| Software rendering (`SDL_GetWindowSurface`, zero-copy wl_shm) | ✅ done, tested |
| OpenGL / OpenGL ES: GLX on X11 for desktop GL and for GLES when the server has `GLX_EXT_create_context_es_profile` (as stock SDL3), EGL otherwise and on Wayland / KMSDRM (llvmpipe on GPU-less systems) | ✅ done, verified by pixel read-back |
| Drop-in for binaries built against stock SDL3 (`libSDL3.so.0`, symbol version `SDL3_0.0.0`) | ✅ done, tested with Dear ImGui and Nuklear SDL3+OpenGL3 examples |
| Vulkan WSI (`SDL_Vulkan_*`, lavapipe) | ✅ done, verified by swapchain read-back |
| Pointer lock (`zwp_pointer_constraints` + `zwp_relative_pointer`) | ✅ done, tested against a mini compositor |
| Linux / KMSDRM (dumb buffers, GBM/EGL, VK_KHR_display, hardware cursor) | ✅ done (no DRM device in CI; build-tested) |
| `dummy` driver | ✅ done, used for headless CI (incl. RAM-framebuffer surfaces) |
| `offscreen` driver (`SDL_VIDEODRIVER=offscreen`, explicit-only) | ✅ done, RAM-framebuffer surfaces, native OpenGL via EGL device + pbuffer (`test_offscreen`, `test_gl_offload_offscreen`), Vulkan via `VK_EXT_headless_surface` readback (`test_vk_offload_live_offscreen`), explicit GPU selection (`test_gpu_select`) |
| Web (WebAssembly, wasm32-wasi; **no Emscripten**): canvas windows, DOM input, WebGL1/2, motion sensors | ✅ done, tested in node + headless Chromium |
| Windows / Win32 (WGL, Vulkan, raw input, IME, file/clipboard, window management) | ✅ done, tested natively on Windows 7 SP1 x64 with MinGW-w64 (Win10-only APIs resolved dynamically; GPU/input tests skip when the driver/desktop is absent) |
| Android (arm64-v8a, armeabi-v7a, x86, x86_64): single-window Vulkan (`VK_KHR_android_surface`), touch, IME text input, JNI `SensorManager` accelerometer | 🚧 partial — all four ABIs cross-compiled in CI at API 24; only x86_64 has been run, on an API 30 emulator (render + tilt). GL, clipboard and filesystem paths are still stubbed, see [docs/android-status.md](docs/android-status.md) |
| HarmonyOS / OpenHarmony (`ohos` driver, ArkUI XComponent): single window, touch, mouse + wheel, physical keyboard, IME text, clipboard, Vulkan (`VK_OHOS_surface`) and GLES via EGL | 🚧 implemented, **not yet run on a device** — type-checked against the platform's own public headers in CI-style gate `tests/run_ohos_compile_check.sh`; no cross-build, no emulator. Raw input is not available here by design (no `/dev/input` in the app sandbox), see [docs/harmonyos-status.md](docs/harmonyos-status.md) and [docs/harmonyos-research.md](docs/harmonyos-research.md) |
| macOS / Cocoa | 🔜 next platform |

## Architecture

Internal symbols follow the namespacing rules in
[docs/naming-conventions.md](docs/naming-conventions.md) (the static archive
shares a namespace with the host application, so nothing internal may stay
bare).

```
            ┌──────────────────────────────────────────────────────┐
            │                 input worker thread                  │
 /dev/input │  epoll ─► batch read(struct input_event)             │
 event*  ───┤   ├─► user callbacks (your code, lowest latency)     │
            │   ├─► SPSC ring ──► SDL_PumpEvents ──► SDL_Event     │
            │   └─► SPSC ring ──► SDLop_PollRawEvents              │
            └───────────────┬──────────────────────────────────────┘
                            │ eventfd wake
   Wayland / X11 fd ───► SDL_PumpEvents (main thread)
   (windows, native keys)   │
                               ▼
                    SDL_PollEvent / SDL_WaitEvent / state queries
```

- **No locks, no allocation on the hot path.** The producer/consumer rings use
  acquire/release atomics with cache-line-padded indices; the SDL event queue
  is a fixed 128-slot ring; error strings are thread-local buffers.
- **One translation, one place.** Raw events keep native evdev codes
  (zero cost). The single evdev→`SDL_Scancode` table lookup happens only when
  draining into SDL events.
### Input routing and focus

SDLop never mixes input sources: SDL keyboard **and** mouse events come
either all from evdev (`/dev/input`) or all from the window system.

- **X11 / Wayland default to window-system input.** The evdev worker is not
  started; keys, buttons, motion, wheel and relative motion all come from the
  server/compositor, which owns focus, layout and delivery.
- **`SDLOP_RAW_INPUT=1` makes evdev the only source on X11 / Wayland.** The
  driver then drops its own key, button, motion, wheel and relative-motion
  events; it still tracks focus, enter/leave, keymap/layout/lock state and
  repeat settings, and the pointer position it reports only re-anchors the
  position evdev's deltas are added to. Because `/dev/input` sees the whole
  seat, raw events are filtered with the window system's focus: keys need one
  of our windows to have keyboard focus, pointer input needs the pointer over
  one of our windows (or relative mode on the focused window); releases of
  keys/buttons SDL reported down always pass, and a drag that started in our
  window keeps its motion. All or nothing: if the worker cannot read both a
  keyboard and a pointer, SDLop logs why and uses window-system input for
  both. Raw pointers may use REL_X/Y or single-contact ABS_X/Y with valid
  ranges and mouse/pen buttons; absolute coordinates scale to the focused
  window. Direct touchscreens, touchpads and multitouch stay with the window
  system. See [input report fixes and verification](docs/input-report-fixes.md).
  Terminal device removal releases its held SDL state. If a required device
  class is lost, both SDL input classes fall back together to the window system;
  native raw observers can continue on surviving devices. New devices require
  video reinitialization. See [input lifecycle fixes/tests](docs/input-lifecycle-fixes.md).
- **fbdev / kmsdrm use evdev by default** (`SDLOP_RAW_INPUT=0` turns that
  off). SDL keyboard events use evdev only while SDLop owns `K_OFF` on the
  foreground VT. A working raw keyboard is required before disabling the
  kernel keyboard handler. Ctrl+Alt+Fn is forwarded through `VT_ACTIVATE`.
  Switch-away detaches keyboard delivery and releases SDL's held key state.
  fbdev takes the console keyboard by default (`K_OFF`), like kmsdrm; set
  `SDLOP_FBDEV_CONSOLE_KEYS=0` to leave terminal input working. With raw input
  disabled/unavailable the console also retains its kernel handler, because
  Ctrl+Alt+Fn forwarding needs the evdev worker.
- **The low-latency raw API needs the worker.** `SDLop_RegisterRawEventCallback`
  runs on the worker thread and `SDLop_PollRawEvents` drains a separate ring;
  on X11/Wayland they only receive events with `SDLOP_RAW_INPUT=1`. These
  expose global device events, including keys, regardless of window/VT focus.
  Applications using this API must implement their own focus/security policy;
  do not treat it as a focus-filtered SDL event queue. `SDLop_RawInputAvailable`
  reports worker availability, not current SDL source ownership: X11/Wayland
  initially use evdev for both keyboard and mouse, but can fall back to the
  window system after a required device class is lost while the worker remains
  available for callbacks/polling on surviving devices.
- **Timestamp provenance follows the source.** Raw-derived SDL events convert
  kernel times to SDL's tick epoch; window-system events use the native
  handler's receipt time. The raw-input benchmark below measures the evdev path.

`SDLOP_DISABLE_RAW_INPUT=1` (legacy) never starts the worker, whatever
`SDLOP_RAW_INPUT` says. `0` or an empty value leaves the default.

### Options: environment or code

Every `SDLOP_*` environment variable is also an SDL hint of the same name
(`SDLOP_HINT_*` macros in `<SDL3/SDLop.h>`), so code can choose it too:

```c
SDL_SetHint(SDLOP_HINT_RAW_INPUT, "1");      /* app default; the environment may override */
SDL_SetHintWithPriority(SDLOP_HINT_X11_NO_SHM, "1",
                        SDL_HINT_OVERRIDE);  /* wins over the environment */
SDL_Init(SDL_INIT_VIDEO);
```

Precedence: `SDL_HINT_OVERRIDE` hint > environment > lower-priority hint >
built-in default. Options are read when the subsystem or driver using them
initialises (mostly `SDL_Init`), so set them first; `SDL_ResetHint` returns to
environment/default, and `SDL_Quit` drops all hints (as in SDL3). The
environment is read through `SDL_GetEnvironment()`, a snapshot taken on first
use, so change it with `SDL_setenv_unsafe` after that. Booleans: unset/empty = default, `0`/`false`/`off`/`no` =
false, anything else true.

| Option | Meaning |
|---|---|
| `SDLOP_RAW_INPUT` | evdev input (default: on for kmsdrm/fbdev, off for X11/Wayland; see above) |
| `SDLOP_DISABLE_RAW_INPUT` | legacy: never start evdev input |
| `SDLOP_LOG_PRIORITY` | default log priority when `SDL_LOGGING` is unset |
| `SDLOP_POWER_SUPPLY_PATH` | sysfs power-supply directory (tests) |
| `TTYNO` | console drivers: VT to run on (implies switching to it) |
| `SDLOP_X11_NO_SHM`, `_NO_RENDER`, `_NO_TOUCH` | don't use MIT-SHM / XRender / XInput2 touch |
| `SDLOP_X11_RELATIVE_WARP` | relative mode by warping instead of XInput2 raw motion |
| `SDLOP_X11_EGL_PLATFORM` | `x11` skips the EGL xcb platform |
| `SDLOP_OFFLOAD`, `SDLOP_GL_OFFLOAD`, `SDLOP_VULKAN_OFFLOAD` (`SDLOP_VK_OFFLOAD`) | GPU offload policy: `auto` (default), `0`/`off`, `1`/`force`; the per-API option wins (see Notes) |
| `SDLOP_GL_OFFLOAD_PRIME` | kmsdrm: `0` copies offloaded GL frames instead of PRIME scan-out |
| `SDLOP_WAYLAND_NO_VIEWPORTER` | Wayland: don't use `wp_viewporter` (clear colour as a filled full-size buffer) |
| `SDL_VIDEO_FORCE_EGL` (`SDL_HINT_VIDEO_FORCE_EGL`) | X11: all contexts (desktop GL and GLES) through EGL instead of GLX (stock SDL3 hint) |
| `SDL_OPENGL_ES_DRIVER` (`SDL_HINT_OPENGL_ES_DRIVER`) | X11: GLES contexts through EGL instead of GLX (stock SDL3 hint) |
| `SDL_OPENGL_LIBRARY` (`SDL_HINT_OPENGL_LIBRARY`) | X11: library to load GLX from (default `libGL.so.1`, then `libGLX.so.0`) |
| `SDLOP_KMSDRM_*` | `DEVICE`, `CONNECTOR`, `ATOMIC`, `ATOMIC_CURSOR`, `DOUBLE_BUFFER`, `FLIP_TIMEOUT_MS`, `HOTPLUG`, `KEEP_MASTER`, `NOFLIP`, `REQUIRE_MASTER`, `VT_SWITCH` (see `sdlop_kmsdrm.c`) |
| `SDLOP_FBDEV_*` | `PATH`, `SIZE`, `DUMP`, `CURSOR`, `CONSOLE_KEYS`, `TAKEOVER`, `VT_SWITCH` (see `sdlop_fbdev.c`) |
| `SDLOP_LIB_*` | dlopen name for `X11`, `XCB`, `XCB_RANDR`, `XCB_RENDER`, `XCB_SHM`, `XCB_XINPUT`, `XCB_XKB`, `XKB`, `XKBCOMMON_X11`, `WAYLAND`, `EGL`, `DRM`, `GBM` (`none` disables an optional X11 extension library) |

### fbdev arbitration

If a target VT already belongs to another program (`KD_GRAPHICS` or
`VT_PROCESS`), fbdev leaves its console state **and scanout pixels** untouched.
Window surfaces and presents remain usable in RAM; frames are not made visible.
`SDLOP_FBDEV_TAKEOVER=0` explicitly requests direct framebuffer rendering without
console arbitration, including on an owned VT. Use it only when external
coordination makes those writes safe. It is not the default refusal behavior.

The fbdev software cursor is composited into a private frame before the dirty
region is copied to the card, and copies wait for `FBIO_WAITFORVSYNC` when the
driver implements it. That avoids the cursor disappearing between the erase
and redraw steps during motion. `SDLOP_FBDEV_CURSOR=0` disables the cursor;
`SDLOP_FBDEV_CONSOLE_KEYS=0` keeps the console keyboard handler alive.

KMSDRM prefers the hardware cursor plane (atomic when available, legacy ioctls
otherwise) and now sets it up before a Vulkan window hands DRM master over.
Drivers that expose no usable cursor plane (some NVIDIA KMS setups reject both
cursor ioctls) get a software cursor composited into the dumb scanout, which
keeps the pointer visible for Vulkan/GL offload presents. Native `VK_KHR_display`
WSI still depends on the driver's own cursor support.

Both console drivers use the same XCursor theme bitmap, hotspot and premultiplied
alpha handling, so the pointer looks the same on KMSDRM and fbdev. When no theme
is installed they fall back to the same built-in arrow.

Console drivers reserve their VT release/acquire signals until shutdown. They
undo only signal blocks they introduced; unrelated application signal-mask
changes made after video initialization are preserved. Do not change the two
reserved VT signal bits while the driver owns them.

## Benchmarks (this sandbox, x86-64, RelWithDebInfo)

Event queue — identical source compiled against SDLop and SDL3 3.2.10 (measured
before the 3.4 update),
dummy video driver, 1M events, push+drain pattern:

| | SDLop | SDL3 | speedup |
|---|---|---|---|
| push + poll | 10.4 ns/event (≈96 M/s) | 48.6 ns/event (≈21 M/s) | **4.6×** |
| empty `SDL_PumpEvents` | 4.5 ns | 41.2 ns | **9.2×** |

Raw input path (synthetic uinput device, 2000 events):

| path | p50 | avg | p95 |
|---|---|---|---|
| kernel → worker-thread callback | 5.2 µs | 11.2 µs | 11.4 µs |
| kernel → main-thread `SDL_PumpEvents` | 9.1 µs | 16.0 µs | 21.8 µs |

(includes the uinput→evdev kernel round-trip; real hardware is similar)

Rendering and windows — software rasterizers (llvmpipe), the same programs
built against SDLop and stock SDL3 3.4.20, 640×480 unless noted:

| X11 (Xvfb) | SDLop | SDL3 |
|---|---|---|
| software surface: full-window fill + present | ≈3 300 fps (≈300 µs; present ≈180 µs: MIT-SHM + sync) | ≈330 fps (≈3 000 µs) |
| desktop GL (GLX): clear + swap, 320×240 | ≈220 µs | ≈225 µs |
| desktop GL forced through EGL (`SDL_VIDEO_FORCE_EGL=1`, the pre-GLX path) | ≈310 µs | |
| GLES 2 (GLX ES profile): clear + swap | ≈2 600 fps | context fails on this server (GLXBadFBConfig) |
| create + destroy a window | ≈0.4–0.5 ms | ≈2.4–2.8 ms |

| Wayland (Weston 10, headless) | SDLop |
|---|---|
| software surface: full-window fill + present | ≈400 fps, paced by the compositor (see below) |
| GLES (Mesa EGL): clear + swap | ≈385 fps, same pacing |
| create + destroy a window | ≈115 µs |

Wayland software presentation follows the `wl_buffer` contract: a buffer is
written only after the compositor's `wl_buffer.release` (see Notes), so the
software frame rate is bounded by how fast the compositor gives buffers back.
Weston releases one per repaint, about every 2.5 ms here, and Mesa's EGL
waits on the same releases. Compositors that copy `wl_shm` buffers at
commit and release them right away allow higher rates. **Earlier releases
published ≈11 000 fps here**, and an external comparison measured ≈17 500
fps. Those numbers came from re-attaching one buffer every frame without
waiting for its release, which let the application draw into a buffer the
compositor was still reading. They measured a protocol violation, not
presentation, and should not be compared with conforming clients.
Window creation used to take ≈3.4 ms here (≈0.8 ms in the external run),
mostly from mapping and filling a full-size buffer during the configure
handshake. The clear colour is now a 1×1 buffer scaled by `wp_viewporter`.

Reproduce: `cmake --build build && ./build/bench_events && ./build/bench_events_sdl3`
and `./build/bench_raw_latency` (needs `/dev/uinput` access; sudo only if necessary), and
`SDL_VIDEODRIVER=x11|wayland ./build/bench_render` for the rendering numbers.
The raw-input benchmark reports kernel-timestamp → callback, raw polling,
SDL polling and SDL waiting distributions (including p99/max). Use `--stress`
for burst injection concurrent with main-thread draining.
**No root or input devices are needed for API overhead:** run
`./build/bench_raw_latency_pipe --api-overhead`. The same pipe-backed executable
without that flag (or with `--stress`) exercises the real worker and consumers
using userspace timestamps, not kernel evdev/hardware timing. See the
[baseline methodology, measured rootless results and validation status](docs/input-latency-baseline.md)
for modes, prerequisites and regression-gate instructions.

For sustained input, use e.g.
`./build/bench_raw_latency_pipe --reports 1000000 --rate 16000 --axes 2`.
The default is 160,000 reports at 16 kHz per mode; report count, mean rate,
burst size and axis count are configurable. Reports are not native events:
X + Y + SYN at 16 kHz is 48,000 native records/s. The
[pre-fix million-report load results](docs/input-load-sustained.md) include the
losses observed at higher rates, not just short-run latency percentiles.
The subsequent [input loss reduction report](docs/input-loss-reduction.md)
describes queue backpressure, larger bounded buffers, bulk raw polling, and
repeated before/after results—including memory/latency tradeoffs and the
unavailable kernel-uinput validation. The follow-up
[worker wakeup and clock-selection report](docs/input-worker-wakeup-clock.md)
covers the forced wakeup-race regression, EVIOCSCLOCKID setup/fallback, and
remaining callback-tail acceptance limits.

`SDLop_GetRawInputStats` reports independent SDL/raw-poll ring drop counts.
The SDL adapter now handles `SYN_DROPPED` and SDL raw-ring overflow by querying
current key/button state; raw callbacks remain native and unfiltered by recovery.
This restores current supported state, not missing motion or event history.
See [state recovery and counters](docs/input-state-recovery.md) for fault tests,
limitations, and the **currently uncleared callback performance gate**.
The [self-audit and pinned SDL3 comparison](docs/input-audit-sdl3.md) documents
reentrant-pump and continuous-device fixes, checked benchmark transport,
identical-source rootless measurements, and deferred gaps (including wheel
selection, frame aggregation, hot-add/reopen discovery and focus/VT snapshots).
The [dispatch optimization follow-up](docs/input-dispatch-optimization.md)
measures single-writer counter publication and SPSC index caching, with retained
counter-only experiments, a rootless CPU-work proxy (`bench_raw_dispatch`) and
explicit latency/throughput tradeoffs. The full callback gate remains uncleared.
The [regression follow-up](docs/input-regression-followup.md) adds TSan and queue
boundary coverage, removes absent-unregister allocations, reclaims callback
snapshots after worker join, and records rejected native-path experiments. The
retained raw trial, test, and sanitizer logs are indexed in
[docs/benchmarks/README.md](docs/benchmarks/README.md); their historical results
do not clear the current callback performance gate.

## API surface (SDL3-compatible)

788 SDL3 functions; every one is declared in `include/SDL3/` (generated from
the SDL 3.4.20 headers by `tools/gen_headers.py`), exported by `libSDLop.so`
with the same signature as SDL3, and checked by the `api_exports` test.

| Area | Coverage |
|---|---|
| Init / hints / properties / log / error / timers / stdlib | `SDL_Init*`, `SDL_*Hint*`, `SDL_*Property*`, `SDL_Log*`, `SDL_GetTicks*`, `SDL_AddTimer`, `SDL_malloc`…`SDL_vsnprintf`, `SDL_iconv*`, atomics, thread priority (`SDL_SetCurrentThreadPriority`, `SDL_SetLinuxThreadPriority*`, no RealtimeKit), `SDL_main` + main callbacks (`SDL_AppInit`/`AppIterate`/`AppEvent`/`AppQuit`) |
| Haptics | SDL3's haptic core + dummy backend (`SDL_haptic.c`, `SDL_haptic_dummy.c`): effect validation, rumble state and SDL3 errors; no haptic devices are exposed and joystick rumble remains unsupported |
| Video | displays + modes, content scale, window create (incl. `WithProperties`), popups/tooltips (parent-relative), min/max size, aspect ratio, bordered / resizable / always-on-top / focusable / modal / parent, opacity, icon, borders size, flash, sync, safe area, fullscreen modes, `SDL_GetWindows`, screensaver |
| Grabs & mouse | relative mode, mouse/keyboard grab, mouse rect, `SDL_CaptureMouse`, warp (window + global), global mouse state, cursors (`SDL_CreateCursor`, color + animated cursors, system cursors from the XCursor theme, show/hide), device lists (`SDL_GetMice`/`GetKeyboards`/`GetTouchDevices` + names) |
| Events | queue, `SDL_PeepEvents`, filters + watches, `SDL_WaitEvent*`, user events, `SDL_GetEventDescription` |
| Keyboard / text | keymaps with xkb layouts, key names, text input start/stop, compose |
| Surfaces | create/convert/duplicate/scale/flip/rotate, palettes, colorspaces, blend modes, color keys, `SDL_BlitSurface*` incl. scaled/tiled/9-grid, float/HDR (PQ, 10-bit) conversions, premultiplied alpha, rects |
| OpenGL / Vulkan | GLX (X11 desktop GL) and EGL contexts (`SDL_GL_*`, `SDL_GL_ExtensionSupported`), `SDL_EGL_*` (current display/config/surface, attribute callbacks; NULL for GLX contexts, as stock), Vulkan WSI (`SDL_Vulkan_*`) |
| Filesystem | `SDL_GetBasePath`, `SDL_GetPrefPath`, `SDL_GetUserFolder` (XDG), `SDL_CreateDirectory`, `SDL_EnumerateDirectory`, `SDL_GetPathInfo`, `SDL_CopyFile`, `SDL_RenamePath`, `SDL_RemovePath`, `SDL_GetCurrentDirectory` (no `SDL_GlobDirectory`) |
| Joystick / gamepad | Linux evdev backend (`SDL_joystick_evdev.c`): `/dev/input/event*` enumeration + hotplug (inotify with an mtime-gated fallback, like SDL3), axes/buttons/hats, device events and a generic gamepad mapping; no new dependencies. On Windows the dummy backend is used. With no controller attached the whole `SDL_joystick.h` / `SDL_gamepad.h` API behaves like stock SDL3: empty lists, failing opens, harmless NULL handles, working string/label helpers (`tests/test_evdev_joystick.c` uses uinput) |
| Sensors | `SDL_INIT_SENSOR` on Linux: the evdev worker classifies accelerometers (`INPUT_PROP_ACCELEROMETER` / `ABS_X/Y/Z`) and gyroscopes (`ABS_RX/RY/RZ`) at device open, reports three values in `data[0..2]`, and delivers `SDL_EVENT_SENSOR_UPDATE` through the lock-free input ring or a low-latency worker callback (`SDLop_SetSensorCallback`). On the web the same two kinds come from the page's `DeviceMotionEvent` (`src/sensor/SDL_sensor.c`, `web/sdlop.mjs`), converted exactly as SDL3's emscripten backend converts them (gravity re-normalized to `SDL_STANDARD_GRAVITY`, `rotationRate` in rad/s as `alpha/beta/gamma` -> `x/y/z`) and published from `SDL_UpdateSensors()`. No sensors means the stock dummy behaviour; `tests/test_sensor_evdev.c` uses uinput, `tests/test_web_sensor.c` a synthetic event |
| Misc | assertions (`SDL_assert` handler/report, `SDL_ASSERT` hint), message boxes (zenity, like SDL3 on Wayland), `SDL_OpenURL` (xdg-open), `SDL_GetPowerInfo` (sysfs), GUID strings, system theme (settings portal, `SDL_EVENT_SYSTEM_THEME_CHANGED`) and window progress (Unity launcher API) over a built-in D-Bus client (no libdbus; `SDLOP_NO_DBUS=1` turns it off), file dialogs (`SDL_Show*FileDialog`, `SDL_ShowOpenFolderDialog`: xdg-desktop-portal, else zenity; `SDL_HINT_FILE_DIALOG_DRIVER`; modal to the parent window on X11 and, through xdg-foreign, on Wayland). D-Bus, portals and the zenity dialogs are POSIX-only; Windows builds neither |

Unsupported with an SDL error (like a stock SDL3 build without that feature):
FOURCC/YUV surfaces, RLE acceleration, BMP/PNG I/O (needs `SDL_IOStream`).
Out of scope by design: audio, renderer, GPU, camera and iostream.

`struct`/enum/constant ABI is byte-identical to SDL3 3.4.20 (verified by an
offset/value harness compiled against both header sets), and SDLop's exported
symbols are a strict subset of `libSDL3.so` 3.4.20 (`tools/api_subset_check.sh`).
Surface pixel output is diffed against the reference library
(`tests/run_surface_diff.sh`).

### SDLop extensions (`<SDL3/SDLop.h>`) — the asyncinput-style API

```c
#include <SDL3/SDLop.h>

/* zero-cost native constants: SDLop_KEY_W, SDLop_BTN_LEFT, SDLop_REL_X, ...
   (identical to Linux evdev codes, like asyncinput's NI_* constants) */

void on_raw(const SDLop_RawEvent *ev, void *ud) {   /* worker thread! */
    if (ev->type == SDLop_EV_KEY && ev->code == SDLop_KEY_W && ev->value) {
        /* ~µs after the kernel saw it */
    }
}
SDLop_RegisterRawEventCallback(on_raw, NULL);  /* like ni_register_callback */

SDLop_RawEvent raws[64];
int n = SDLop_PollRawEvents(raws, 64);         /* like ni_poll */

SDLop_RawInputAvailable();     /* raw callback/poll worker is running? */
SDLop_GetRawEventCount();
SDLop_SetWindowClearColor(w, 0x30, 0xA0, 0x40);  /* no renderer needed */
```

`SDLop_RawEvent` = `{ device, type, code, value, timestamp_ns }` — exactly
`struct input_event` semantics. The standard SDL event queue keeps working in
parallel; mix both models freely.

## Prebuilt libraries

Every CI run publishes the libraries it built as downloadable artifacts - no
build required, no toolchain to install. Open the run (Actions -> CI -> the run
for your commit), scroll to **Artifacts**, and download the one you want:

Every name starts with the platform and its architecture (`linux-x86_64`,
`windows-x86_64`, `web-wasm32`), then the configuration. Only these builds are
produced and that is what the names say; nothing else is built or claimed.
One artifact per configuration: the Windows rows are split into
three shards to run the tests in parallel, but the build is not split, so only
the first shard publishes and there is nothing to tell apart.

Linux is built for both architectures GitHub hosts natively: x86_64 (Debug,
Release, Release+LTO) and arm64 (Debug). The arm64 row is not decoration -
`src/SDL_thread.c` and `src/video/sdlop_gl_offload.c` have `__x86_64__` /
`__i386__` branches, so it is the only build that compiles the other side of
those `#if`s and runs the tests on it. GitHub has no other Linux architecture:
ARM32 runners were retired in November 2026.

| artifact | static library | shared library |
|---|---|---|
| `SDLop-linux-x86_64-Release-LTO` | `libsdlop.a` | `libSDLop.so` |
| `SDLop-linux-x86_64-Release` / `-Debug` | `libsdlop.a` | `libSDLop.so` |
| `SDLop-linux-arm64-Debug` | `libsdlop.a` | `libSDLop.so` |
| `SDLop-windows-x86_64-Release-LTO` | `libsdlop.a` | `libSDLop.dll` + `libSDLop_import.dll.a` (MinGW) |
| `SDLop-windows-x86_64-Debug` | `libsdlop.a` | `libSDLop.dll` + `libSDLop_import.dll.a` (MinGW) |
| `SDLop-windows-x86_64-msvc-Release` / `-Debug` / `-Release-LTO` | `sdlop.lib` | `SDLop.dll` + `SDLop_import.lib` (MSVC) |
| `SDLop-web-wasm32-Release` / `-Debug` / `-Release-LTO` | `libsdlop.a` (wasm32-wasi) | - (wasm is static only) |

Each zip is a drop-in tree:

```
include/SDL3/...        the public headers, matching these binaries
include/webgpu/...
lib/                    the libraries above
BUILD_INFO.txt          commit, build time, runner, run id, and a
                        size + sha256 table for every file
```

**Pick MSVC or MinGW by your compiler, not by your OS.** The `windows-*`
artifacts are cross-compiled with `x86_64-w64-mingw32`; their import library
(`.dll.a`) cannot be linked by `cl.exe`, and the `msvc-*` `.lib` files cannot be
linked by MinGW. Both ship the same API.

```sh
Every command below was run against the unpacked artifacts before this
section was written.

```sh
# Linux, shared
gcc app.c -I include -L lib -lSDLop -Wl,-rpath,'$ORIGIN/lib' -o app

# Linux, static
gcc app.c -I include lib/libsdlop.a -lm -ldl -lpthread -o app

# MinGW, shared. NOTE: -lSDLop_import, not -lSDLop - on Windows the shared
# library's import archive carries the dll's name (see CMakeLists, where that
# is forced by NTFS being case-insensitive and sdlop.lib being taken).
x86_64-w64-mingw32-gcc app.c -I include -L lib -lSDLop_import -o app.exe

# MinGW, static - Windows resolves imports at link time, so the system
# libraries the code calls have to be named:
x86_64-w64-mingw32-gcc app.c -I include lib/libsdlop.a -o app.exe \
    -lwinpthread -lws2_32 -luuid -lole32 -loleaut32 -luser32 -lgdi32 \
    -lshell32 -ladvapi32 -limm32 -lversion -lsetupapi -lopengl32

# MSVC, shared
cl app.c /I include /link lib\SDLop_import.lib
```

Independent of artifacts, the CI also **caches what it repeats**: the SDL 3.4.20
reference build (43-58 s per job), the ccache object directory per
(platform, build type, LTO) triple - measured 81 % hit rate and 52 s -> 43 s on
a run where the key was restored - and apt's package lists. The Wine tests run
as three shards, each with its own X display and Wine prefix, because 36 of the
29 tests there are `RUN_SERIAL` by necessity and cannot overlap on one desktop.

Artifacts are kept for 30 days and are tied to the commit in `BUILD_INFO.txt`.
An artifact is uploaded even when the row's tests fail (`if: always()`), so a
binary is always available for the commit a bug report names - check the
`BUILD_INFO.txt` hash against your checkout before trusting one from a red run.

## Build

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build -j
ctest --test-dir build            # headless tests

# Optional: compare public layouts and every SDLK_*/SDL_KMOD_*/SDL_SCANCODE_*
# constant with stock SDL3 3.4.20 headers (CI runs this)
cmake -S . -B build-abi \
  -DSDL3_REFERENCE_INCLUDE=/path/to/SDL3/include
cmake --build build-abi -j
ctest --test-dir build-abi -R abi_check --output-on-failure
```

### Build time

Three things set the wall-clock cost of a build, all of them platform-neutral:

**The library is compiled once, not twice.** `sdlop` (static) and
`sdlop_shared` are built from the same sources through one `OBJECT` library, so
51 files are compiled rather than 102. On a 2-core machine with everything but
the dummy/fbdev/X11 drivers disabled, a clean `-j2` build went from **19.3 s to
12.9 s** with identical symbol counts (1189 in the static library, 798 exported
by the shared one), because half the build was two copies of the same work.
Anything that changes code generation has to be set on `sdlop_objects`, not on
the two libraries - they no longer compile anything. `DLL_EXPORT` and
`SDLOP_THREADS_BACKEND` are the two that matter, and both are applied there.

**A compiler cache is picked up automatically** when one is installed:

```sh
cmake -S . -B build              # uses ccache/sccache if present
cmake -S . -B build -DSDLOP_COMPILER_CACHE=off   # or =ccache, =sccache
```

It works the same way for zig cc, gcc, clang and MSVC. The case it is for is
not the first build - nothing can make 51 compiles faster than 51 compiles -
but the branch switch, the reconfigure and the "touched a core header" rebuild.
Measured here after touching `src/internal/sdlop_internal.h`: **9.0 s**, which a
warm cache turns into copies.

**Debug builds are the fast ones.** A clean Debug build (`-O0 -g`, no LTO) is
6.0 s against 12.9 s for the optimised one on 2 cores, because the optimiser is
most of the work. That is the configuration to iterate in; the optimised builds
are the ones that get measured.

**The tests can be built against either library.** `SDLOP_TEST_LINK`
(`static` default, `shared`, `both`) decides which one the suite links. `both`
additionally builds a `_shared` twin of every test that uses only public API and
runs it - 95 of the 127 test sources qualify; the other 32 call internals like
`SDLOP_SendKeyboardKey` that the version script hides, and those can only ever
link statically. Before this, 0 of 43 test targets linked the shared library, so
a symbol that compiled but was not exported was caught only by the export-list
diff, never by running anything.

**LTO is one switch, it is for optimised builds only, and it is checked rather
than assumed.** `-DSDLOP_LTO=ON`:

| | gcc | clang / zig |
|---|---|---|
| flag | `-flto=auto` | `-flto=thin` |

A Debug build ignores it, and says so. Link-time optimisation optimises
optimised code; at `-O0` there is nothing cross-translation-unit to inline, and
the flag took the Debug build from **6.0 s to 54.8 s** on 2 cores — nine times
the cost for no benefit, in the configuration whose whole point is fast
iteration. `-g` stays, since it is only 0.8 s of that 6.0 s and a debug build
without debug info is not a debug build.

Four things had to be right before LTO worked in Release, and each failed
silently first: `INTERPROCEDURAL_OPTIMIZATION` has to be set on the object
library (the shared and static libraries compile nothing now); the switch has to
be enabled *before* the test targets are created, because `add_link_options`
only reaches targets made after it; the zig toolchain has to name an archiver or
`CMAKE_C_COMPILER_AR` stays `NOTFOUND`; and GCC has no `-flto=thin`. Sizes on
wasm, `snake.wasm`: Release+LTO 172 KB vs 178 KB.

**The browser test suite sizes itself to the machine's memory, not just its
cores.** Each test launches a headless Chromium holding a WebGPU device on
SwiftShader. On 2 cores / 1982 MB the WebGPU batch at `-j4` peaks at 1880 MB -
inside 5% of the machine - and at that margin an unrelated leak tips the run
into swap, where tests miss their 180 s timeouts and look like code failures
rather than a thrashing box. The default is now `min(2 x cores, 6, RAM / 600 MB)`,
so that machine runs 3 at a time and the suite takes 17.6 s (36/36).
`ctest -j N` still overrides it.

Build switches: `SDLop_BUILD_TESTS`, `SDLop_BUILD_EXAMPLES`,
`SDLop_BUILD_BENCHMARKS` (all ON by default) and `SDLop_BUILD_TOOLS` (default:
same as `SDLop_BUILD_TESTS`). The tools are `wl_injector` and the behaviour
probes. On Linux, `SDLop_INPUT_BACKEND=epoll` (default) selects the single
multiplexing input worker; `SDLop_INPUT_BACKEND=threads` selects one
blocking-`read()` thread per device instead, supervised by a small control
thread that cancels the readers at shutdown. Both backends feed the same
SPSC rings and callback API; the threads backend serializes ring publication
because several device threads can publish concurrently. The Wayland input injectors are skipped, with a configure message,
when wayland-client, libxkbcommon or the vendored virtual-input protocol
XMLs (`tests/protocols/`) are missing.

The manually driven Wayland behavior trace is built with the tools
(`SDLop_BUILD_TOOLS`) but is not registered with CTest because it waits for
an external input script:

```sh
cmake --build build --target behaviour_probe_wayland
SDLOP_DISABLE_RAW_INPUT=1 WAYLAND_DISPLAY=wayland-0 \
  ./build/behaviour_probe_wayland --seconds 8 > wayland-trace.txt
```

The program prints `READY-INPUT` after the window is configured. At that point,
use the same compositor-side key/pointer script for SDLop and stock SDL3, then
compare the traces. Use `--relative` when comparing relative-pointer behavior.
A reference driver ships with the repo: once `READY-INPUT` appears, run
`./build/behaviour_probe_inject` (target `behaviour_probe_inject`) to replay
the scripted enter/motion/click/key/wheel sequence on sway or any compositor
implementing the wlr virtual-pointer + virtual-keyboard protocols.
`SDLOP_DISABLE_RAW_INPUT=1` is important: it forces SDLop to use Wayland seat
input rather than `/dev/input`.

Build deps: `wayland-protocols` + `wayland-scanner` (for the generated
protocol code) and the `wayland-client`/`xkbcommon`/`EGL` **headers** — all
standard on Wayland distros. Static `libsdlop.a` and shared `libSDLop.so`
are produced.

Runtime loading is SDL3-style dynamic: `libwayland-client.so.0`,
`libxkbcommon.so.0`, `libEGL.so.1`, `libwayland-egl.so.1`, `libvulkan.so.1`
and the X11 libraries (`libxcb.so.1`, `libxcb-shm.so.0`, `libxcb-xkb.so.1`,
`libxkbcommon-x11.so.0`, `libxcb-xinput.so.0`, `libxcb-randr.so.0`, and
`libX11.so.6` + `libGL.so.1` for GLX, `libX11.so.6` also for EGL stacks
without `EGL_EXT_platform_xcb`) are all `dlopen`-ed on demand — nothing optional is linked
(`objdump -p libSDLop.so` shows NEEDED: libc and libm only). Apps link just
`-lsdlop` (plus `-lpthread -ldl -lm` where the toolchain doesn't fold them
into libc). Missing libs degrade gracefully: no wayland-client -> dummy
video driver; no xkbcommon -> windowing still works; no libxcb-shm /
-xkb / -xinput / -randr -> X11 uses `xcb_put_image`, core keymaps,
warp-based relative mode and a single root display. Override probe names
with `SDLOP_LIB_WAYLAND` / `SDLOP_LIB_XKB` / `SDLOP_LIB_EGL` /
`SDLOP_LIB_XCB` / `SDLOP_LIB_XCB_SHM` / `SDLOP_LIB_XCB_XKB` /
`SDLOP_LIB_XKBCOMMON_X11` / `SDLOP_LIB_XCB_XINPUT` / `SDLOP_LIB_XCB_RANDR` /
`SDLOP_LIB_X11` (the value `none` disables a module).

Driver order is wayland → x11 → kmsdrm → fbdev → dummy (X11 is used when
`WAYLAND_DISPLAY` is unset or the compositor is unreachable);
`offscreen` is explicit-only (`SDL_VIDEODRIVER=offscreen`) and never part of
the automatic fallback, so headless auto-detection still ends at `dummy`;
`SDL_VIDEODRIVER=x11` forces it, e.g. to run under XWayland. Building the X11
driver needs only the xcb **headers** (`libxcb*-dev`, `libxkbcommon-x11-dev`);
without them it is skipped (`-DSDLOP_VIDEO_X11=OFF` disables it explicitly).

### Choosing a GPU

On a machine with more than one GPU, or one with a software rasterizer and a
real GPU, SDLop picks the hardware device first. To name a device explicitly:

```sh
SDLOP_VULKAN_GPU=NVIDIA      ./app    # Vulkan only, by name
SDLOP_GL_GPU=1               ./app    # OpenGL/EGL only, by index
SDLOP_GPU=software           ./app    # both APIs
```

Each accepts an index into the hardware-first device list, the words
`hardware` / `software`, or a case-insensitive fragment of the device name
(`AMD`, `NVIDIA`, `RADV`, `llvmpipe`). `SDLOP_VULKAN_GPU` / `SDLOP_VK_GPU` and
`SDLOP_GL_GPU` beat the shared `SDLOP_GPU` / `SDLOP_GPU_DEVICE`.

The same syntax works from code, because every `SDLOP_*` knob is a hint:

```c
SDL_SetHint(SDLOP_HINT_GPU, "NVIDIA");           /* SDLOP_GPU */
SDL_SetHint(SDLOP_HINT_VULKAN_GPU, "software");   /* SDLOP_VULKAN_GPU */
```

A selector that matches nothing is an **error**, not a silent fallback: the GL
path refuses to create a window (`SDL_GetError()` names the variable, the value
and the devices that do exist) and the Vulkan path fails
`vkEnumeratePhysicalDevices` with `VK_ERROR_INITIALIZATION_FAILED`. Rendering on
the wrong GPU without saying so is the failure this exists to prevent.
`SDLOP_GPU_STRICT=0` downgrades it to a warning for applications that would
rather start anyway.

The `offscreen` driver renders OpenGL the same way stock SDL3's offscreen
driver does: it takes the first EGL device that initializes and gives each
window a pbuffer of the window size, so `SDL_GL_SwapWindow` is
`eglSwapBuffers` on that pbuffer. Nothing is read back and nothing is copied:
there is no display to copy to. A GPU is not required — on a machine without
one this is Mesa's `EGL_MESA_device_software` (llvmpipe), which is reported at
`SDL_LOG_CATEGORY_VIDEO` level as `SDLop: offscreen OpenGL via EGL (llvmpipe
… (software))` so it is never mistaken for hardware. This path is this
driver's own, independent of `SDLOP_GL_OFFLOAD`, whose GPU-render-plus-copy
mechanism has nothing to present to here. Vulkan is the opposite case: with no
native `VK_EXT_headless_surface` implementation, requests fall through to the
generic Vulkan offload, which renders on a device and reads back into this
driver's RAM framebuffer — that readback is the only output, so it is
meaningful.

```sh
SDL_VIDEODRIVER=offscreen ./build/test_offscreen        # software + GL
SDL_VIDEODRIVER=offscreen ./build/test_gl_offload_offscreen
```

Tests that need privileges/compositor skip cleanly:

```sh
WAYLAND_DISPLAY=wayland-0 ctest --test-dir build   # wayland integration test
xvfb-run -s "-screen 0 1280x1024x24" ctest --test-dir build  # X11 suite
sudo ./build/test_evdev_uinput                     # raw evdev end-to-end
```

### Drop-in use with binaries built against stock SDL3

`libSDLop.so` exports only `SDL_*`, every symbol tagged with stock SDL3's
version node `SDL3_0.0.0` (`tools/sdlop.sym`, CMake option
`SDLOP_SYMBOL_VERSIONING`, default ON). That makes two setups work:

```sh
# 1. alias: no rebuild of SDLop needed
mkdir -p dropin && ln -sf "$PWD/build/libSDLop.so" dropin/libSDL3.so.0
LD_LIBRARY_PATH=$PWD/dropin ./app-built-against-SDL3

# 2. real SDL3 file names: libSDL3.so.0.4.20, SONAME libSDL3.so.0 (opt-in,
#    because it collides with an installed SDL3)
cmake -S . -B build-sdl3 -DSDLOP_SDL3_SONAME=ON && cmake --build build-sdl3
LD_LIBRARY_PATH=$PWD/build-sdl3 ./app-built-against-SDL3
```

Both load without the "no version information available" warning. Things
stock SDL3 apps rely on that SDLop now matches: `SDL_CreateWindow` without
`SDL_Init` initializes video + events (`SDL_WasInit` = `0x4020`), init flag
dependencies (`GAMEPAD` → `JOYSTICK` → `EVENTS`), GLX contexts on X11, the
gamepad/joystick API (real evdev devices when present, no-device behaviour
otherwise) and the `SDL_filesystem.h` helpers (`tests/test_dropin_compat.c`,
`tests/test_evdev_joystick.c`, `tests/test_glx.c`). An app that calls an
SDL3 function outside SDLop's subset still fails to load with "undefined
symbol": run it with `LD_BIND_NOW=1` to see all of them at once.

### Web (WebAssembly, no Emscripten)

```sh
# zig is picked automatically when it is on PATH (`pip install ziglang`);
# -DWASI_SDK_PATH=/opt/wasi-sdk or -DSDLOP_WASM_CC=clang also work
cmake -S . -B build-web -G Ninja \
      -DCMAKE_TOOLCHAIN_FILE=cmake/wasm32-wasi.cmake \
      -DCMAKE_BUILD_TYPE=Release
cmake --build build-web -j
ctest --test-dir build-web -E _browser       # the .wasm modules under node
CHROME_PATH=/usr/bin/chromium \
  ctest --test-dir build-web -R _browser     # real DOM + WebGL/WebGPU runs
```

#### Threads (opt-in)

The web build is threadless by default: `SDL_CreateThread` fails with
"SDL threads are not supported on the web" and the artifact imports nothing
pthread-shaped (`test_web_no_pthread` guards that). A **separate, opt-in
build** adds real WebAssembly threads — each worker instantiates the same
module against one shared `WebAssembly.Memory`; there is still no Emscripten
and no emscripten pthreads:

```sh
cmake -S . -B build-web-threads -G Ninja \
      -DCMAKE_TOOLCHAIN_FILE=cmake/wasm32-wasi.cmake \
      -DCMAKE_BUILD_TYPE=Release \
      -DSDLOP_WEB_THREADS=ON
cmake --build build-web-threads -j
ctest --test-dir build-web-threads -E _browser    # node
CHROME_PATH=/usr/bin/chromium \
  ctest --test-dir build-web-threads -R _browser  # Chromium (JSPI + COOP/COEP)
```

What the option buys, and what it costs:

* **Headers**: the page must be cross-origin isolated
  (`Cross-Origin-Opener-Policy: same-origin` + `Cross-Origin-Embedder-Policy:
  require-corp`) or `SharedArrayBuffer` does not exist. A threaded artifact on
  a page without those headers is refused at load with a readable error, not
  at the first spawn. Node needs no headers.
* **Link flags**: `-Wl,--shared-memory -Wl,--import-memory
  -Wl,--max-memory=<bytes>` plus `-matomics -mbulk-memory` at link time; the
  loader requires a maximum of at least 128 MiB (worker stacks and TLS are
  reserved at the top of linear memory: 1 MiB stacks, 64 KiB TLS slots, 64
  threads maximum) and interposes its own locked `malloc` — wasi-libc's
  allocator is not multi-instance safe (measured).
* **Main-thread waits**: joining from the page's main thread needs a
  suspendable stack (JSPI, present in Chromium 158). Without it, waits return
  "SDL_WaitThread would block on a stack that cannot wait" instead of
  spinning. Node's main thread waits directly in `Atomics.wait`.
* **Worker rejections** (named errors, never a hang or a DOM call): a worker
  cannot create threads (`SDL_CreateThread`), cannot pump events
  (`SDL_PumpEvents`), and other main-thread-owned host calls fail the same
  way.

The reasoning behind the mechanism is `docs/web-threads-feasibility.md`
(Phase 0) and `docs/web-threads-design.md` (Phase 1).

Each browser test launches its own headless Chromium with a software Vulkan
adapter and spends most of its life waiting for one to start, so the suite is
CPU-idle when run one at a time: about 39 s here, against about 16 s with four
running at once. Configure writes a small `bin/ctest` wrapper into the build
directory that sets a default `CTEST_PARALLEL_LEVEL` (two browsers per core,
capped at six) and otherwise passes everything through, so a plain `ctest` gets
that scheduling without anyone having to remember `-j`. Put
`build-web/bin` on `PATH` to use it. It is a default and nothing more: an
explicit `ctest -j N` wins, an already-exported `CTEST_PARALLEL_LEVEL` is left
untouched, and `SDLOP_NO_PARALLEL_TESTS=1` disables it completely. More than about three browsers per core
is counterproductive - they start missing their navigation timeouts and fail for
reasons that have nothing to do with the code.

There is no Emscripten anywhere: no `emcc`, no `emscripten.h`, no JS glue
generated by a toolchain. The library is compiled to a plain **wasm32-wasi
reactor** and talks to the page through a small, explicit ABI:

| piece | file | what it is |
|---|---|---|
| toolchain | `cmake/wasm32-wasi.cmake` | picks zig / wasi-sdk / clang-with-sysroot, sets `SDLOP_WEB_BUILD` (see `docs/web.md`) |
| C <-> JS contract | `src/video/web/sdlop_web_host.h` | the `sdlop_host_*` imports (canvas/DOM/GL/sensors/battery) plus the three that implement sleeping - `sdlop_host_can_suspend`, `sdlop_host_sleep_ns`, `sdlop_host_sleep_spin_ns`, declared in `src/internal/sdlop_platform.h` next to the macros that choose between them - and the exports the page calls (`sdlop_web_entry`, `sdlop_web_frame`, `sdlop_web_on_*`, the GL string/mapping allocators); only i32/f64 cross the boundary, strings go through a scratch arena. The full description is `docs/web.md` |
| video driver | `src/video/web/sdlop_web.c` | `SDL_CreateWindow` -> `<canvas>`, resize/fullscreen/pointer lock/title, pixel density from `devicePixelRatio` (`SDL_WINDOW_HIGH_PIXEL_DENSITY` sizes the backing store), software-framebuffer presenter |
| GL | `src/video/web/webgl_api.def` + `tools/gen_webgl.py` | WebGL 1 / GLES 2 and WebGL 2 / GLES 3 context selection plus the declared GL entry points are wasm imports from module `gl`; the generator emits C trampolines (so `SDL_GL_GetProcAddress` works), the import table and the JS dispatcher |
| GL object names | `web/gl_handles.mjs` | WebGL returns and takes JavaScript objects where GL uses `GLuint`s: a per-context registry maps one to the other, so `glCreateShader`/`glGenBuffers`/... hand the app a name and `glBindTexture`/`glUseProgram`/... get it back (0 means "no object", like GL) |
| WebGPU C API | `include/webgpu/webgpu.h`, `src/video/web/sdlop_webgpu.c` | thin ownership/descriptor adapter for the vendored upstream API: all 202 exported entry points are present and proc-address tested; of those, 139 are written out and the other 63 are `DEFINE_OBJECT_REFS` / `DEFINE_LABEL` expansions. GPU work stays in the browser |
| WebGPU host bridge | `web/webgpu.mjs`, `src/video/web/sdlop_webgpu_host.h` | the `wgpu` wasm import module forwards to `navigator.gpu` and translates descriptors through a little-endian binary ABI; it does not implement a GPU backend or pull in a native WebGPU runtime |
| WebGPU tables | `src/video/web/webgpu.json`, `tools/gen_webgpu.py` | generates numeric enums, proc lookup names and the shared limit-field order from the pinned upstream spec |
| JS runtime | `web/sdlop.mjs` | instantiates the module, implements WASI (`clock_time_get`, `random_get`, `fd_write`, ...), WebGL/WebGPU wiring and DOM input |
| static keymap | `src/SDL_keyboard_web.c` | US layout table; no xkbcommon on the web |

The browser driver selects WebGL 1 for the GLES 2 baseline and WebGL 2 when an
ES context with `SDL_GL_CONTEXT_MAJOR_VERSION >= 3` is requested. A WebGL 2
request fails rather than silently becoming WebGL 1 when the browser cannot
create it, and `SDL_GL_GetAttribute()` then reports the version that really is
current rather than the attributes the request left behind. The bridge covers
**every function operation in the core Khronos WebGL 1 and WebGL 2 IDL** (the
extension IDL's methods live on extension objects and are not bridged - see
`docs/web.md`), plus the
GLES C spellings WebGL names differently (`glClearDepthf` -> `clearDepth`,
`glDepthRangef` -> `depthRange`, `glGetString`/`glGetStringi` ->
`getParameter`, the `glGen*`/`glDelete*` pairs -> `createX`/`deleteX`) and three
WebGL-only operations without a GLES C entry point: `glGetBufferSubData`,
`glDrawingBufferStorage`, `glIsContextLost`.

On the GLES side the table is:

* **GLES 2.0: 141 of 142 functions.** The only gap is `glShaderBinary`, which
  WebGL 1 does not provide. The count is name coverage: every listed entry
  point is reachable on the context version that needs it, while the
  extension-provided ES 3 parity functions (instancing, VAOs, draw buffers)
  are not offered on WebGL 1 - those extensions are not advertised there.
* **GLES 3.0: 242 of the 246 functions in `gl3.h`.** The four that WebGL 2
  deliberately does not provide are `glGetProgramBinary`, `glProgramBinary`,
  `glProgramParameteri` and `glShaderBinary` - and `SDL_GL_GetProcAddress()`
  returns NULL for them, as the IDL says it must.
* **GLES 3.1/3.2:** not provided, and `SDL_GL_GetProcAddress()` returns NULL
  for every one of them. WebGL 2 is ES 3.0: there is no WebGL call behind
  `glMemoryBarrier`, the `glDispatchCompute` family, SSBOs, atomic counters,
  `glGetBooleani_v` (an ES 3.1 entry point - it is not part of ES 3.0, so it is
  not in the table) or the other 3.1 additions. ES contexts above 3.0 are
  refused at creation rather than downgraded, and with no current context the
  ES 3 entry points are refused too.

`glGetString`/`glGetStringi` follow the GLES 3 rules: `GL_EXTENSIONS` is a
`GL_INVALID_ENUM` from `glGetString` on a WebGL 2 context, the extensions come
from `glGetStringi(GL_EXTENSIONS, i)` with `GL_NUM_EXTENSIONS`, the names are
reported in their GLES spelling through a WebGL-to-GLES mirror table, every
reported extension is enabled when the context is created, and probing one
through `SDL_GL_ExtensionSupported()` enables it in the WebGL context too. The generated table has 245 entries, and
`tests/web/test_gl_dispatch.mjs` checks it against the IDL list (every method
has an entry point, every entry point names a method that exists) on every
build, in node, against a mock context.

Extension-only features remain conditional on the browser supporting them;
probing an extension through `SDL_GL_ExtensionSupported()` activates it in the
WebGL context. The bridge handles pixel-transfer packing/unpacking, PBO offsets,
integer and non-square uniforms/attributes, object/query/sampler/sync lifetimes,
transform feedback, emulated buffer mapping/readback, compressed texture data,
instanced/range drawing, uniform-block queries, invalidation, and 64-bit state.
The software-surface presenter uses GLES 2-compatible shaders, reusing an
existing app context on a GL window or creating a WebGL 1 context for a
software-only window.

#### WebGPU

Include `<SDL3/SDLop_webgpu.h>` for the browser integration helpers and
`<webgpu/webgpu.h>` for the complete C API. `SDLop_webgpu.h` is intentionally
separate from `<SDL3/SDLop.h>`: WebGPU is browser-only, the desktop SDLop
library does not export the `wgpu*` API, and no Emscripten headers or loader
are involved. The wasm runtime supplies the WebGPU imports automatically.

A canvas is an exclusive graphics context: the same canvas cannot be used for
both WebGL and WebGPU. Create a surface from an SDL window with
`SDLop_WebGPUCreateSurface(window, instance)`, or from a page canvas selector
with `SDLop_WebGPUCreateSurfaceForSelector(instance, "#canvas")`. Then use the
usual upstream `wgpuSurfaceConfigure`, `wgpuSurfaceGetCurrentTexture`, and
`wgpuSurfacePresent` calls. The canvas format should normally come from
`SDLop_WebGPUGetPreferredCanvasFormat()`; if a configure asks for any other
format the bridge configures with the preferred one instead and logs a warning
naming both, rather than present a channel-swapped image. Any `viewFormats` the
caller supplied move with the base format - the sRGB twin follows it, since an
sRGB view over a linear canvas is how a page gets gamma-correct drawing, and
anything unrelated to the replaced format is left alone. A view format tied to
the old base that cannot be mapped would otherwise dangle and make the whole
`configure()` call fail, leaving the surface on its previous configuration. Only the `opaque` and
`premultiplied` composite alpha modes exist on a canvas. `auto` (the value a
caller gets from `WGPU_SURFACE_CONFIGURATION_INIT`) is resolved to `opaque`
silently, because that is what the browser does with an absent alpha mode;
`unpremultiplied` and `inherit` are resolved to `opaque` with a warning, since
they ask for different compositing than they get.

The window layer owns the canvas backing store: it is sized from the logical
window size times the device pixel ratio, and a surface configure does not
resize it. A configure whose width/height disagrees with the canvas logs a
warning and leaves the size alone - size the window, not the surface.

`test_web_webgpu_surface_browser` configures a surface with each of these and
reads the *configured* state back, so the coercion is asserted rather than
logged: a request for `bgra8unorm` when the browser prefers `rgba8unorm` must
land on `rgba8unorm`, `premultiplied` must survive as `premultiplied`, and the
modes without a canvas equivalent must land on `opaque`. Reading the state back
is the only version of this check that cannot pass by accident - a rejected
configure keeps the previous, also-legal, configuration.

`wgpuSurfaceGetCurrentTexture` returns `Error` when the surface is not
configured, the canvas has no size, or the device is lost, and logs the reason
the browser gave. A bare error status with no reason is the least useful thing
a rendering stack can report, because the visible symptom is just a black
canvas.

Browser promise completions and frame pacing are described under
[Async, frames and JSPI](#async-frames-and-jspi).

Adapter/device requests, compilation/error-scope queries, queue completion and
buffer mapping use the upstream callback-info and `WGPUFuture` API. Browser
promise completions honor the callback modes: spontaneous callbacks dispatch
immediately, process-events callbacks are drained by
`wgpuInstanceProcessEvents()`, and wait-any callbacks are drained from
`wgpuInstanceWaitAny()`. Applications using `SDL_MAIN_USE_CALLBACKS` can
continue from these callbacks without blocking the page. `wgpuInstanceWaitAny()` with a nonzero
timeout requires the `TimedWaitAny` instance feature and a JSPI-capable browser;
without JSPI, use callbacks instead. See `examples/webgpu_triangle.c` for a
callback-driven render loop; its browser CTest requires successful pipeline setup
and at least one submitted frame. `tests/test_web_webgpu.c` plus
`tests/web/run_webgpu_mock_test.mjs` provide a Node mock integration check, while
`test_web_webgpu_compute_browser` runs an actual compute dispatch, storage binding,
buffer copy, and asynchronous map readback in Chromium. The
`test_webgpu_api_coverage` CTest verifies that the bridge still defines every
upstream API symbol; the wasm integration test resolves every symbol through
`wgpuGetProcAddress()` as well.

"202/202 entry points" and "202/202 doing GPU work" are different claims, and the
README should not let them blur: of the 202, 139 are written out and 63 are the
`AddRef`/`Release` and `SetLabel` macros, which are object bookkeeping rather
than GPU calls. The GPU work is the 112 `wgpu_*` imports declared in
`src/video/web/sdlop_webgpu_host.h` and implemented in `web/webgpu.mjs` -
112 declared, 112 implemented, none missing on either side.

The mock is deliberately kept on the "does it draw a picture" side: it models
the canvas texture's pixels, applies a pass's clear, paints the fragment colour
its render pipeline declares, and fails unless the centre of the canvas holds
that colour. That catches the blank-canvas class of bug - a pass that ran but
put nothing on the target - which counting `draw()` calls does not. It is still
a mock: descriptor *validity* is the browser's business, and
`test_web_webgpu_depth_browser` is the check that answers to a real device (see
below).

##### Depth and stencil

`test_web_webgpu_depth_browser` is the depth-tested pass test. It renders two
triangles that cover exactly the same pixels, the red one at z = 0.25 and the
green one at z = 0.75, reads the colour target back with
`copyTextureToBuffer`, and requires the centre pixel to be red. If the depth
attachment is not doing its job the green triangle wins and the test fails; if
the pass is invalid the pixel comes back transparent and it fails differently.
Both messages name what happened.

The test exists because the bridge used to drop a depth/stencil load or store
op that was left at its `WGPU*_INIT` value. `WGPULoadOp_Undefined` is `0`, and
the enum-to-string table omits zero-valued names, so decoding produced
`undefined` and the key was silently omitted - producing an attachment that the
browser rejects, and a pass that draws nothing at all. Any attachment that sets
only a store op (or only a clear value) was affected.

The bridge now reads the raw op codes and describes each aspect in exactly one
of two shapes: read-only aspects carry `depthReadOnly` / `stencilReadOnly` and no
ops at all, writable ones carry a complete load/store pair. A lone op is
completed from the caller's other fields rather than dropped - a load with no
store is completed with `store`, a store with no load with `clear`, and an
untouched writable aspect with `clear` then `store`.

Which aspects are emitted at all is decided by the attachment's format, because
the formats disagree: `depth24plus` rejects any stencil field, while
`depth24plus-stencil8` rejects an attachment that does not describe both. The
bridge remembers a texture's format at creation and carries it through
`createView`, so it knows which aspects exist. Where it cannot honour what the
caller asked for - a stencil op on a depth-only format, depth ops on a
stencil-only one, or ops on an aspect marked read-only - it resolves the
descriptor to something valid and logs what it dropped, rather than either
forwarding an invalid pass or discarding the request silently.

An op code is not the same thing as an unset op code. `WGPULoadOp` has a real
zero, so `enumStr()` returning `undefined` can mean either "the caller left it
at `_INIT`" or "the descriptor holds a number that is not in the enum". The two
need opposite treatment: the first is completed with a default, the second
refuses the pass, because guessing an operation for an unrecognised code turns a
broken descriptor into a pass that runs and does something else. `enumCodec()`
separates them, and both `test_web_webgpu_aspects` colour and depth/stencil cases
check it - a colour attachment with a bogus code throws a `TypeError` out of
`beginRenderPass` rather than raising a validation error, so a half-built
descriptor cannot even be observed by the caller.

A view may select a single aspect, and what happens then depends on whether the
format has the aspect being left out - measured on Chromium 156:

  - view selects an aspect the format does not have (`depth-only` of
    `depth24plus`, `stencil-only` of `stencil8`) - refused when the *view* is
    created, so there is no pass to record at all;
  - view drops an aspect the format *does* have (`depth-only` of
    `depth24plus-stencil8`) - a legal view and an illegal attachment, "must
    encompass all aspects of its texture's format";
  - view selects the only aspect the format has (`depth-only` of
    `depth24plus`) - **valid**, and accepted.

That third case used to be warned about as though it would be rejected: a
diagnostic accusing a working pass. The bridge now separates them, and the test
proves the absence of the false warning as well as the presence of the true one
(`--forbid-log` / `--require-log` on the runner), because a C-side PASS cannot
distinguish "the pass worked" from "the pass worked and the bridge complained
about it anyway".

That finding was one instance of a class, so the whole decode path was audited
before merge (see `ENUM_AUDIT.md`). Every one of the 75 places that turns a
`WGPU` enum code into a JavaScript value now declares which of three policies it
follows:

  - **required** — the device rejects the object with the field absent, so a code
    that is not in the enum refuses the `create()` and names the field and the C
    enum (`requiredEnum()`);
  - **optional** — the field has a documented default, so `_Undefined` keeps its
    meaning and only an unrecognised code is reported (`optionalEnum()`);
  - **tri-state** — `WGPULoadOp` / `WGPUStoreOp` / `WGPUOptionalBool`, where the
    zero member and an unknown code mean different things (`enumCodec()`).

`test_web_webgpu_aspects_browser` covers those shapes by running each one as a
real pass under a validation error scope and requiring no error. It ends with a
control case - a buffer with an illegal usage, which the bridge forwards
verbatim - that must be rejected, so the test proves its scopes are observing the
device rather than merely staying quiet.

One thing the tests earned: reverting the read-only handling makes four of those
shapes fail, and reverting the lone-op completion makes two fail. Both of those
regressions existed in an earlier draft of this work and were caught by this
test, not by review.

##### Async, frames and JSPI

The runtime calls the module's `sdlop_web_frame` once per animation frame and
measures how long **that call** took - the clock starts immediately before the
call, not at the top of the tick, because the tick also does its own work and
charging that to the app reports 4 ms frames as 18 ms ones. A frame that throws
or rejects is measured too: the start time outlives the call's scope, because
the frame someone wants to hear about is often the one that died. A frame over the 16 ms budget is logged with its
duration (the first one, then every sixtieth) because a missed frame budget does
not crash - it turns into slow motion with no explanation. A module built with
the web video driver must export `_initialize`, `sdlop_web_entry` and
`sdlop_web_frame`; a mismatch is reported at load time rather than as a
`TypeError` thrown from inside a `requestAnimationFrame` callback.

`SDL_Delay()` suspends properly when the browser has JSPI
(`WebAssembly.Suspending`); without it, it busy-waits and blocks the page. The
runtime logs both the fact and the browser's user agent when a build asked for
JSPI and did not get it, since which browser is in use is the first question
that answer raises. Rendering a frame and waiting for a GPU future are separate
concerns: the synchronous `wgpu*Create*` calls do not spin waiting for the
browser - they return immediately, and completion arrives through the
`WGPUFuture` a caller already has.

The public helper surface also covers `GPUCanvasContext.getConfiguration()`,
`GPUDevice.importExternalTexture()`, and
`GPUQueue.copyExternalImageToTexture()` (methods that are browser-WebGPU-specific
rather than part of the portable C header). External DOM objects are held by
opaque IDs; release handles obtained through
`SDLop_WebGPUQuerySelectorExternal()` or `SDLop_WebGPUGetWindowCanvasHandle()`
with `SDLop_WebGPUReleaseExternal()`.

Notes:

* the module runs one thread, so `SDL_CreateThread` fails like on any
  threadless platform, and semaphores are counters. The mutex/once/rwlock/TLS
  primitives compile to plain code (`src/internal/sdlop_platform.h`,
  `src/SDL_thread.c`) rather than to wasi-libc's pthread shims, so the link does
  not depend on how complete those shims are: a toolchain that ships none of
  them links this build fine, and the built objects reference no `pthread_*`
  symbol at all. Any wasm32-wasi toolchain with wasi-libc works (zig 0.11
  through 0.17 are checked; wasi-sdk likewise). Sleeping is the one thing a
  wasm module cannot do on its own, so `SDL_Delay`/`SDL_WaitEventTimeout` go
  through one host import and the runtime decides: with **JSPI**
  (`WebAssembly.Suspending`/`promising`, auto-detected) the sleep really is a
  timer and suspends the wasm stack, so the page keeps running while the app
  sleeps; without it the same import spins and blocks the page, as before.
  Nothing changes in C either way, and `SDL_MAIN_USE_CALLBACKS` stays the entry
  point that never needs to block;
* raw evdev input is unavailable by design: the `SDLop_*` raw APIs report
  unsupported and standard SDL events come from the DOM;
* motion is `DeviceMotionEvent`, and the runtime back-fills the SDL sensor API
  from it the way SDL3's own emscripten backend does: with `SDL_INIT_SENSOR` a
  page exposes two sensors named `Accelerometer` and `Gyroscope` (`SDL_GetSensors()`
  reports both; under node, or in a browser without the API, none), the
  non-portable type is the sensor type, `SDL_OpenSensor()` starts the DOM listener
  and closing the last sensor of a kind stops it, and readings arrive as
  `SDL_EVENT_SENSOR_UPDATE` plus in `SDL_GetSensorData()` - published from the
  event pump (`SDL_UpdateSensors()`, which honours `SDL_HINT_AUTO_UPDATE_SENSORS`)
  rather than straight from the DOM callback, again like SDL3. The numbers are
  SDL's, not the DOM's: the accelerometer's gravity part is re-normalized to
  `SDL_STANDARD_GRAVITY` (`accelerationIncludingGravity - acceleration`, scaled),
  and `rotationRate` becomes rad/s with `alpha/beta/gamma` mapped to `x/y/z`. A
  reading the page reports as `null` is skipped rather than reported as zero.
  a browser with `DeviceMotionEvent` reports both sensors whether or not the
  machine has the hardware - desktop Chrome does, and then no reading ever
  arrives (SDL3's emscripten backend is the same: its sensor count is a constant
  2). iOS 13+ needs `DeviceMotionEvent.requestPermission()` from a user gesture,
  so the request made when a watch starts - in `SDL_AppInit`, where there is
  never a gesture - cannot be granted; the runtime therefore retries on the next
  *deliberate* pointer or touch press (`pointerdown`/`mousedown`/`touchend`, in
  the capture phase) and the readings start when the user accepts the prompt,
  with no app-side hook. Deliberate is the point: a keystroke never raises the
  prompt (typing is not a request for motion data), and neither does a press
  aimed at an `input`/`textarea`/`select` or a `contenteditable`, which would
  otherwise ask for motion permission over somebody's form field. A page that
  wants the prompt only from its own button - or never - passes
  `loadSDLop({ autoMotionPermission: false })` and calls `await
  host.requestMotionPermission()` from that handler; it resolves to
  `"granted"`, `"denied"` or `"prompt"` (a refusal for want of a gesture is not
  cached as a verdict, and `"denied"` is final), and a second call while a
  request is in flight joins it instead of asking the platform twice;

  Two consequences of copying SDL3 exactly, worth knowing before reading the
  numbers as an inertial measurement:

  * the gyroscope's `x/y/z` are SDL3's mapping of the DOM's `alpha/beta/gamma`,
    which the DOM defines as rotation about the device's z/x/y axes. The gyro
    frame therefore differs from the accelerometer frame by that relabelling -
    it is SDL3's convention, kept so a page and a desktop read alike;
  * the gravity part is scaled by the *sum* of the absolute components, not by
    the vector length (SDL3's formula). Along an axis the reading is exactly
    `SDL_STANDARD_GRAVITY`; an oblique device reads low - about 7.7 m/s² at
    (-2.5, 0.5, 9.6) instead of 9.81. Tilt thresholds should be tuned against
    bytes, not against physics;
* sensors keep working in a background tab only as well as `DeviceMotionEvent`
  does - the browser stops delivering while the page is hidden, so an app should
  not treat a gap in readings as "still". The API is the ordinary one, so the
  same code runs on the desktop evdev backend:

  ```c
  SDL_Init(SDL_INIT_SENSOR | SDL_INIT_VIDEO);
  int count = 0;
  SDL_SensorID *ids = SDL_GetSensors(&count);            /* 2 in a page, 0 without */
  SDL_Sensor *accel = NULL;
  for (int i = 0; i < count; i++) {
      if (SDL_GetSensorTypeForID(ids[i]) == SDL_SENSOR_ACCEL) {
          accel = SDL_OpenSensor(ids[i]);
      }
  }
  SDL_free(ids);
  /* later, from the event loop / SDL_AppEvent */
  if (event->type == SDL_EVENT_SENSOR_UPDATE) {
      /* event->sensor.data[0..2] in m/s^2, gravity included */
  }
  ```

  (`SDL_OpenSensor()` is what starts the page's `deviceMotion` listener; with
  none open the runtime does not listen at all.)
* the callback entry point is driven from `requestAnimationFrame`
  (`sdlop_web_frame()` once per frame); a classic
  `while (!done) { SDL_PollEvent(&e); SDL_Delay(16); }` loop works when the
  browser has JSPI (its sleeps yield, the page stays alive, the module keeps its
  own stack) and freezes the page where it does not, which is what
  `tests/test_web_block.c` tells apart. Events are pumped *and dispatched* on
  every frame, so `SDL_AppEvent` never waits; `SDL_HINT_MAIN_CALLBACK_RATE` caps
  `SDL_AppIterate` only ("20" runs it 20 times a second, "waitevent" only when
  there is input - a 1 Hz app still sees input one frame after it happens);
* **stack switching (JSPI)** is used when the browser has it - Chromium ships
  it on by default, Firefox and Safari do not yet - and it is opt-out, not
  opt-in: `loadSDLop({ jspi: false })` (the test shell takes `?jspi=0`) keeps
  the spin path. The runtime wraps one import, `sdlop_host_sleep_ns`, in
  `WebAssembly.Suspending`, and the calls it makes into the module through
  `WebAssembly.promising` are the entry point, each frame and `_initialize` -
  the stacks a sleep may suspend. It does *not* guess: `SDLOP_SLEEP_NS` asks
  `sdlop_host_can_suspend()` first and spins (`sdlop_host_sleep_spin_ns`) when
  the answer is no, so a suspending call is never made from a stack that cannot
  take it (which would trap, abort the C call half-way and lose whatever it was
  doing). The answer is no inside a DOM handler, and that is load-bearing:
  `sdlop_web_on_key` and friends stay plain synchronous calls because they push
  events and `SDL_PushEvent()` runs the app's event watchers - a press whose
  debouncing watcher slept as a suspension would let its release, dispatched
  next, be queued in front of it, and an app tracking `pressed[key]` would be
  left with the key stuck down (`tests/test_web_dom_sleep.c` checks the order).
  There the sleep spins, exactly as the desktop blocks the thread that is
  pushing an event, and the handler completes with its events queued in order.
  On the app's own stack a sleep does suspend, so a blocking `main()` keeps the
  page alive. A frame that suspends is not re-entered: the next
  `requestAnimationFrame` is noted and taken after the module resumes. At most
  the app's own call is suspended (one entry point or frame, plus whatever is
  nested in it); DOM handlers are never left half-way. "Is this stack plain?"
  is not a guess that call sites have to remember to declare: the host reaches
  the module through an export view that marks every call that is not one of the
  three promising entry points (`web/sdlop.mjs`, `makeExportView()`), so a new
  listener or lookup cannot forget it. The price of spinning there is that a
  sleep in a watcher stalls the tab for as long as it sleeps - and a *wait* in a
  watcher (`SDL_WaitEventTimeout` from an event watch, say) can never see new
  input, since nothing else runs; the desktop has an input thread that keeps the
  queue moving, the web does not. A sleep lasts at least as
  long as asked - `setTimeout()` takes whole milliseconds, so the runtime
  re-arms it until its clock agrees, which is the "on or after" that
  `SDLOP_SLEEP_UNTIL_NS` promises. Asyncify is not involved anywhere - there is
  no Emscripten in this build;
* a pump pass runs each due timer at most once: a repeating timer whose callback
  takes longer than its interval is re-armed for the next frame instead of
  running again inside the same pump (which would freeze the page). The pass
  counts passes instead of comparing timestamps, because the browser's clock is
  coarser than the nanoseconds SDL counts in: `SDL_AddTimerNS(1, ...)` used to
  slip through the guard twice per pump; timers created *during* a pass wait for
  the next one, so a callback that keeps adding timers cannot spin;
* DOM input is in CSS pixels, SDL is in window (logical) units. Mouse
  coordinates *and* the pointer-lock delta (`movementX`/`movementY`) are scaled
  by the logical size over the CSS box, so a canvas displayed at twice its
  logical size (responsive CSS, a stretched fullscreen, a scaled layout) reports
  `(200,100)` as `(100,50)` instead of putting the pointer outside the window,
  and a 10 px mouse movement turns the app by 5 px rather than twice as far as
  the mouse moved. Note it is the *logical* size, not the backing store: on a
  high-density window those differ by the pixel ratio, and SDL3's emscripten
  backend divides by the CSS size too;
* pixel density follows the page, as in SDL3's emscripten backend. The display's
  desktop mode reports the page's `devicePixelRatio` as its `pixel_density` and
  `SDL_GetDisplayContentScale()` returns the same number, while the display's
  bounds stay in CSS pixels. A window created with `SDL_WINDOW_HIGH_PIXEL_DENSITY`
  gets a backing store of `w*ratio x h*ratio` with the CSS box left at `w x h`,
  so the compositor maps one canvas pixel to one device pixel instead of
  upscaling a soft buffer: `SDL_GetWindowSizeInPixels()` is the pixel size,
  `SDL_GetWindowPixelDensity()` the ratio, and the window surface
  (`SDL_GetWindowSurface()`) is sized in pixels. A window without the flag stays
  1:1 and reports a density of 1, which is also how an app detects that it is on
  a low-density canvas. Re-read on `SDL_SetWindowSize`, because a browser zoom or
  a move to another display changes the ratio. A page that lays the canvas out
  itself (`#canvas { width: 100% }`, a grid cell) keeps that layout: the runtime
  asks SDL3's `external_size` question at window creation (a 1x1 backing store,
  then read the CSS size back) and leaves `style.width/height` alone when the
  answer is "the page owns it" - the buffer still grows to `w*ratio`, and input
  still maps back through the CSS box. (SDL3 also adopts the CSS size as the
  window size there; SDLop keeps the size the app asked for, so
  `SDL_GetWindowSize()` stays predictable, and the page decides the layout.)
* the page's `#canvas` is the screen, and it is measured in **CSS pixels**:
  `sdlop_host_canvas_width()`/`height()` - and with them the display's size -
  report the element's CSS box, not its backing store, which on a high-density
  window is `ratio` times bigger. Before `64d9799` the two were always the same
  number, so an app that used `SDL_GetDisplayBounds()` as a pixel count needs to
  scale it by `SDL_GetDisplayContentScale()`. The web backend registers one root
  display, and its bounds, desktop mode, fullscreen list entry and usable bounds
  follow the window that owns that canvas - not the newest window, which is just
  another canvas on the page, and not the size the canvas had at `SDL_Init()`.
  The display is sized when such a window is created (the ordinary
  `SDL_CreateWindow(w, h)` path), on a resize the page makes, on
  `SDL_SetWindowSize`, and it falls back to the canvas' size when that window is
  destroyed (the element stays in the page). A change sends
  `SDL_EVENT_DISPLAY_DESKTOP_MODE_CHANGED` and
  `SDL_EVENT_DISPLAY_USABLE_BOUNDS_CHANGED`;
* a resize the page makes - its own code, a fullscreen the browser entered or
  left, a device-pixel-ratio change - reaches the app as
  `SDL_EVENT_WINDOW_RESIZED` / `SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED`, and in
  fullscreen the canvas renders at the display's real pixels instead of
  stretching its old backing store; SDL's own `SDL_SetWindowSize` does not come
  back as an event;
* the page owns the lock keys. The DOM modifier mask in a key event already
  carries the new Caps/Num/Scroll Lock state, so `SDL_GetModState()` reports it
  and the library does not toggle it a second time;
* there are no files, so `fd_seek` answers `ESPIPE` for stdin/stdout/stderr
  rather than pretending to have seeked;
* WebGL has no client-side vertex/index arrays: bind a buffer with
  `glBufferData` and pass byte offsets to `glVertexAttribPointer` /
  `glDrawElements` (the software-framebuffer presenter does exactly that);
* pixel transfers honour GLES pixel-store layout: alignment, row length and
  row/pixel skips for pack and unpack, plus image height/image skips for WebGL 2
  unpack. Rows are padded to 4 bytes by default, so a 1x2 RGB image spans 8
  bytes; `glPixelStorei(..., 1)` means tightly packed rows. The marshalled span
  ends at the last transferred pixel (not padding after the final row), and is
  bounded to available wasm memory so malformed sizes become GL validation
  errors rather than JavaScript typed-array exceptions. Transfer views use the
  type WebGL requires: `GL_UNSIGNED_SHORT_5_6_5` goes in as a `Uint16Array`,
  `GL_FLOAT` as a `Float32Array`, `GL_UNSIGNED_INT_24_8` as a `Uint32Array` -
  a `Uint8Array` of the same memory is rejected with `GL_INVALID_OPERATION`;
* the state queries (`glGetIntegerv`/`glGetFloatv`/`glGetBooleanv`) go through
  `getParameter()`, and any result that is an object - a binding, a framebuffer
  attachment, `GL_VERTEX_ATTRIB_ARRAY_BUFFER_BINDING` - comes back as the GL
  name (`GL_ARRAY_BUFFER_BINDING` -> the name `glGenBuffers` handed out);
* `glGetString` gives every queried name its own storage *per context*, like GL
  does: the pointer an app keeps from `glGetString(GL_VERSION)` still reads as a
  version after `GL_VENDOR`/`GL_RENDERER` were queried, and creating or
  destroying another context does not move it. Those copies are released when
  the context goes - `SDL_GL_DestroyContext` *and* the window that owned it
  being destroyed without that call - so creating and dropping windows does not
  accumulate them;
* `glGetString(GL_EXTENSIONS)` reports **GLES** names, which is not what a
  WebGL context says. `WEBGL_compressed_texture_s3tc` is reported as
  `GL_EXT_texture_compression_s3tc`, and a name with no GLES spelling -
  `GL_WEBGL_*` exists in no GLES header, and the debug/lose-context extensions
  are browser-only - is not reported at all. `GL_NUM_EXTENSIONS` counts the list
  an app can actually read, rather than the browser's own list, so indexing it
  with `glGetStringi` stays in bounds. This matters because a renderer written
  against GLES asks for `GL_EXT_draw_buffers` and friends, and
  `SDL_GL_ExtensionSupported()` compares the string exactly;
* an extension is only reported if its entry points work. On WebGL 2
  `WEBGL_draw_buffers` reports as `GL_EXT_draw_buffers`; on WebGL 1 it is
  dropped along with `ANGLE_instanced_arrays`, `OES_vertex_array_object` and
  `EXT_disjoint_timer_query`, because those expose their API through the
  extension object (`glDrawBuffersWEBGL`, `glBindVertexArrayOES`,
  `glDrawArraysInstancedANGLE`, ...) and this bridge dispatches core methods
  only. Answering `true` there would mean `SDL_GL_GetProcAddress()` returns
  NULL for the function the app just asked about. An extension whose methods
  arrive in core ES 3.0 is reported, and its core entry points are reachable
  through the ES 3 gate;
* every extension that is reported is also enabled when the context is created.
  WebGL extensions are opt-in, so without this a shader with `#extension
  GL_OES_standard_derivatives : enable` fails to compile on a context that
  reports `GL_OES_standard_derivatives` - a state no native ES 2.0/3.0 driver
  produces, because there an advertised extension already works. Probing an
  extension still enables it, so the answer never depends on which came first.
* a window surface and a GL context can be used on the same window, as in stock
  SDL: the canvas has exactly one WebGL context, so the software presenter
  blits through the one the app draws with. It saves the app's state before the
  blit - current program, viewport, the active texture unit and the bindings of
  that unit and of unit 0 (which it uploads and samples on), the `ARRAY_BUFFER`
  binding, unpack alignment, the vertex attrib arrays it uses, and the enable
  bits that would cut a full-screen quad (depth test, blending, scissor,
  culling, stencil) plus the colour mask - and restores all of it afterwards,
  along with the context that was current. Presenting therefore neither changes
  what the app sees nor what its next frame draws with;
* a uniform location of `-1` ("the shader does not use this uniform") is ignored
  by every setter - the scalar `glUniform1f/2f/3f/4f` and `glUniform1i/2i/3i/4i`
  as well as the `*v` and matrix ones - without raising a GL error, as GL says,
  so the app's next real error is reported on the very next `glGetError()`;
* an object name that names nothing is never handed to WebGL, where passing
  `null` for a program or shader throws a `TypeError` that would take the whole
  module (the page) down. The error follows GL: `0` is not an error at all
  (`glBind*(.., 0)` and `glUseProgram(0)` unbind, `glDelete*(0)` does nothing),
  a name that was issued and then deleted is silently ignored by the deleters
  and answered `false` by `glIs*`, and a name that was never issued - or is a
  live object of another class - is `GL_INVALID_VALUE`;
* every pointer and count the C side passes is checked against wasm memory
  before it becomes a typed-array view, and every view is clamped. A bad
  pointer, an overflowed size, a NaN or negative count, a string without a
  terminator and a pointer past the end of the heap all become an empty or
  clamped view (and so a GL error or a no-op), never a JavaScript `RangeError`:
  an exception thrown out of a wasm import aborts the module, which on the web
  is the whole page. `tests/web/test_gl_dispatch.mjs` drives every entry point
  with hostile arguments to keep that true;
* a lost context is not an exception either: the runtime answers the calls
  WebGL refuses after `WEBGL_lose_context` (`getParameter`, `getError`,
  `isContextLost`) and everything else stays a no-op, so an app's event loop
  keeps running until it hears about the loss;
* GLboolean arguments reach WebGL as real booleans: a C `GLboolean` is "any
  non-zero", and the four such arguments (`glVertexAttribPointer`'s
  `normalized`, `glColorMask`, `glDepthMask`, `glSampleCoverage`'s `invert`)
  are explicitly coerced (`!!value`) before they cross the import. WebIDL
  would coerce a number via `ToBoolean` anyway, so this is defense in depth,
  not something WebGL itself rejects. `glIsBuffer()` and the
  other identity queries answer from the object-name registry with the class
  the name was created as: a `glGen*` name is reserved but not an object until
  its first *successful* bind (ES: names "acquire state and type only when they
  are first bound"), a `glCreate*` name is an object immediately, and a name
  handed to a call of another class is `GL_INVALID_OPERATION` instead of a
  WebIDL `TypeError` through the wasm import;
* `glActiveTexture` selects the unit it is given. The generated table used to
  translate its parameter as an object name (the parameter is *called*
  `texture`), so every unit but 0 became `glActiveTexture(0)`: multitexturing
  silently sampled unit 0. Object-name arguments are chosen by type now - they
  are `GLuint`, or a uniform `location` (`GLint`) - so the unit number passes
  through;
* a scalar answer to `glGetVertexAttribfv` is written as the `GLfloat` it is
  (an integer view read back as a float is a denormal such as 5.6e-45);
* GLES spellings whose WebGL method is named differently are mapped
  (`glClearDepthf` -> `clearDepth`, `glDepthRangef` -> `depthRange`) instead of
  becoming silent no-ops;
* deleting a shader or a program does not free its name while GL keeps the
  object alive: an attached shader and the current program stay valid (and keep
  rendering) until they are detached / no longer current, exactly as in
  Chromium. Buffers, textures, framebuffers and renderbuffers die on the spot;
* ES 3.0 requests select WebGL 2 and the generated entry-point table includes
  the exposed ES 3.0 APIs; unsupported profiles or versions above ES 3.0 fail
  explicitly instead of silently creating a lower-level WebGL context;
* strings the library hands the page - window titles, `SDL_OpenURL` - are
  copied into the runtime's fixed 4096-byte arena with a bound, so a long title
  is truncated instead of running off the end of it;
* `SDL_OpenURL()` only opens `http:` and `https:` URLs: a page that runs a
  module it does not fully trust must not be talked into `javascript:` or
  `data:` (they execute in the page's own origin). A refused URL makes
  `SDL_OpenURL()` return `false` with an error. A popup blocker cannot be
  detected - with `noopener`, `window.open()` returns `null` by spec whether the
  tab opened or not - so a blocked popup is silent, and the call reports success;
* `sdlop_host_eval()` - the test hook that evaluates JavaScript in the page - is
  off unless the host opts in with `loadSDLop({ allowEval: true })`, which
  `tests/web/shell.html` and `run_node_test.mjs` do. A page that embeds somebody
  else's module never has to hand it an unrestricted `eval()`;
* the web build carries its own `SDL_qsort_r` (wasi-libc has no `qsort_r`):
  the partition is three-way, so 10k equal keys cost ~10k comparisons instead
  of the ~50M a two-way partition needs;
* file dialogs, D-Bus theme/progress and the session bus are stubbed out: a
  browser has none of them.

`tests/web/` is the whole harness: `shell.html` (a `#canvas` and nothing else),
`run_node_test.mjs` (runs a module under node: no DOM, so the dummy driver) and
`run_browser_test.mjs` (serves the build directory and drives headless Chromium
through puppeteer-core). `test_host_policy.mjs` checks the runtime's own
guard rails without a module or a browser: the `allowEval` gate, the
`SDL_OpenURL()` scheme allowlist, and the iOS motion-permission state machine
(a request refused for want of a gesture must not be cached, the retry it arms
on the next deliberate press has to reach the platform and be removed afterwards,
a keystroke or a press in a text field must not raise it, and
`autoMotionPermission: false` must leave nothing armed).
`test_canvas_size.mjs` does the same for pixel density against a stub DOM: the
backing store, the CSS box (including a canvas the page lays out itself, which SDL
must not resize), the unit SDL is told about and the unit mouse events arrive
in. `test_web_hidpi` runs in Chromium twice, once at 1x and once with
`--scale 2` (a puppeteer viewport with `deviceScaleFactor: 2`, because headless
Chromium ignores `--force-device-scale-factor`), so the high-density path is
measured at both ratios and not just compiled. `test_web` covers both environments - node: dummy
driver + keymap table + sorting + timers; browser: window on `#canvas`, synthetic
`KeyboardEvent`/`MouseEvent`/`WheelEvent` injected with `sdlop_host_eval()`
flowing through the DOM listeners into the SDL queue (including a canvas shown at
twice its backing size, for absolute positions and for pointer-lock motion), a
page-made and an SDL-made resize with the display's bounds/mode following them,
a window created at a size of its own moving the display while a second window
does not,
`beforeunload` close request, WebGL
context + `glGetString`, software-surface blit with the canvas read back to prove
the pixels arrived (the clear color is read back too, so a
dispatcher that drops a call cannot pass on `glGetError` alone) - while
`test_web_gl` drives a whole
resource workflow (shaders, program, scalar and matrix uniforms, VBO, texture,
FBO + renderbuffer, draw, `glReadPixels`, state queries incl. object-valued
ones, row alignment, packed 16-bit uploads, `glGetString` results that survive a
second context, string slots released with a window destroyed without
`SDL_GL_DestroyContext` (checked with counting allocators), `-1` uniform
locations ignored by every setter, a window surface presented on a GL window
leaving the app's program, viewport, bindings, unpack alignment and vertex
attrib array - and its current context - exactly as they were (and presenting
anyway with the app's scissor box, colour mask and depth test in force), stale
names that answer `GL_INVALID_VALUE`
without taking the module down, scalar `glGetVertexAttribfv` answers, the GLES
spellings, deferred deletion, deletes) and `test_web_frames` / `test_web_rate` prove the
`SDL_MAIN_USE_CALLBACKS` loop (one blit per frame, clean shutdown) and
`SDL_HINT_MAIN_CALLBACK_RATE` in both environments, including that a 1 Hz loop
still dispatches events immediately and that a frame sleeping 400 ms in
`SDL_AppIterate` neither nests the module nor stops the loop - and that a key the
page dispatches *while that frame is suspended* reaches the app through a DOM
handler whose event watch sleeps, i.e. the one state where "is this stack plain?"
decides between spinning and a trap. `test_web_block` is
the other way round: a classic blocking `main()` (half its frames wait in
`SDL_Delay`, the rest in `SDL_WaitEventTimeout`) with the page asked whether it
was alive meanwhile - a 10 ms `setInterval` in the page has to tick while the app
sleeps, which it cannot do when the module spins, so the test fails without JSPI
(`--jspi 0`) and passes with it. `test_web_dom_sleep` is the DOM side of the
same thing: an event watch that sleeps 5 ms, once for an event pushed from C and
once for a key the page dispatches (the handler the DOM calls must not trap - the
event has to arrive either way - and its sleep must not let the next event
overtake it: a press whose watcher sleeps is followed by its release, and the app
has to see them in that order), plus 20 sub-millisecond sleeps that must not come
back early. The two web examples are loaded in the browser too
(`--alive`): the page has to answer after a few seconds, which it cannot do if a
blocking loop froze the tab - and `--alive` also requires the module to be *still
running* at that point, so an example that cannot create its window and exits
during startup fails instead of answering, and an uncaught error in the page
fails any test. That makes 16 tests in the web build.

The suite is verified against two compositors (13/13 on both):

| compositor                | renderer | notes                                            |
|---------------------------|----------|--------------------------------------------------|
| sway 1.10 / wlroots 0.18  | pixman   | full suite incl. virtual input + pointer lock    |
| weston 14 headless        | GL/no-op | wlr-virtual-input tests skip (protocol absent)   |

Highlights:

- `test_gl_matrix` — ES 2.0, ES 3.0, GL 3.3 core, GL 4.5 core contexts on
  llvmpipe; FBO clear/read-back per config; `SDL_GL_SHARE_WITH_CURRENT_CONTEXT`
  verified by reading context A's texture through an FBO in shared context B.
  (Mesa gives at least the requested version — llvmpipe reports ES 3.2 / 4.5.)
- `test_vulkan` — instance/device/swapchain, render pass clear, image→buffer
  read-back, present on lavapipe.
- `test_vulkan_compute` — compute pipeline from embedded SPIR-V
  (`tests/shaders/compute_fill.comp`), storage buffer + descriptor set,
  dispatch + fence, all 256 outputs verified.
- `test_virtual_input` — end-to-end input against a real compositor via the
  wlr virtual-input protocols (XMLs vendored from wlroots 0.18 in
  `tests/protocols/`): pointer enter at an exact position, xkbcommon keymap +
  key events, buttons, wheel, pointer-lock relative motion, absolute motion
  after unlock. On sway it drives a second SDLop client connection.

## Examples

- `examples/window.c` — classic SDL3 loop; **compiles unmodified against real
  SDL3 too** (verified). Built for the web (as is `surface_plasma`) it uses
  `SDL_MAIN_USE_CALLBACKS` instead: a blocking loop only works where the
  browser can suspend the wasm stack (JSPI), so the callback entry point stays
  the portable route,
  and `tests/web/run_browser_test.mjs --alive` loads the examples in Chromium
  and checks the tab still answers, so the artefacts someone opens first are
  tested rather than assumed.
- `examples/snake.c` — complete game, and the end-to-end consumer of the sensor
  path: `SDL_GetSensors` → `SDL_OpenSensor` → `SDL_GetSensorData` /
  `SDL_EVENT_SENSOR_UPDATE` → `SDL_CloseSensor`, steering by tilt where a
  browser (or a phone) has an accelerometer and by arrows/WASD everywhere else.
  Built for the web with `SDL_MAIN_USE_CALLBACKS`, like the other examples, and
  loaded in Chromium by `--alive` so the sensor build is exercised, not assumed.
- `examples/wasd.c` — asyncinput-style: raw callback drives movement, with
  automatic SDL-queue fallback when raw input is unavailable (on X11/Wayland
  run it with `SDLOP_RAW_INPUT=1` for the raw path).
- `examples/raw_latency.c` — measures kernel→callback latency percentiles
  (asyncinput `read_keys` equivalent).
- `examples/surface_plasma.c` — software rendering: plasma drawn straight
  into the zero-copy shm window surface (on the web: one frame per animation
  frame, through the same presenter).
- `examples/gl_triangle.c` — OpenGL ES 2 triangle via EGL (llvmpipe on
  GPU-less systems), with center-pixel read-back.
- `examples/vulkan_clear.c` — full Vulkan swapchain loop via `SDL_Vulkan_*`,
  cycling clear color verified by `vkCmdCopyImageToBuffer` read-back. With
  `--offload` it runs on the offload GPU (NVIDIA included, via transparent
  swapchain emulation) and reads back into shm/dumb framebuffers.
- `examples/vulkan_stress.c` — heavier GPU workload: compute-updated instanced
  particles, an offscreen scene pass and a post-process pass, with animated
  frame checksums. It follows SDLop's capability-based offload policy by
  default; `--offload` and `--native` force either path. Defaults are a modest
  60 frames at 320x180 with 256 particles; the full stress preset is
  `--frames 300 --size 1280x720 --particles 4096`.
- `tests/mini_compositor.c` — a tiny purpose-built Wayland compositor
  (wl_seat + pointer-constraints + relative-pointer) that makes the pointer
  lock integration testable without a seat-capable compositor.

## Notes & limitations

- Raw evdev input needs read access to `/dev/input` (root or `input` group);
  otherwise SDLop silently uses window-system input. On X11/Wayland it is off
  unless `SDLOP_RAW_INPUT=1`; then SDL events follow the window system's
  focus, while the raw callback/poll API, like asyncinput, sees the whole seat.
- Wayland cannot position toplevel windows: `SDL_SetWindowPosition` returns
  false for them. Popup and tooltip windows are `xdg_popup`s placed relative
  to their parent (menus grab input and close on outside clicks). Requests
  without a Wayland protocol (always-on-top, borders size; opacity and icon
  when the compositor lacks alpha-modifier / xdg-toplevel-icon) report "That
  operation is not supported", as in SDL3. Optional protocols used when the
  compositor offers them: xdg-decoration (server-side borders), xdg-activation
  (raise/flash), idle-inhibit (screensaver), keyboard-shortcuts-inhibit
  (keyboard grab), pointer constraints (mouse grab, mouse rect, relative
  mode), alpha-modifier (opacity), xdg-toplevel-icon, xdg-dialog (modal),
  xdg-foreign (`SDL_PROP_WINDOW_WAYLAND_XDG_TOPLEVEL_EXPORT_HANDLE_STRING`,
  the file chooser portal's parent).
  `SDL_WINDOW_TRANSPARENT` windows get ARGB8888 shm buffers and window
  surfaces (premultiplied alpha, as in stock), start fully transparent
  (`SDLop_SetWindowClearColor` makes the clear opaque) and EGL configs with
  alpha (`SDL_GL_ALPHA_SIZE` 8 when it was 0); every other window that is
  fully opaque sets a `wl_surface` opaque region so the compositor can skip
  blending. GL rendered through the offload fallback (no native EGL window)
  is still presented opaque.
- X11 specifics: EWMH (`_NET_WM_STATE`) is used for fullscreen/maximize when a
  WM advertises it; without a WM SDLop emulates both (borderless
  display-sized window, like SDL3's legacy path). Key repeat is detected via
  XKB detectable auto-repeat (timestamp pairing as fallback) and generated
  client-side like on Wayland. Relative mouse mode = XInput2 raw motion +
  confined pointer grab + blank cursor; warp-to-center without XInput2.
  Content scale follows `SDL_VIDEO_X11_SCALING_FACTOR`, `Xft.dpi`, then
  `GDK_SCALE`. Desktop OpenGL uses GLX like stock SDL3 (loaders such as
  GLEW need `glXGetCurrentDisplay()`), on a private Xlib connection.
  OpenGL ES uses GLX as well when the server has
  `GLX_EXT_create_context_es_profile` (any ES version; the older
  `GLX_EXT_create_context_es2_profile` alone: ES 2.0) on top of
  `GLX_ARB_create_context_profile`, which avoids an EGL detour on drivers
  whose GLX path is the fast one. Unlike stock, the ES version is not capped
  by `GL_ARB_ES3_compatibility`: the driver is asked, and a version it
  refuses falls back to EGL (on every EGL path, X11/Wayland/KMSDRM, the ES
  version is passed like stock: X.0 as `EGL_CONTEXT_CLIENT_VERSION`, X.Y
  through `EGL_KHR_create_context`, so an unavailable version fails instead
  of returning a different one). `SDL_VIDEO_FORCE_EGL=1` (everything),
  `SDL_OPENGL_ES_DRIVER=1` (GLES only) and systems without usable GLX use
  EGL (`EGL_PLATFORM_XCB_EXT`, else `EGL_PLATFORM_X11_EXT`); `SDL_EGL_*`
  return NULL for GLX contexts, as in stock. GLX contexts honour
  `SDL_GL_CONTEXT_NO_ERROR` (`GLX_ARB_create_context_no_error`),
  `SDL_GL_CONTEXT_ROBUST_ACCESS_FLAG` / `SDL_GL_CONTEXT_RESET_NOTIFICATION`
  (`GLX_ARB_create_context_robustness`) and
  `SDL_GL_CONTEXT_RELEASE_BEHAVIOR` (`GLX_ARB_context_flush_control`), each
  only when the server has the extension (otherwise ignored). Framebuffer
  attributes (`SDL_GL_ALPHA_SIZE`, `SDL_GL_DEPTH_SIZE`, `SDL_GL_STENCIL_SIZE`,
  ...) pick the driver's best `glXChooseFBConfig` match and OpenGL windows
  are created with that config's X visual, as in stock SDL3 / GLFW (RGB888 +
  depth 0 gets exactly that; set them before `SDL_CreateWindow`).
  `SDL_GL_GetAttribute` reports the realised sizes of the current context
  (all backends), like stock. Swap control:
  `GLX_EXT_swap_control` (+ `_tear` for adaptive vsync, interval -1), else
  MESA, else SGI; as in stock SDL3, `SDL_GL_SetSwapInterval` fails with "not
  supported" when there is none (e.g. Xvfb).
  `SDLOP_X11_NO_SHM=1` disables MIT-SHM. Layout switches (`setxkbmap`, XKB
  group changes) are followed live and reported as
  `SDL_EVENT_KEYMAP_CHANGED`; without libxcb-xkb only full keymap changes
  are seen, not group switches.
- Keyboard layouts (Wayland, X11, evdev): keycodes follow the active xkb
  layout with SDL3's rules: `SDL_EVENT_KEY_DOWN` carries the unshifted key,
  non-Latin layouts (ru, el, ...) keep the US-QWERTY letter keycodes, and
  AZERTY keeps `SDLK_1`... on the number row while
  `SDL_GetKeyFromScancode(..., false)` reports the layout's symbol
  (`й`, `&`, `é`...). Call `SDL_StartTextInput(window)` to receive text: text
  delivery and dead-key/Compose processing are inactive by default, and stopping
  text input ends that compose session. Composition uses xkbcommon's compose
  tables (locale from `LC_ALL`, `LC_CTYPE`, `LANG`, else `C`; needs
  libxkbcommon >= 0.5 and the X11 Compose data, otherwise text is emitted
  uncomposed).
- Input methods (`SDL_StartTextInput`): X11 uses XIM (as stock SDL3).
  Wayland uses `zwp_text_input_v3`; when the compositor doesn't offer it,
  Fcitx 5 or IBus is used over D-Bus (their session-bus portals), as stock
  SDL3 does. The choice follows stock's `SDL_IM_MODULE` (`fcitx`, `ibus`,
  anything else turns it off), then `XMODIFIERS` / `GTK_IM_MODULE` /
  `QT_IM_MODULE`; with none of those set, only an input method that is
  already running is used. Nothing touches the bus until text input starts,
  and keys go to the input method only while text input is active.
  Committed text arrives as `SDL_EVENT_TEXT_INPUT` and the preedit as
  `SDL_EVENT_TEXT_EDITING`. Key events are still delivered for keys the
  input method takes, just without their own text.
- Touch: `wl_touch` on Wayland and XInput 2.2 multitouch on X11 deliver
  `SDL_EVENT_FINGER_*` (x/y/dx/dy normalized to the window, pressure 1 while
  down; on X11 touchID = source device, fingerID = touch id). Like SDL3, the
  first finger also drives a left-button mouse with
  `which == SDL_TOUCH_MOUSEID` (the window systems stop emulating the pointer
  once a client takes touch events); `SDL_TOUCH_MOUSE_EVENTS=0` in the
  environment turns that off. `SDLOP_X11_NO_TOUCH=1` leaves the touch
  selection (and thus the server's own pointer emulation) to X11.
- Relative mouse mode uses real pointer lock (`zwp_pointer_constraints` +
  `zwp_relative_pointer`) on Wayland when the compositor has a seat/pointer,
  and raw evdev deltas when `SDLOP_RAW_INPUT=1` made evdev the input source;
  otherwise deltas come from the relative-pointer protocol.
- Window decorations: X11 uses `_MOTIF_WM_HINTS`; Wayland asks for
  server-side decorations via xdg-decoration (borderless windows request
  client-side mode, and SDLop draws none). Compositors without
  xdg-decoration (e.g. GNOME) show no title bar.
- Wayland software surfaces: the `SDL_GetWindowSurface` pixels are a
  client-side XRGB8888 buffer at a fixed address. Each
  `SDL_UpdateWindowSurface(Rects)` copies the damage into a `wl_shm` buffer
  the compositor has released, then attaches and commits it. Each buffer
  tracks what it has missed, so a present copies only the new damage plus
  the previous frame's. The cycle is two buffers, and a third only while the
  compositor holds both. A present waits for a release only when all three are
  held. That wait dispatches only buffer events, never input or window events.
  Until something is presented, a window shows its clear colour: a 1×1
  buffer scaled with `wp_viewporter`, or a filled full-size buffer when the
  compositor lacks it or `SDLOP_WAYLAND_NO_VIEWPORTER=1`. GL offload frames
  use the same buffer cycle. `test_wayland_buffers` checks all of this
  against a strict test compositor. The GL and Vulkan paths were validated
  against Mesa's software rasterizers (llvmpipe/lavapipe) but work with any
  EGL/Vulkan driver.
- Hardware GPU offload (OpenGL via EGL surfaceless/pbuffer on a hardware
  DRM render node; Vulkan via `VK_EXT_headless_surface` with hardware GPU
  prioritization) activates automatically when the display backend lacks
  native hardware presentation (e.g. `dummy`, `wl_shm`-only Wayland, or
  KMSDRM where the `VK_KHR_display` display/mode/plane/surface probe fails),
  presenting frames back through the window framebuffer (`wl_shm`, DRM dumb
  buffers, or `SDL_GetWindowSurface`). On KMSDRM, auto mode prefers native
  Vulkan WSI when that full capability probe succeeds; the NVIDIA proprietary
  driver is kept on the safe offload path unless selected explicitly with
  `0`/`off`.
  Configure via `SDLOP_OFFLOAD` (global default: `auto`, `0`/`off`/`false`/`no`,
  or `1`/`on`/`true`/`yes`/`force`), overridden per API by
  `SDLOP_GL_OFFLOAD` and `SDLOP_VULKAN_OFFLOAD` (or `SDLOP_VK_OFFLOAD`).
  Like every SDLop option these are also hints: `SDL_SetHint(SDLOP_HINT_GL_OFFLOAD, "0")`
  etc. (environment over a normal hint, `SDL_HINT_OVERRIDE` over both).
- `SDLop_SetWindowClearColor` tints a window that has no surface/GL/Vulkan
  content yet. If a window surface exists, it fills the surface and presents
  it (X11 and Wayland).
- Window surfaces survive resizes. `SDL_GetWindowSurface` keeps returning
  the same `SDL_Surface`, and the driver resizes it in place. Stock SDL3
  instead invalidates the surface, and `SDL_UpdateWindowSurface` fails
  until the surface is fetched again. The resize happens lazily: nothing
  is reallocated while resize events are handled. `SDL_GetWindowSurface`
  resizes the surface once. `SDL_UpdateWindowSurface` first presents the
  frame drawn at the old size, then resizes the surface. New contents start
  at the clear colour. The memory is reused when it fits: Wayland `wl_shm`
  pools and X11 MIT-SHM segments are allocated with 25% headroom. While a
  Wayland compositor reports an interactive resize, SDLop applies one
  configure per frame callback, using the newest one (as stock does).
- Web: the static keymap is US-layout only (browser text input events are
  not used yet); `SDL_GL_SHARE_WITH_CURRENT_CONTEXT` is ignored (WebGL has no
  cross-context object sharing);
  no Vulkan (WebGPU would be the web analog).

## Why "faster"?

1. Zero-allocation fixed-size event structures vs SDL3's dynamically sized
   queue with mutex + per-event bookkeeping.
2. Single-purpose code paths — no subsystem dispatch, no event watches/filters
   layer, no device-object indirection.
3. Lock-free SPSC rings instead of lock-protected queues between threads.
4. No translation on the raw path; one table lookup only when you consume
   SDL events.

## License

zlib license (same as SDL). Scancode/keycode tables and names are derived
from SDL3 headers (© Sam Lantinga, zlib) — attribution in the file headers.
