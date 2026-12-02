package io.driftkeys.sdlop;

import android.app.Activity;
import android.hardware.Sensor;
import android.hardware.SensorEvent;
import android.hardware.SensorEventListener;
import android.hardware.SensorManager;
import android.os.Bundle;
import android.util.Log;
import android.view.Surface;
import android.view.SurfaceHolder;
import android.view.SurfaceView;
import android.view.MotionEvent;
import android.view.WindowManager;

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
    private static final String TAG = "DriftKeysSDLop";
    private SurfaceView surfaceView;
    private Thread nativeThread;
    private SensorManager sensorManager;
    private Sensor accelerometer;

    static {
        System.loadLibrary("driftkeys_sdlop");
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
            nativeRunMain();
        }
    }

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);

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
        nativeInit(accelerometer != null);

        // A static runner (no Activity reference) so the long-lived native
        // thread does not leak this Activity if it is destroyed and recreated.
        // On recreation nativeRunMain is a no-op (the loop is already running),
        // so this extra thread simply returns.
        nativeThread = new Thread(new NativeMainRunner(), "SDLOPMain");
        nativeThread.start();
    }

    private boolean handleTouch(MotionEvent event) {
        final int action = event.getActionMasked();
        final int pointerIndex = event.getActionIndex();
        final int pointerId = event.getPointerId(pointerIndex);
        final float x = event.getX(pointerIndex);
        final float y = event.getY(pointerIndex);
        final float pressure = event.getPressure(pointerIndex);
        nativeTouch(action, pointerId, x, y, pressure);
        // Additional simultaneous pointers beyond the action pointer (MOVE batches all of them).
        if (action == MotionEvent.ACTION_MOVE) {
            for (int i = 0; i < event.getPointerCount(); i++) {
                if (i == pointerIndex) continue;
                nativeTouch(action, event.getPointerId(i), event.getX(i), event.getY(i), event.getPressure(i));
            }
        }
        return true;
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
    }

    @Override
    public void surfaceDestroyed(SurfaceHolder holder) {
        Log.i(TAG, "surfaceDestroyed");
        nativeSurfaceDestroyed();
    }

    @Override
    public void onWindowFocusChanged(boolean hasFocus) {
        super.onWindowFocusChanged(hasFocus);
        nativeWindowFocusChanged(hasFocus);
    }

    @Override
    protected void onPause() {
        super.onPause();
        if (sensorManager != null && accelerometer != null) {
            sensorManager.unregisterListener(this, accelerometer);
        }
        nativePause();
    }

    @Override
    protected void onResume() {
        super.onResume();
        if (sensorManager != null && accelerometer != null) {
            // SENSOR_DELAY_GAME (~20ms) is plenty for a tilt-driven cursor
            // and far cheaper than SENSOR_DELAY_FASTEST.
            sensorManager.registerListener(this, accelerometer, SensorManager.SENSOR_DELAY_GAME);
        }
        nativeResume();
    }

    @Override
    protected void onDestroy() {
        // isFinishing() is true when the Activity is going away for good (back
        // press / finish()); false for a config-change recreation (rotation,
        // density, etc.). Only a final finish should quit the native loop -
        // recreation keeps it alive so the new Activity's surface rebinds to
        // the same SDL_Window without a costly teardown/re-init.
        nativeDestroy(isFinishing());
        super.onDestroy();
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

    private native void nativeInit(boolean hasAccelerometer);
    private static native void nativeRunMain();
    private native void nativeSurfaceCreated(Surface surface);
    private native void nativeSurfaceChanged(int width, int height);
    private native void nativeSurfaceDestroyed();
    private native void nativeTouch(int action, int pointerId, float x, float y, float pressure);
    private native void nativeAccel(float x, float y, float z);
    private native void nativeWindowFocusChanged(boolean hasFocus);
    private native void nativePause();
    private native void nativeResume();
    private native void nativeDestroy(boolean finishing);
}
