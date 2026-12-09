# WebGPU blank canvas — root cause, with a real browser

**Status:** root-caused and fixed. All 31 tests pass (17 non-browser, 14 browser).
**Environment:** Chromium 156.0.8078.129, sway 1.10.1 (headless wlroots backend), Debian 13,
no GPU (`/dev/dri` absent) — WebGPU on SwiftShader's software Vulkan (Dawn).
**Toolchain:** zig 0.17.1 + wasi-libc, exactly as `cmake/wasm32-wasi.cmake` specifies.
(No Emscripten anywhere in this project — the earlier "no emcc" excuse was wrong.)

---

## Root cause

**The renderer is correct. Chromium does not composite a WebGPU canvas in this environment.**

Proven by reading the real `webgpu_triangle.wasm`'s canvas texture back **inside the frame**
(a shim on `GPUQueue.prototype.submit`, so nothing stale is read after presentation destroys it):

| sample | actual RGBA | expected |
|---|---|---|
| centre | `[31, 184, 240, 255]` | `vec4f(0.12, 0.72, 0.94, 1.0)` → 31,184,240 |
| corner | `[6, 9, 20, 255]` | clear `(0.025, 0.035, 0.08)` → 6,9,20 |

The triangle is drawn, pixel-exact. Meanwhile a compositor capture (`grim`, the real sway
output) of the same 640×480 canvas region is **100% page background** — the canvas
contributes nothing.

The asymmetry is confirmed with a control page holding a WebGL2 canvas and a WebGPU canvas
side by side: the WebGL2 canvas composites perfectly (solid green), the WebGPU canvas is
absent. So it is specific to the WebGPU presentation path, not a broken compositor.

### Two distinct symptoms, one cause

| mode | symptom |
|---|---|
| **headless** | `getCurrentTexture()` works, then the device is lost — `reason=destroyed`, `message="Device was destroyed."` — and later GPU work fails with `A valid external Instance reference no longer exists` |
| **headed in sway** | no device loss at all; 120–180 frames submitted; the canvas simply never reaches the compositor |

The user's "Device was destroyed" report is **reproduced exactly** (headless). The
"minimal JS page loses its device on a canvas texture but not an offscreen one" report is
**reproduced exactly**. Both are Chrome behaviours, not SDLop bugs.

---

## The actual bug: the test could not tell "rendered" from "blank"

`webgpuTriangleOk` was:

```js
alive.webgpuTriangle.ready === 1 && alive.webgpuTriangle.frames > 0
```

`examples/webgpu_triangle.c` does `++submitted_frames` **unconditionally** after
`wgpuQueueSubmit`, so a completely blank canvas reports `ready=1, frames=N` and the test
passes. That is why a blank window shipped green — verified: the **old** harness passes
`example_webgpu_triangle_browser` in the same browser where the canvas is empty.

There was no pixel assertion to preserve. One is now written (see below).

---

## Fix

`tests/web/run_browser_test.mjs`:

1. **Pixel assertion that works in every mode.** `configure()` on the canvas context is
   wrapped to add `COPY_SRC`; on the 30th `submit()` the canvas texture is copied to a
   buffer and mapped, *before the rAF callback returns* — after presentation the browser
   destroys the texture, which is why naive readback fails with
   `Destroyed texture ... used in a submit`. Asserted:
   - centre ≈ `[31, 184, 240]` (the triangle)
   - corner ≈ `[6, 9, 20]` (the clear)
   - tolerance ±3 per channel: wide enough for rounding, far too narrow to accept a blank
     canvas (`0,0,0,0`) or the page background (`16,16,20`).

   Deliberately **not** a canvas snapshot: `drawImage`/screenshot reads transparent black
   even when rendering works, because presentation never reaches the headless compositor.

2. **WebGPU adapter flags.** The launcher passed `--use-gl=angle --use-angle=swiftshader`,
   which steer *OpenGL*; WebGPU has its own adapter selection. Added:
   `--enable-features=Vulkan --use-vulkan=swiftshader --use-webgpu-adapter=swiftshader
   --disable-vulkan-surface`.

`CMakeLists.txt`: registers `test_webgpu_pixel_check` (a plain Node test, no browser).

`tests/web/run_webgpu_pixel_check_test.mjs`: tests the check itself. It parses the colours
out of `examples/webgpu_triangle.c` rather than duplicating them, so a change to the example
fails loudly instead of leaving a stale expectation. Accepts a real frame (±1 rounding);
rejects blank, page-background, clear-only, triangle-only, and no-sample.

### The assertion demonstrably fails

Changing the expected colour to `[999,999,999]`:

```
WebGPU pixels: centre=[31,184,240,255] ... corner=[6,9,20,255] ... canvas=640,480
FAIL the canvas did not hold the expected picture (a blank canvas reads 0,0,0,0)
EXIT=1
```

Restored, it passes:

```
WebGPU triangle: ready=1, submitted frames=177
WebGPU pixels: centre=[31,184,240,255] (want 31,184,240), corner=[6,9,20,255] (want 6,9,20), canvas=640,480
EXIT=0
```

---

## Test results

```
17/17 non-browser tests passed   (was 16/16; +test_webgpu_pixel_check)
14/14 browser tests passed       (incl. example_webgpu_triangle_browser)
```

Exact commands used:

```bash
export PATH=/usr/local/lib/python3.13/site-packages/ziglang:$PATH
cmake -S . -B build-web -G Ninja -DCMAKE_TOOLCHAIN_FILE=cmake/wasm32-wasi.cmake -DSDLop_BUILD_EXAMPLES=ON
cmake --build build-web
cmake --build build-web --target sdlop_web_runtime   # stages web/*.mjs into build-web/web/
cd build-web && CHROME_PATH=/usr/bin/chromium ctest --output-on-failure
```

---

## Things worth knowing

- **`sdlop_web_runtime` must be built explicitly.** `add_custom_target(... ALL ...)` does not
  get picked up when building a single target like `webgpu_triangle`, so `build-web/web/`
  ends up holding only the generated `webgl_glue.mjs` and the page fails with
  `Failed to fetch dynamically imported module: .../web/sdlop.mjs`. That is a pre-existing
  papercut, not something this change introduced.
- **The browser test cannot run headless-and-visible here.** `probe-*.png` under
  `tests/web/` are exploratory artifacts; the compositor capture (`grim`) is the only
  trustworthy "what does the user see" view.
- **Why not assert on the canvas you can see?** Because in this environment it never gets
  composited — headed or headless. A test asserting visible pixels on the compositor would
  fail on a perfectly good renderer. The canvas *texture* is the honest place to assert.

---

## Reproduce

```bash
# the app, judged the way the suite now judges it
cd /home/user/w/sd && CHROME_PATH=/usr/bin/chromium \
  node tests/web/run_browser_test.mjs build-web --module webgpu_triangle.wasm --alive 3

# the in-frame pixel evidence, independent of the test harness
node tests/web/probe_inframe.mjs            # headed in sway: centre=[31,184,240,255]
node tests/web/probe_inframe.mjs --headless # device loss, so readback is refused
```
