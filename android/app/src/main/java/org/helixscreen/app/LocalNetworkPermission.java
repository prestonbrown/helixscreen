package org.helixscreen.app;

import android.app.Activity;
import android.content.pm.PackageManager;
import android.os.Build;
import android.util.Log;

/**
 * Local network access (ACCESS_LOCAL_NETWORK).
 *
 * Moonraker lives on the LAN, so every connection to a printer depends on this
 * permission where the platform enforces it: an API 37+ device running an app that
 * targets 37+. Anywhere else INTERNET grants it implicitly, and the platform guidance
 * is to neither declare nor request it, so nothing is asked.
 *
 * A refusal is reported to native code, whose connection screens then name the
 * permission (translated) instead of blaming the printer's address. The permission is
 * named by string so this compiles against SDKs without the constant.
 */
final class LocalNetworkPermission {
    static final String PERMISSION = "android.permission.ACCESS_LOCAL_NETWORK";
    static final int REQUEST_CODE = 0x1A17;
    static final int MIN_SDK = 37;

    private static final String TAG = "HelixLocalNet";

    private LocalNetworkPermission() {}

    /** True when the platform gates the LAN behind the permission for this app. */
    static boolean isEnforced(int deviceSdk, int targetSdk) {
        return deviceSdk >= MIN_SDK && targetSdk >= MIN_SDK;
    }

    /** Whether to show the permission prompt now. */
    static boolean shouldRequest(boolean enforced, boolean granted, boolean alreadyAskedThisLaunch) {
        return enforced && !granted && !alreadyAskedThisLaunch;
    }

    private static boolean isEnforcedFor(Activity a) {
        return isEnforced(Build.VERSION.SDK_INT, a.getApplicationInfo().targetSdkVersion);
    }

    private static boolean isDenied(Activity a) {
        return isEnforcedFor(a)
            && a.checkSelfPermission(PERMISSION) != PackageManager.PERMISSION_GRANTED;
    }

    /**
     * Tells native code whether the LAN is refused. Called on create, on every resume
     * (a grant in system settings does not restart the process) and after a prompt.
     */
    static void publish(Activity a) {
        boolean denied = isDenied(a);
        try {
            nativeSetLocalNetworkDenied(denied);
        } catch (UnsatisfiedLinkError e) {
            Log.w(TAG, "native library not loaded; local network state not published");
        }
    }

    /** Asks for the permission when the platform enforces it and it is not yet granted. */
    static void requestIfNeeded(Activity a, boolean alreadyAskedThisLaunch) {
        publish(a);
        boolean enforced = isEnforcedFor(a);
        boolean granted = !isDenied(a);
        if (!shouldRequest(enforced, granted, alreadyAskedThisLaunch)) return;
        Log.i(TAG, "requesting " + PERMISSION);
        a.requestPermissions(new String[] {PERMISSION}, REQUEST_CODE);
    }

    /** Whether a permission-result callback is the answer to this class's request. */
    static boolean isOwnResult(int requestCode) {
        return requestCode == REQUEST_CODE;
    }

    private static native void nativeSetLocalNetworkDenied(boolean denied);
}
