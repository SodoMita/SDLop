/*
  SDLop - Android JNI bridge.

  Trimmed port of SDL3's src/core/android/SDL_android.c (zlib licensed):
  same shape (Java UI thread pushes lifecycle/surface/touch callbacks,
  a dedicated Java-created thread runs the native entry point and calls
  back into JNI only from already-attached threads) with the parts upstream
  SDL needs for joysticks/haptics/sensors/HID/clipboard/dialogs/IME-compose
  left out; DriftKeys is a touch-only overlay and does not need them.

  Exported names follow Java package io.driftkeys.sdlop, class SDLOPActivity.

  Portions Copyright (C) 1997-2026 Sam Lantinga <slouken@libsdl.org> (SDL3).
  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/
#include "../../video/android/sdlop_android_internal.h"
#include <android/log.h>
#include <android/native_window_jni.h>
#include <errno.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <time.h>
#include <unistd.h>

#define LOG_TAG "DriftKeysSDLop"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

#define JNI_FN(name) Java_io_driftkeys_sdlop_SDLOPActivity_##name
/* InputConnection natives live on the SDLOPInputConnection class (static). */
#define JNI_IC_FN(name) Java_io_driftkeys_sdlop_SDLOPInputConnection_##name

/* The actual application entry point (e.g. examples/android_vulkan_window
 * or, later, the DriftKeys-SDLop keyboard app). Linked into the same .so. */
extern int main(int argc, char *argv[]);

void SDLOP_Android_PushEvent(const SDLOP_AndroidEvent *ev)
{
    /* Before InitRuntime publishes the ring (runtime_ready), or after
     * SDL_Quit (shutting_down), there is no consumer: drop the event rather
     * than touch an uninitialized ring or a stale eventfd. The acquire load
     * pairs with the release store at the end of InitRuntime, so a push that
     * sees runtime_ready also sees the fully-written ring fields. */
    if (!atomic_load_explicit(&sdlop_android.runtime_ready, memory_order_acquire) ||
        atomic_load_explicit(&sdlop_android.shutting_down, memory_order_acquire)) {
        return;
    }
    if (!SDLOP_RingPush(&sdlop_android.event_ring, ev)) {
        LOGE("event ring full, dropping event type=%d", (int)ev->type);
    }
    int fd = sdlop_android.event_fd;
    if (fd >= 0) {
        uint64_t one = 1;
        ssize_t r = write(fd, &one, sizeof(one));
        (void)r; /* EAGAIN: counter already non-zero, poll will wake anyway */
    }
}

ANativeWindow *SDLOP_Android_AcquireNativeWindow(void)
{
    ANativeWindow *result = NULL;
    pthread_mutex_lock(&sdlop_android.window_mutex);
    if (sdlop_android.native_window) {
        result = sdlop_android.native_window;
        ANativeWindow_acquire(result);
    }
    pthread_mutex_unlock(&sdlop_android.window_mutex);
    return result;
}

/* ---- native->Java upcalls (video device hooks run on the native main thread,
 * which Java created via NativeMainRunner, so it is already JVM-attached and
 * GetEnv succeeds; AttachCurrentThread is a fallback for any other caller).
 * Method IDs are looked up per call - these are infrequent (keyboard show/hide,
 * relative-mode toggle) and the Activity class is stable across recreation.
 * The Java methods post the actual UI work to the main-looper Handler. ---- */
static JNIEnv *android_GetEnv(void)
{
    JavaVM *jvm = sdlop_android.jvm;
    JNIEnv *env = NULL;
    if (!jvm) {
        return NULL;
    }
    jint rc = (*jvm)->GetEnv(jvm, (void **)&env, JNI_VERSION_1_6);
    if (rc == JNI_EDETACHED) {
        if ((*jvm)->AttachCurrentThread(jvm, &env, NULL) != JNI_OK) {
            return NULL;
        }
    } else if (rc != JNI_OK) {
        return NULL;
    }
    return env;
}

bool SDLOP_Android_ShowTextInput(int input_type, int x, int y, int w, int h)
{
    JNIEnv *env = android_GetEnv();
    jobject act = sdlop_android.activity;
    if (!env || !act) {
        return false;
    }
    jclass cls = (*env)->GetObjectClass(env, act);
    jmethodID mid = (*env)->GetMethodID(env, cls, "showTextInput", "(IIIII)Z");
    jboolean ok = JNI_FALSE;
    if (mid) {
        ok = (*env)->CallBooleanMethod(env, act, mid, input_type, x, y, w, h);
    }
    (*env)->DeleteLocalRef(env, cls);
    return ok == JNI_TRUE;
}

void SDLOP_Android_HideTextInput(void)
{
    JNIEnv *env = android_GetEnv();
    jobject act = sdlop_android.activity;
    if (!env || !act) {
        return;
    }
    jclass cls = (*env)->GetObjectClass(env, act);
    jmethodID mid = (*env)->GetMethodID(env, cls, "hideTextInput", "()V");
    if (mid) {
        (*env)->CallVoidMethod(env, act, mid);
    }
    (*env)->DeleteLocalRef(env, cls);
}

bool SDLOP_Android_SetRelativeMouseEnabled(bool enabled)
{
    JNIEnv *env = android_GetEnv();
    jobject act = sdlop_android.activity;
    if (!env || !act) {
        return false;
    }
    jclass cls = (*env)->GetObjectClass(env, act);
    jmethodID mid = (*env)->GetMethodID(env, cls, "setRelativeMouseEnabled", "(Z)Z");
    jboolean ok = JNI_FALSE;
    if (mid) {
        ok = (*env)->CallBooleanMethod(env, act, mid, (jboolean)enabled);
    }
    (*env)->DeleteLocalRef(env, cls);
    return ok == JNI_TRUE;
}

static void *main_thread_entry(void *arg)
{
    (void)arg;
    LOGI("native main thread starting");
    int rc = main(0, NULL);
    LOGI("native main() returned %d", rc);
    /* main() only returns on a final Activity finish (SDL_EVENT_QUIT) or a
     * fatal init error - not on recreation, where the loop keeps running.
     * Clear the "started" latch so a later fresh launch can start a new loop
     * instead of being a permanent no-op. The latch means "currently running",
     * and main() has already called SDL_Quit() by this point, so a restart
     * re-initializes cleanly. */
    atomic_store_explicit(&sdlop_android.main_started, false, memory_order_release);
    return NULL;
}

JNIEXPORT void JNICALL JNI_FN(nativeInit)(JNIEnv *env, jobject thiz, jboolean hasAccelerometer)
{
    (*env)->GetJavaVM(env, &sdlop_android.jvm);
    /* On Activity recreation a previous global ref may still be held (if
     * nativeDestroy has not run yet); release it before taking the new one. */
    if (sdlop_android.activity) {
        (*env)->DeleteGlobalRef(env, sdlop_android.activity);
    }
    sdlop_android.activity = (*env)->NewGlobalRef(env, thiz);
    /* Set synchronously here, before Java starts the native thread (see
     * SDLOPActivity.onCreate): that Thread.start() is a happens-before edge,
     * so main()/SDL_Init(SDL_INIT_SENSOR) always see the final value with
     * no race, even though nothing locks has_accel. */
    sdlop_android.has_accel = hasAccelerometer ? true : false;
    /* Initialize the shared runtime here, on the UI thread, before
     * Thread.start() launches the native main thread. Every later UI-thread
     * callback (surface/touch/sensor/lifecycle) runs after this returns, and
     * the native thread is started after it, so the ring/eventfd/mutex are
     * fully published to both - closing the pre-SDL_Init race where an early
     * surfaceChanged could be lost and the window left at the wrong size. */
    SDLOP_Android_InitRuntime();
    LOGI("nativeInit (accelerometer %s)", sdlop_android.has_accel ? "present" : "not present");
}

/* Static native method (the Java side runs it from a static Runnable that does
 * not capture the Activity), so the second argument is a jclass, not a jobject.
 * The native main() persists across Activity recreation, so a second call from
 * a recreated Activity is a no-op (the latch is already set). After a FINAL
 * finish (isFinishing -> SDL_EVENT_QUIT) main() returns and main_thread_entry
 * clears the latch, so a later fresh launch can start the loop again. */
JNIEXPORT void JNICALL JNI_FN(nativeRunMain)(JNIEnv *env, jclass clazz)
{
    (void)env;
    (void)clazz;
    bool already = atomic_exchange(&sdlop_android.main_started, true);
    if (already) {
        return;
    }
    main_thread_entry(NULL);
}

JNIEXPORT void JNICALL JNI_FN(nativeSurfaceCreated)(JNIEnv *env, jobject thiz, jobject surface)
{
    (void)thiz;
    pthread_mutex_lock(&sdlop_android.window_mutex);
    if (sdlop_android.native_window) {
        ANativeWindow_release(sdlop_android.native_window);
    }
    sdlop_android.native_window = ANativeWindow_fromSurface(env, surface);
    pthread_mutex_unlock(&sdlop_android.window_mutex);
    LOGI("nativeSurfaceCreated: %p", (void *)sdlop_android.native_window);

    SDLOP_AndroidEvent ev = { 0 };
    ev.type = SDLOP_ANDROID_EVENT_SURFACE_CREATED;
    SDLOP_Android_PushEvent(&ev);
}

JNIEXPORT void JNICALL JNI_FN(nativeSurfaceChanged)(JNIEnv *env, jobject thiz, jint w, jint h)
{
    (void)env; (void)thiz;
    LOGI("nativeSurfaceChanged: %dx%d", w, h);
    SDLOP_AndroidEvent ev = { 0 };
    ev.type = SDLOP_ANDROID_EVENT_SURFACE_CHANGED;
    ev.data1 = w;
    ev.data2 = h;
    SDLOP_Android_PushEvent(&ev);
}

/* SDL3-style orientation bridge: the Activity computes the natural orientation
 * and the current display rotation (see getNaturalOrientation/getCurrentRotation
 * in SDLOPActivity.java) and reports both here at onCreate and on surfaceChanged.
 * Latch them for android_Init's initial display add, and push an event so the
 * pump updates the live display on rotation. Only the main thread touches the
 * SDLop_Display; the atomics make the init-time read safe. */
JNIEXPORT void JNICALL JNI_FN(nativeSetDisplayOrientation)(JNIEnv *env, jobject thiz, jint natural, jint rotation)
{
    (void)env; (void)thiz;
    atomic_store_explicit(&sdlop_android.natural_orientation, (int)natural, memory_order_release);
    atomic_store_explicit(&sdlop_android.current_rotation, (int)rotation, memory_order_release);
    SDLOP_AndroidEvent ev = { 0 };
    ev.type = SDLOP_ANDROID_EVENT_ORIENTATION;
    ev.data1 = natural;
    ev.data2 = rotation;
    SDLOP_Android_PushEvent(&ev);
}

JNIEXPORT void JNICALL JNI_FN(nativeSurfaceDestroyed)(JNIEnv *env, jobject thiz)
{
    (void)env; (void)thiz;
    LOGI("nativeSurfaceDestroyed");
    pthread_mutex_lock(&sdlop_android.window_mutex);
    if (sdlop_android.native_window) {
        ANativeWindow_release(sdlop_android.native_window);
        sdlop_android.native_window = NULL;
    }
    uint64_t seq = ++sdlop_android.surface_destroy_seq;
    pthread_mutex_unlock(&sdlop_android.window_mutex);

    SDLOP_AndroidEvent ev = { 0 };
    ev.type = SDLOP_ANDROID_EVENT_SURFACE_DESTROYED;
    SDLOP_Android_PushEvent(&ev);

    /* Block the UI thread until the renderer has quiesced, so Android does not
     * reuse or free the underlying Surface while a present is still in flight.
     * The ack is gated on renderer shutdown, NOT mere event delivery: the pump
     * acks SURFACE_DESTROYED only if the app has already reported quiescence via
     * SDLop_AndroidSetRenderingActive(false), and that call also acks directly.
     * The wait is bounded to avoid an ANR if the app never quiesces.
     *
     * Contract: the Android lifecycle delivers onPause (-> SDL_EVENT_WINDOW_HIDDEN)
     * before surfaceDestroyed; apps MUST stop submitting render work on HIDDEN,
     * idle the device, tear down the swapchain, then call
     * SDLop_AndroidSetRenderingActive(false). The demo does exactly that, so the
     * callback normally returns without waiting. */
    pthread_mutex_lock(&sdlop_android.window_mutex);
    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_sec += 1;
    while (sdlop_android.surface_ack_seq < seq &&
           !atomic_load_explicit(&sdlop_android.shutting_down, memory_order_acquire)) {
        if (pthread_cond_timedwait(&sdlop_android.surface_cond, &sdlop_android.window_mutex, &deadline) == ETIMEDOUT) {
            LOGE("nativeSurfaceDestroyed: native thread did not acknowledge within 1s");
            break;
        }
    }
    pthread_mutex_unlock(&sdlop_android.window_mutex);
}

JNIEXPORT void JNICALL JNI_FN(nativeTouch)(JNIEnv *env, jobject thiz, jint action, jint pointerId,
                                           jfloat x, jfloat y, jfloat pressure)
{
    (void)env; (void)thiz;
    SDLOP_AndroidEvent ev = { 0 };
    ev.type = SDLOP_ANDROID_EVENT_TOUCH;
    ev.action = action;
    ev.pointer_id = pointerId;
    ev.x = x;
    ev.y = y;
    ev.pressure = pressure;
    SDLOP_Android_PushEvent(&ev);
}

JNIEXPORT void JNICALL JNI_FN(nativeAccel)(JNIEnv *env, jobject thiz, jfloat x, jfloat y, jfloat z)
{
    (void)env; (void)thiz;
    /* Raw android.hardware.SensorEvent.values for TYPE_ACCELEROMETER (m/s^2,
     * same axis convention SDL's own Android backend uses for SDL_SENSOR_ACCEL,
     * so app code written against SDL_GetSensorData is portable unchanged).
     * Routed through the event ring like touch, so only the native main
     * thread ever touches sdlop_android.accel[] - see android_PumpEvents()
     * in sdlop_android.c. */
    SDLOP_AndroidEvent ev = { 0 };
    ev.type = SDLOP_ANDROID_EVENT_ACCEL;
    ev.x = x;
    ev.y = y;
    ev.pressure = z;
    SDLOP_Android_PushEvent(&ev);
}

JNIEXPORT void JNICALL JNI_FN(nativeWindowFocusChanged)(JNIEnv *env, jobject thiz, jboolean hasFocus)
{
    (void)env; (void)thiz;
    SDLOP_AndroidEvent ev = { 0 };
    ev.type = SDLOP_ANDROID_EVENT_WINDOW_FOCUS;
    ev.data1 = hasFocus ? 1 : 0;
    SDLOP_Android_PushEvent(&ev);
}

JNIEXPORT void JNICALL JNI_FN(nativePause)(JNIEnv *env, jobject thiz)
{
    (void)env; (void)thiz;
    SDLOP_AndroidEvent ev = { 0 };
    ev.type = SDLOP_ANDROID_EVENT_PAUSE;
    SDLOP_Android_PushEvent(&ev);
}

JNIEXPORT void JNICALL JNI_FN(nativeResume)(JNIEnv *env, jobject thiz)
{
    (void)env; (void)thiz;
    SDLOP_AndroidEvent ev = { 0 };
    ev.type = SDLOP_ANDROID_EVENT_RESUME;
    SDLOP_Android_PushEvent(&ev);
}

/* SDL3's SDLActivity.onTrimMemory -> nativeLowMemory: the OS is asking the
 * process to free memory. Forwarded to the main thread, which fires
 * SDL_EVENT_LOW_MEMORY (SDL_main's event watch dispatches it to callback-style
 * apps immediately, even while backgrounded and not polling). */
JNIEXPORT void JNICALL JNI_FN(nativeLowMemory)(JNIEnv *env, jobject thiz)
{
    (void)env; (void)thiz;
    SDLOP_AndroidEvent ev = { 0 };
    ev.type = SDLOP_ANDROID_EVENT_LOWMEMORY;
    SDLOP_Android_PushEvent(&ev);
}

/* SDL3's SDLSurface routes TOOL_TYPE_MOUSE motion/buttons (onTouch +
 * onGenericMotionEvent) to onNativeMouse. Absolute surface-pixel coordinates;
 * the pump diffs the button state into press/release like SDL_androidmouse.c. */
JNIEXPORT void JNICALL JNI_FN(nativeMouse)(JNIEnv *env, jobject thiz, jint buttons, jint action,
                                           jfloat x, jfloat y)
{
    (void)env; (void)thiz;
    SDLOP_AndroidEvent ev = { 0 };
    ev.type = SDLOP_ANDROID_EVENT_MOUSE;
    ev.action = action;
    ev.data1 = buttons;
    ev.x = x;
    ev.y = y;
    SDLOP_Android_PushEvent(&ev);
}

JNIEXPORT void JNICALL JNI_FN(nativeMouseWheel)(JNIEnv *env, jobject thiz, jfloat x, jfloat y)
{
    (void)env; (void)thiz;
    SDLOP_AndroidEvent ev = { 0 };
    ev.type = SDLOP_ANDROID_EVENT_MOUSE_WHEEL;
    ev.x = x;
    ev.y = y;
    SDLOP_Android_PushEvent(&ev);
}

/* SDL3's onNativePen: stylus/eraser touch + hover. data1 carries the SDL pen
 * input flags computed in Java (barrel buttons >> 4, tip/eraser bit), data2 the
 * SDL_PenDeviceType. The pump registers the pen and emits SDL_EVENT_PEN_*. */
JNIEXPORT void JNICALL JNI_FN(nativePen)(JNIEnv *env, jobject thiz, jint penId, jint deviceType,
                                         jint buttons, jint action, jfloat x, jfloat y, jfloat pressure)
{
    (void)env; (void)thiz;
    SDLOP_AndroidEvent ev = { 0 };
    ev.type = SDLOP_ANDROID_EVENT_PEN;
    ev.action = action;
    ev.pointer_id = penId;
    ev.data1 = buttons;
    ev.data2 = deviceType;
    ev.x = x;
    ev.y = y;
    ev.pressure = pressure;
    SDLOP_Android_PushEvent(&ev);
}

/* Physical keyboard: SDL3's onNativeKeyDown/Up. The pump maps the Android
 * keycode to an SDL scancode (ported SDL3 table) and feeds SDLOP_SendKeyboardKey,
 * which also emits text via the active keymap when text input is on. */
JNIEXPORT void JNICALL JNI_FN(nativeKey)(JNIEnv *env, jobject thiz, jboolean down, jint keycode, jint repeat)
{
    (void)env; (void)thiz;
    SDLOP_AndroidEvent ev = { 0 };
    ev.type = SDLOP_ANDROID_EVENT_KEY;
    ev.down = down;
    ev.data1 = keycode;
    ev.data2 = repeat;
    SDLOP_Android_PushEvent(&ev);
}

/* SDL3's nativeSetScreenResolution: surface size + density(dpi/160) + refresh.
 * The pump updates the display desktop mode / bounds / content scale so display
 * queries stay truthful across rotation and density changes. */
JNIEXPORT void JNICALL JNI_FN(nativeSetDisplayMetrics)(JNIEnv *env, jobject thiz, jint w, jint h,
                                                       jfloat density, jfloat refreshRate)
{
    (void)env; (void)thiz;
    SDLOP_AndroidEvent ev = { 0 };
    ev.type = SDLOP_ANDROID_EVENT_DISPLAY_METRICS;
    ev.data1 = w;
    ev.data2 = h;
    ev.x = density;
    ev.y = refreshRate;
    SDLOP_Android_PushEvent(&ev);
}

/* Relative mouse motion (captured pointer / AXIS_RELATIVE_X/Y). The pump feeds
 * it to SDLOP_SendMouseMotion as relative-only deltas (SDLOP_NO_POS). */
JNIEXPORT void JNICALL JNI_FN(nativeMouseRelative)(JNIEnv *env, jobject thiz, jfloat xrel, jfloat yrel)
{
    (void)env; (void)thiz;
    SDLOP_AndroidEvent ev = { 0 };
    ev.type = SDLOP_ANDROID_EVENT_MOUSE_RELATIVE;
    ev.x = xrel;
    ev.y = yrel;
    SDLOP_Android_PushEvent(&ev);
}

/* SDL3's SDLSurface.updateHDRHeadroom -> window HDR properties (Android 15+).
 * Sets the stock SDL_PROP_WINDOW_HDR_* properties and fires the state-changed
 * event only when the enabled flag or headroom actually changes. */
JNIEXPORT void JNICALL JNI_FN(nativeSetHDRHeadroom)(JNIEnv *env, jobject thiz, jfloat headroom)
{
    (void)env; (void)thiz;
    SDL_Window *window = sdlop_android.window;
    if (!window) {
        return;
    }
    SDL_PropertiesID props = SDL_GetWindowProperties(window);
    if (!props) {
        return;
    }
    const bool enabled = headroom > 1.0f;
    const float prev_headroom = SDL_GetFloatProperty(props, SDL_PROP_WINDOW_HDR_HEADROOM_FLOAT, 1.0f);
    const bool prev_enabled = SDL_GetBooleanProperty(props, SDL_PROP_WINDOW_HDR_ENABLED_BOOLEAN, false);
    SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_HDR_ENABLED_BOOLEAN, enabled);
    SDL_SetFloatProperty(props, SDL_PROP_WINDOW_SDR_WHITE_LEVEL_FLOAT, 1.0f);
    SDL_SetFloatProperty(props, SDL_PROP_WINDOW_HDR_HEADROOM_FLOAT, enabled ? headroom : 1.0f);
    if (enabled != prev_enabled || headroom != prev_headroom) {
        SDLOP_SendWindowEvent(window, SDL_EVENT_WINDOW_HDR_STATE_CHANGED, 0, 0);
    }
}

/* Soft keyboard actually became visible (Java calls this after showSoftInput). */
JNIEXPORT void JNICALL JNI_FN(onNativeScreenKeyboardShown)(JNIEnv *env, jclass cls)
{
    (void)env; (void)cls;
    atomic_store_explicit(&sdlop_android.screen_keyboard_shown, true, memory_order_release);
}

/* SDL3's onNativeSoftReturnKey: optionally let the soft Return key hide the IME
 * (SDL_HINT_RETURN_KEY_HIDES_IME) instead of inserting a newline. */
JNIEXPORT jboolean JNICALL JNI_FN(onNativeSoftReturnKey)(JNIEnv *env, jclass cls)
{
    (void)env; (void)cls;
    if (SDL_GetHintBoolean(SDL_HINT_RETURN_KEY_HIDES_IME, false)) {
        SDL_StopTextInput(sdlop_android.window);
        return JNI_TRUE;
    }
    return JNI_FALSE;
}

/* SDL3's onNativeKeyboardFocusLost: the DummyEdit/SurfaceView lost IME focus
 * (e.g. Back hid the keyboard) -> stop text input, which also hides it. */
JNIEXPORT void JNICALL JNI_FN(onNativeKeyboardFocusLost)(JNIEnv *env, jclass cls)
{
    (void)env; (void)cls;
    SDL_StopTextInput(sdlop_android.window);
}

/* SDL3's SDLInputConnection.nativeGenerateScancodeForUnichar: synthesize a key
 * press/release for a soft-keyboard character so apps that listen for key events
 * (not just text) still see input. Backspace is the critical case (the
 * deleteSurroundingText workaround); letters/digits/space/common keys covered.
 * The actual character case/punctuation is delivered via nativeCommitText. */
static void android_SendUnicodeKey(jchar c)
{
    SDL_Scancode sc = SDL_SCANCODE_UNKNOWN;
    if (c == '\b') {
        sc = SDL_SCANCODE_BACKSPACE;
    } else if (c == '\n' || c == '\r') {
        sc = SDL_SCANCODE_RETURN;
    } else if (c == '\t') {
        sc = SDL_SCANCODE_TAB;
    } else if (c == ' ') {
        sc = SDL_SCANCODE_SPACE;
    } else if (c >= 'a' && c <= 'z') {
        sc = (SDL_Scancode)(SDL_SCANCODE_A + (c - 'a'));
    } else if (c >= 'A' && c <= 'Z') {
        sc = (SDL_Scancode)(SDL_SCANCODE_A + (c - 'A'));
    } else if (c >= '1' && c <= '9') {
        sc = (SDL_Scancode)(SDL_SCANCODE_1 + (c - '1'));
    } else if (c == '0') {
        sc = SDL_SCANCODE_0;
    }
    if (sc == SDL_SCANCODE_UNKNOWN) {
        return;
    }
    SDLOP_SendKeyboardKey(true, false, sc, 0, 0);
    SDLOP_SendKeyboardKey(false, false, sc, 0, 0);
}

JNIEXPORT void JNICALL JNI_IC_FN(nativeGenerateScancodeForUnichar)(JNIEnv *env, jclass cls, jchar c)
{
    (void)env; (void)cls;
    android_SendUnicodeKey(c);
}

/* SDL3's SDLInputConnection.nativeCommitText: committed IME text -> SDL text
 * input (gated by SDL_StartTextInput in the shared layer). */
JNIEXPORT void JNICALL JNI_IC_FN(nativeCommitText)(JNIEnv *env, jclass cls, jstring text, jint newCursorPosition)
{
    (void)cls; (void)newCursorPosition;
    if (!text) {
        return;
    }
    const char *utf = (*env)->GetStringUTFChars(env, text, NULL);
    if (utf) {
        SDLOP_SendKeyboardText(utf, 0);
        (*env)->ReleaseStringUTFChars(env, text, utf);
    }
}

JNIEXPORT void JNICALL JNI_FN(nativeDestroy)(JNIEnv *env, jobject thiz, jboolean finishing)
{
    SDLOP_AndroidEvent ev = { 0 };
    ev.type = SDLOP_ANDROID_EVENT_DESTROY;
    /* Activity.isFinishing(): true when the Activity is going away for good
     * (back press / finish()), false for a config-change recreation. The pump
     * quits the native loop only on a final finish. */
    ev.data1 = finishing ? 1 : 0;
    SDLOP_Android_PushEvent(&ev);
    /* Release the global ref only if it still points to THIS Activity. On a
     * config-change recreation nativeInit(new) may already have swapped in the
     * new Activity's ref (see its comment); deleting that here would drop the
     * live Activity's ref. IsSameObject makes the release order-independent. */
    if (sdlop_android.activity && (*env)->IsSameObject(env, sdlop_android.activity, thiz)) {
        (*env)->DeleteGlobalRef(env, sdlop_android.activity);
        sdlop_android.activity = NULL;
    }
}
