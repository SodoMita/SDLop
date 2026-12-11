package org.sdlop;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.Context;
import android.content.DialogInterface;
import android.content.res.Configuration;
import android.hardware.Sensor;
import android.hardware.SensorEvent;
import android.hardware.SensorEventListener;
import android.hardware.SensorManager;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.os.Process;
import android.util.Log;
import android.view.Display;
import android.view.KeyEvent;
import android.view.Surface;
import android.view.SurfaceHolder;
import android.view.SurfaceView;
import android.view.MotionEvent;
import android.view.View;
import android.view.WindowManager;
import android.view.inputmethod.EditorInfo;
import android.view.inputmethod.InputConnection;
import android.view.inputmethod.InputMethodManager;

/**
 * Minimal Activity shell hosting the SDLop-rendered native view, modeled on
 * SDL3's org.libsdl.app.SDLActivity (a Java-created thread runs the native
 * main loop; the UI thread only forwards SurfaceHolder/touch/lifecycle/
 * accelerometer callbacks into JNI) but trimmed to what a touch+tilt-driven
 * Vulkan overlay app needs - no joystick/HID/clipboard-dialog plumbing.
 *
 * Accelerometer wiring (for tilt-to-joystick, see SDL_ANDROID_SensorDriver
 * in src/sensor/SDL_sensor.c): android.hardware sensors are delivered to
 * apps only through SensorManager/SensorEventListener - they are never
 * exposed as /dev/input (evdev) nodes the way touchscreens, physical
 * keyboards and USB/Bluetooth gamepads are. So unlike those, accelerometer
 * data has to be bridged from Java into native code explicitly here.
 */
public class SDLOPActivity extends Activity implements SurfaceHolder.Callback, SensorEventListener {
    private static final String TAG = "SDLopAndroid";
    /* Name passed to System.loadLibrary(). The app owns this: it must match the
     * CMake target that links SDLop with the app's main() (the reference in
     * android-project/CMakeLists.txt builds "sdlop_app"). */
    private static final String NATIVE_LIBRARY = "sdlop_app";
    /* SDL_DisplayOrientation values mirrored from SDL_video.h (like SDL3's
     * SDLActivity) for the natural-orientation computation below. */
    private static final int SDL_ORIENTATION_LANDSCAPE = 1;
    private static final int SDL_ORIENTATION_PORTRAIT = 3;
    /* SDL_PenDeviceType.SDL_PEN_DEVICE_TYPE_DIRECT (pen touches the display). */
    private static final int SDL_PEN_DEVICE_TYPE_DIRECT = 1;
    private static final int SENSOR_RETRY_COUNT = 3;
    private SurfaceView surfaceView;
    private Thread nativeThread;
    private SensorManager sensorManager;
    private Sensor accelerometer;
    /* UI-thread handler for posting IME / pointer-capture work from the native
     * main thread (InputMethodManager and requestPointerCapture need the UI thread). */
    private Handler uiHandler;
    private int textInputType = EditorInfo.TYPE_CLASS_TEXT;
    private boolean relativeMouse;

    /* SDL3-style load guard (SDLActivity.mBrokenLibraries): a missing or
     * ABI-mismatched .so must not turn every later native call into an
     * UnsatisfiedLinkError crash. Record the failure here, show an error
     * dialog in onCreate, and skip all native calls in the lifecycle
     * callbacks below. No ReLinker fallback: SDLop ships one small .so. */
    private static boolean brokenLibraries;
    private static String libraryErrorMsg = "";
    static {
        try {
            System.loadLibrary(NATIVE_LIBRARY);
        } catch (UnsatisfiedLinkError e) {
            brokenLibraries = true;
            libraryErrorMsg = e.toString();
            Log.e(TAG, "loadLibrary failed: " + e);
        }
    }

    /* Named *static* nested class with an explicit back-reference, instead
     * of an inline "new SurfaceView(this) { ... }" anonymous override or a
     * non-static inner class. Purely a toolchain workaround: this project's
     * build-tools 30.0.3 `d8` throws an internal NPE while dexing any class
     * compiled by a modern (JDK 11+) javac that has a synthetic/"mandated"
     * outer-instance constructor parameter - which javac adds a
     * MethodParameters attribute for on *both* anonymous classes and
     * non-static inner classes (old d8 chokes on that attribute). A static
     * nested class with a plain, explicit field has no such synthetic
     * parameter, so no MethodParameters attribute gets emitted. Functionally
     * identical either way. */
    private static class TouchSurfaceView extends SurfaceView {
        private final SDLOPActivity owner;

        TouchSurfaceView(SDLOPActivity owner) {
            super(owner);
            this.owner = owner;
        }

        @Override
        public boolean onTouchEvent(MotionEvent event) {
            return owner.handleTouch(event);
        }

        @Override
        public boolean onKeyDown(int keyCode, KeyEvent event) {
            return owner.handleKey(event);
        }

        @Override
        public boolean onKeyUp(int keyCode, KeyEvent event) {
            return owner.handleKey(event);
        }

        @Override
        public boolean onGenericMotionEvent(MotionEvent event) {
            return owner.handleGenericMotion(event);
        }

        @Override
        public boolean onCheckIsTextEditor() {
            // Required so onCreateInputConnection is consulted for the soft keyboard.
            return true;
        }

        @Override
        public InputConnection onCreateInputConnection(EditorInfo outAttrs) {
            outAttrs.inputType = owner.textInputType;
            outAttrs.imeOptions = EditorInfo.IME_FLAG_NO_EXTRACT_UI | EditorInfo.IME_FLAG_NO_FULLSCREEN;
            return new SDLOPInputConnection(this, true);
        }

        @Override
        public boolean onCapturedPointerEvent(MotionEvent event) {
            // API 26+ relative mouse mode (pointer capture).
            return owner.handleCapturedPointer(event);
        }

        @Override
        public boolean onKeyPreIme(int keyCode, KeyEvent event) {
            // Back hides the soft keyboard before reaching onKeyDown; tell native
            // to stop text input (SDL3's SDLDummyEdit.onKeyPreIme). SDL_StopTextInput
            // is a no-op when text input isn't active, so this is safe regardless.
            if (event.getAction() == KeyEvent.ACTION_UP && keyCode == KeyEvent.KEYCODE_BACK) {
                onNativeKeyboardFocusLost();
            }
            return super.onKeyPreIme(keyCode, event);
        }
    }

    /* Static nested Runnable for the native main thread. It must NOT capture
     * the Activity: the native loop persists across Activity destruction and
     * recreation (it is started once per process), so a Runnable holding the
     * first Activity would leak that destroyed Activity (and its SurfaceView)
     * for the whole process lifetime. A static class with no outer instance
     * also avoids the d8 MethodParameters NPE described above. nativeRunMain
     * is static to match. */
    private static class NativeMainRunner implements Runnable {
        @Override
        public void run() {
            // SDL3 runs its SDLThread at DISPLAY priority for lower input/render
            // latency; match that before entering native main. Best-effort.
            try {
                Process.setThreadPriority(Process.THREAD_PRIORITY_DISPLAY);
            } catch (Exception e) {
                Log.w(TAG, "setThreadPriority failed: " + e);
            }
            nativeRunMain();
        }
    }

    /* Static nested OnClickListener with an explicit Activity field for the
     * load-failure dialog - SDL3 uses an anonymous DialogInterface.OnClickListener
     * here, but that hits the d8 MethodParameters NPE described above, so the
     * same explicit-field workaround as TouchSurfaceView applies. */
    private static class ExitDialogListener implements DialogInterface.OnClickListener {
        private final Activity activity;

        ExitDialogListener(Activity activity) {
            this.activity = activity;
        }

        @Override
        public void onClick(DialogInterface dialog, int which) {
            activity.finish();
        }
    }

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        if (brokenLibraries) {
            // Same UX as SDL3: explain, offer Exit, and never touch native code.
            // No SurfaceView is created and no listener registered, so the
            // surface/touch/sensor callbacks cannot fire either.
            new AlertDialog.Builder(this)
                    .setTitle("SDLop Error")
                    .setMessage("An error occurred while trying to start the application. "
                            + "Please try again and/or reinstall.\n\nError: " + libraryErrorMsg)
                    .setPositiveButton("Exit", new ExitDialogListener(this))
                    .setCancelable(false)
                    .show();
            return;
        }
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        uiHandler = new Handler(Looper.getMainLooper());

        surfaceView = new TouchSurfaceView(this);
        surfaceView.getHolder().addCallback(this);
        surfaceView.setFocusable(true);
        surfaceView.setFocusableInTouchMode(true);
        setContentView(surfaceView);

        sensorManager = (SensorManager) getSystemService(SENSOR_SERVICE);
        accelerometer = sensorManager != null ? sensorManager.getDefaultSensor(Sensor.TYPE_ACCELEROMETER) : null;
        Log.i(TAG, "accelerometer " + (accelerometer != null ? "present" : "not present"));

        // Passed synchronously, before nativeThread.start(), so main() sees
        // a fully-initialized value with no race (Thread.start() is a
        // happens-before edge for everything written before it).
        /* Bind the natives before the first call. SDLop carries no Java
         * package: registration maps method names and signatures onto this
         * class, so a host app may live in any package.
         *
         * The InputConnection instance is what its two natives register
         * against, so one is created here rather than passing null - null
         * skipped the second table, leaving nativeCommitText and
         * nativeGenerateScancodeForUnichar unimplemented, and the IME's first
         * commitText then threw UnsatisfiedLinkError. */
        if (SDLOPInputConnection.current == null) {
            new SDLOPInputConnection(surfaceView, true);
        }
        if (!SDLOPJNI.registerNatives(this, SDLOPInputConnection.current)) {
            throw new RuntimeException("SDLop: native method registration failed " +
                    "(does this class declare every native method SDLOPActivity does?)");
        }
        nativeInit(accelerometer != null);
        // SDL3-style: report natural orientation + current rotation so the native
        // display starts with the correct orientation (and refreshes on rotation).
        nativeSetDisplayOrientation(getNaturalOrientation(), getCurrentRotation());

        // A static runner (no Activity reference) so the long-lived native
        // thread does not leak this Activity if it is destroyed and recreated.
        // On recreation nativeRunMain is a no-op (the loop is already running),
        // so this extra thread simply returns.
        nativeThread = new Thread(new NativeMainRunner(), "SDLOPMain");
        nativeThread.start();
    }

    private boolean handleTouch(MotionEvent event) {
        final int action = event.getActionMasked();
        final int pointerCount = event.getPointerCount();
        final boolean pointerAction =
                action == MotionEvent.ACTION_POINTER_DOWN || action == MotionEvent.ACTION_POINTER_UP;
        // SDL3's SDLSurface.onTouch loop: POINTER_DOWN/UP report only the pointer
        // at actionIndex; every other action (DOWN/UP/MOVE/CANCEL) reports ALL
        // pointers. CANCEL-to-all matters: when the system takes over a gesture
        // (back swipe, notification shade) the whole gesture is canceled, and
        // releasing only one finger would leave the others stuck down in SDL's
        // touch state - stuck keys for an on-screen keyboard.
        int i = pointerAction ? event.getActionIndex() : 0;
        do {
            final int toolType = event.getToolType(i);
            final float x = event.getX(i);
            final float y = event.getY(i);
            float pressure = event.getPressure(i);
            if (pressure > 1.0f) {
                // getPressure() may exceed 1.0 on some devices; SDL3 clamps too.
                pressure = 1.0f;
            }
            if (toolType == MotionEvent.TOOL_TYPE_MOUSE) {
                // SDL3 routes mouse-tool events to the mouse path, not touch.
                nativeMouse(event.getButtonState(), action, x, y);
            } else if (toolType == MotionEvent.TOOL_TYPE_STYLUS || toolType == MotionEvent.TOOL_TYPE_ERASER) {
                nativePen(event.getPointerId(i), SDL_PEN_DEVICE_TYPE_DIRECT,
                        penButtonState(event, toolType), action, x, y, pressure);
            } else {
                // TOOL_TYPE_FINGER / TOOL_TYPE_UNKNOWN
                nativeTouch(action, event.getPointerId(i), x, y, pressure);
            }
            if (pointerAction) {
                break;
            }
        } while (++i < pointerCount);
        return true;
    }

    /* SDL3's SDLSurface pen button mapping: barrel buttons live in
     * getButtonState() bits 5+ (BUTTON_STYLUS_PRIMARY/SECONDARY); >>4 aligns them
     * to SDL_PEN_INPUT_BUTTON_1/2. Bit 0 = stylus tip (SDL_PEN_INPUT_DOWN), bit 30
     * = eraser tip (SDL_PEN_INPUT_ERASER_TIP); middle button -> SDL button 3. */
    private static int penButtonState(MotionEvent event, int toolType) {
        int state = (event.getButtonState() >> 4)
                | (1 << (toolType == MotionEvent.TOOL_TYPE_STYLUS ? 0 : 30));
        if ((event.getButtonState() & MotionEvent.BUTTON_TERTIARY) != 0) {
            state |= 0x08;
        }
        return state;
    }

    /* Mouse hover/wheel/buttons and stylus hover arrive here (no touch contact).
     * SDL3 handles these in its SDLGenericMotionListener; absolute mode only -
     * relative mouse (API 26 pointer capture) is intentionally not ported. */
    private boolean handleGenericMotion(MotionEvent event) {
        final int action = event.getActionMasked();
        if (action == MotionEvent.ACTION_SCROLL) {
            nativeMouseWheel(event.getAxisValue(MotionEvent.AXIS_VSCROLL),
                    event.getAxisValue(MotionEvent.AXIS_HSCROLL));
            return true;
        }
        final int toolType = event.getToolType(0);
        final float x = event.getX(0);
        final float y = event.getY(0);
        if (toolType == MotionEvent.TOOL_TYPE_MOUSE) {
            nativeMouse(event.getButtonState(), action, x, y);
            return true;
        }
        if (toolType == MotionEvent.TOOL_TYPE_STYLUS || toolType == MotionEvent.TOOL_TYPE_ERASER) {
            float pressure = event.getPressure(0);
            if (pressure > 1.0f) {
                pressure = 1.0f;
            }
            nativePen(event.getPointerId(0), SDL_PEN_DEVICE_TYPE_DIRECT,
                    penButtonState(event, toolType), action, x, y, pressure);
            return true;
        }
        return false;
    }

    private boolean handleKey(KeyEvent event) {
        final int keyCode = event.getKeyCode();
        // Back keeps Android's default (finish the Activity -> native quit),
        // matching SDL3 with SDL_ANDROID_TRAP_BACK_BUTTON unset. Other physical
        // keys become SDL key events (and text via the keymap when input is on).
        if (keyCode == KeyEvent.KEYCODE_BACK) {
            return false;
        }
        // Android delivers OS auto-repeat as repeated ACTION_DOWN with a rising
        // repeatCount. SDLop's window-system path generates its own key repeat
        // (like Wayland/X11, which always pass repeat=false), so consume the OS
        // repeats here to avoid double repeats; forward only initial press/release.
        if (event.getRepeatCount() > 0) {
            return true;
        }
        final boolean down = event.getAction() == KeyEvent.ACTION_DOWN;
        nativeKey(down, keyCode, 0);
        return true;
    }

    /* Relative mouse mode (API 26 pointer capture): captured events carry relative
     * deltas on AXIS_RELATIVE_X/Y. Motion -> nativeMouseRelative; buttons -> the
     * normal mouse path (the pump skips absolute motion while relative). */
    private boolean handleCapturedPointer(MotionEvent event) {
        if (!relativeMouse) {
            return false;
        }
        final int action = event.getActionMasked();
        if (action == MotionEvent.ACTION_MOVE) {
            nativeMouseRelative(event.getAxisValue(MotionEvent.AXIS_RELATIVE_X),
                    event.getAxisValue(MotionEvent.AXIS_RELATIVE_Y));
        } else {
            nativeMouse(event.getButtonState(), action, 0.0f, 0.0f);
        }
        return true;
    }

    /* ---- IME / on-screen keyboard. Called from native (StartTextInput /
     * StopTextInput hooks) on the native main thread; post UI work to the main
     * looper (InputMethodManager requires the UI thread). SDL3 uses a
     * commandHandler + ShowTextInputTask; the x/y/w/h pan&scan region is not used
     * here because the InputConnection is hosted on the SurfaceView directly. ---- */
    boolean showTextInput(int inputType, int x, int y, int w, int h) {
        if (uiHandler == null || surfaceView == null) {
            return false;
        }
        textInputType = inputType;
        uiHandler.post(new ShowTextInputTask(this));
        return true;
    }

    void hideTextInput() {
        if (uiHandler == null || surfaceView == null) {
            return;
        }
        uiHandler.post(new HideTextInputTask(this));
    }

    /* Relative mouse mode toggle (native SetWindowRelativeMouseMode hook). Pointer
     * capture is API 26+; request/release it on the UI thread. */
    boolean setRelativeMouseEnabled(boolean enabled) {
        if (Build.VERSION.SDK_INT < 26) {
            return false;
        }
        relativeMouse = enabled;
        if (uiHandler == null || surfaceView == null) {
            return false;
        }
        uiHandler.post(new PointerCaptureTask(this, enabled));
        return true;
    }

    /* Static nested Runnables (explicit Activity field) - same d8 MethodParameters
     * workaround as the other nested classes; no synthetic outer-instance param. */
    private static class ShowTextInputTask implements Runnable {
        private final SDLOPActivity activity;
        ShowTextInputTask(SDLOPActivity activity) { this.activity = activity; }
        @Override
        public void run() {
            View v = activity.surfaceView;
            if (v == null) {
                return;
            }
            v.requestFocus();
            InputMethodManager imm = (InputMethodManager) activity.getSystemService(Context.INPUT_METHOD_SERVICE);
            if (imm != null) {
                imm.showSoftInput(v, 0);
                if (imm.isAcceptingText()) {
                    onNativeScreenKeyboardShown();
                }
            }
        }
    }

    private static class HideTextInputTask implements Runnable {
        private final SDLOPActivity activity;
        HideTextInputTask(SDLOPActivity activity) { this.activity = activity; }
        @Override
        public void run() {
            View v = activity.surfaceView;
            if (v == null) {
                return;
            }
            InputMethodManager imm = (InputMethodManager) activity.getSystemService(Context.INPUT_METHOD_SERVICE);
            if (imm != null) {
                imm.hideSoftInputFromWindow(v.getWindowToken(), 0);
            }
        }
    }

    private static class PointerCaptureTask implements Runnable {
        private final SDLOPActivity activity;
        private final boolean enable;
        PointerCaptureTask(SDLOPActivity activity, boolean enable) {
            this.activity = activity;
            this.enable = enable;
        }
        @Override
        public void run() {
            View v = activity.surfaceView;
            if (v == null) {
                return;
            }
            if (enable) {
                v.requestPointerCapture();
            } else {
                v.releasePointerCapture();
            }
        }
    }

    /* SDL3's SDLActivity.dispatchingKeyEvent: SDLop routes physical keys through
     * onKeyDown (not the InputConnection), so during IME text updates we are never
     * mid key-dispatch; scancodes for committed text are always generated. */
    static boolean dispatchingKeyEvent() {
        return false;
    }

    @Override
    public void surfaceCreated(SurfaceHolder holder) {
        Log.i(TAG, "surfaceCreated");
        nativeSurfaceCreated(holder.getSurface());
    }

    @Override
    public void surfaceChanged(SurfaceHolder holder, int format, int width, int height) {
        Log.i(TAG, "surfaceChanged " + width + "x" + height);
        nativeSurfaceChanged(width, height);
        // A resize is usually a rotation; refresh the display orientation too.
        nativeSetDisplayOrientation(getNaturalOrientation(), getCurrentRotation());
        // SDL3-style display metrics: real density (densityDpi/160) and panel
        // refresh rate, so content scale / refresh / bounds stay truthful across
        // rotation and density changes instead of the static 1.0 / 60 Hz defaults.
        Display display = getWindowManager().getDefaultDisplay();
        float density = getResources().getDisplayMetrics().densityDpi / 160.0f;
        nativeSetDisplayMetrics(width, height, density, display.getRefreshRate());
        nativeSetHDRHeadroom(getEstimatedHDRHeadroom(display));
    }

    /* SDL3's SDLSurface.getEstimatedHDRHeadroom: Android 15+ (API 35) can report
     * the display HDR/SDR ratio; below that HDR rendering isn't meaningful, so
     * report 1.0 (disabled). The Display HDR methods are API 34+, queried via
     * reflection so this compiles regardless of the project's compile SDK. */
    private float getEstimatedHDRHeadroom(Display display) {
        if (Build.VERSION.SDK_INT < 35) {
            return 1.0f;
        }
        try {
            java.lang.reflect.Method avail = Display.class.getMethod("isHdrSdrRatioAvailable");
            if ((Boolean) avail.invoke(display)) {
                java.lang.reflect.Method ratio = Display.class.getMethod("getHdrSdrRatio");
                float r = (Float) ratio.invoke(display);
                return r > 1.0f ? r : 1.0f;
            }
        } catch (Throwable ignored) {
            // Method absent or display doesn't support it: HDR disabled.
        }
        return 1.0f;
    }

    @Override
    public void surfaceDestroyed(SurfaceHolder holder) {
        Log.i(TAG, "surfaceDestroyed");
        nativeSurfaceDestroyed();
    }

    @Override
    public void onWindowFocusChanged(boolean hasFocus) {
        super.onWindowFocusChanged(hasFocus);
        if (!brokenLibraries) {
            nativeWindowFocusChanged(hasFocus);
        }
    }

    @Override
    protected void onPause() {
        super.onPause();
        if (sensorManager != null && accelerometer != null) {
            unregisterSensorListener(sensorManager, this, accelerometer);
        }
        if (!brokenLibraries) {
            nativePause();
        }
    }

    @Override
    protected void onResume() {
        super.onResume();
        if (sensorManager != null && accelerometer != null) {
            // SENSOR_DELAY_GAME (~20ms) is plenty for a tilt-driven cursor
            // and far cheaper than SENSOR_DELAY_FASTEST.
            registerSensorListener(sensorManager, this, accelerometer, SensorManager.SENSOR_DELAY_GAME);
        }
        if (!brokenLibraries) {
            nativeResume();
        }
    }

    @Override
    protected void onDestroy() {
        // isFinishing() is true when the Activity is going away for good (back
        // press / finish()); false for a config-change recreation (rotation,
        // density, etc.). Only a final finish should quit the native loop -
        // recreation keeps it alive so the new Activity's surface rebinds to
        // the same SDL_Window without a costly teardown/re-init.
        if (!brokenLibraries) {
            nativeDestroy(isFinishing());
        }
        super.onDestroy();
    }

    @Override
    public void onTrimMemory(int level) {
        super.onTrimMemory(level);
        // SDL3's SDLActivity.onTrimMemory reports every trim level as
        // SDL_EVENT_LOW_MEMORY so the app can drop caches before the OS
        // starts killing background processes.
        if (!brokenLibraries) {
            nativeLowMemory();
        }
    }

    @Override
    public void onSensorChanged(SensorEvent event) {
        if (event.sensor.getType() == Sensor.TYPE_ACCELEROMETER) {
            nativeAccel(event.values[0], event.values[1], event.values[2]);
        }
    }

    @Override
    public void onAccuracyChanged(Sensor sensor, int accuracy) {
        // Not needed: keyboard_core.h's tilt-to-joystick mapping just wants
        // a roughly-stable direction, not calibration-grade accuracy.
    }

    /* SDL3-style orientation helpers (SDLActivity.getNaturalOrientation /
     * getCurrentRotation). Natural orientation is inferred from the display
     * rotation combined with the current configuration orientation; the native
     * side maps (natural, rotation) to an SDL_ORIENTATION_* value. */
    private int getNaturalOrientation() {
        Configuration config = getResources().getConfiguration();
        Display display = getWindowManager().getDefaultDisplay();
        int rotation = display.getRotation();
        if (((rotation == Surface.ROTATION_0 || rotation == Surface.ROTATION_180) &&
                config.orientation == Configuration.ORIENTATION_LANDSCAPE) ||
            ((rotation == Surface.ROTATION_90 || rotation == Surface.ROTATION_270) &&
                config.orientation == Configuration.ORIENTATION_PORTRAIT)) {
            return SDL_ORIENTATION_LANDSCAPE;
        }
        return SDL_ORIENTATION_PORTRAIT;
    }

    private int getCurrentRotation() {
        Display display = getWindowManager().getDefaultDisplay();
        switch (display.getRotation()) {
            case Surface.ROTATION_90:  return 90;
            case Surface.ROTATION_180: return 180;
            case Surface.ROTATION_270: return 270;
            default:                   return 0;
        }
    }

    /* SDL3's SDLSensorManager serializes register/unregister and retries on
     * java.util.ConcurrentModificationException, which some devices (Android 16
     * / Samsung Tab S9 Ultra) throw from SensorManager. Static synchronized
     * methods give the same mutual exclusion without a nested instance (also
     * avoiding the d8 MethodParameters issue described above). */
    private static synchronized void registerSensorListener(SensorManager manager, SensorEventListener listener,
                                                            Sensor sensor, int samplingPeriodUs) {
        for (int retries = 0; ; ) {
            try {
                manager.registerListener(listener, sensor, samplingPeriodUs);
                return;
            } catch (java.util.ConcurrentModificationException e) {
                if (++retries > SENSOR_RETRY_COUNT) {
                    Log.w(TAG, "registerListener: giving up after ConcurrentModificationException");
                    return;
                }
                try { Thread.sleep(1); } catch (InterruptedException ignored) { }
            }
        }
    }

    private static synchronized void unregisterSensorListener(SensorManager manager, SensorEventListener listener,
                                                              Sensor sensor) {
        for (int retries = 0; ; ) {
            try {
                manager.unregisterListener(listener, sensor);
                return;
            } catch (java.util.ConcurrentModificationException e) {
                if (++retries > SENSOR_RETRY_COUNT) {
                    Log.w(TAG, "unregisterListener: giving up after ConcurrentModificationException");
                    return;
                }
                try { Thread.sleep(1); } catch (InterruptedException ignored) { }
            }
        }
    }

    private native void nativeInit(boolean hasAccelerometer);
    private static native void nativeRunMain();
    private native void nativeSurfaceCreated(Surface surface);
    private native void nativeSurfaceChanged(int width, int height);
    private native void nativeSetDisplayOrientation(int natural, int rotation);
    private native void nativeSurfaceDestroyed();
    private native void nativeTouch(int action, int pointerId, float x, float y, float pressure);
    private native void nativeMouse(int buttons, int action, float x, float y);
    private native void nativeMouseWheel(float x, float y);
    private native void nativePen(int penId, int deviceType, int buttons, int action, float x, float y, float pressure);
    private native void nativeKey(boolean down, int keyCode, int repeat);
    private native void nativeSetDisplayMetrics(int width, int height, float density, float refreshRate);
    private native void nativeSetHDRHeadroom(float headroom);
    private native void nativeMouseRelative(float xrel, float yrel);
    static native boolean onNativeSoftReturnKey();
    private static native void onNativeKeyboardFocusLost();
    private static native void onNativeScreenKeyboardShown();
    private native void nativeAccel(float x, float y, float z);
    private native void nativeWindowFocusChanged(boolean hasFocus);
    private native void nativePause();
    private native void nativeResume();
    private native void nativeLowMemory();
    private native void nativeDestroy(boolean finishing);
}
