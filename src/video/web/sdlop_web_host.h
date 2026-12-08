/*
  SDLop - web (WebAssembly) host interface.

  This header is the whole contract between the C library and the JavaScript
  runtime in web/sdlop.mjs. There is no Emscripten and no C library on the
  host side: the library is compiled to a freestanding wasm32-wasi module and
  talks to the browser through the imports below (module "sdlop_web") and
  through the exports the runtime calls back into.

  Design rules
    * only scalars (i32/f64) and host-managed opaque handles cross the
      boundary, so no string or struct layout has to be agreed on;
    * strings are copied into a scratch arena the runtime allocates from
      (SDLOP_WebScratch()), which keeps the ABI pointer-free;
    * the runtime never allocates inside the library's heap and the library
      never touches DOM objects - one owner per object.

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/

#ifndef sdlop_web_host_h_
#define sdlop_web_host_h_

#include "internal/sdlop_internal.h"

#if SDLOP_WEB

#define SDLOP_WEB_IMPORT(name) __attribute__((import_module("sdlop_web"), import_name(#name)))
/* The attribute stringifies its argument, so entries are written bare:
 * SDLOP_WEB_EXPORT(sdlop_web_entry) exports "sdlop_web_entry". */
#define SDLOP_WEB_EXPORT(name) __attribute__((export_name(#name)))

/* No window can be created before this returns true (no DOM at all: the node
 * test runner, for instance). The driver Init then fails and SDL falls back
 * to the dummy driver, exactly like a desktop session without a display. */
extern int sdlop_host_available(void) SDLOP_WEB_IMPORT(sdlop_host_available);
/* size of the page's #canvas, used for the initial display mode */
extern int sdlop_host_canvas_width(void) SDLOP_WEB_IMPORT(sdlop_host_canvas_width);
extern int sdlop_host_canvas_height(void) SDLOP_WEB_IMPORT(sdlop_host_canvas_height);
/* devicePixelRatio of the page (1 when the browser has none): the display's
 * pixel density, and the ratio a HIGH_PIXEL_DENSITY window's backing store is
 * sized by, exactly as SDL3's emscripten backend does it. */
extern double sdlop_host_device_pixel_ratio(void) SDLOP_WEB_IMPORT(sdlop_host_device_pixel_ratio);

/* canvases: the first handle is the page's #canvas, later ones are created */
extern int sdlop_host_win_create(void) SDLOP_WEB_IMPORT(sdlop_host_win_create);
extern void sdlop_host_win_destroy(int win) SDLOP_WEB_IMPORT(sdlop_host_win_destroy);
extern void sdlop_host_win_get_id(int win, char *buffer, uint32_t max_len) SDLOP_WEB_IMPORT(sdlop_host_win_get_id);
extern int sdlop_host_win_width(int win) SDLOP_WEB_IMPORT(sdlop_host_win_width);
extern int sdlop_host_win_height(int win) SDLOP_WEB_IMPORT(sdlop_host_win_height);
/* Size a canvas: the backing store becomes w*pixel_ratio x h*pixel_ratio (the
 * pixels the app draws) and the CSS box stays w x h (what the compositor
 * scales, at most 1:1 when the ratio is the page's). */
extern void sdlop_host_win_set_size(int win, int w, int h, double pixel_ratio) SDLOP_WEB_IMPORT(sdlop_host_win_set_size);
/* attach DOM input listeners for a canvas (idempotent) */
extern void sdlop_host_win_listen(int win) SDLOP_WEB_IMPORT(sdlop_host_win_listen);
extern void sdlop_host_win_fullscreen(int win, int on) SDLOP_WEB_IMPORT(sdlop_host_win_fullscreen);
/* 1 = locked, 0 = refused (needs a user gesture), -1 = error */
extern int sdlop_host_win_pointer_lock(int win, int on) SDLOP_WEB_IMPORT(sdlop_host_win_pointer_lock);
extern void sdlop_host_set_title(const char *title) SDLOP_WEB_IMPORT(sdlop_host_set_title);

/* WebGL contexts: handle > 0, or <= 0 on failure */
extern int sdlop_host_gl_create(int win, int major, int alpha, int depth, int stencil, int antialias) SDLOP_WEB_IMPORT(sdlop_host_gl_create);
extern void sdlop_host_gl_destroy(int gl) SDLOP_WEB_IMPORT(sdlop_host_gl_destroy);
extern int sdlop_host_gl_make_current(int gl) SDLOP_WEB_IMPORT(sdlop_host_gl_make_current);
/* the context that is current right now (0 when none is) */
extern int sdlop_host_gl_get_current(void) SDLOP_WEB_IMPORT(sdlop_host_gl_get_current);

/* The software presenter blits through the canvas' WebGL context, which is the
 * same one an app with SDL_WINDOW_OPENGL draws with: the runtime snapshots the
 * app's GL state before the blit and restores it afterwards. The attrib indices
 * are the presenter's (they are pinned with glBindAttribLocation), -1 skips one.
 * present_end also makes `previous` current again. */
extern void sdlop_host_present_begin(int gl, int attrib0, int attrib1) SDLOP_WEB_IMPORT(sdlop_host_present_begin);
extern void sdlop_host_present_end(int gl, int previous) SDLOP_WEB_IMPORT(sdlop_host_present_end);

/* Sleeping: sdlop_host_can_suspend() and the two sleeps are declared in
 * internal/sdlop_platform.h, next to the sleep macros that call them
 * (SDLOP_SLEEP_NS), because the macros decide between them. */

/* frame loop: ask the runtime to call back into sdlop_web_frame() */
extern void sdlop_host_request_frame(void) SDLOP_WEB_IMPORT(sdlop_host_request_frame);
/* entry point returned: hand the process exit code to the host */
extern void sdlop_host_exit(int code) SDLOP_WEB_IMPORT(sdlop_host_exit);

/* Open a URL in a new tab: 1 when the runtime handed it to window.open(), 0
 * when it refused it (only http(s) is passed on). A popup blocker cannot be
 * detected from here: with "noopener" window.open() returns null by spec, so a
 * blocked popup is indistinguishable from an opened one. */
extern int sdlop_host_open_url(const char *url) SDLOP_WEB_IMPORT(sdlop_host_open_url);
/* battery state: 0..1, or < 0 when the browser does not expose it */
extern double sdlop_host_battery_level(void) SDLOP_WEB_IMPORT(sdlop_host_battery_level);
extern int sdlop_host_battery_charging(void) SDLOP_WEB_IMPORT(sdlop_host_battery_charging);
/* evaluate JavaScript in the page (test hook: synthetic DOM events). Only a
 * host loaded with loadSDLop({ allowEval: true }) runs it: a page that embeds a
 * third-party module should not hand it an unrestricted eval(). */
extern void sdlop_host_eval(const char *js) SDLOP_WEB_IMPORT(sdlop_host_eval);

/* Sensors. The page's DeviceMotionEvent is the only source: `kind` is an
 * SDL_SensorType (SDL_SENSOR_ACCEL or SDL_SENSOR_GYRO).
 *   available()  - 1 if this page can deliver that kind at all (the browser has
 *                  DeviceMotionEvent; it says nothing about hardware, and
 *                  nothing about permission, which the runtime asks for when a
 *                  watch starts)
 *   watch()      - attach or detach the deviceMotion listener for one kind, so
 *                  the page only runs it while a sensor is open. On iOS 13+ the
 *                  permission request that goes with it cannot be granted
 *                  outside a user gesture, so the runtime re-asks from the
 *                  first deliberate pointer/touch press by itself (not from a
 *                  keystroke or a press in a text field, and not at all with
 *                  loadSDLop({ autoMotionPermission: false })); the C side needs
 *                  no hook for that, the readings simply start then */
extern int sdlop_host_sensor_available(int kind) SDLOP_WEB_IMPORT(sdlop_host_sensor_available);
extern int sdlop_host_sensor_watch(int kind, int on) SDLOP_WEB_IMPORT(sdlop_host_sensor_watch);

/* ------------------------------------------------------------------ */
/* Library -> runtime entry points (called by web/sdlop.mjs)           */
/* ------------------------------------------------------------------ */

/* Run the application's main(); called once by the runtime at start-up.
 * Defined in sdlop_web.c (so the linker keeps it: it is only called by the
 * host) and implemented by SDL_main.c. */
SDLOP_WEB_EXPORT(sdlop_web_entry)
void SDLOP_WebEntry(void);
/* One iteration of the SDL_MAIN_USE_CALLBACKS loop (called from the host's
 * requestAnimationFrame when the app uses that entry point). */
SDLOP_WEB_EXPORT(sdlop_web_frame)
void SDLOP_WebFrame(void);

/* SDL_main.c: the parts the exported wrappers above forward to */
void SDLOP_MainEntry(void);
void SDLOP_MainFrame(void);

SDLOP_WEB_EXPORT(sdlop_web_on_key)
void SDLOP_WebOnKey(int down, int repeat, int keycode, int location, int mods, const char *code);
SDLOP_WEB_EXPORT(sdlop_web_on_mouse_move)
void SDLOP_WebOnMouseMove(int win, double x, double y, double dx, double dy);
SDLOP_WEB_EXPORT(sdlop_web_on_mouse_button)
void SDLOP_WebOnMouseButton(int win, int down, int dom_button, double x, double y);
SDLOP_WEB_EXPORT(sdlop_web_on_wheel)
void SDLOP_WebOnWheel(int win, double dx, double dy, int delta_mode);
SDLOP_WEB_EXPORT(sdlop_web_on_pointerlock)
void SDLOP_WebOnPointerLock(int win, int active);
SDLOP_WEB_EXPORT(sdlop_web_on_focus)
void SDLOP_WebOnFocus(int focused);
/* One DeviceMotionEvent reading, already converted to SDL units: m/s^2 for the
 * accelerometer (with the gravity part at SDL_STANDARD_GRAVITY) and rad/s for
 * the gyroscope, which is what SDL_SENSOR_ACCEL/SDL_SENSOR_GYRO report
 * everywhere. The reading is stored, not published: the driver hands it to
 * SDL_UpdateSensors() on the next event pump, and that is what stamps it
 * (SDL_GetTicksNS(), like SDL3's emscripten backend) - the DOM's timeStamp is
 * on a different clock (milliseconds since navigation), so it is not carried. */
SDLOP_WEB_EXPORT(sdlop_web_on_sensor)
void SDLOP_WebOnSensor(int kind, double x, double y, double z);
SDLOP_WEB_EXPORT(sdlop_web_on_beforeunload)
void SDLOP_WebOnBeforeUnload(void);
SDLOP_WEB_EXPORT(sdlop_web_on_resize)
void SDLOP_WebOnResize(int win, int w, int h);

/* Arena the runtime copies argument strings into. Reset by the runtime
 * before each callback; SDLOP_WEB_SCRATCH_SIZE bounds one call. */
#define SDLOP_WEB_SCRATCH_SIZE 4096
SDLOP_WEB_EXPORT(sdlop_web_scratch)
char *SDLOP_WebScratch(int len);
/* Capacity of the arena (bytes, terminator included), so the runtime can
 * bound what it writes without hard-coding the number. */
SDLOP_WEB_EXPORT(sdlop_web_scratch_size)
int SDLOP_WebScratchSize(void);
/* Copy a C string into the arena, truncated to fit. The length handed to
 * SDLOP_WebScratch() only places the terminator - it does not bound the
 * write - so a caller with a string of unknown length uses this instead of
 * strcpy()ing into the arena itself. */
char *SDLOP_WebCopyString(const char *text);

/* Storage for GL string results (glGetString and friends). A GL string stays
 * valid for the life of the context that returned it, so every queried name
 * gets its own slot *per context*: asking for GL_VENDOR must not overwrite the
 * pointer an application already holds for GL_VERSION, and creating or
 * destroying another context must not move it either. The slot holds len bytes
 * plus a terminator; NULL when len is out of range. */
SDLOP_WEB_EXPORT(sdlop_web_gl_string)
char *SDLOP_WebGLString(int context, int name, int len);
/* Drop the slots of one (destroyed) context. */
void SDLOP_WebGLStringRelease(int context);
/* Temporary wasm-memory blocks for emulated GLES buffer mappings. The blocks
 * are tracked per context: one the runtime forgot to free (a context destroyed
 * with a mapping still live) goes away with that context, and never takes
 * another context's live mapping with it. */
SDLOP_WEB_EXPORT(sdlop_web_gl_map_alloc)
void *SDLOP_WebGLMapAlloc(int context, int size);
SDLOP_WEB_EXPORT(sdlop_web_gl_map_free)
void SDLOP_WebGLMapFree(void *ptr);
/* free the mapping blocks of one (destroyed) context */
SDLOP_WEB_EXPORT(sdlop_web_gl_map_release)
void SDLOP_WebGLMapReleaseAll(int context);

/* ------------------------------------------------------------------ */
/* helpers shared with the rest of the library                         */
/* ------------------------------------------------------------------ */

/* host handles of live SDL windows, -1 when none */
int SDLOP_WebWindowHost(SDL_Window *window);
/* SDL_Window for a host canvas handle, NULL when unknown */
SDL_Window *SDLOP_WebWindowFromHost(int host);

/* webgl_glue.c (generated) */
void *SDLOP_WebGLGetProcAddress(const char *name);
int SDLOP_WebGLProcMajor(const char *name);
int SDLOP_WebGLProcCount(void);
const char *SDLOP_WebGLProcName(int index);

#endif /* SDLOP_WEB */

#endif /* sdlop_web_host_h_ */
