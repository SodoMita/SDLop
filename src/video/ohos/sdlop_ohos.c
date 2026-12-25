/*
  SDLop - HarmonyOS / OpenHarmony video driver.

  Shape ported from SDL3's src/video/openharmony (SDL_openharmonyvideo.c,
  SDL_openharmonyevents.c; libsdl-org/SDL#16281, zlib licensed) and
  restructured onto this tree's Android backend, which already solved the three
  problems this platform shares with it: one OS-owned surface, events arriving
  on a thread that is not the application thread, and a surface that vanishes
  while the process lives on.

  What is different, and why:

  - No evdev, by construction. HarmonyOS apps have no /dev/input (and on
    Huawei devices the kernel is not Linux at all), so this driver is the only
    input source and the raw-input worker is not compiled for OHOS
    (CMakeLists.txt's if(OHOS) source list). The project-wide invariant holds
    for a new reason here: one backend, one source of truth.
  - Display metrics come from the display-manager C API rather than an ArkTS
    upcall, so size/density/refresh are right before the first surface
    callback lands.
  - Touch arrives in window-relative logical units (vp) while the surface is
    measured in device pixels, so density is applied here and
    SDL_Window's logical size stays distinct from its pixel size.

  Portions Copyright (C) 1997-2026 Sam Lantinga <slouken@libsdl.org> (SDL3).
  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/
#include "sdlop_ohos_internal.h"
#include "sdlop_ohos_keymap.h"

#include <window_manager/oh_display_manager.h>

#include <poll.h>
#include <sys/eventfd.h>
#include <string.h>
#include <unistd.h>

/* event_fd starts at -1 (not 0) so a push that somehow precedes InitRuntime
 * never writes to stdin; InitRuntime replaces it with a real eventfd.
 * window_mutex is statically initialized for the opposite reason: surface
 * callbacks lock it from the ArkUI thread, possibly before InitRuntime has
 * run on either thread, and a zeroed-but-uninitialized pthread mutex that
 * another thread then pthread_mutex_inits around a lock is undefined. */
SDLOP_OhosState sdlop_ohos = {
    .event_fd = -1,
    .window_mutex = PTHREAD_MUTEX_INITIALIZER
};

static int ohos_RefreshMHz(void);
static float ohos_PixelDensity(void);
static void ohos_ReleaseMouseButtons(float x, float y, Uint64 now);

/* ------------------------------------------------------------------ */
/* Runtime init and the cross-thread event channel                      */
/* ------------------------------------------------------------------ */

/* Idempotent, and callable from either thread: the ArkUI thread may deliver a
 * surface callback before the application thread has reached ohos_Init. The
 * atomic claim is the guard; runtime_ready is published with release semantics
 * after the ring is built, so a push can never observe a half-built ring. */
void SDLOP_OHOS_InitRuntime(void)
{
    if (atomic_exchange_explicit(&sdlop_ohos.init_claimed, true, memory_order_acq_rel)) {
        return;
    }
    /* window_mutex deliberately not initialized here: see the state comment. */
    sdlop_ohos.event_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    SDLOP_RingInit(&sdlop_ohos.event_ring, sdlop_ohos.event_storage,
                   SDL_arraysize(sdlop_ohos.event_storage), sizeof(SDLOP_OhosEvent));
    atomic_store_explicit(&sdlop_ohos.pixel_density, 1.0f, memory_order_release);
    atomic_store_explicit(&sdlop_ohos.runtime_ready, true, memory_order_release);
}

/* Producer side (ArkUI thread). Never blocks and never allocates: a full ring
 * drops the event and counts it, which is SDLop_Ring's contract. */
void SDLOP_OHOS_PushEvent(const SDLOP_OhosEvent *ev)
{
    if (!atomic_load_explicit(&sdlop_ohos.runtime_ready, memory_order_acquire) ||
        atomic_load_explicit(&sdlop_ohos.shutting_down, memory_order_acquire)) {
        return;
    }
    if (!SDLOP_RingPush(&sdlop_ohos.event_ring, ev)) {
        return;
    }
    if (sdlop_ohos.event_fd >= 0) {
        const uint64_t one = 1;
        ssize_t ignored = write(sdlop_ohos.event_fd, &one, sizeof(one));
        (void)ignored;
    }
}

/* ------------------------------------------------------------------ */
/* Input translation (application thread)                              */
/* ------------------------------------------------------------------ */

/* Held-input tracking (application thread): what the OS has told us is
 * down, so focus loss / backgrounding / surface destruction can release
 * it instead of leaving SDL believing a finger, key or button is still
 * held when the window comes back - no matching up-event will ever
 * arrive for those. */
static SDL_FingerID ohos_active_fingers[16];
static int ohos_num_active_fingers;
static bool ohos_keys_down[SDL_SCANCODE_COUNT];

static void ohos_TrackFinger(SDL_FingerID finger, bool down)
{
    for (int i = 0; i < ohos_num_active_fingers; i++) {
        if (ohos_active_fingers[i] == finger) {
            if (!down) {
                ohos_active_fingers[i] = ohos_active_fingers[--ohos_num_active_fingers];
            }
            return;
        }
    }
    if (down && ohos_num_active_fingers < (int)SDL_arraysize(ohos_active_fingers)) {
        ohos_active_fingers[ohos_num_active_fingers++] = finger;
    }
}

/* Touch coordinates are relative to the XComponent in logical units, which is
 * SDL_Window's space; SDLop's touch path wants 0..1. Touch ID 0 is invalid, so
 * the one HarmonyOS touchscreen is device 1 - same convention as Android. */
static void ohos_HandleTouch(const SDLOP_OhosEvent *ev)
{
    SDL_Window *window = sdlop_ohos.window;
    if (!window || window->w <= 0 || window->h <= 0) {
        return;
    }
    float nx = ev->x / (float)window->w;
    float ny = ev->y / (float)window->h;
    if (nx < 0.0f) nx = 0.0f;
    if (nx > 1.0f) nx = 1.0f;
    if (ny < 0.0f) ny = 0.0f;
    if (ny > 1.0f) ny = 1.0f;

    const SDL_TouchID touch = (SDL_TouchID)1;
    const SDL_FingerID finger = (SDL_FingerID)(ev->pointer_id + 1);
    const Uint64 now = ev->timestamp_ns ? ev->timestamp_ns : SDLOP_MonotonicNS();

    SDLOP_AddTouch(touch, SDL_TOUCH_DEVICE_DIRECT, "ohos-touchscreen");

    switch (ev->action) {
    case SDLOP_OHOS_ACT_DOWN:
        SDLOP_SendTouch(SDL_EVENT_FINGER_DOWN, touch, finger, nx, ny, 0.0f, 0.0f, ev->pressure, window->id, now);
        ohos_TrackFinger(finger, true);
        break;
    case SDLOP_OHOS_ACT_MOVE:
        SDLOP_SendTouch(SDL_EVENT_FINGER_MOTION, touch, finger, nx, ny, 0.0f, 0.0f, ev->pressure, window->id, now);
        break;
    case SDLOP_OHOS_ACT_UP:
        SDLOP_SendTouch(SDL_EVENT_FINGER_UP, touch, finger, nx, ny, 0.0f, 0.0f, 0.0f, window->id, now);
        ohos_TrackFinger(finger, false);
        break;
    case SDLOP_OHOS_ACT_CANCEL:
        SDLOP_SendTouch(SDL_EVENT_FINGER_CANCELED, touch, finger, nx, ny, 0.0f, 0.0f, 0.0f, window->id, now);
        ohos_TrackFinger(finger, false);
        break;
    default:
        break;
    }
}

/* Physical keyboard. The NDK exposes no keyboard device list, so there is no
 * hotplug notification: register the keyboard on first input, as the Android
 * backend and SDL3's OpenHarmony port both do. */
static void ohos_HandleKey(const SDLOP_OhosEvent *ev)
{
    SDLOP_AddKeyboard(0, "HarmonyOS keyboard");
    const SDL_Scancode sc = SDLOP_OHOS_ScancodeForKeyCode((OH_NativeXComponent_KeyCode)ev->data1);
    if (sc == SDL_SCANCODE_UNKNOWN) {
        return;
    }
    /* No repeat on this platform: the NDK's key action is DOWN/UP only and
     * the NAPI layer always sends data2 = 0 (SDL_DispatchKeyEvent has the
     * details), so the repeat argument is false for every event today. It
     * stays wired to data2 rather than hardcoded so a future SDK repeat
     * bit has somewhere to land. */
    ohos_keys_down[sc] = ev->down;
    SDLOP_SendKeyboardKey(ev->down, ev->data2 != 0, sc, 0,
                          ev->timestamp_ns ? ev->timestamp_ns : SDLOP_MonotonicNS());
}

/* arkui.input_event.MouseButtonType values (and the bit values ArkUI reports in
 * UIInputEvent_Button.button), as SDL sees them. */
#define OHOS_BUTTON_PRIMARY  0x01
#define OHOS_BUTTON_SECONDARY 0x02
#define OHOS_BUTTON_MIDDLE   0x04
#define OHOS_BUTTON_BACK     0x08
#define OHOS_BUTTON_FORWARD  0x10

static Uint8 ohos_TranslateMouseButton(int bit)
{
    switch (bit) {
    case OHOS_BUTTON_PRIMARY:   return SDL_BUTTON_LEFT;
    case OHOS_BUTTON_SECONDARY: return SDL_BUTTON_RIGHT;
    case OHOS_BUTTON_MIDDLE:    return SDL_BUTTON_MIDDLE;
    case OHOS_BUTTON_BACK:      return SDL_BUTTON_X1;
    case OHOS_BUTTON_FORWARD:   return SDL_BUTTON_X2;
    default:                    return 0;
    }
}

static int ohos_mouse_buttons;

/* ArkUI's mouse callback gives an absolute position plus one button per event
 * (press/release) rather than a button mask, so the mask is maintained here and
 * each transition is diffed. That keeps back/forward working and gives the
 * hover path a state to clear. */
static void ohos_HandleMouse(const SDLOP_OhosEvent *ev)
{
    SDL_Window *window = sdlop_ohos.window;
    if (!window) {
        return;
    }
    SDLOP_AddMouse(0, "HarmonyOS mouse");
    const Uint64 now = ev->timestamp_ns ? ev->timestamp_ns : SDLOP_MonotonicNS();
    const Uint8 button = ohos_TranslateMouseButton(ev->data1);

    switch (ev->action) {
    case SDLOP_OHOS_ACT_MOVE:
    case SDLOP_OHOS_ACT_HOVER_ENTER:
    case SDLOP_OHOS_ACT_HOVER_LEAVE:
        /* Relative mouse mode is refused (see ohos_SetWindowRelativeMouseMode),
         * so only absolute motion exists here. */
        SDLOP_SendMouseMotion(ev->x, ev->y, 0.0f, 0.0f, now);
        break;
    case SDLOP_OHOS_ACT_DOWN:
    case SDLOP_OHOS_ACT_BUTTON_PRESS:
        SDLOP_SendMouseMotion(ev->x, ev->y, 0.0f, 0.0f, now);
        if (button) {
            ohos_mouse_buttons |= ev->data1;
            SDLOP_SendMouseButton(true, button, ev->x, ev->y, now);
        }
        break;
    case SDLOP_OHOS_ACT_UP:
    case SDLOP_OHOS_ACT_BUTTON_RELEASE:
        SDLOP_SendMouseMotion(ev->x, ev->y, 0.0f, 0.0f, now);
        if (button) {
            ohos_mouse_buttons &= ~ev->data1;
            SDLOP_SendMouseButton(false, button, ev->x, ev->y, now);
        }
        break;
    case SDLOP_OHOS_ACT_CANCEL:
        /* An interrupted grab must not leave the app holding a button. */
        ohos_ReleaseMouseButtons(ev->x, ev->y, now);
        break;
    default:
        break;
    }
}

static void ohos_ReleaseMouseButtons(float x, float y, Uint64 now)
{
    for (int i = 0; i < 5; i++) {
        const int bit = (1 << i);
        const Uint8 b = ohos_TranslateMouseButton(bit);
        if (b && (ohos_mouse_buttons & bit)) {
            SDLOP_SendMouseButton(false, b, x, y, now);
        }
    }
    ohos_mouse_buttons = 0;
}

/* Release every held finger, key and button without an OS event to
 * answer: focus loss, backgrounding and surface destruction all strand
 * the "down" side of a gesture, and SDL would otherwise keep reporting
 * it held after the round-trip (phantom button, stuck finger, latched
 * key). Fingers are CANCELED, not UP: the system interrupted them, the
 * user did not lift them. */
static void ohos_ReleaseHeldInput(void)
{
    const Uint64 now = SDLOP_MonotonicNS();
    ohos_ReleaseMouseButtons(sdlop.mouse_x, sdlop.mouse_y, now);
    if (sdlop_ohos.window) {
        for (int i = 0; i < ohos_num_active_fingers; i++) {
            SDLOP_SendTouch(SDL_EVENT_FINGER_CANCELED, (SDL_TouchID)1, ohos_active_fingers[i],
                            0.0f, 0.0f, 0.0f, 0.0f, 0.0f, sdlop_ohos.window->id, now);
        }
    }
    ohos_num_active_fingers = 0;
    for (int sc = 0; sc < (int)SDL_SCANCODE_COUNT; sc++) {
        if (ohos_keys_down[sc]) {
            ohos_keys_down[sc] = false;
            SDLOP_SendKeyboardKey(false, false, (SDL_Scancode)sc, 0, now);
        }
    }
}

static void ohos_HandleWheel(const SDLOP_OhosEvent *ev)
{
    if (!sdlop_ohos.window) {
        return;
    }
    SDLOP_AddMouse(0, "HarmonyOS mouse");
    /* ev->x / ev->y already carry horizontal / vertical deltas in SDL's sign
     * convention, converted on the callback thread where the axis values are
     * read (OH_ArkUI_AxisEvent_Get*AxisValue returns per-step scroll deltas). */
    SDLOP_SendMouseWheel(ev->x, ev->y, SDLOP_MonotonicNS());
}

/* The IME hands over committed text only - the platform owns the composition
 * buffer - so this is text, never editing. Longer than SDLOP_OHOS_TEXT_MAX the
 * NAPI layer splits into several events. */
static void ohos_HandleText(const SDLOP_OhosEvent *ev)
{
    if (ev->text[0]) {
        SDLOP_SendKeyboardText(ev->text, SDLOP_MonotonicNS());
    }
}

/* Resize, in logical units, with the pixel size of the surface reported
 * alongside it. Both are needed: the web and Android backends differ on
 * whether the two coincide, and on a HiDPI phone they do not. */
static void ohos_HandleResize(int logical_w, int logical_h)
{
    SDL_Window *window = sdlop_ohos.window;
    if (!window || logical_w <= 0 || logical_h <= 0) {
        return;
    }
    if (window->w == logical_w && window->h == logical_h) {
        return;
    }
    window->w = logical_w;
    window->h = logical_h;
    SDLOP_SendWindowEvent(window, SDL_EVENT_WINDOW_RESIZED, logical_w, logical_h);
    SDLOP_SendWindowEvent(window, SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED,
                          sdlop_ohos.surface_w, sdlop_ohos.surface_h);
}

/* SDL3's SDL_SendAppEvent equivalent: a data-less app-lifecycle event.
 * SDL_PushEvent stamps the timestamp, and SDL_main's event watch dispatches
 * these to callback-style apps immediately. */
static void ohos_SendAppEvent(SDL_EventType type)
{
    SDL_Event event = { 0 };
    event.type = type;
    SDL_PushEvent(&event);
}

/* Focus, with the same flag bookkeeping as the Android backend: visibility and
 * focus here are driven by the ability lifecycle, not SDL_Show/HideWindow. */
static void ohos_SetFocused(bool focused)
{
    SDL_Window *window = sdlop_ohos.window;
    if (!window) {
        return;
    }
    if (focused) {
        sdlop.keyboard_focus = window;
        sdlop.mouse_focus = window;
        window->flags |= SDL_WINDOW_INPUT_FOCUS | SDL_WINDOW_MOUSE_FOCUS;
    } else {
        window->flags &= ~(SDL_WINDOW_INPUT_FOCUS | SDL_WINDOW_MOUSE_FOCUS);
        if (sdlop.keyboard_focus == window) {
            sdlop.keyboard_focus = NULL;
        }
        if (sdlop.mouse_focus == window) {
            sdlop.mouse_focus = NULL;
        }
        /* No up-event will arrive from the OS for whatever is held right
         * now; release it here or it sticks across the focus round-trip. */
        ohos_ReleaseHeldInput();
    }
    SDLOP_SendWindowEvent(window, focused ? SDL_EVENT_WINDOW_FOCUS_GAINED : SDL_EVENT_WINDOW_FOCUS_LOST, 0, 0);
}

/* ------------------------------------------------------------------ */
/* Event pump                                                          */
/* ------------------------------------------------------------------ */

static void ohos_PumpEvents(SDLop_VideoDevice *device, int timeout_ms)
{
    (void)device;
    SDLOP_OhosEvent batch[32];

    if (timeout_ms > 0 && SDLOP_RingEmpty(&sdlop_ohos.event_ring)) {
        struct pollfd pfd;
        pfd.fd = sdlop_ohos.event_fd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        if (pfd.fd >= 0) {
            poll(&pfd, 1, timeout_ms);
        }
    }

    /* Drain the wake counter before the ring: popping first can consume the
     * wake for an event queued after the last pop and delay it a whole timeout
     * (see android_PumpEvents for the same ordering decision). */
    if (sdlop_ohos.event_fd >= 0) {
        uint64_t val;
        while (read(sdlop_ohos.event_fd, &val, sizeof(val)) > 0) { }
    }

    for (;;) {
        const uint32_t n = SDLOP_RingPopBatch(&sdlop_ohos.event_ring, batch, SDL_arraysize(batch));
        if (n == 0) {
            break;
        }
        for (uint32_t i = 0; i < n; i++) {
            const SDLOP_OhosEvent *ev = &batch[i];
            switch (ev->type) {
            case SDLOP_OHOS_EVENT_SURFACE_CREATED:
                if (ev->data1 > 0 && ev->data2 > 0) {
                    sdlop_ohos.surface_w = ev->data1;
                    sdlop_ohos.surface_h = ev->data2;
                }
                SDLOP_OHOS_RefreshWindowSurface(sdlop_ohos.window);
                if (sdlop_ohos.window) {
                    sdlop_ohos.window->flags &= ~SDL_WINDOW_HIDDEN;
                    SDLOP_SendWindowEvent(sdlop_ohos.window, SDL_EVENT_WINDOW_SHOWN, 0, 0);
                    ohos_SetFocused(true);
                }
                break;
            case SDLOP_OHOS_EVENT_SURFACE_CHANGED:
                sdlop_ohos.surface_w = ev->data1;
                sdlop_ohos.surface_h = ev->data2;
                SDLOP_OHOS_RefreshWindowSurface(sdlop_ohos.window);
                {
                    /* Re-sampled, not the cached Init value: a foldable or
                     * display change between surfaces alters density, and
                     * the logical size derived below depends on it. */
                    const float density = ohos_PixelDensity();
                    const int lw = density > 0.0f ? (int)(ev->data1 / density) : ev->data1;
                    const int lh = density > 0.0f ? (int)(ev->data2 / density) : ev->data2;
                    ohos_HandleResize(lw, lh);
                    if (sdlop_ohos.display_id) {
                        SDLOP_SetDisplayDesktopMode(sdlop_ohos.display_id, lw, lh, ohos_RefreshMHz(), density);
                    }
                }
                break;
            case SDLOP_OHOS_EVENT_SURFACE_DESTROYED:
                ohos_ReleaseHeldInput();
                /* Drop the render thread's reference first: everything it holds
                 * (EGL surface, Vulkan swapchain) is invalid from here on. */
                SDLOP_OHOS_RefreshWindowSurface(sdlop_ohos.window);
                if (sdlop_ohos.window) {
                    sdlop_ohos.window->flags |= SDL_WINDOW_HIDDEN;
                    SDLOP_SendWindowEvent(sdlop_ohos.window, SDL_EVENT_WINDOW_HIDDEN, 0, 0);
                }
                break;
            case SDLOP_OHOS_EVENT_FOCUS_GAINED:
                ohos_SetFocused(true);
                break;
            case SDLOP_OHOS_EVENT_FOCUS_LOST:
                ohos_SetFocused(false);
                break;
            case SDLOP_OHOS_EVENT_FOREGROUND:
                if (sdlop_ohos.window) {
                    sdlop_ohos.window->flags &= ~SDL_WINDOW_HIDDEN;
                    SDLOP_SendWindowEvent(sdlop_ohos.window, SDL_EVENT_WINDOW_SHOWN, 0, 0);
                }
                ohos_SendAppEvent(SDL_EVENT_WILL_ENTER_FOREGROUND);
                ohos_SendAppEvent(SDL_EVENT_DID_ENTER_FOREGROUND);
                break;
            case SDLOP_OHOS_EVENT_BACKGROUND:
                ohos_ReleaseHeldInput();
                if (sdlop_ohos.window) {
                    sdlop_ohos.window->flags |= SDL_WINDOW_HIDDEN;
                    SDLOP_SendWindowEvent(sdlop_ohos.window, SDL_EVENT_WINDOW_HIDDEN, 0, 0);
                }
                ohos_SendAppEvent(SDL_EVENT_WILL_ENTER_BACKGROUND);
                ohos_SendAppEvent(SDL_EVENT_DID_ENTER_BACKGROUND);
                break;
            case SDLOP_OHOS_EVENT_DESTROY:
                ohos_ReleaseHeldInput();
                if (sdlop_ohos.window) {
                    sdlop_ohos.window->flags |= SDL_WINDOW_HIDDEN;
                    SDLOP_SendWindowEvent(sdlop_ohos.window, SDL_EVENT_WINDOW_HIDDEN, 0, 0);
                }
                SDLOP_SendQuitEvent();
                ohos_SendAppEvent(SDL_EVENT_TERMINATING);
                break;
            case SDLOP_OHOS_EVENT_LOW_MEMORY:
                ohos_SendAppEvent(SDL_EVENT_LOW_MEMORY);
                break;
            case SDLOP_OHOS_EVENT_TOUCH:
                ohos_HandleTouch(ev);
                break;
            case SDLOP_OHOS_EVENT_KEY:
                ohos_HandleKey(ev);
                break;
            case SDLOP_OHOS_EVENT_MOUSE:
                ohos_HandleMouse(ev);
                break;
            case SDLOP_OHOS_EVENT_WHEEL:
                ohos_HandleWheel(ev);
                break;
            case SDLOP_OHOS_EVENT_TEXT:
                ohos_HandleText(ev);
                break;
            }
        }
        if (n < SDL_arraysize(batch)) {
            break;
        }
    }
}

static int ohos_GetEventFD(SDLop_VideoDevice *device)
{
    (void)device;
    return sdlop_ohos.event_fd;
}

/* ------------------------------------------------------------------ */
/* Display / init                                                     */
/* ------------------------------------------------------------------ */

/* Refresh rate in mHz; 60000 when the driver does not report one, so the
 * display still has a mode (SDL_WaitEventTiming and present-latency queries
 * both divide by it). */
static int ohos_RefreshMHz(void)
{
    uint32_t hz = 0;
    if (OH_NativeDisplayManager_GetDefaultDisplayRefreshRate(&hz) == 0 && hz > 0) {
        return (int)(hz * 1000u);
    }
    return 60000;
}

static float ohos_PixelDensity(void)
{
    float density = 0.0f;
    if (OH_NativeDisplayManager_GetDefaultDisplayDensityPixels(&density) == 0 && density > 0.0f) {
        atomic_store_explicit(&sdlop_ohos.pixel_density, density, memory_order_release);
    }
    return atomic_load_explicit(&sdlop_ohos.pixel_density, memory_order_acquire);
}

/* The display manager's orientation enum maps one-to-one onto SDL's, which is
 * why this reads the orientation rather than the rotation: OH's
 * NativeDisplayManager_Rotation is an index (0..3), not an angle. */
static SDL_DisplayOrientation ohos_CurrentOrientation(void)
{
    NativeDisplayManager_Orientation orientation = DISPLAY_MANAGER_UNKNOWN;
    if (OH_NativeDisplayManager_GetDefaultDisplayOrientation(&orientation) != DISPLAY_MANAGER_OK) {
        return SDL_ORIENTATION_UNKNOWN;
    }
    switch (orientation) {
    case DISPLAY_MANAGER_PORTRAIT:          return SDL_ORIENTATION_PORTRAIT;
    case DISPLAY_MANAGER_LANDSCAPE:         return SDL_ORIENTATION_LANDSCAPE;
    case DISPLAY_MANAGER_PORTRAIT_INVERTED: return SDL_ORIENTATION_PORTRAIT_FLIPPED;
    case DISPLAY_MANAGER_LANDSCAPE_INVERTED:return SDL_ORIENTATION_LANDSCAPE_FLIPPED;
    default:                                return SDL_ORIENTATION_UNKNOWN;
    }
}

static bool ohos_Init(SDLop_VideoDevice *device)
{
    (void)device;
    SDLOP_OHOS_InitRuntime();
    atomic_store_explicit(&sdlop_ohos.shutting_down, false, memory_order_release);

    const float density = ohos_PixelDensity();
    int32_t dw = 0, dh = 0;
    if (OH_NativeDisplayManager_GetDefaultDisplayWidth(&dw) != 0 || dw <= 0) {
        dw = sdlop_ohos.surface_w > 0 ? sdlop_ohos.surface_w : 1080;
    }
    if (OH_NativeDisplayManager_GetDefaultDisplayHeight(&dh) != 0 || dh <= 0) {
        dh = sdlop_ohos.surface_h > 0 ? sdlop_ohos.surface_h : 2280;
    }
    if (sdlop_ohos.surface_w <= 0 || sdlop_ohos.surface_h <= 0) {
        sdlop_ohos.surface_w = dw;
        sdlop_ohos.surface_h = dh;
    }
    const int lw = density > 0.0f ? (int)(dw / density) : dw;
    const int lh = density > 0.0f ? (int)(dh / density) : dh;
    const SDL_DisplayOrientation orient = ohos_CurrentOrientation();

    sdlop_ohos.display_id = SDLOP_AddDisplay("ohos", lw, lh, ohos_RefreshMHz(),
                                             orient != SDL_ORIENTATION_UNKNOWN ? orient : SDL_ORIENTATION_PORTRAIT,
                                             NULL, true);
    if (sdlop_ohos.display_id) {
        SDLOP_SetDisplayPixelDensity(sdlop_ohos.display_id, density);
        SDLOP_SetDisplayContentScale(sdlop_ohos.display_id, density);
        if (orient != SDL_ORIENTATION_UNKNOWN) {
            SDLOP_SetDisplayOrientation(sdlop_ohos.display_id, SDL_ORIENTATION_PORTRAIT, orient);
        }
    }
    return true;
}

static void ohos_Quit(SDLop_VideoDevice *device)
{
    (void)device;
    /* Stop accepting events first: the ArkUI thread may still deliver surface
     * callbacks after the application thread has left the loop, and a push into
     * a torn-down display list is a use-after-free. */
    atomic_store_explicit(&sdlop_ohos.shutting_down, true, memory_order_release);
    if (sdlop_ohos.display_id) {
        SDLOP_DelDisplay(sdlop_ohos.display_id, false);
        sdlop_ohos.display_id = 0;
    }
    /* The ring, eventfd and mutex live for the process lifetime, exactly as in
     * the Android backend: UI-thread callbacks can still touch them after
     * SDL_Quit, so destroying them would trade one leaked fd for a race. */
}

/* ------------------------------------------------------------------ */
/* Text input / on-screen keyboard                                     */
/* ------------------------------------------------------------------ */

/* arkui.inputmethodkit.InputType values, as SDL3's OpenHarmony port uses them.
 * The soft keyboard has no C API - only @ohos.inputMethod in ArkTS - so this
 * one call crosses to the NAPI layer; everything else here stays in C. */
#define OHOS_IME_TYPE_TEXT 0
#define OHOS_IME_TYPE_MULTILINE_TEXT 1
#define OHOS_IME_TYPE_EMAIL 5
#define OHOS_IME_TYPE_NUMBER 8
#define OHOS_IME_TYPE_PASSWORD 7
#define OHOS_IME_TYPE_USERNAME 10
#define OHOS_IME_CAP_NONE 0
#define OHOS_IME_CAP_WORDS 2
#define OHOS_IME_CAP_LETTERS 3
#define OHOS_IME_CAP_SENTENCES 1

static bool ohos_StartTextInput(SDLop_VideoDevice *device, SDL_Window *window, SDL_PropertiesID props)
{
    (void)device; (void)window;
    int input_type = OHOS_IME_TYPE_TEXT;

    switch ((int)SDL_GetNumberProperty(props, SDL_PROP_TEXTINPUT_TYPE_NUMBER, SDL_TEXTINPUT_TYPE_TEXT)) {
    case SDL_TEXTINPUT_TYPE_TEXT_EMAIL:
        input_type = OHOS_IME_TYPE_EMAIL;
        break;
    case SDL_TEXTINPUT_TYPE_TEXT_PASSWORD_HIDDEN:
    case SDL_TEXTINPUT_TYPE_NUMBER_PASSWORD_HIDDEN:
        input_type = OHOS_IME_TYPE_PASSWORD;
        break;
    case SDL_TEXTINPUT_TYPE_TEXT_PASSWORD_VISIBLE:
        break; /* same panel, the field masks nothing */
    case SDL_TEXTINPUT_TYPE_NUMBER:
    case SDL_TEXTINPUT_TYPE_NUMBER_PASSWORD_VISIBLE:
        input_type = OHOS_IME_TYPE_NUMBER;
        break;
    case SDL_TEXTINPUT_TYPE_TEXT_USERNAME:
        input_type = OHOS_IME_TYPE_USERNAME;
        break;
    default:
        break;
    }
    /* Multiline is its own InputType here, not a flag on the text type. */
    if (input_type == OHOS_IME_TYPE_TEXT &&
        SDL_GetBooleanProperty(props, SDL_PROP_TEXTINPUT_MULTILINE_BOOLEAN, false)) {
        input_type = OHOS_IME_TYPE_MULTILINE_TEXT;
    }
    int cap_type = OHOS_IME_CAP_NONE;
    switch ((int)SDL_GetNumberProperty(props, SDL_PROP_TEXTINPUT_CAPITALIZATION_NUMBER, SDL_CAPITALIZE_NONE)) {
    case SDL_CAPITALIZE_SENTENCES: cap_type = OHOS_IME_CAP_SENTENCES; break;
    case SDL_CAPITALIZE_WORDS: cap_type = OHOS_IME_CAP_WORDS; break;
    case SDL_CAPITALIZE_LETTERS: cap_type = OHOS_IME_CAP_LETTERS; break;
    default: break;
    }
    /* !!! FIXME: window->text_input_rect is not passed on. The ArkTS keyboard
     * panel takes no caret anchor (unlike Android's InputConnection), so there
     * is nothing to give it until the platform grows a hint for it; this is why
     * UpdateTextInputArea below is a no-op too. */
    if (!SDLOP_OHOS_ShowScreenKeyboard(input_type, cap_type)) {
        return false;
    }
    atomic_store_explicit(&sdlop_ohos.screen_keyboard_shown, true, memory_order_release);
    return true;
}

static bool ohos_StopTextInput(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device; (void)window;
    atomic_store_explicit(&sdlop_ohos.screen_keyboard_shown, false, memory_order_release);
    SDLOP_OHOS_HideScreenKeyboard();
    return true;
}

static bool ohos_ClearComposition(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device; (void)window;
    /* The platform IME owns the composition buffer and commits finished text, so
     * there is never an SDL-side composition to drop. */
    return true;
}

static bool ohos_UpdateTextInputArea(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device; (void)window;
    return true; /* no caret anchor on this platform; see StartTextInput */
}

static bool ohos_HasScreenKeyboardSupport(SDLop_VideoDevice *device)
{
    (void)device;
    return true;
}

static bool ohos_ScreenKeyboardShown(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device; (void)window;
    return atomic_load_explicit(&sdlop_ohos.screen_keyboard_shown, memory_order_acquire);
}

/* ------------------------------------------------------------------ */
/* Window-manager behaviour (all C APIs, no ArkTS round trip)          */
/* ------------------------------------------------------------------ */

/* No title API on this platform: the window-manager C surface exposes the label
 * only through OH_WindowManager_GetWindowProperties() (read-only), and the
 * ArkTS-side window.setTitle() is a UIContext call with no NDK equivalent. SDL
 * keeps window->title for the app, so reporting success - the same answer the
 * Android backend gives for a SurfaceView. */
static bool ohos_SetWindowTitle(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device; (void)window;
    return true;
}

static bool ohos_SetWindowSize(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device; (void)window;
    /* The compositor owns the surface size (XComponent layout, then
     * OnSurfaceChanged); a resize request cannot be honoured, and reporting an
     * error would spam apps that just try. Same answer as Android. */
    return true;
}

static bool ohos_SetWindowPosition(SDLop_VideoDevice *device, SDL_Window *device_window)
{
    (void)device; (void)device_window;
    return true; /* single-window, laid out by ArkUI */
}

static void ohos_WindowNoop(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device; (void)window;
}

static bool ohos_SetWindowFullscreen(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    /* "Fullscreen" on this platform means the system bars are gone; the window
     * already covers the screen either way (SDL3's OpenHarmony port gives the
     * flag the same meaning). */
    const bool bars = (window->flags & SDL_WINDOW_FULLSCREEN) == 0;
    /* Recorded atomically: SDLOP_OHOS_SetWindowId reads it on the ArkUI
     * thread to re-apply a fullscreen request that arrived before the
     * window id did, and SDL_Window must not be touched from that thread. */
    atomic_store_explicit(&sdlop_ohos.system_bars_hidden, !bars, memory_order_release);
    return SDLOP_OHOS_SetSystemBars(bars, bars);
}

/* OH_WindowManager_LockCursor() is @since 22 and needs
 * ohos.permission.LOCK_WINDOW_CURSOR. Calling it unconditionally would make the
 * library unloadable on an API 16-21 device (undefined symbol), and this tree
 * has no per-API availability macro, so the capability is a build-time option
 * that stays off until it has been exercised on a device. Everything else in
 * this backend is compiled against the floor API level (16). */
#ifdef SDLOP_OHOS_HAVE_LOCK_CURSOR
/* See sdlop_ohos_window.c: oh_window.h needs this declaration first. */
#include <multimedia/image_framework/image/pixelmap_native.h>
#include <window_manager/oh_window.h>
#endif

static bool ohos_SetWindowRelativeMouseMode(SDLop_VideoDevice *device, SDL_Window *window, bool enabled)
{
    (void)device; (void)window;
#ifdef SDLOP_OHOS_HAVE_LOCK_CURSOR
    const int32_t window_id = atomic_load_explicit(&sdlop_ohos.window_id, memory_order_acquire);
    if (window_id == 0) {
        return SDL_SetError("ohos: window id not known yet");
    }
    /* isCursorFollowMovement = false parks the pointer while mouse motion keeps
     * arriving, which is what relative mode needs; the lock drops by itself when
     * the window loses focus. */
    const int32_t rc = enabled ? OH_WindowManager_LockCursor(window_id, false)
                               : OH_WindowManager_UnlockCursor(window_id);
    if (rc != 0) {
        return SDL_SetError("ohos: cursor lock failed (%d); needs ohos.permission.LOCK_WINDOW_CURSOR", (int)rc);
    }
    atomic_store_explicit(&sdlop_ohos.relative_mouse, enabled, memory_order_release);
    return true;
#else
    (void)enabled;
    return SDL_SetError("ohos: relative mouse mode needs OH_WindowManager_LockCursor (API 22+) and "
                        "SDLOP_OHOS_HAVE_LOCK_CURSOR is not enabled in this build");
#endif
}

static bool ohos_SuspendScreenSaver(SDLop_VideoDevice *device)
{
    (void)device;
    return SDLOP_OHOS_SetKeepScreenOn(true);
}

/* SDLop_VideoDevice has no ResumeScreenSaver hook (the core's
 * SDL_ResumeScreenSaver is the counterpart of the suspend request, which the
 * driver does not need to see), so releasing the screen-on request happens on
 * the way out of fullscreen and at quit. */

static void ohos_GetWindowSizeInPixels(SDLop_VideoDevice *device, SDL_Window *window, int *w, int *h)
{
    (void)device;
    /* The surface is the truth about pixels; before one exists fall back to the
     * logical size times density (what the core would compute anyway). */
    *w = sdlop_ohos.surface_w > 0 ? sdlop_ohos.surface_w : window->w;
    *h = sdlop_ohos.surface_h > 0 ? sdlop_ohos.surface_h : window->h;
}

/* ------------------------------------------------------------------ */
/* Device table                                                        */
/* ------------------------------------------------------------------ */

SDLop_VideoDevice SDLop_ohos_device = {
    "ohos",
    ohos_Init,
    ohos_Quit,
    SDLOP_OHOS_CreateWindow,
    SDLOP_OHOS_DestroyWindow,
    SDLOP_OHOS_ShowWindow,
    SDLOP_OHOS_HideWindow,
    ohos_SetWindowTitle,
    ohos_SetWindowSize,
    ohos_SetWindowPosition,
    ohos_WindowNoop, /* MinimizeWindow: the launcher owns that */
    ohos_WindowNoop, /* MaximizeWindow */
    ohos_WindowNoop, /* RestoreWindow */
    ohos_SetWindowFullscreen,
    ohos_WindowNoop, /* RaiseWindow */
    NULL,            /* SetWindowClearColor: software surface path not implemented yet */
    ohos_SetWindowRelativeMouseMode,
    ohos_PumpEvents,
    ohos_GetEventFD,
    NULL, /* CreateWindowFramebuffer */
    NULL, /* UpdateWindowFramebuffer */
    NULL, /* DestroyWindowFramebuffer */
    SDLOP_OHOS_GL_CreateContext,
    SDLOP_OHOS_GL_MakeCurrent,
    SDLOP_OHOS_GL_SwapBuffers,
    SDLOP_OHOS_GL_DeleteContext,
    NULL, /* GL_GetProcAddress: the shared loader resolves the GLES sonames */
    SDLOP_OHOS_GL_SetSwapInterval,
    SDLOP_OHOS_GL_GetSwapInterval,
    NULL, /* GL_GetAttribute: the requested version is the version we get */
    SDLOP_OHOS_Vulkan_CreateSurface,
    SDLOP_OHOS_Vulkan_GetInstanceExtensions,
    .Vulkan_GetPresentationSupport = NULL, /* NULL = always supported, correct here */
    .supports_popups = false,
    .window_system_input = true,
    .SetClipboardData = SDLOP_OHOS_SetClipboardData,
    .GetClipboardData = SDLOP_OHOS_GetClipboardData,
    .HasClipboardData = SDLOP_OHOS_HasClipboardData,
    .GetTextMimeTypes = SDLOP_OHOS_GetTextMimeTypes,
    .GetWindowSizeInPixels = ohos_GetWindowSizeInPixels,
    .SuspendScreenSaver = ohos_SuspendScreenSaver,
    .EGL_GetWindowSurface = SDLOP_OHOS_EGL_GetWindowSurface,
    .UpdateTextInputArea = ohos_UpdateTextInputArea,
    .StartTextInput = ohos_StartTextInput,
    .StopTextInput = ohos_StopTextInput,
    .ClearComposition = ohos_ClearComposition,
    .HasScreenKeyboardSupport = ohos_HasScreenKeyboardSupport,
    .ScreenKeyboardShown = ohos_ScreenKeyboardShown,
};
