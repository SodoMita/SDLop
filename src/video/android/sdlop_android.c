/*
  SDLop - Android video driver.

  Structure and event handling ported from SDL3's SDL_androidvideo.c /
  SDL_androidtouch.c / SDL_androidevents.c (zlib licensed), adapted to
  SDLop_VideoDevice's leaner vtable and its lock-free event ring (the same
  mechanism SDLop's evdev worker already uses) instead of upstream's
  Android_ActivityMutex + condition variable.

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/
#include "sdlop_android_internal.h"
#include <poll.h>
#include <sys/eventfd.h>
#include <time.h>
#include <unistd.h>

SDLOP_AndroidState sdlop_android;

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

static void android_PumpEvents(SDLop_VideoDevice *device, int timeout_ms)
{
    (void)device;
    SDLOP_AndroidEvent batch[32];
    uint64_t drained_total = 0;

    if (timeout_ms > 0 && SDLOP_RingEmpty(&sdlop_android.event_ring)) {
        struct pollfd pfd = { sdlop_android.event_fd, POLLIN, 0 };
        poll(&pfd, 1, timeout_ms);
    }

    for (;;) {
        uint32_t n = SDLOP_RingPopBatch(&sdlop_android.event_ring, batch, SDL_arraysize(batch));
        if (n == 0) {
            break;
        }
        drained_total += n;
        for (uint32_t i = 0; i < n; i++) {
            const SDLOP_AndroidEvent *ev = &batch[i];
            switch (ev->type) {
            case SDLOP_ANDROID_EVENT_SURFACE_CREATED:
                sdlop_android.surface_ready = true;
                SDLOP_Android_RefreshWindowSurface(sdlop_android.window);
                break;
            case SDLOP_ANDROID_EVENT_SURFACE_CHANGED:
                sdlop_android.surface_ready = true;
                SDLOP_Android_RefreshWindowSurface(sdlop_android.window);
                android_HandleResize(ev->data1, ev->data2);
                break;
            case SDLOP_ANDROID_EVENT_SURFACE_DESTROYED:
                sdlop_android.surface_ready = false;
                SDLOP_Android_RefreshWindowSurface(sdlop_android.window);
                break;
            case SDLOP_ANDROID_EVENT_WINDOW_FOCUS:
                if (sdlop_android.window) {
                    SDLOP_SendWindowEvent(sdlop_android.window,
                                          ev->data1 ? SDL_EVENT_WINDOW_FOCUS_GAINED : SDL_EVENT_WINDOW_FOCUS_LOST, 0, 0);
                }
                break;
            case SDLOP_ANDROID_EVENT_PAUSE:
                sdlop_android.app_resumed = false;
                if (sdlop_android.window) {
                    SDLOP_SendWindowEvent(sdlop_android.window, SDL_EVENT_WINDOW_HIDDEN, 0, 0);
                }
                break;
            case SDLOP_ANDROID_EVENT_RESUME:
                sdlop_android.app_resumed = true;
                if (sdlop_android.window) {
                    SDLOP_SendWindowEvent(sdlop_android.window, SDL_EVENT_WINDOW_SHOWN, 0, 0);
                }
                break;
            case SDLOP_ANDROID_EVENT_DESTROY:
                if (sdlop_android.window) {
                    SDLOP_SendWindowEvent(sdlop_android.window, SDL_EVENT_WINDOW_CLOSE_REQUESTED, 0, 0);
                }
                break;
            case SDLOP_ANDROID_EVENT_TOUCH:
                android_HandleTouch(ev);
                break;
            case SDLOP_ANDROID_EVENT_KEY:
                /* Physical-keyboard / back-button input: not needed by a
                 * touch-driven overlay keyboard; intentionally unhandled. */
                break;
            case SDLOP_ANDROID_EVENT_INSETS:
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

    if (drained_total > 0) {
        /* drain the eventfd counter down to zero so the next poll() blocks again */
        uint64_t val;
        while (read(sdlop_android.event_fd, &val, sizeof(val)) > 0) { }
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
    pthread_mutex_init(&sdlop_android.window_mutex, NULL);
    sdlop_android.event_fd = eventfd(0, EFD_NONBLOCK);
    SDLOP_RingInit(&sdlop_android.event_ring, sdlop_android.event_storage,
                   SDL_arraysize(sdlop_android.event_storage), sizeof(SDLOP_AndroidEvent));

    int w = sdlop_android.surface_w > 0 ? sdlop_android.surface_w : 1080;
    int h = sdlop_android.surface_h > 0 ? sdlop_android.surface_h : 2280;
    sdlop_android.display_id = SDLOP_AddDisplay("android", w, h, 60000, SDL_ORIENTATION_PORTRAIT, NULL, true);
    return true;
}

static void android_Quit(SDLop_VideoDevice *device)
{
    (void)device;
    if (sdlop_android.display_id) {
        SDLOP_DelDisplay(sdlop_android.display_id, false);
    }
    if (sdlop_android.event_fd >= 0) {
        close(sdlop_android.event_fd);
        sdlop_android.event_fd = -1;
    }
    pthread_mutex_destroy(&sdlop_android.window_mutex);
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
    NULL,               /* SetWindowRelativeMouseMode */
    android_PumpEvents,
    android_GetEventFD,
    NULL, /* CreateWindowFramebuffer: Vulkan-only surface for now */
    NULL, /* UpdateWindowFramebuffer */
    NULL, /* DestroyWindowFramebuffer */
    NULL, NULL, NULL, NULL, NULL, NULL, NULL, /* GL_* : ANGLE/EGL can be added the same way as Vulkan later */
    SDLOP_Android_Vulkan_CreateSurface,
    SDLOP_Android_Vulkan_GetInstanceExtensions,
    .Vulkan_GetPresentationSupport = NULL, /* NULL = always supported, correct for Android */
    .supports_popups = false,
    .window_system_input = true,
    .GetWindowSizeInPixels = android_GetWindowSizeInPixels,
};
