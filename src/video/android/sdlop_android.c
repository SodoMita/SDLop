/*
  SDLop - Android video driver.

  Structure and event handling ported from SDL3's SDL_androidvideo.c /
  SDL_androidtouch.c / SDL_androidevents.c (zlib licensed), adapted to
  SDLop_VideoDevice's leaner vtable and its lock-free event ring (the same
  mechanism SDLop's evdev worker already uses) instead of upstream's
  Android_ActivityMutex + condition variable.

  Portions Copyright (C) 1997-2026 Sam Lantinga <slouken@libsdl.org> (SDL3).
  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/
#include "sdlop_android_internal.h"
#include "sdlop_android_keymap.h"
#include <poll.h>
#include <sys/eventfd.h>
#include <time.h>
#include <unistd.h>

/* event_fd starts at -1 (not 0) so a push that somehow precedes InitRuntime
 * never writes to stdin; InitRuntime replaces it with a real eventfd. */
SDLOP_AndroidState sdlop_android = { .event_fd = -1 };

/* One-time initialization of everything the Java UI thread and the native
 * main thread share. Called from nativeInit (UI thread, before Thread.start)
 * and, defensively, from android_Init. The atomic claim makes it idempotent;
 * runtime_ready is published with release semantics AFTER the ring fields are
 * written, and PushEvent acquires it, so no push can observe a half-built ring.
 * In the real flow nativeInit completes before any surface/touch callback and
 * before the native thread starts, so nothing is actually dropped. */
void SDLOP_Android_InitRuntime(void)
{
    if (atomic_exchange_explicit(&sdlop_android.init_claimed, true, memory_order_acq_rel)) {
        return;
    }
    pthread_mutex_init(&sdlop_android.window_mutex, NULL);
    pthread_cond_init(&sdlop_android.surface_cond, NULL);
    sdlop_android.event_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    SDLOP_RingInit(&sdlop_android.event_ring, sdlop_android.event_storage,
                   SDL_arraysize(sdlop_android.event_storage), sizeof(SDLOP_AndroidEvent));
    atomic_store_explicit(&sdlop_android.runtime_ready, true, memory_order_release);
}

/* Public SDLop extension (SDL3/SDLop.h). The app reports renderer quiescence so
 * the surface-destruction handshake covers actual GPU shutdown, not just event
 * delivery. See the header for the contract. */
void SDLop_AndroidSetRenderingActive(bool active)
{
    if (active) {
        atomic_store_explicit(&sdlop_android.renderer_quiesced, false, memory_order_release);
        return;
    }
    atomic_store_explicit(&sdlop_android.renderer_quiesced, true, memory_order_release);
    /* Release any pending surfaceDestroyed wait. Before runtime init there can
     * be no pending destruction (and no mutex yet), so just record the state. */
    if (!atomic_load_explicit(&sdlop_android.runtime_ready, memory_order_acquire)) {
        return;
    }
    pthread_mutex_lock(&sdlop_android.window_mutex);
    sdlop_android.surface_ack_seq = sdlop_android.surface_destroy_seq;
    pthread_cond_broadcast(&sdlop_android.surface_cond);
    pthread_mutex_unlock(&sdlop_android.window_mutex);
}

/* ------------------------------------------------------------------ */
/* Touch: SDL3 convention - coordinates normalized 0..1 against the    */
/* window size, like the wayland/x11 backends.                         */
/* ------------------------------------------------------------------ */
#define ACTION_DOWN 0
#define ACTION_UP 1
#define ACTION_MOVE 2
#define ACTION_CANCEL 3
#define ACTION_POINTER_DOWN 5
#define ACTION_POINTER_UP 6
#define ACTION_HOVER_MOVE 7
#define ACTION_SCROLL 8
#define ACTION_HOVER_ENTER 9
#define ACTION_HOVER_EXIT 10
#define ACTION_BUTTON_PRESS 11
#define ACTION_BUTTON_RELEASE 12

/* android.view.MotionEvent.BUTTON_* (mouse button state bits) */
#define MOUSE_BUTTON_PRIMARY 1
#define MOUSE_BUTTON_SECONDARY 2
#define MOUSE_BUTTON_TERTIARY 4
#define MOUSE_BUTTON_BACK 8
#define MOUSE_BUTTON_FORWARD 16

static void android_HandleTouch(const SDLOP_AndroidEvent *ev)
{
    SDL_Window *window = sdlop_android.window;
    if (!window || window->w <= 0 || window->h <= 0) {
        return;
    }
    float nx = ev->x / (float)window->w;
    float ny = ev->y / (float)window->h;
    if (nx < 0.0f) nx = 0.0f;
    if (nx > 1.0f) nx = 1.0f;
    if (ny < 0.0f) ny = 0.0f;
    if (ny > 1.0f) ny = 1.0f;

    /* Touch ID 0 is invalid in SDL3; Android only has one touch device. */
    SDL_TouchID touch = (SDL_TouchID)1;
    SDL_FingerID finger = (SDL_FingerID)(ev->pointer_id + 1);
    Uint64 now = SDLOP_MonotonicNS();

    SDLOP_AddTouch(touch, SDL_TOUCH_DEVICE_DIRECT, "android-touchscreen");

    switch (ev->action) {
    case ACTION_DOWN:
    case ACTION_POINTER_DOWN:
        SDLOP_SendTouch(SDL_EVENT_FINGER_DOWN, touch, finger, nx, ny, 0.0f, 0.0f, ev->pressure, window->id, now);
        break;
    case ACTION_MOVE:
        SDLOP_SendTouch(SDL_EVENT_FINGER_MOTION, touch, finger, nx, ny, 0.0f, 0.0f, ev->pressure, window->id, now);
        break;
    case ACTION_UP:
    case ACTION_POINTER_UP:
        SDLOP_SendTouch(SDL_EVENT_FINGER_UP, touch, finger, nx, ny, 0.0f, 0.0f, 0.0f, window->id, now);
        break;
    case ACTION_CANCEL:
        SDLOP_SendTouch(SDL_EVENT_FINGER_CANCELED, touch, finger, nx, ny, 0.0f, 0.0f, 0.0f, window->id, now);
        break;
    default:
        break;
    }
}

/* SDL3's Android_OnMouse (SDL_androidmouse.c): derive press/release from
 * button-state changes so we work across Android variants that report buttons
 * as DOWN/UP, BUTTON_PRESS/RELEASE, or HOVER_ENTER/EXIT. Surface pixels ==
 * window pixels on Android, so coordinates pass straight to the window-relative
 * mouse API. SDLop's mouse sends drive the global mouse (which = 0). */
static int android_mouse_last_state;

static Uint8 android_TranslateMouseButton(int state)
{
    if (state & MOUSE_BUTTON_PRIMARY)   return SDL_BUTTON_LEFT;
    if (state & MOUSE_BUTTON_SECONDARY) return SDL_BUTTON_RIGHT;
    if (state & MOUSE_BUTTON_TERTIARY)  return SDL_BUTTON_MIDDLE;
    if (state & MOUSE_BUTTON_FORWARD)   return SDL_BUTTON_X1;
    if (state & MOUSE_BUTTON_BACK)      return SDL_BUTTON_X2;
    return 0;
}

static void android_HandleMouse(const SDLOP_AndroidEvent *ev)
{
    if (!sdlop_android.window) {
        return;
    }
    /* No mouse hotplug notifications on Android: register on first input, like
     * SDL3's SDL_AddMouse(SDL_DEFAULT_MOUSE_ID). Idempotent. */
    SDLOP_AddMouse(0, "Android mouse");
    const Uint64 now = SDLOP_MonotonicNS();
    const int state = ev->data1;
    /* In relative mode, motion arrives via MOUSE_RELATIVE (captured pointer);
     * absolute motion here would jump the cursor, so only buttons are handled. */
    const bool rel = atomic_load_explicit(&sdlop_android.relative_mouse, memory_order_acquire);
    switch (ev->action) {
    case ACTION_MOVE:
    case ACTION_HOVER_MOVE:
        if (!rel) {
            SDLOP_SendMouseMotion(ev->x, ev->y, 0.0f, 0.0f, now);
        }
        break;
    case ACTION_SCROLL:
        SDLOP_SendMouseWheel(ev->x, ev->y, now);
        break;
    case ACTION_UP:
    case ACTION_DOWN:
    case ACTION_BUTTON_PRESS:
    case ACTION_BUTTON_RELEASE:
    case ACTION_HOVER_ENTER:
    case ACTION_HOVER_EXIT: {
        const int press = state & ~android_mouse_last_state;
        const int release = android_mouse_last_state & ~state;
        static const int buttons[] = {
            MOUSE_BUTTON_PRIMARY, MOUSE_BUTTON_SECONDARY, MOUSE_BUTTON_TERTIARY,
            MOUSE_BUTTON_BACK, MOUSE_BUTTON_FORWARD
        };
        if (!rel) {
            SDLOP_SendMouseMotion(ev->x, ev->y, 0.0f, 0.0f, now);
        }
        for (int i = 0; i < (int)(sizeof(buttons) / sizeof(buttons[0])); i++) {
            if (press & buttons[i]) {
                SDLOP_SendMouseButton(true, android_TranslateMouseButton(buttons[i]), ev->x, ev->y, now);
            }
            if (release & buttons[i]) {
                SDLOP_SendMouseButton(false, android_TranslateMouseButton(buttons[i]), ev->x, ev->y, now);
            }
        }
        android_mouse_last_state = state;
        break;
    }
    default:
        break;
    }
}

/* SDL3's Android_OnPen (SDL_androidpen.c). Pen handle = pointer_id + 1 (0 is
 * invalid). Register on first sight, send motion + pressure axis, diff barrel
 * buttons against SDL_GetPenStatus, and map action to proximity/touch. Like
 * SDL3's Android port, only the pressure axis is reported (tilt/etc. a TODO). */
static void android_HandlePen(const SDLOP_AndroidEvent *ev)
{
    SDL_Window *window = sdlop_android.window;
    if (!window) {
        return;
    }
    void *handle = (void *)(size_t)(ev->pointer_id + 1);
    const Uint64 now = SDLOP_MonotonicNS();
    SDL_PenID pen = SDLOP_FindPenByHandle(handle);
    if (!pen) {
        SDLop_PenInfo info;
        memset(&info, 0, sizeof(info));
        info.capabilities = SDLOP_PEN_CAPABILITY_PRESSURE | SDLOP_PEN_CAPABILITY_ERASER;
        info.num_buttons = 2;
        info.subtype = SDLOP_PEN_TYPE_PEN;
        info.device_type = (SDL_PenDeviceType)ev->data2;
        info.max_tilt = -1.0f;
        pen = SDLOP_AddPen("Android pen", &info, handle, window, true, now);
        if (!pen) {
            return;
        }
    }
    SDLOP_SendPenMotion(now, pen, window, ev->x, ev->y);
    SDLOP_SendPenAxis(now, pen, window, SDL_PEN_AXIS_PRESSURE, ev->pressure);

    const int button = ev->data1;
    const SDL_PenInputFlags current = SDLOP_GetPenStatus(pen, NULL, 0);
    const int diff = (int)(current ^ (SDL_PenInputFlags)button);
    for (Uint8 i = 1; i <= 5; i++) {
        const int mask = (1 << i);
        if (diff & mask) {
            SDLOP_SendPenButton(now, pen, window, i, (button & mask) != 0);
        }
    }
    /* The tip/eraser bit is always set in `button`; use the action to decide
     * down/up (getButtonState does not report tip contact state). */
    switch (ev->action) {
    case ACTION_HOVER_ENTER:
        SDLOP_SendPenProximity(now, pen, window, true);
        break;
    case ACTION_CANCEL:
    case ACTION_HOVER_EXIT:
        SDLOP_SendPenProximity(now, pen, window, false);
        break;
    case ACTION_DOWN:
    case ACTION_POINTER_DOWN:
        SDLOP_SendPenTouch(now, pen, window, (button & SDL_PEN_INPUT_ERASER_TIP) != 0, true);
        break;
    case ACTION_UP:
    case ACTION_POINTER_UP:
        SDLOP_SendPenTouch(now, pen, window, (button & SDL_PEN_INPUT_ERASER_TIP) != 0, false);
        break;
    default:
        break;
    }
}

/* Physical keyboard: map the Android keycode via the ported SDL3 table and feed
 * the shared keyboard path (which also emits text through the active keymap when
 * text input is on). Register the keyboard on first input (no hotplug notify). */
static void android_HandleKey(const SDLOP_AndroidEvent *ev)
{
    SDLOP_AddKeyboard(0, "Android keyboard");
    const SDL_Scancode sc = android_TranslateKeycode(ev->data1);
    if (sc == SDL_SCANCODE_UNKNOWN) {
        return;
    }
    SDLOP_SendKeyboardKey(ev->down, ev->data2 != 0, sc, 0, SDLOP_MonotonicNS());
}

static void android_HandleResize(int w, int h)
{
    SDL_Window *window = sdlop_android.window;
    sdlop_android.surface_w = w;
    sdlop_android.surface_h = h;
    if (window && (window->w != w || window->h != h)) {
        window->w = w;
        window->h = h;
        SDLOP_SendWindowEvent(window, SDL_EVENT_WINDOW_RESIZED, w, h);
        SDLOP_SendWindowEvent(window, SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED, w, h);
    }
}

/* SDL3's SDL_SendAppEvent: a data-less app-lifecycle event. SDL_PushEvent
 * stamps the timestamp, and SDL_main's event watch dispatches these to
 * callback-style apps immediately (they can arrive while the app is
 * backgrounded and not polling its queue). */
static void android_SendAppEvent(SDL_EventType type)
{
    SDL_Event event = { 0 };
    event.type = type;
    SDL_PushEvent(&event);
}

/* Map the Activity's natural orientation + display rotation to an SDL
 * orientation. Identical to SDL3's onNativeRotationChanged: a landscape-natural
 * device is offset by 90 degrees, then rotation%360 selects the quadrant. */
static SDL_DisplayOrientation android_ComputeOrientation(int natural, int rotation)
{
    if (natural == SDL_ORIENTATION_LANDSCAPE) {
        rotation += 90;
    }
    switch (rotation % 360) {
    case 0:   return SDL_ORIENTATION_PORTRAIT;
    case 90:  return SDL_ORIENTATION_LANDSCAPE;
    case 180: return SDL_ORIENTATION_PORTRAIT_FLIPPED;
    case 270: return SDL_ORIENTATION_LANDSCAPE_FLIPPED;
    default:  return SDL_ORIENTATION_UNKNOWN;
    }
}

static void android_PumpEvents(SDLop_VideoDevice *device, int timeout_ms)
{
    (void)device;
    SDLOP_AndroidEvent batch[32];

    if (timeout_ms > 0 && SDLOP_RingEmpty(&sdlop_android.event_ring)) {
        struct pollfd pfd = { sdlop_android.event_fd, POLLIN, 0 };
        poll(&pfd, 1, timeout_ms);
    }

    /* Drain the wake counter BEFORE draining the ring. A producer that pushes
     * after this read leaves the counter non-zero, so the next poll() still
     * wakes even though that event is already queued in the ring. Draining
     * after the pop loop instead could clear the wake for an event pushed
     * between the last empty pop and the drain, delaying it until a timeout. */
    if (sdlop_android.event_fd >= 0) {
        uint64_t val;
        while (read(sdlop_android.event_fd, &val, sizeof(val)) > 0) { }
    }

    for (;;) {
        uint32_t n = SDLOP_RingPopBatch(&sdlop_android.event_ring, batch, SDL_arraysize(batch));
        if (n == 0) {
            break;
        }
        for (uint32_t i = 0; i < n; i++) {
            const SDLOP_AndroidEvent *ev = &batch[i];
            switch (ev->type) {
            case SDLOP_ANDROID_EVENT_SURFACE_CREATED:
                SDLOP_Android_RefreshWindowSurface(sdlop_android.window);
                break;
            case SDLOP_ANDROID_EVENT_SURFACE_CHANGED:
                SDLOP_Android_RefreshWindowSurface(sdlop_android.window);
                android_HandleResize(ev->data1, ev->data2);
                break;
            case SDLOP_ANDROID_EVENT_SURFACE_DESTROYED:
                SDLOP_Android_RefreshWindowSurface(sdlop_android.window);
                /* Acknowledge only once the renderer has actually quiesced.
                 * The app signals that with SDLop_AndroidSetRenderingActive(false)
                 * after stopping GPU work and idling the device (on HIDDEN).
                 * Usually HIDDEN precedes surfaceDestroyed, so it has already
                 * quiesced and we ack here; otherwise the app's later call acks
                 * and wakes the UI thread. Acking on mere event delivery would
                 * let surfaceDestroyed return while a present is still in
                 * flight. RefreshWindowSurface took window_mutex internally and
                 * released it, so locking here is not nested. */
                if (atomic_load_explicit(&sdlop_android.renderer_quiesced, memory_order_acquire)) {
                    pthread_mutex_lock(&sdlop_android.window_mutex);
                    sdlop_android.surface_ack_seq = sdlop_android.surface_destroy_seq;
                    pthread_cond_broadcast(&sdlop_android.surface_cond);
                    pthread_mutex_unlock(&sdlop_android.window_mutex);
                }
                break;
            case SDLOP_ANDROID_EVENT_WINDOW_FOCUS:
                if (sdlop_android.window) {
                    SDL_Window *window = sdlop_android.window;
                    if (ev->data1) {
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
                    }
                    SDLOP_SendWindowEvent(window,
                                          ev->data1 ? SDL_EVENT_WINDOW_FOCUS_GAINED : SDL_EVENT_WINDOW_FOCUS_LOST, 0, 0);
                }
                break;
            case SDLOP_ANDROID_EVENT_PAUSE:
                if (sdlop_android.window) {
                    /* Visibility here is driven by the Activity lifecycle, not
                     * SDL_Show/HideWindow, so update the HIDDEN flag ourselves
                     * (as the win32 backend does) to keep SDL_GetWindowFlags
                     * truthful for apps that poll it instead of the event. */
                    sdlop_android.window->flags |= SDL_WINDOW_HIDDEN;
                    SDLOP_SendWindowEvent(sdlop_android.window, SDL_EVENT_WINDOW_HIDDEN, 0, 0);
                }
                /* SDL3's Android_OnPause fires WILL + DID back-to-back (Android
                 * has no separate "will" callback). Apps save state / drop
                 * caches here; callback-style apps get them immediately. */
                android_SendAppEvent(SDL_EVENT_WILL_ENTER_BACKGROUND);
                android_SendAppEvent(SDL_EVENT_DID_ENTER_BACKGROUND);
                break;
            case SDLOP_ANDROID_EVENT_RESUME:
                if (sdlop_android.window) {
                    sdlop_android.window->flags &= ~SDL_WINDOW_HIDDEN;
                    SDLOP_SendWindowEvent(sdlop_android.window, SDL_EVENT_WINDOW_SHOWN, 0, 0);
                }
                /* SDL3's Android_OnResume: WILL then DID foreground. */
                android_SendAppEvent(SDL_EVENT_WILL_ENTER_FOREGROUND);
                android_SendAppEvent(SDL_EVENT_DID_ENTER_FOREGROUND);
                break;
            case SDLOP_ANDROID_EVENT_DESTROY:
                /* Activity destroyed. data1 carries Activity.isFinishing():
                 * - recreation (0): the native thread and the single SDL_Window
                 *   persist; treat as "surface gone / window hidden" and let a
                 *   new Activity's surfaceCreated + onResume rebind + SHOWN.
                 * - final finish (1): the Activity is going away for good, so
                 *   quit the native loop too - otherwise the thread and its
                 *   resources would linger in the background after the app is
                 *   finished. HIDDEN first lets the renderer quiesce cleanly. */
                if (sdlop_android.window) {
                    sdlop_android.window->flags |= SDL_WINDOW_HIDDEN;
                    SDLOP_SendWindowEvent(sdlop_android.window, SDL_EVENT_WINDOW_HIDDEN, 0, 0);
                }
                if (ev->data1) {
                    SDLOP_SendQuitEvent();
                    /* SDL3's Android_OnDestroy: quit, then SDL_EVENT_TERMINATING
                     * (its event watch delivers TERMINATING to callback-style
                     * apps even though the queue is about to be abandoned).
                     * Unlike SDL3 we do not flush the queue first: poll-style
                     * apps here still need the WINDOW_HIDDEN above to quiesce
                     * the renderer before they see QUIT. */
                    android_SendAppEvent(SDL_EVENT_TERMINATING);
                }
                break;
            case SDLOP_ANDROID_EVENT_LOWMEMORY:
                android_SendAppEvent(SDL_EVENT_LOW_MEMORY);
                break;
            case SDLOP_ANDROID_EVENT_TOUCH:
                android_HandleTouch(ev);
                break;
            case SDLOP_ANDROID_EVENT_KEY:
                android_HandleKey(ev);
                break;
            case SDLOP_ANDROID_EVENT_MOUSE:
                android_HandleMouse(ev);
                break;
            case SDLOP_ANDROID_EVENT_MOUSE_RELATIVE:
                if (sdlop_android.window) {
                    SDLOP_AddMouse(0, "Android mouse");
                    SDLOP_SendMouseMotion(SDLOP_NO_POS, SDLOP_NO_POS, ev->x, ev->y, SDLOP_MonotonicNS());
                }
                break;
            case SDLOP_ANDROID_EVENT_MOUSE_WHEEL:
                if (sdlop_android.window) {
                    SDLOP_AddMouse(0, "Android mouse");
                    SDLOP_SendMouseWheel(ev->x, ev->y, SDLOP_MonotonicNS());
                }
                break;
            case SDLOP_ANDROID_EVENT_PEN:
                android_HandlePen(ev);
                break;
            case SDLOP_ANDROID_EVENT_DISPLAY_METRICS:
                if (sdlop_android.display_id) {
                    const int refresh_mhz = (int)(ev->y * 1000.0f + 0.5f);
                    SDLOP_SetDisplayDesktopMode(sdlop_android.display_id, ev->data1, ev->data2,
                                                refresh_mhz, ev->x);
                    /* SDLop stores the window display scale separately; keep it
                     * in sync with the display content scale (Android: one window). */
                    if (sdlop_android.window && ev->x > 0.0f &&
                        sdlop_android.window->display_scale != ev->x) {
                        sdlop_android.window->display_scale = ev->x;
                        SDLOP_SendWindowEvent(sdlop_android.window, SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED, 0, 0);
                    }
                }
                break;
            case SDLOP_ANDROID_EVENT_INSETS:
                /* Reserved for navigation-bar / display-cutout insets. No Java
                 * producer yet (WindowInsets is not bridged), so this is a
                 * no-op; an edge-to-edge overlay keyboard would consume the
                 * bottom inset to stay clear of the gesture bar. Deferred. */
                break;
            case SDLOP_ANDROID_EVENT_ORIENTATION:
                if (sdlop_android.display_id) {
                    SDL_DisplayOrientation current = android_ComputeOrientation(ev->data1, ev->data2);
                    SDLOP_SetDisplayOrientation(sdlop_android.display_id,
                                                (SDL_DisplayOrientation)ev->data1, current);
                }
                break;
            case SDLOP_ANDROID_EVENT_ACCEL: {
                sdlop_android.accel[0] = ev->x;
                sdlop_android.accel[1] = ev->y;
                sdlop_android.accel[2] = ev->pressure;
                /* If an app has actually opened the Android accelerometer
                 * (SDL_ANDROID_SensorDriver in SDL_sensor.c), push this
                 * sample straight into it and fire SDL_EVENT_SENSOR_UPDATE;
                 * harmless no-op if nothing has opened it yet. */
                SDL_Sensor *accel_sensor = SDLOP_FindSensorByDeviceIndex(SDLOP_ANDROID_ACCEL_DEVICE_INDEX);
                if (accel_sensor) {
                    struct timespec ts;
                    clock_gettime(CLOCK_MONOTONIC, &ts);
                    Uint64 now_ns = (Uint64)ts.tv_sec * 1000000000ull + (Uint64)ts.tv_nsec;
                    SDLOP_SendSensorUpdate(now_ns, accel_sensor, now_ns, sdlop_android.accel, 3);
                }
                break;
            }
            }
        }
        if (n < SDL_arraysize(batch)) {
            break;
        }
    }
}

static int android_GetEventFD(SDLop_VideoDevice *device)
{
    (void)device;
    return sdlop_android.event_fd;
}

static bool android_Init(SDLop_VideoDevice *device)
{
    (void)device;
    /* Normally already done in nativeInit before the native thread started;
     * idempotent fallback for a build/embedder that reaches SDL_Init first. */
    SDLOP_Android_InitRuntime();
    /* Re-enable event delivery if a previous SDL_Quit set the teardown flag. */
    atomic_store_explicit(&sdlop_android.shutting_down, false, memory_order_release);
    /* A (re)initialized renderer is active until it reports quiescence; clear
     * any stale quiesced flag left by a previous run so a relaunch after a
     * final finish does not auto-ack the first surface destruction. */
    atomic_store_explicit(&sdlop_android.renderer_quiesced, false, memory_order_release);

    int w = sdlop_android.surface_w > 0 ? sdlop_android.surface_w : 1080;
    int h = sdlop_android.surface_h > 0 ? sdlop_android.surface_h : 2280;
    /* Natural orientation reported by the Activity (portrait until the first
     * nativeSetDisplayOrientation); derive the current one from the reported
     * rotation. The pump's ORIENTATION handler keeps it live on rotation. */
    int natural = atomic_load_explicit(&sdlop_android.natural_orientation, memory_order_acquire);
    if (natural == SDL_ORIENTATION_UNKNOWN) {
        natural = SDL_ORIENTATION_PORTRAIT;
    }
    int rotation = atomic_load_explicit(&sdlop_android.current_rotation, memory_order_acquire);
    sdlop_android.display_id = SDLOP_AddDisplay("android", w, h, 60000, (SDL_DisplayOrientation)natural, NULL, true);
    SDLOP_SetDisplayOrientation(sdlop_android.display_id, (SDL_DisplayOrientation)natural,
                                android_ComputeOrientation(natural, rotation));
    return true;
}

static void android_Quit(SDLop_VideoDevice *device)
{
    (void)device;
    /* Stop accepting events first: the Java UI thread may still deliver
     * surface/lifecycle callbacks after the native main() returns. */
    atomic_store_explicit(&sdlop_android.shutting_down, true, memory_order_release);
    if (sdlop_android.display_id) {
        SDLOP_DelDisplay(sdlop_android.display_id, false);
        sdlop_android.display_id = 0;
    }
    /* The ring, eventfd, window_mutex and surface_cond intentionally live for
     * the process lifetime. Destroying them here would race UI-thread
     * callbacks that lock the mutex / write the fd (destroyed-mutex UB,
     * writes to a recycled fd), and a later SDL_Init must be able to reuse
     * them (InitRuntime is idempotent). One fd + one mutex + one cond leaked
     * at teardown is safe and removes both hazards. */
}

static void android_ShowWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    sdlop.keyboard_focus = window;
    sdlop.mouse_focus = window;
    window->flags |= SDL_WINDOW_INPUT_FOCUS | SDL_WINDOW_MOUSE_FOCUS;
}

static void android_HideWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    window->flags &= ~(SDL_WINDOW_INPUT_FOCUS | SDL_WINDOW_MOUSE_FOCUS);
}

static bool android_SetWindowTitle(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device; (void)window;
    return true; /* no title bar on Android */
}

static bool android_SetWindowSize(SDLop_VideoDevice *device, SDL_Window *window)
{
    /* The compositor (Android window manager / IME host) owns the surface
     * size; SDL-side resize requests are not meaningful here. */
    (void)device; (void)window;
    return true;
}

static bool android_SetWindowPosition(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device; (void)window;
    return true;
}

static void android_WindowNoop(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device; (void)window;
}

static bool android_SetWindowFullscreen(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device; (void)window;
    return true; /* always fullscreen/edge-to-edge */
}

static void android_GetWindowSizeInPixels(SDLop_VideoDevice *device, SDL_Window *window, int *w, int *h)
{
    (void)device;
    *w = window->w;
    *h = window->h;
}

/* ---- Text input / on-screen keyboard (SDL3 Android IME, adapted to SDLop's
 * StartTextInput/StopTextInput hooks). The Activity hosts the InputConnection on
 * the SurfaceView and shows/hides the soft keyboard via InputMethodManager. ---- */
static bool android_StartTextInput(SDLop_VideoDevice *device, SDL_Window *window, SDL_PropertiesID props)
{
    (void)device;
    /* Android InputType flags (android.text.InputType). SDL3's
     * Android_ShowScreenKeyboard builds these from the text-input properties;
     * the explicit SDL_PROP_TEXTINPUT_ANDROID_INPUTTYPE_NUMBER overrides all. */
    const int TYPE_CLASS_TEXT = 0x00000001;
    const int TYPE_CLASS_NUMBER = 0x00000002;
    const int TYPE_TEXT_FLAG_CAP_CHARACTERS = 0x00001000;
    const int TYPE_TEXT_FLAG_CAP_WORDS = 0x00002000;
    const int TYPE_TEXT_FLAG_CAP_SENTENCES = 0x00004000;
    const int TYPE_TEXT_FLAG_AUTO_COMPLETE = 0x00010000;
    const int TYPE_TEXT_FLAG_AUTO_CORRECT = 0x00008000;
    const int TYPE_TEXT_FLAG_MULTI_LINE = 0x00020000;
    const int TYPE_TEXT_FLAG_NO_SUGGESTIONS = 0x00080000;
    const int TYPE_TEXT_VARIATION_EMAIL_ADDRESS = 0x00000020;
    const int TYPE_TEXT_VARIATION_PERSON_NAME = 0x00000060;
    const int TYPE_TEXT_VARIATION_PASSWORD = 0x00000080;
    const int TYPE_TEXT_VARIATION_VISIBLE_PASSWORD = 0x00000090;
    const int TYPE_NUMBER_VARIATION_PASSWORD = 0x00000010;
    const int TYPE_NUMBER_FLAG_DECIMAL = 0x00002000;
    const int TYPE_NUMBER_FLAG_SIGNED = 0x00001000;

    int input_type = (int)SDL_GetNumberProperty(props, SDL_PROP_TEXTINPUT_ANDROID_INPUTTYPE_NUMBER, -1);
    if (input_type < 0) {
        const int type = (int)SDL_GetNumberProperty(props, SDL_PROP_TEXTINPUT_TYPE_NUMBER, SDL_TEXTINPUT_TYPE_TEXT);
        const int capitalization = (int)SDL_GetNumberProperty(props, SDL_PROP_TEXTINPUT_CAPITALIZATION_NUMBER, SDL_CAPITALIZE_NONE);
        const bool autocorrect = SDL_GetBooleanProperty(props, SDL_PROP_TEXTINPUT_AUTOCORRECT_BOOLEAN, false);
        const bool multiline = SDL_GetBooleanProperty(props, SDL_PROP_TEXTINPUT_MULTILINE_BOOLEAN, false);
        switch (type) {
        case SDL_TEXTINPUT_TYPE_TEXT:
            input_type = TYPE_CLASS_TEXT;
            if (autocorrect) {
                input_type |= TYPE_TEXT_FLAG_AUTO_CORRECT | TYPE_TEXT_FLAG_AUTO_COMPLETE;
            }
            break;
        case SDL_TEXTINPUT_TYPE_TEXT_NAME:
            input_type = TYPE_CLASS_TEXT | TYPE_TEXT_VARIATION_PERSON_NAME;
            break;
        case SDL_TEXTINPUT_TYPE_TEXT_EMAIL:
            input_type = TYPE_CLASS_TEXT | TYPE_TEXT_VARIATION_EMAIL_ADDRESS;
            break;
        case SDL_TEXTINPUT_TYPE_TEXT_USERNAME:
            input_type = TYPE_CLASS_TEXT | TYPE_TEXT_FLAG_NO_SUGGESTIONS;
            break;
        case SDL_TEXTINPUT_TYPE_TEXT_PASSWORD_HIDDEN:
            input_type = TYPE_CLASS_TEXT | TYPE_TEXT_VARIATION_PASSWORD;
            break;
        case SDL_TEXTINPUT_TYPE_TEXT_PASSWORD_VISIBLE:
            input_type = TYPE_CLASS_TEXT | TYPE_TEXT_VARIATION_VISIBLE_PASSWORD;
            break;
        case SDL_TEXTINPUT_TYPE_NUMBER:
            input_type = TYPE_CLASS_NUMBER | TYPE_NUMBER_FLAG_DECIMAL | TYPE_NUMBER_FLAG_SIGNED;
            break;
        case SDL_TEXTINPUT_TYPE_NUMBER_PASSWORD_HIDDEN:
            input_type = TYPE_CLASS_NUMBER | TYPE_NUMBER_VARIATION_PASSWORD;
            break;
        case SDL_TEXTINPUT_TYPE_NUMBER_PASSWORD_VISIBLE:
            input_type = TYPE_CLASS_NUMBER | TYPE_NUMBER_VARIATION_PASSWORD | TYPE_TEXT_VARIATION_VISIBLE_PASSWORD;
            break;
        default:
            input_type = TYPE_CLASS_TEXT;
            break;
        }
        switch (capitalization) {
        case SDL_CAPITALIZE_SENTENCES:
            input_type |= TYPE_TEXT_FLAG_CAP_SENTENCES;
            break;
        case SDL_CAPITALIZE_WORDS:
            input_type |= TYPE_TEXT_FLAG_CAP_WORDS;
            break;
        case SDL_CAPITALIZE_LETTERS:
            input_type |= TYPE_TEXT_FLAG_CAP_CHARACTERS;
            break;
        default:
            break;
        }
        if (multiline) {
            input_type |= TYPE_TEXT_FLAG_MULTI_LINE;
        }
    }
    const SDL_Rect *r = &window->text_input_rect;
    return SDLOP_Android_ShowTextInput(input_type, r->x, r->y, r->w, r->h);
}

static bool android_StopTextInput(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device; (void)window;
    atomic_store_explicit(&sdlop_android.screen_keyboard_shown, false, memory_order_release);
    SDLOP_Android_HideTextInput();
    return true;
}

static bool android_ClearComposition(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device; (void)window;
    /* SDL3's Android InputConnection commits composing text directly (no
     * separate composition buffer), so there is nothing to clear here. */
    return true;
}

static bool android_UpdateTextInputArea(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device; (void)window;
    /* The rect is stored in window->text_input_rect and passed at StartTextInput.
     * The SurfaceView-hosted InputConnection does not use a separate pan&scan
     * editor view, so live repositioning is a no-op (SDL3 moves its DummyEdit). */
    return true;
}

static bool android_HasScreenKeyboardSupport(SDLop_VideoDevice *device)
{
    (void)device;
    return true;
}

static bool android_ScreenKeyboardShown(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device; (void)window;
    return atomic_load_explicit(&sdlop_android.screen_keyboard_shown, memory_order_acquire);
}

/* Relative mouse mode: request pointer capture on the SurfaceView (API 26+).
 * Captured/relative axes then arrive via nativeMouseRelative. */
static bool android_SetWindowRelativeMouseMode(SDLop_VideoDevice *device, SDL_Window *window, bool enabled)
{
    (void)device; (void)window;
    const bool ok = SDLOP_Android_SetRelativeMouseEnabled(enabled);
    atomic_store_explicit(&sdlop_android.relative_mouse, enabled && ok, memory_order_release);
    return ok;
}

SDLop_VideoDevice SDLop_android_device = {
    "android",
    android_Init,
    android_Quit,
    SDLOP_Android_CreateWindow,
    SDLOP_Android_DestroyWindow,
    android_ShowWindow,
    android_HideWindow,
    android_SetWindowTitle,
    android_SetWindowSize,
    android_SetWindowPosition,
    android_WindowNoop, /* MinimizeWindow */
    android_WindowNoop, /* MaximizeWindow */
    android_WindowNoop, /* RestoreWindow */
    android_SetWindowFullscreen,
    android_WindowNoop, /* RaiseWindow */
    NULL,               /* SetWindowClearColor (software path unused) */
    android_SetWindowRelativeMouseMode,
    android_PumpEvents,
    android_GetEventFD,
    NULL, /* CreateWindowFramebuffer: Vulkan-only surface for now */
    NULL, /* UpdateWindowFramebuffer */
    NULL, /* DestroyWindowFramebuffer */
    NULL, NULL, NULL, NULL, NULL, NULL, NULL, /* GL_* : ANGLE/EGL can be added the same way as Vulkan later */
    NULL, /* GL_GetAttribute */
    SDLOP_Android_Vulkan_CreateSurface,
    SDLOP_Android_Vulkan_GetInstanceExtensions,
    .Vulkan_GetPresentationSupport = NULL, /* NULL = always supported, correct for Android */
    .supports_popups = false,
    .window_system_input = true,
    .GetWindowSizeInPixels = android_GetWindowSizeInPixels,
    .StartTextInput = android_StartTextInput,
    .StopTextInput = android_StopTextInput,
    .ClearComposition = android_ClearComposition,
    .UpdateTextInputArea = android_UpdateTextInputArea,
    .HasScreenKeyboardSupport = android_HasScreenKeyboardSupport,
    .ScreenKeyboardShown = android_ScreenKeyboardShown,
};
