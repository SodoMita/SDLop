/*
  SDLop - Android video driver, internal state.

  Ported from SDL3's src/video/android + src/core/android (zlib licensed)
  and trimmed to what a single-window Vulkan overlay app needs: window/
  surface lifecycle, touch input and VK_KHR_android_surface. Joystick,
  haptic, sensor, camera, HID, clipboard-dialog and IME-composition glue
  that upstream SDL carries for general-purpose games are intentionally
  left out; they can be ported the same way later if needed.

  Portions Copyright (C) 1997-2026 Sam Lantinga <slouken@libsdl.org> (SDL3).
  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/
#ifndef SDLOP_ANDROID_INTERNAL_H
#define SDLOP_ANDROID_INTERNAL_H

#include "internal/sdlop_internal.h"
#include "internal/sdlop_ring.h"
#include <android/native_window.h>
#include <jni.h>
#include <pthread.h>
#include <stdatomic.h>

#ifdef __cplusplus
extern "C" {
#endif

/* SDL_Sensor::device_index value used for the single Android accelerometer
 * (SDL_ANDROID_SensorDriver, src/sensor/SDL_sensor.c). Picked well away from
 * the small ordinals the evdev driver hands out from scanning /dev/input, so
 * the two drivers' device indices can never collide on a sensor lookup even
 * though they share one field on SDL_Sensor. */
#define SDLOP_ANDROID_ACCEL_DEVICE_INDEX 10000

typedef enum SDLOP_AndroidEventType
{
    SDLOP_ANDROID_EVENT_SURFACE_CREATED,
    SDLOP_ANDROID_EVENT_SURFACE_CHANGED, /* data1=w data2=h */
    SDLOP_ANDROID_EVENT_SURFACE_DESTROYED,
    SDLOP_ANDROID_EVENT_WINDOW_FOCUS,    /* data1=has_focus */
    SDLOP_ANDROID_EVENT_PAUSE,
    SDLOP_ANDROID_EVENT_RESUME,
    SDLOP_ANDROID_EVENT_DESTROY,         /* data1=isFinishing (1=final quit, 0=recreate) */
    SDLOP_ANDROID_EVENT_TOUCH,           /* action,pointer_id,x,y,pressure (pixels) */
    SDLOP_ANDROID_EVENT_KEY,             /* down, data1=android keycode, data2=repeat count */
    SDLOP_ANDROID_EVENT_INSETS,          /* data1=bottom inset (navigation bar), px */
    SDLOP_ANDROID_EVENT_ACCEL,           /* x,y,pressure reused as accel x,y,z (m/s^2);
                                           * see SDL_ANDROID_SensorDriver in SDL_sensor.c */
    SDLOP_ANDROID_EVENT_ORIENTATION,     /* data1=natural SDL_ORIENTATION_*, data2=rotation deg (0/90/180/270) */
    SDLOP_ANDROID_EVENT_LOWMEMORY,       /* no payload; Activity.onTrimMemory -> SDL_EVENT_LOW_MEMORY */
    SDLOP_ANDROID_EVENT_MOUSE,           /* action, data1=button state, x,y (pixels); TOOL_TYPE_MOUSE */
    SDLOP_ANDROID_EVENT_MOUSE_RELATIVE,  /* x=xrel, y=yrel (captured pointer / relative axes) */
    SDLOP_ANDROID_EVENT_MOUSE_WHEEL,     /* x=AXIS_VSCROLL, y=AXIS_HSCROLL */
    SDLOP_ANDROID_EVENT_PEN,             /* action, pointer_id, data1=pen button state, data2=device type, x,y,pressure */
    SDLOP_ANDROID_EVENT_DISPLAY_METRICS  /* data1=w data2=h, x=density(dpi/160), y=refresh rate (Hz) */
} SDLOP_AndroidEventType;

typedef struct SDLOP_AndroidEvent
{
    SDLOP_AndroidEventType type;
    int32_t action;
    int32_t pointer_id;
    float x, y, pressure;
    int32_t data1, data2;
    bool down;
    uint32_t unicode;
} SDLOP_AndroidEvent;

/* Everything the JNI thread (Java UI thread) and the SDLop thread share.
 * native_window is refcounted by ANativeWindow_acquire/_release and is only
 * ever replaced under window_mutex so Vulkan_CreateSurface can grab a
 * consistent pointer from any thread. */
typedef struct SDLOP_AndroidState
{
    JavaVM *jvm;
    jobject activity; /* global ref to the Activity/Service instance */

    pthread_mutex_t window_mutex;
    ANativeWindow *native_window;
    int surface_w, surface_h;

    /* One-time runtime init (ring/eventfd/mutex/cond). Performed in nativeInit
     * on the Java UI thread BEFORE Thread.start() launches the native main
     * thread, so every later JNI callback and the native thread observe a
     * fully-published ring (release/acquire via runtime_ready). init_claimed
     * makes the initializer idempotent (android_Init calls it too as a
     * fallback). shutting_down gates event pushes after SDL_Quit. */
    _Atomic bool init_claimed;
    _Atomic bool runtime_ready;
    _Atomic bool shutting_down;

    /* Surface-destruction handshake, protected by window_mutex: the UI thread
     * blocks in nativeSurfaceDestroyed until the native main thread has
     * observed SURFACE_DESTROYED (surface_ack_seq catches surface_destroy_seq)
     * or a bounded timeout elapses. See sdlop_android_jni.c. */
    pthread_cond_t surface_cond;
    uint64_t surface_destroy_seq;
    uint64_t surface_ack_seq;
    /* Set by the app via SDLop_AndroidSetRenderingActive(): false while the
     * renderer is submitting GPU work, true once it has stopped and idled the
     * device. The SURFACE_DESTROYED ack is gated on this so the Java
     * surfaceDestroyed callback only returns after renderer shutdown, not
     * merely after the event was delivered. Defaults to false (active). */
    _Atomic bool renderer_quiesced;

    SDL_Window *window; /* the single SDL_Window, once created */
    SDL_DisplayID display_id;

    /* On-screen keyboard visibility, set from the UI thread via
     * onNativeScreenKeyboardShown / hideTextInput and read by the
     * ScreenKeyboardShown device hook (main thread). Best-effort query. */
    _Atomic bool screen_keyboard_shown;
    /* Relative mouse mode requested by SDL_SetWindowRelativeMouseMode; the
     * Activity uses it to decide whether to report captured/relative axes. */
    _Atomic bool relative_mouse;

    /* Display orientation, reported by the Activity (SDL3-style). Written on
     * the UI thread in nativeSetDisplayOrientation, read on the main thread in
     * android_Init (initial) and the pump (runtime, via the ORIENTATION event).
     * Atomics keep the init-time read race-free even if a surfaceChanged lands
     * while SDL_Init is running. natural_orientation is a SDL_ORIENTATION_*
     * value (0/UNKNOWN until first reported); current_rotation is degrees. */
    _Atomic int natural_orientation;
    _Atomic int current_rotation;

    /* Accelerometer, for SDL_ANDROID_SensorDriver (src/sensor/SDL_sensor.c).
     * has_accel is set once, synchronously, in nativeInit() - before the
     * native main thread is started via Thread.start() in Java, so there is
     * a happens-before edge and no race reading it from main(). accel[] is
     * the latched last reading (x,y,z m/s^2); it is only ever written from
     * the native main thread, in android_PumpEvents() when it drains an
     * SDLOP_ANDROID_EVENT_ACCEL event, keeping with this file's "main
     * thread only touches shared native state" rule. */
    bool has_accel;
    float accel[3];

    SDLOP_Ring event_ring;
    SDLOP_AndroidEvent event_storage[256];
    int event_fd; /* eventfd, signalled on push, drained on pump; -1 until
                   * InitRuntime, then kept open for the process lifetime */

    /* Latches once per process: the native main() runs a single persistent
     * loop that survives Activity destruction/recreation (it is not restarted
     * per Activity), so this is "started", not "currently running". */
    _Atomic bool main_started;
} SDLOP_AndroidState;

extern SDLOP_AndroidState sdlop_android;

/* sdlop_android.c */
void SDLOP_Android_InitRuntime(void); /* idempotent; called from nativeInit + android_Init */

/* sdlop_android_jni.c */
void SDLOP_Android_PushEvent(const SDLOP_AndroidEvent *ev);
ANativeWindow *SDLOP_Android_AcquireNativeWindow(void); /* caller must ANativeWindow_release() */

/* native->Java upcalls (implemented in sdlop_android_jni.c). The native main
 * thread is a Java-created thread, so it is already JVM-attached; these run on
 * it (video device hooks) and post UI work to the Activity's main-looper Handler.
 * Return false / no-op when the JVM or Activity ref is unavailable. */
bool SDLOP_Android_ShowTextInput(int input_type, int x, int y, int w, int h);
void SDLOP_Android_HideTextInput(void);
bool SDLOP_Android_SetRelativeMouseEnabled(bool enabled);

/* sdlop_android_window.c / sdlop_android.c */
bool SDLOP_Android_CreateWindow(SDLop_VideoDevice *device, SDL_Window *window);
void SDLOP_Android_DestroyWindow(SDLop_VideoDevice *device, SDL_Window *window);
void SDLOP_Android_RefreshWindowSurface(SDL_Window *window);
ANativeWindow *SDLOP_Android_GetWindowNativeWindow(SDL_Window *window);

/* sdlop_android_vulkan.c */
bool SDLOP_Android_Vulkan_CreateSurface(SDLop_VideoDevice *device, SDL_Window *window, void *instance,
                                        const void *allocator, Uint64 *surface);
const char *const *SDLOP_Android_Vulkan_GetInstanceExtensions(SDLop_VideoDevice *device, Uint32 *count);

/* sdlop_android_jni.c - native method registration.

   The JNI bridge is not bound to any Java package: the host app calls the
   exported Java_org_sdlop_SDLOPJNI_registerNatives() (from org.sdlop.SDLOPJNI)
   passing its own Activity, and optionally its InputConnection. Registration
   binds the C table to those classes by method name and signature, so an app
   in any package can host SDLop. The class must declare the native methods
   that SDLOPActivity does; android-project/ has one to copy. */
bool SDLOP_Android_JNIRegisterNatives(JNIEnv *env, jclass activity_class,
                                      jclass input_connection_class);

#ifdef __cplusplus
}
#endif

#endif /* SDLOP_ANDROID_INTERNAL_H */
