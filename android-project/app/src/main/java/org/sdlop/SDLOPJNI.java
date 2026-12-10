package org.sdlop;

/**
 * The one Java class SDLop is bound to.
 *
 * <p>Everything else in the bridge is registered at runtime: {@link #registerNatives}
 * takes the host app's Activity (and, optionally, its InputConnection) and binds
 * the C natives to those classes by method name and signature. That is why an
 * app living in any package can host SDLop - the binary carries no package name,
 * and adding a second SDLop-based app does not mean rebuilding the library.
 *
 * <p>The class passed in must declare the same native methods that
 * {@code android-project/.../SDLOPActivity.java} does; that file is the
 * reference to copy. Nothing else about it is fixed: it may extend any Activity
 * subclass and its package is its own business.
 *
 * <p>Call this after {@code System.loadLibrary(...)} and before touching any
 * other native method.
 */
public final class SDLOPJNI {
    private SDLOPJNI() {
    }

    /**
     * Binds SDLop's natives to the given instances.
     *
     * @param activity         the Activity hosting SDLop; must declare every native
     *                         method listed in sdlop_android_jni.c
     * @param inputConnection  the InputConnection instance, or {@code null} if the
     *                         app does not use the soft keyboard (text input then
     *                         reports unsupported instead of failing)
     * @return true when every native was registered
     */
    public static native boolean registerNatives(Object activity, Object inputConnection);
}
